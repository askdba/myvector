#!/usr/bin/env python3
"""Index administration from SQL needs a privilege (#387).

The MYVECTOR_INDEX_* procedures are wrappers around the SQL function
myvector_search_open_udf. MySQL has no EXECUTE privilege for loadable
functions, so before this fix any account that could connect could call the
function directly and build, reload or drop the index of a table it had no
privileges on: the work runs through the myvector.cnf connection.

The function now requires MYVECTOR_ADMIN (a dynamic privilege the plugin and
the component register) or SUPER, of the account the statement runs as. Inside
a procedure with SQL SECURITY DEFINER that account is the definer, so EXECUTE
on a MYVECTOR_INDEX_* procedure is what lets an ordinary account use it.

This test starts a fresh mysql:<ver> container and checks:
  - MYVECTOR_ADMIN is registered and can be granted;
  - an account with no privileges is refused every action of the function,
    and cannot call the procedures either; the index is untouched;
  - an account with only EXECUTE on the procedures can use them, and is still
    refused the function;
  - an account with MYVECTOR_ADMIN can call the function;
  - a routine defined by an unprivileged account is refused, whoever calls it;
  - root's ordinary workflow is unchanged;
  - component: MYVECTOR_INDEX_MIGRATE (SQL SECURITY INVOKER) needs
    MYVECTOR_ADMIN of the caller.

Usage:
  python3 scripts/test-index-admin-privilege.py --plugin-dir dist/plugin-8.4
  python3 scripts/test-index-admin-privilege.py \\
      --component-dir dist/component-9.7 --image mysql:9.7

Exit 0 = all checks passed.
"""

import argparse
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "online_idle", os.path.join(HERE, "test-online-updates-idle.py"))
idle = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(idle)

DIM = 4
IDX = "vtest.t.v"
REFUSED = "requires the MYVECTOR_ADMIN privilege"
USER_PW = "Idx-admin-pw-1"
QUERY = "myvector_construct('[1,1,1,1]')"


def main():
    ap = argparse.ArgumentParser()
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--plugin-dir", default="dist/plugin-8.4")
    mode.add_argument("--component-dir",
                      help="test a component build instead of the plugin")
    ap.add_argument("--image", default="mysql:8.4")
    ap.add_argument("--keep", action="store_true",
                    help="keep the container for debugging")
    args = ap.parse_args()

    component = bool(args.component_dir)
    srv = idle.Server(args.image, f"myv-idxadm-{os.getpid()}")
    results = []

    def record(name, ok, detail):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}")

    def run(q, user="root", db=None):
        """(rows, error text) of q run as user."""
        pw = idle.PW if user == "root" else USER_PW
        r = idle.sh(["docker", "exec", "-i", srv.name, "mysql", f"-u{user}",
                     f"-p{pw}", "-N", "-B"] + ([db] if db else []),
                    inp=q, check=False)
        rows = [line.split("\t") for line in r.stdout.splitlines() if line]
        err = "\n".join(l for l in r.stderr.splitlines() if "password" not in l)
        return rows, err

    def direct(action, user, extra=""):
        return run(f"SELECT myvector_search_open_udf('{IDX}', '', 'id', "
                   f"'{action}', '{extra}');", user)

    def neighbours():
        """Keys root's search returns, or the error."""
        rows, err = run(f"SELECT myvector_ann_set('{IDX}', 'id', {QUERY}, 'nn=3');")
        return err or (rows[0][0] if rows else "")

    try:
        srv.wait_ready()
        if component:
            idle.install_component(srv, args.component_dir)
        else:
            idle.install_plugin(srv, args.plugin_dir)
        srv.sql("CREATE DATABASE vtest;", db=None)

        if component:
            srv.sql(f"""CREATE TABLE t (id INT PRIMARY KEY,
                v VARBINARY({DIM * 4 + 64}) COMMENT 'MYVECTOR COLUMN """
                    f"""type=hnsw,dim={DIM},size=100,idcol=id,dist=L2');""")
        else:
            srv.sql(f"""CREATE TABLE t (id INT PRIMARY KEY,
                v MYVECTOR(type=HNSW,dim={DIM},size=100));""")
        srv.sql("""INSERT INTO t (id, v) VALUES
            (1, myvector_construct('[1,1,1,1]')),
            (2, myvector_construct('[2,2,2,2]')),
            (3, myvector_construct('[3,3,3,3]'));""")

        # --- 1. root's workflow is unchanged, the privilege exists ----------
        rows, err = run(f"CALL mysql.MYVECTOR_INDEX_BUILD('{IDX}','id');")
        record("1a. root builds an index with the procedure",
               not err and rows and rows[0][0].startswith("SUCCESS"),
               err or f"rows={rows}")
        before = neighbours()
        record("1b. root searches it", before == "[1,2,3]", f"keys={before!r}")
        rows, err = direct("status", "root")
        record("1c. root may call the function directly",
               not err and rows and "Vector Index" in " ".join(rows[0]),
               err or f"rows={rows[:1]}")

        rows, err = run("SHOW PRIVILEGES;")
        record("1d. MYVECTOR_ADMIN is a registered privilege",
               any(r and r[0].upper() == "MYVECTOR_ADMIN" for r in rows),
               err or "SHOW PRIVILEGES")

        # plain: nothing. exec_user: EXECUTE on the procedures only.
        # idx_admin: MYVECTOR_ADMIN only. None of them can read the table.
        _, err = run(f"""
            CREATE USER plain@'%' IDENTIFIED BY '{USER_PW}';
            CREATE USER exec_user@'%' IDENTIFIED BY '{USER_PW}';
            CREATE USER idx_admin@'%' IDENTIFIED BY '{USER_PW}';
            GRANT EXECUTE ON PROCEDURE mysql.MYVECTOR_INDEX_STATUS TO exec_user@'%';
            GRANT EXECUTE ON PROCEDURE mysql.MYVECTOR_INDEX_BUILD TO exec_user@'%';
            GRANT EXECUTE ON PROCEDURE mysql.MYVECTOR_INDEX_DROP TO exec_user@'%';
            GRANT MYVECTOR_ADMIN ON *.* TO idx_admin@'%';""")
        record("1e. the accounts are created and MYVECTOR_ADMIN is granted",
               not err, err or "ok")
        for user in ("plain", "exec_user", "idx_admin"):
            _, err = run("SELECT COUNT(*) FROM vtest.t;", user)
            record(f"1f. {user} cannot read the table", "denied" in err, err or "no error")

        # --- 2. an account with no privileges is refused ---------------------
        actions = ["status", "drop", "build", "load", "save", "refresh"]
        if component:
            actions += ["migrate", "migrate_finish", "note", "replica_warning",
                        "online_warning"]
        for action in actions:
            rows, err = direct(action, "plain",
                               "innodb" if action.startswith("migrate") else "")
            record(f"2a. plain is refused '{action}' of the function",
                   REFUSED in err and not rows, err or f"rows={rows}")
        rows, err = run(f"CALL mysql.MYVECTOR_INDEX_DROP('{IDX}');", "plain")
        record("2b. plain cannot call MYVECTOR_INDEX_DROP",
               "execute command denied" in err, err or f"rows={rows}")
        after = neighbours()
        record("2c. the index is as it was", after == before,
               f"keys={after!r} (want {before!r})")

        # --- 3. EXECUTE on the procedures is enough to use them -------------
        rows, err = run(f"CALL mysql.MYVECTOR_INDEX_STATUS('{IDX}');", "exec_user")
        record("3a. exec_user calls MYVECTOR_INDEX_STATUS",
               not err and rows, err or f"rows={rows[:1]}")
        rows, err = direct("drop", "exec_user")
        record("3b. exec_user is still refused the function",
               REFUSED in err and not rows, err or f"rows={rows}")
        rows, err = run(f"CALL mysql.MYVECTOR_INDEX_LOAD('{IDX}');", "exec_user")
        record("3c. exec_user cannot call a procedure it was not granted",
               "execute command denied" in err, err or f"rows={rows}")
        rows, err = run(f"CALL mysql.MYVECTOR_INDEX_DROP('{IDX}');", "exec_user")
        gone = neighbours()
        record("3d. exec_user drops the index with the procedure",
               not err and gone != before, err or f"search now: {gone!r}")
        rows, err = run(f"CALL mysql.MYVECTOR_INDEX_BUILD('{IDX}','id');", "exec_user")
        back = neighbours()
        record("3e. exec_user builds it again with the procedure",
               not err and rows and rows[0][0].startswith("SUCCESS") and back == before,
               err or f"rows={rows} keys={back!r}")

        # --- 4. MYVECTOR_ADMIN allows the function ---------------------------
        rows, err = direct("status", "idx_admin")
        record("4a. idx_admin (MYVECTOR_ADMIN, no SUPER) calls the function",
               not err and rows and "Vector Index" in " ".join(rows[0]),
               err or f"rows={rows[:1]}")
        _, err = run("REVOKE MYVECTOR_ADMIN ON *.* FROM idx_admin@'%';")
        rows, err2 = direct("status", "idx_admin")
        record("4b. and is refused once it is revoked",
               not err and REFUSED in err2, err or err2 or f"rows={rows}")

        # --- 5. the definer of a routine is who is checked -------------------
        # Wrapping the function in a routine gives no way around the check:
        # a definer without the privilege is refused even when root calls.
        _, err = run(f"""
            CREATE DEFINER = plain@'%' PROCEDURE vtest.wrapped()
              SELECT myvector_search_open_udf('{IDX}', '', 'id', 'drop', '');
            CREATE DEFINER = plain@'%' PROCEDURE vtest.wrapped_invoker()
              SQL SECURITY INVOKER
              SELECT myvector_search_open_udf('{IDX}', '', 'id', 'status', '');
            GRANT EXECUTE ON PROCEDURE vtest.wrapped TO plain@'%';
            GRANT EXECUTE ON PROCEDURE vtest.wrapped_invoker TO plain@'%';""")
        record("5a. routines defined by plain are created", not err, err or "ok")
        rows, err = run("CALL vtest.wrapped();", "plain")
        record("5b. plain's own DEFINER routine is refused",
               REFUSED in err, err or f"rows={rows}")
        rows, err = run("CALL vtest.wrapped();")
        record("5c. and refused when root calls it (it runs as plain)",
               REFUSED in err, err or f"rows={rows}")
        rows, err = run("CALL vtest.wrapped_invoker();", "plain")
        record("5d. an INVOKER routine is refused for plain",
               REFUSED in err, err or f"rows={rows}")
        rows, err = run("CALL vtest.wrapped_invoker();")
        record("5e. and allowed for root",
               not err and rows, err or f"rows={rows[:1]}")
        after = neighbours()
        record("5f. the index is as it was", after == before,
               f"keys={after!r} (want {before!r})")

        # --- 6. MYVECTOR_INDEX_MIGRATE runs as its caller (component) --------
        if component:
            _, err = run(f"""
                CREATE USER mover@'%' IDENTIFIED BY '{USER_PW}';
                GRANT SELECT, ALTER ON vtest.t TO mover@'%';
                GRANT EXECUTE ON PROCEDURE mysql.MYVECTOR_INDEX_MIGRATE TO mover@'%';""")
            record("6a. mover has ALTER on the table and EXECUTE on the procedure",
                   not err, err or "ok")
            rows, err = run(f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{IDX}', 'innodb');",
                            "mover")
            comment = srv.sql("SELECT column_comment FROM information_schema.columns "
                              "WHERE table_schema='vtest' AND table_name='t' "
                              "AND column_name='v';")[0][0]
            record("6b. without MYVECTOR_ADMIN the move is refused, nothing changed",
                   REFUSED in err and "storage=innodb" not in comment,
                   err or f"rows={rows} comment={comment!r}")
            _, err = run("GRANT MYVECTOR_ADMIN ON *.* TO mover@'%';")
            rows, err2 = run(f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{IDX}', 'innodb');",
                             "mover")
            # The move itself needs more than this plain server has (gtid_mode
            # = ON; scripts/test-innodb-migrate.py covers it). What matters
            # here is that the function now answers instead of refusing.
            answer = rows[0][0] if rows and rows[0] else ""
            record("6c. with MYVECTOR_ADMIN the function answers the move",
                   not err and REFUSED not in err2 and
                   answer.startswith(("SUCCESS", "ERROR: index")),
                   err or err2 or f"answer={answer!r}")
            after = neighbours()
            record("6d. the index is as it was", after == before,
                   f"keys={after!r} (want {before!r})")

        # --- 7. the server is fine ------------------------------------------
        r = idle.sh(["docker", "exec", srv.name, "mysqladmin", "ping", "-uroot",
                     f"-p{idle.PW}", "--silent"], check=False)
        record("7. server still answers ping", r.returncode == 0, "mysqladmin ping")
    finally:
        if not args.keep:
            srv.remove()

    print("PASSED" if results and all(results) else "FAILED")
    return 0 if results and all(results) else 1


if __name__ == "__main__":
    sys.exit(main())
