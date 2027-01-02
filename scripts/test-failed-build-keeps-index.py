#!/usr/bin/env python3
"""A MYVECTOR_INDEX_BUILD that fails before it has read the table keeps the
index that was there (#399).

A build reset the index (dropped the graph in memory and the saved files)
before it connected to read the table, and saved the index whatever the read
returned. A build that then could not read the table left an empty index in
memory and saved it over the one that was there. On the plugin, a refused
LOCK TABLES was not even reported (the CALL returned SUCCESS), and a failed
SELECT crashed the server.

The build now connects, locks the table and reads its rows first, and resets
the index only then. This test makes a rebuild fail after the procedure's
validation has passed, in two ways, with the account that myvector.cnf names:

  lock    the account loses LOCK TABLES on the schema: LOCK TABLES is refused.
  select  the account keeps SELECT on the id column only (and UPDATE on the
          vector column, so information_schema still shows it): LOCK TABLES
          works and the SELECT of the rows is refused.

For a file-backed index, an online one, and on the component the same two
with storage=innodb, plus a KNN index (in memory only):

  1. every index is built, and answers searches; new rows are inserted (they
     reach the online indexes only).
  2. "select", then "lock": each rebuild returns an error that says why and
     that the index is left as it was; the server is alive; the index has the
     rows it had; the sampled rows are found by their own vector (same
     answers as before for an index that is not online); the saved index is
     as it was (same file checksums, or the same generation and node count in
     myvector.index_meta). Rows inserted afterwards still reach the online
     indexes.
  3. the server is restarted while LOCK TABLES is still refused: a build of
     an index that is not in memory fails the same way and removes nothing;
     MYVECTOR_INDEX_LOAD then loads the saved index and the searches answer.
  4. with the privileges back, every build succeeds, holds the new rows and
     finds them.
  5. the one case in which the index is still dropped first: the column's
     options changed since the index was opened. The status of a build that
     then cannot read the table says so instead of "left as it was".
  6. MYVECTOR_INDEX_REFRESH of an index with track=, with the same two
     failures: it returns the error without ", Vector Index refreshed at",
     the server is alive (the plugin crashed) and the index is as it was;
     with the privileges back it adds the new rows.

Usage:
  python3 scripts/test-failed-build-keeps-index.py --plugin-dir dist/plugin-8.4
  python3 scripts/test-failed-build-keeps-index.py \\
      --component-dir dist/component-8.4 --image mysql:8.4

Exit 0 = all checks passed.
"""

import argparse
import importlib.util
import os
import random
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "online_idle", os.path.join(HERE, "test-online-updates-idle.py"))
idle = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(idle)

DIM = 8
ROWS = 300
NEW_ROWS = 20   # inserted after the first build
LATE_ROWS = 10  # inserted after the failed builds
SAMPLES = 12
ACCOUNT = "mv_conn"
ACCOUNT_PW = "mv_conn_pw"
SUFFIX = "left as it was"


class Index:
    def __init__(self, table, kind, opts, online=False, innodb=False):
        self.table = table
        self.name = f"vtest.{table}.v"
        self.kind = kind          # HNSW or KNN
        self.opts = opts
        self.online = online
        self.innodb = innodb
        self.vectors = {}
        self.label = (kind + (", storage=innodb" if innodb else
                              (", files" if kind == "HNSW" else ", in memory"))
                      + (", online=Y" if online else ""))

    @property
    def saved(self):
        return self.kind == "HNSW"


def main():
    ap = argparse.ArgumentParser()
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--component-dir")
    mode.add_argument("--plugin-dir")
    ap.add_argument("--image", default="mysql:8.4")
    ap.add_argument("--keep", action="store_true",
                    help="keep the container for debugging")
    args = ap.parse_args()
    component = bool(args.component_dir)
    results = []
    name = f"myv-failbuild-{os.getpid()}"
    # storage=innodb needs GTID mode.
    idle.sh(["docker", "run", "-d", "--name", name,
             "-e", f"MYSQL_ROOT_PASSWORD={idle.PW}", "-e", "MYSQL_ROOT_HOST=%",
             args.image] +
            (["--gtid-mode=ON", "--enforce-gtid-consistency=ON"] if component else []))
    srv = object.__new__(idle.Server)
    srv.name = name
    rnd = random.Random(399)

    indexes = [Index("f", "HNSW", ""), Index("fo", "HNSW", ",online=Y", online=True)]
    if component:
        indexes += [Index("i", "HNSW", ",storage=innodb", innodb=True),
                    Index("io", "HNSW", ",storage=innodb,online=Y", online=True,
                          innodb=True)]
    indexes.append(Index("k", "KNN", ""))
    # For step 6 only: an index with a tracking column, to refresh.
    tracked = Index("r", "HNSW", ",track=ts")

    def record(name, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}"[:600], flush=True)

    def run(q, db="vtest"):
        """(rows, error text); never raises for an SQL error."""
        r = idle.sh(["docker", "exec", "-i", srv.name, "mysql", "-uroot",
                     f"-p{idle.PW}", "-N", "-B"] + ([db] if db else []),
                    inp=q, check=False)
        rows = [line.split("\t") for line in r.stdout.splitlines() if line]
        err = "\n".join(l for l in r.stderr.splitlines() if "password" not in l)
        return rows, err.strip()

    def alive():
        return idle.sh(["docker", "exec", srv.name, "mysqladmin", "ping", "-uroot",
                        f"-p{idle.PW}", "--silent"], check=False).returncode == 0

    def restart():
        idle.sh(["docker", "restart", srv.name])
        for _ in range(90):
            if alive():
                break
            time.sleep(2)
        else:
            raise RuntimeError("MySQL did not come back after the restart")
        # Wait for the binlog listener: it loads the online indexes and then
        # opens its dump session. A build that runs before that is not what
        # this test is about (on the plugin, an online index built while the
        # listener is still starting can be reloaded by it from the files
        # just saved, and then does not follow the binlog).
        for _ in range(60):
            rows, _ = run("SELECT COUNT(*) FROM information_schema.processlist "
                          "WHERE command LIKE 'Binlog Dump%';", db=None)
            if rows and rows[0][0] != "0":
                break
            time.sleep(1)
        time.sleep(2)  # its first events give it a position

    def status_of(rows, err):
        return rows[0][0] if rows and rows[0] else f"(no status) {err}"

    def build(ix):
        return status_of(*run(f"CALL mysql.myvector_index_build('{ix.name}','id');"))

    def refresh(ix):
        return status_of(*run(f"CALL mysql.myvector_index_refresh('{ix.name}','id');"))

    def load(ix):
        return status_of(*run(f"CALL mysql.myvector_index_load('{ix.name}');"))

    def index_rows(ix):
        rows, _ = run(f"CALL mysql.myvector_index_status('{ix.name}');")
        if not rows:
            return -1
        # A KNN index calls them "Rows Inserted".
        m = re.search(r"(?:Current Rows|Rows Inserted) : (\d+)",
                      rows[0][0].replace("\\n", "\n"))
        return int(m.group(1)) if m else -1

    def wait_rows(ix, want, timeout=60):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if index_rows(ix) == want:
                return True
            time.sleep(1)
        return False

    def insert(ix, first, count):
        vals = []
        for i in range(first, first + count):
            ix.vectors[i] = "[" + ",".join(f"{rnd.uniform(-1, 1):.4f}"
                                           for _ in range(DIM)) + "]"
            vals.append(f"({i}, myvector_construct('{ix.vectors[i]}'))")
        srv.sql(f"INSERT INTO {ix.table} (id, v) VALUES " + ", ".join(vals) + ";")

    def answers(ix, ids):
        """The five nearest keys for the vector of each id, or an error."""
        q = "".join(f"SELECT myvector_ann_set('{ix.name}','id',myvector_construct("
                    f"'{ix.vectors[i]}'),'nn=5');" for i in ids)
        rows, err = run(q)
        out = [[int(x) for x in re.findall(r"-?\d+", r[0])] for r in rows]
        return out, err

    def found(ix, ids):
        """(ok, detail): each id is the nearest key for its own vector, and
        every search returns five keys."""
        got, err = answers(ix, ids)
        bad = [i for i, g in zip(ids, got) if len(g) != 5 or g[0] != i]
        ok = len(got) == len(ids) and not bad
        return ok, (f"{len(ids)} searches, {len(got)} answers, {len(bad)} wrong"
                    + (f", first wrong: id {bad[0]} -> {got[ids.index(bad[0])]}"
                       if bad else "") + (f"; {err[:150]}" if err else ""))

    def saved_state(ix):
        """What is saved for the index: file checksums, or its index_meta row."""
        if ix.innodb:
            rows, _ = run("SELECT state, generation, node_count FROM "
                          f"myvector.index_meta WHERE index_name = '{ix.name}';",
                          db=None)
            return tuple(rows[0]) if rows else None
        r = idle.sh(["docker", "exec", "-u", "0", srv.name, "bash", "-c",
                     f"find {index_dir[0]} -maxdepth 1 -type f "
                     f"-name '{ix.name}.hnsw.index*' "
                     "! -name '*.status' ! -name '*.ckpt.state' "
                     "-exec sha256sum {} + 2>/dev/null | sort -k2"], check=False)
        return tuple(tuple(line.split()) for line in r.stdout.splitlines())

    def saved_ok(ix, before):
        """(ok, detail): the saved index is the one that was there. An online
        index is checkpointed as rows arrive, so only what must not change
        is compared for it: its files are there, or its generation."""
        now = saved_state(ix)
        if ix.innodb:
            if ix.online:
                ok = bool(now) and bool(before) and now[:2] == before[:2] and \
                    int(now[2]) >= ROWS
            else:
                ok = bool(now) and now == before
            return ok, f"index_meta (state, generation, nodes) {before} -> {now}"
        if ix.online:
            ok = len(now) >= 3
        else:
            ok = len(now) >= 3 and now == before
        return ok, (f"{len(before)} files before, {len(now)} now, "
                    f"{'same' if now == before else 'different'} checksums")

    def set_privileges(how):
        """The account of myvector.cnf: 'full', or one of the two failures."""
        q = [f"REVOKE ALL PRIVILEGES, GRANT OPTION FROM '{ACCOUNT}'@'%';",
             f"GRANT REPLICATION SLAVE, REPLICATION CLIENT ON *.* TO '{ACCOUNT}'@'%';",
             f"GRANT SELECT ON mysql.* TO '{ACCOUNT}'@'%';"]
        if how == "full":
            q.append(f"GRANT SELECT, LOCK TABLES ON vtest.* TO '{ACCOUNT}'@'%';")
        elif how == "lock":
            q.append(f"GRANT SELECT ON vtest.* TO '{ACCOUNT}'@'%';")
        else:  # select
            q.append(f"GRANT LOCK TABLES ON vtest.* TO '{ACCOUNT}'@'%';")
            for ix in indexes + [tracked]:
                q.append(f"GRANT SELECT (id), UPDATE (v) ON vtest.{ix.table} "
                         f"TO '{ACCOUNT}'@'%';")
        srv.sql("\n".join(q), db=None)

    def write_config():
        datadir = srv.sql("SELECT @@datadir;", db=None)[0][0]
        cnf = (f"myvector_host=127.0.0.1\\nmyvector_port=3306\\n"
               f"myvector_user_id={ACCOUNT}\\nmyvector_user_password={ACCOUNT_PW}\\n")
        for path in [f"{datadir}myvector.cnf"] + (["/myvector.cnf"] if component else []):
            idle.sh(["docker", "exec", "-u", "0", srv.name, "bash", "-c",
                     f"printf '{cnf}' > {path} && chown mysql:mysql {path} && "
                     f"chmod 600 {path}"])

    index_dir = []  # where the index files are: set once the server is up

    EXPECT = {"lock": "LOCK TABLES failed", "select": "Build query failed"}

    def failed_builds(tag, how, todo, before, in_memory=True):
        """Rebuild each index while the build cannot read the table."""
        for ix in todo:
            st = build(ix)
            up = alive()
            record(f"{tag} {ix.label}: the build returns the error",
                   up and not st.startswith("SUCCESS") and EXPECT[how] in st
                   and SUFFIX in st,
                   f"{'server alive' if up else 'SERVER DOWN'}; status: {st[:300]}")
            if not up:
                raise RuntimeError("the server is down")
            if in_memory:
                n = index_rows(ix)
                record(f"{tag} {ix.label}: the index holds the rows it had",
                       n == before[ix.name]["rows"],
                       f"Current Rows = {n}, before the build {before[ix.name]['rows']}")
                ok, detail = found(ix, before[ix.name]["ids"])
                record(f"{tag} {ix.label}: sampled rows are found by their own vector",
                       ok, detail)
                if not ix.online:
                    got, _ = answers(ix, before[ix.name]["ids"])
                    record(f"{tag} {ix.label}: the same answers as before the build",
                           got == before[ix.name]["answers"],
                           f"{sum(a == b for a, b in zip(got, before[ix.name]['answers']))}"
                           f" of {len(before[ix.name]['answers'])} equal")
            if ix.saved:
                ok, detail = saved_ok(ix, before[ix.name]["saved"])
                record(f"{tag} {ix.label}: the saved index is as it was", ok, detail)

    try:
        srv.wait_ready()
        if component:
            idle.install_component(srv, args.component_dir)
        else:
            idle.install_plugin(srv, args.plugin_dir)
            # The index directory must be the same after the restarts.
            srv.sql("SET PERSIST myvector_index_dir = '/var/lib/mysql';", db=None)
        # The component keeps its index files in the data directory.
        index_dir.append(srv.sql("SELECT @@datadir;", db=None)[0][0] if component
                         else "/var/lib/mysql")
        srv.sql("CREATE DATABASE vtest;", db=None)
        for ix in indexes + [tracked]:
            if component:
                # The plugin's MYVECTOR(...) adds the tracking column itself.
                ts = (", ts TIMESTAMP DEFAULT CURRENT_TIMESTAMP"
                      if "track=" in ix.opts else "")
                srv.sql(f"CREATE TABLE {ix.table} (id INT PRIMARY KEY, "
                        f"v VARBINARY({DIM * 4 + 64}) NULL COMMENT 'MYVECTOR COLUMN "
                        f"type={ix.kind},dim={DIM},size=5000,idcol=id,dist=L2{ix.opts}'"
                        f"{ts});")
            else:
                srv.sql(f"CREATE TABLE {ix.table} (id INT PRIMARY KEY, "
                        f"v MYVECTOR(type={ix.kind},dim={DIM},size=5000,idcol=id,"
                        f"dist=L2{ix.opts}) NULL);")
            insert(ix, 1, ROWS)

        # From here on the index procedures and the binlog listener use an
        # account of their own, whose privileges the test takes away.
        srv.sql(f"CREATE USER '{ACCOUNT}'@'%' IDENTIFIED BY '{ACCOUNT_PW}';", db=None)
        set_privileges("full")
        write_config()
        restart()

        # --- 1. build, search, insert ------------------------------------
        before = {}
        for ix in indexes:
            st = build(ix)
            ids = rnd.sample(range(1, ROWS + 1), SAMPLES)
            ok, detail = found(ix, ids)
            record(f"1. {ix.label}: built and searchable",
                   st.startswith("SUCCESS") and index_rows(ix) == ROWS and ok,
                   f"{st[:120]}; {detail}")
            before[ix.name] = {"ids": ids}
        for ix in indexes:
            insert(ix, ROWS + 1, NEW_ROWS)
        for ix in indexes:
            want = ROWS + NEW_ROWS if ix.online else ROWS
            reached = wait_rows(ix, want)
            record(f"1. {ix.label}: {'the new rows reach the index' if ix.online else 'the new rows are in the table only'}",
                   reached, f"Current Rows = {index_rows(ix)} (want {want})")
            b = before[ix.name]
            b["rows"] = want
            b["answers"], _ = answers(ix, b["ids"])
            b["saved"] = saved_state(ix) if ix.saved else None
            if ix.saved:
                record(f"1. {ix.label}: the index is saved",
                       bool(b["saved"]) and (ix.innodb or len(b["saved"]) >= 3),
                       f"{b['saved'] if ix.innodb else [s[1] for s in b['saved']]}")

        # --- 2. builds that cannot read the table ------------------------
        set_privileges("select")
        failed_builds("2a. SELECT refused,", "select", indexes, before)
        set_privileges("lock")
        failed_builds("2b. LOCK TABLES refused,", "lock", indexes, before)

        # An online index still follows the table after its failed builds.
        for ix in indexes:
            insert(ix, ROWS + NEW_ROWS + 1, LATE_ROWS)
        for ix in indexes:
            b = before[ix.name]
            if ix.online:
                b["rows"] += LATE_ROWS
                reached = wait_rows(ix, b["rows"])
                record(f"2c. {ix.label}: rows inserted after the failed builds reach "
                       "the index", reached,
                       f"Current Rows = {index_rows(ix)} (want {b['rows']})")
            if ix.saved and not ix.online:
                ok, detail = saved_ok(ix, b["saved"])
                record(f"2c. {ix.label}: the saved index is still as it was", ok, detail)

        # --- 3. restart; a failed build of an index that is not loaded ---
        restart()
        record("3. the server restarted", alive(), "")
        persistent = [ix for ix in indexes if ix.saved]
        failed_builds("3a. LOCK TABLES refused, not loaded,", "lock",
                      [ix for ix in persistent if not ix.online], before,
                      in_memory=False)
        for ix in persistent:
            if ix.online:
                # Loaded when the server starts.
                reached = wait_rows(ix, before[ix.name]["rows"])
                st = "loaded at start" if reached else "not loaded at start"
            else:
                st = load(ix)
                reached = st.startswith("SUCCESS")
            n = index_rows(ix)
            ok, detail = found(ix, before[ix.name]["ids"])
            record(f"3b. {ix.label}: the saved index loads after the restart and answers",
                   reached and n == before[ix.name]["rows"] and ok,
                   f"{st[:150]}; Current Rows = {n} (want {before[ix.name]['rows']}); "
                   f"{detail}")

        # --- 4. the privileges are back: the build works ------------------
        set_privileges("full")
        total = ROWS + NEW_ROWS + LATE_ROWS
        new_ids = list(range(ROWS + 1, total + 1))
        for ix in indexes:
            st = build(ix)
            n = index_rows(ix)
            ok, detail = found(ix, before[ix.name]["ids"] + new_ids)
            record(f"4. {ix.label}: a later build succeeds and holds the new rows",
                   st.startswith("SUCCESS") and n == total and ok,
                   f"{st[:120]}; Current Rows = {n} (want {total}); {detail}")

        # --- 5. the one case that still drops first: changed options ------
        ix = indexes[0]
        if component:
            srv.sql(f"ALTER TABLE {ix.table} MODIFY v VARBINARY({DIM * 4 + 64}) NULL "
                    f"COMMENT 'MYVECTOR COLUMN type=HNSW,dim={DIM},size=6000,idcol=id,"
                    "dist=L2';")
        else:
            srv.sql(f"ALTER TABLE {ix.table} MODIFY v MYVECTOR(type=HNSW,dim={DIM},"
                    "size=6000,idcol=id,dist=L2) NULL;")
        set_privileges("lock")
        st = build(ix)
        record("5a. options changed, LOCK TABLES refused: the status says that the "
               "earlier index was dropped",
               alive() and EXPECT["lock"] in st and "earlier options was dropped" in st
               and SUFFIX not in st, st[:300])
        set_privileges("full")
        st = build(ix)
        ok, detail = found(ix, before[ix.name]["ids"] + new_ids)
        record("5b. options changed: the build with the privileges back succeeds",
               st.startswith("SUCCESS") and index_rows(ix) == total and ok,
               f"{st[:120]}; {detail}")

        # --- 6. a refresh that cannot read the table ----------------------
        ix = tracked
        st = build(ix)
        ids = rnd.sample(range(1, ROWS + 1), SAMPLES)
        record("6a. an index with track= is built",
               st.startswith("SUCCESS") and index_rows(ix) == ROWS, st[:120])
        time.sleep(1.5)  # the tracking column has a resolution of one second
        insert(ix, ROWS + 1, NEW_ROWS)
        for how, label in (("select", "SELECT"), ("lock", "LOCK TABLES")):
            set_privileges(how)
            st = refresh(ix)
            up = alive()
            n = index_rows(ix) if up else -1
            ok, detail = found(ix, ids) if up else (False, "")
            record(f"6b. {label} refused: the refresh returns the error and does not "
                   "say 'refreshed at'; the index is as it was",
                   up and EXPECT[how] in st and "refreshed at" not in st
                   and n == ROWS and ok,
                   f"{'server alive' if up else 'SERVER DOWN'}; status: {st[:200]}; "
                   f"Current Rows = {n} (want {ROWS}); {detail}")
            if not up:
                raise RuntimeError("the server is down")
        set_privileges("full")
        st = refresh(ix)
        n = index_rows(ix)
        ok, detail = found(ix, ids + list(range(ROWS + 1, ROWS + NEW_ROWS + 1)))
        record("6c. with the privileges back the refresh adds the new rows",
               st.startswith("SUCCESS") and "refreshed at" in st
               and n == ROWS + NEW_ROWS and ok,
               f"{st[:160]}; Current Rows = {n} (want {ROWS + NEW_ROWS}); {detail}")
    except Exception as e:  # a server that went down, a statement that failed
        record("the test ran to its end", False, f"{type(e).__name__}: {e}"[:500])
        if not alive():
            print("--- last lines of the server log ---")
            print("\n".join(srv.log().splitlines()[-25:]))
    finally:
        if not args.keep:
            srv.remove()

    print("PASSED" if results and all(results) else "FAILED")
    return 0 if results and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
