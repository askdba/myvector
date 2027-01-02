#!/usr/bin/env python3
"""The component's myvector.cnf: parsing (#379) and a changed, removed or late
file (#380).

The component used to join the lines of myvector.cnf with commas and parse
them as a column's MYVECTOR(...) options. A line with an empty value
("myvector_socket=") ended the parsing, a '|' in a value dropped every option
before it, and a ',' split the value (#379). It also kept the settings of an
earlier read when the file was gone or refused for its mode or owner, and a
file created after the component had started left online index updates off
with nothing but an error log line to say so (#380).

This test starts a mysql:<ver> container and installs the component with NO
myvector.cnf, then checks:

  A. the late file (#380): with the file created after the component started,
     a build and a load of an online=Y index succeed with a warning on the
     CALL ("Online index updates are off (...): restart the server ..."); a
     build of an index that is not online has no warning; after a server
     restart the listener runs, the warning is gone and inserted rows reach
     the index.
  B. parsing (#379): an empty value followed by other options; a password
     with '|'; a password with ','; and one file with comment lines, an empty
     line, spaces around '=', a key given twice, an unknown key, CRLF line
     ends and a password with '|', ',', '=', '#' and two spaces. The listener
     is started from a file with an empty value and a '|' password, and each
     build must log in as the account the file names (general log).
  C. a file that is no longer usable (#380): removed after a successful
     load, made group or world readable, or owned by another user, the index
     procedures fail with an error that says why, and no login is attempted
     with the account read earlier; with the file back they work again, and
     online updates went on throughout.

The plugin has its own reader and is not affected: with --plugin-dir there is
nothing to test.

Usage:
  python3 scripts/test-component-config-file.py \\
      --component-dir dist/component-8.4 --image mysql:8.4

Exit 0 = pass, 1 = fail.
"""
import argparse
import os
import re
import subprocess
import sys
import time

PW = "myvector"
REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# Accounts the config file names, with passwords the old parser lost.
ACCOUNTS = {
    "u_plain": "plainpw",
    "u_pipe": "ab|cd",
    "u_comma": "ab,cd",
    "u_mix": "p|q,r=s #t  u",
}


def sh(cmd, inp=None, check=True, timeout=600):
    """Run a command. A hung docker/mysql call fails after `timeout` seconds
    instead of stalling the test (600 s allows a first-time image pull)."""
    try:
        r = subprocess.run(cmd, input=inp, capture_output=True, text=True,
                           timeout=timeout)
    except subprocess.TimeoutExpired:
        raise RuntimeError(f"{' '.join(cmd)} timed out after {timeout}s")
    if check and r.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd)} failed:\n{r.stdout}\n{r.stderr}")
    return r


class Server:
    def __init__(self, image, name):
        self.name = name
        sh(["docker", "run", "-d", "--name", name,
            "-e", f"MYSQL_ROOT_PASSWORD={PW}", "-e", "MYSQL_ROOT_HOST=%",
            image])

    def run(self, q, db="vtest"):
        """(rows, error text) of a script; rows are lists of columns."""
        args = ["docker", "exec", "-i", self.name, "mysql", "-uroot",
                f"-p{PW}", "-N", "-B"]
        if db:
            args.append(db)
        r = sh(args, inp=q, check=False)
        err = "\n".join(line for line in r.stderr.splitlines()
                        if "Using a password" not in line)
        rows = [line.split("\t") for line in r.stdout.splitlines() if line]
        return rows, err.strip()

    def sql(self, q, db="vtest"):
        rows, err = self.run(q, db)
        if err:
            raise RuntimeError(f"SQL failed: {err}\n{q[:300]}")
        return rows

    def ping(self):
        # Over TCP: the entrypoint's temporary init server has networking off,
        # so only the final server answers.
        return sh(["docker", "exec", self.name, "mysqladmin", "ping", "-uroot",
                   f"-p{PW}", "-h127.0.0.1", "--protocol=TCP", "--silent"],
                  check=False).returncode == 0

    def wait_ready(self, first=True):
        for _ in range(120):
            if self.ping():
                if not first:
                    return
                # the entrypoint restarts mysqld once after init
                time.sleep(5)
                if self.ping():
                    return
            time.sleep(2)
        raise RuntimeError("MySQL did not become ready")

    def restart(self):
        sh(["docker", "restart", self.name])
        self.wait_ready(first=False)

    def log(self):
        r = sh(["docker", "logs", self.name], check=False)
        return r.stdout + r.stderr

    def remove(self):
        sh(["docker", "rm", "-fv", self.name], check=False)


def install_component(srv, component_dir):
    """Install the component. No myvector.cnf is written: part A needs the
    component to start without one."""
    # The plain mysql:<ver> image may lack libmysqlclient (see
    # scripts/smoke-component.sh); install it from the MySQL CDN if missing.
    sh(["docker", "exec", "-u", "0", srv.name, "bash", "-c", """
        ldconfig -p | grep -q libmysqlclient && exit 0
        V=$(mysqld --version | grep -oE '[0-9]+\\.[0-9]+\\.[0-9]+' | head -1)
        B="https://cdn.mysql.com/Downloads/MySQL-${V%.*}"; A=$(uname -m)
        for p in common client-plugins libs; do
          rpm -ivh --nodeps "$B/mysql-community-$p-$V-1.el9.$A.rpm" || true
        done
        ldconfig"""], check=False)
    pdir = srv.sql("SELECT @@plugin_dir;", db=None)[0][0]
    sh(["docker", "cp", os.path.join(component_dir, "libmyvector_component.so"),
        f"{srv.name}:{pdir}/myvector.so"])
    sh(["docker", "cp", os.path.join(component_dir, "myvector.json"),
        f"{srv.name}:{pdir}/myvector.json"])
    with open(os.path.join(REPO, "sql", "myvector_install_component.sql")) as f:
        srv.sql(f.read(), db="mysql")


def cnf_text(user, password, first="", eol="\n"):
    """A config file for `user`. first: lines put before the settings."""
    lines = ["myvector_host=127.0.0.1", "myvector_port=3306",
             f"myvector_user_id={user}", f"myvector_user_password={password}"]
    return first + eol.join(lines) + eol


def main():
    ap = argparse.ArgumentParser()
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--plugin-dir")
    mode.add_argument("--component-dir", default="dist/component-8.4")
    ap.add_argument("--image", default="mysql:8.4")
    ap.add_argument("--keep", action="store_true",
                    help="keep the container for debugging")
    args = ap.parse_args()
    if args.plugin_dir:
        print("[PASS] plugin build: the plugin has its own config file reader; "
              "nothing to test")
        return 0

    srv = Server(args.image, f"myv-config-file-{os.getpid()}")
    results = []
    state = {"cnf": None}

    def record(what, ok, detail=""):
        results.append((what, bool(ok), detail))
        print(f"[{'PASS' if ok else 'FAIL'}] {what}"
              + (f": {detail}" if detail else ""), flush=True)

    def put_cnf(text, mode="600", owner="mysql:mysql"):
        # As root: an image may run as another user, which cannot chown.
        sh(["docker", "exec", "-i", "-u", "0", srv.name, "bash", "-c",
            f"cat > {state['cnf']} && chown {owner} {state['cnf']} && "
            f"chmod {mode} {state['cnf']}"], inp=text)

    def root_sh(cmd):
        sh(["docker", "exec", "-u", "0", srv.name, "bash", "-c", cmd])

    def call(stmt):
        """(Status text, warning messages) of a CALL of an index procedure."""
        rows, err = srv.run(f"{stmt}; SHOW WARNINGS;")
        if err:
            return f"SQL ERROR: {err}", []
        warnings = [r[2] for r in rows
                    if len(r) == 3 and r[0] in ("Warning", "Note", "Error")]
        status = " ".join(rows[0]) if rows else ""
        return status, warnings

    def build(table):
        return call(f"CALL mysql.myvector_index_build('vtest.{table}.v','id')")

    def current_rows(table):
        rows, _ = srv.run(f"CALL mysql.myvector_index_status('vtest.{table}.v');")
        text = rows[0][0].replace("\\n", "\n") if rows and rows[0] else ""
        m = re.search(r"Current Rows : (\d+)", text)
        return int(m.group(1)) if m else -1

    def wait_rows(table, want, timeout=30):
        got = -1
        deadline = time.time() + timeout
        while time.time() < deadline:
            got = current_rows(table)
            if got == want:
                break
            time.sleep(0.5)
        return got

    def dump_users(timeout=0):
        """The accounts of the binlog dump sessions (the listener's)."""
        deadline = time.time() + timeout
        while True:
            users = [u for (u,) in srv.sql(
                "SELECT user FROM information_schema.processlist "
                "WHERE command LIKE 'Binlog Dump%';", db=None)]
            if users or time.time() >= deadline:
                return users
            time.sleep(1)

    def logins(user):
        """Login attempts of an account so far, successful or refused, from
        the general log (a refused one is logged as 'Access denied for user
        ...')."""
        return int(srv.sql(
            "SELECT COUNT(*) FROM mysql.general_log WHERE command_type = "
            f"'Connect' AND CONVERT(argument USING utf8mb4) LIKE '%{user}%';",
            db=None)[0][0])

    next_id = [1]

    def insert(table, n):
        rows = ",".join(
            f"({i},myvector_construct('[{i % 7},{i % 5},{i % 3},1]'))"
            for i in range(next_id[0], next_id[0] + n))
        next_id[0] += n
        srv.sql(f"INSERT INTO {table} VALUES {rows};")

    try:
        srv.wait_ready()
        srv.sql("CREATE DATABASE vtest;", db=None)
        for user, password in ACCOUNTS.items():
            srv.sql(f"CREATE USER '{user}'@'%' IDENTIFIED BY '{password}'; "
                    f"GRANT ALL ON *.* TO '{user}'@'%';", db=None)
        srv.sql("SET GLOBAL log_output = 'TABLE'; SET GLOBAL general_log = ON;",
                db=None)
        datadir = srv.sql("SELECT @@datadir;", db=None)[0][0]
        state["cnf"] = f"{datadir}myvector.cnf"

        # ---- A. the file is created after the component has started -------
        install_component(srv, args.component_dir)
        record("A1. without myvector.cnf the error log says online updates "
               "are off",
               "no connection settings in" in srv.log())
        opts = "type=hnsw,dim=4,size=10000,m=16,ef=50,idcol=id,dist=L2"
        srv.sql(f"""CREATE TABLE t (id INT PRIMARY KEY, v VARBINARY(128)
            COMMENT 'MYVECTOR COLUMN {opts},online=Y');
            CREATE TABLE t2 (id INT PRIMARY KEY, v VARBINARY(128)
            COMMENT 'MYVECTOR COLUMN {opts}');""")
        insert("t", 50)
        srv.sql("INSERT INTO t2 SELECT * FROM t;")

        status, warnings = build("t")
        record("A2. without the file a build fails and says the file does "
               "not exist",
               status.startswith("ERROR") and "does not exist" in status,
               status)

        put_cnf(cnf_text("root", PW))
        status, warnings = build("t")
        text = " ".join(warnings)
        record("A3. with the file created late, a build of an online=Y index "
               "succeeds", status.startswith("SUCCESS"), status)
        record("A4. ... and warns that online updates are off until a restart",
               "Online index updates are off" in text
               and "restart the server" in text, text or "no warning")
        status, warnings = call("CALL mysql.myvector_index_load('vtest.t.v')")
        text = " ".join(warnings)
        record("A5. a load of the online=Y index warns too",
               status.startswith("SUCCESS")
               and "Online index updates are off" in text,
               f"{status} / {text or 'no warning'}")
        status, warnings = build("t2")
        record("A6. a build of an index that is not online has no warning",
               status.startswith("SUCCESS") and not warnings,
               f"{status} / {warnings}")
        insert("t", 5)
        time.sleep(3)
        got = current_rows("t")
        record("A7. rows inserted meanwhile do not reach the index (the "
               "warning is true)", got == 50, f"Current Rows {got}, expected 50")

        # The listener starts from a file the old parser lost: an empty value
        # first, then a password with '|'.
        put_cnf(cnf_text("u_pipe", ACCOUNTS["u_pipe"],
                         first="myvector_socket=\n"))
        srv.restart()
        srv.sql("SET GLOBAL log_output = 'TABLE'; SET GLOBAL general_log = ON;",
                db=None)
        users = dump_users(timeout=60)
        record("A8. after a restart the listener runs, as the account of a "
               "file with an empty value and a '|' password",
               users == ["u_pipe"], f"binlog dump sessions: {users}")
        status, warnings = build("t")
        record("A9. a build of the online=Y index has no warning now",
               status.startswith("SUCCESS") and not warnings,
               f"{status} / {warnings}")
        insert("t", 5)
        got = wait_rows("t", 60)
        record("A10. inserted rows reach the index", got == 60,
               f"Current Rows {got}, expected 60")

        # ---- B. parsing ---------------------------------------------------
        def parses(label, user, text):
            before = logins(user)
            put_cnf(text)
            status, warnings = build("t2")
            after = logins(user)
            record(f"{label}: the build succeeds, logged in as {user}",
                   status.startswith("SUCCESS") and after > before,
                   f"{status}; logins of {user}: {before} -> {after}")

        parses("B1. an empty value followed by other options", "u_plain",
               cnf_text("u_plain", ACCOUNTS["u_plain"],
                        first="myvector_socket=\n"))
        parses("B2. a password with '|'", "u_pipe",
               cnf_text("u_pipe", ACCOUNTS["u_pipe"]))
        parses("B3. a password with ','", "u_comma",
               cnf_text("u_comma", ACCOUNTS["u_comma"]))
        parses("B4. comments, an empty line, spaces around '=', a key given "
               "twice, an unknown key, CRLF, a password with '|' ',' '=' '#' "
               "and two spaces", "u_mix",
               "# settings, with a = and a , in the comment\r\n"
               "\r\n"
               "myvector_socket=\r\n"
               "  myvector_host =  127.0.0.1\t\r\n"
               "myvector_port = 3306\r\n"
               "some_unknown_key=whatever\r\n"
               "myvector_user_id=u_plain\r\n"
               "myvector_user_id = u_mix\r\n"
               f"myvector_user_password={ACCOUNTS['u_mix']}\r\n")

        # ---- C. a file that is no longer usable ---------------------------
        good = cnf_text("u_plain", ACCOUNTS["u_plain"])

        def refused(label, make_unusable, want):
            put_cnf(good)
            status, _ = build("t2")
            loaded = status.startswith("SUCCESS")
            before = logins("u_plain")
            make_unusable()
            status, _ = build("t2")
            after = logins("u_plain")
            record(f"{label}: the build fails and says why",
                   loaded and status.startswith("ERROR") and want in status,
                   status if loaded else "the build before it failed")
            record(f"{label}: no login with the account read earlier",
                   after == before, f"logins of u_plain: {before} -> {after}")
            status, _ = call("CALL mysql.myvector_index_load('vtest.t2.v')")
            record(f"{label}: a load fails the same way",
                   status.startswith("ERROR") and want in status, status)

        refused("C1. the file removed after a successful load",
                lambda: root_sh(f"rm -f {state['cnf']}"), "does not exist")
        refused("C2. the file made group readable (0640)",
                lambda: root_sh(f"chmod 640 {state['cnf']}"), "is refused")
        refused("C3. the file made world readable (0644)",
                lambda: root_sh(f"chmod 644 {state['cnf']}"), "is refused")
        # mysqld does not run as root in the server image, so it cannot open
        # a 0600 file of another user at all.
        refused("C4. the file given to another user (root, 0600)",
                lambda: root_sh(f"chown root:root {state['cnf']}"),
                "cannot be opened")

        put_cnf(good)
        status, warnings = build("t2")
        record("C5. with the file back a build succeeds",
               status.startswith("SUCCESS"), status)
        insert("t", 5)
        got = wait_rows("t", 65)
        record("C6. online updates went on: inserted rows reach the online "
               "index", got == 65, f"Current Rows {got}, expected 65")
        users = dump_users()
        record("C7. the listener still has its one session",
               users == ["u_pipe"], f"binlog dump sessions: {users}")
    except Exception as e:  # noqa: BLE001
        record("no exception", False, str(e))
    finally:
        if args.keep:
            print(f"container kept: {srv.name}")
        else:
            srv.remove()

    failed = [r for r in results if not r[1]]
    print(f"\n{len(results) - len(failed)} of {len(results)} checks passed")
    if failed:
        print("\nFAILED:")
        for what, _, detail in failed:
            print(f"  - {what}: {detail}")
        return 1
    print("\nPASSED")
    return 0


if __name__ == "__main__":
    sys.exit(main())
