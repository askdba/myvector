#!/usr/bin/env python3
"""Replicated mode refuses a Group Replication member (RFC-005 4.10).

myvector_index_replication = ON has no Group Replication support yet: after a
change of primary nothing would make the new primary the writer of the index
rows, so the indexes would stop being checkpointed without a word. Until that
exists, a server that is a member of a group refuses storage=innodb indexes
in replicated mode, with an error that says why.

One server, which becomes a group of one (bootstrap). Checks:

  G1. The plugin installed but not started (the server has no member row, or
      one that is OFFLINE): replicated mode works as on any server.
  G2. The member ONLINE: a build of a storage=innodb index is refused, the
      error names Group Replication, and no index row is written.
  G3. ... a load of an index stored before is refused the same way.
  G3b. ... an index stored before the server joined can't be built again
      with storage=file either: its stored row is replicated mode's.
  G4. ... a storage=file index is not affected.
  G5. Group Replication stopped: the stored index loads again and the refused
      build succeeds.
  G5b. The way out for such an index: MYVECTOR_INDEX_MIGRATE to 'file' while
      no group is running; in the group formed afterwards it is searched. (A
      group of one: a member taken out of a larger group to do this could not
      join it again, see docs/usage.md.)
  G6. myvector_index_replication = OFF (standalone mode) on an ONLINE member:
      a storage=innodb index builds; the check is replicated mode's only.

Usage:
  python3 scripts/test-innodb-replicated-gr.py --component-dir dist/component-8.4 \\
      --image mysql:8.4

Exit 0 = all checks passed.
"""

import argparse
import importlib.util
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "innodb_replicated", os.path.join(HERE, "test-innodb-replicated.py"))
repl = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(repl)
idle = repl.idle

GROUP = "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee"
ROWS = 200


def main():
    ap = argparse.ArgumentParser()
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--component-dir")
    mode.add_argument("--plugin-dir")
    ap.add_argument("--image", default="mysql:8.4")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    if not args.component_dir:
        print("[PASS] plugin build: storage=innodb needs the component; nothing to test")
        print("\nALL PASSED (1/1)")
        return 0

    results = []
    tag = f"myv-gr-{os.getpid()}"
    idle.sh(["docker", "network", "create", tag])
    N = repl.Node(args.image, tag + "-n", tag, 1)

    def record(what, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {what}: {detail}"[:600], flush=True)

    def member_state():
        r = N.sql("SELECT MEMBER_STATE FROM performance_schema.replication_group_members "
                  "WHERE MEMBER_ID = @@server_uuid;", db=None)
        return r[0][0] if r else "(no row)"

    def start_group():
        # XCom, named: the default is MYSQL from 26.10 on, which wants the
        # server's own port and credentials for it.
        N.sql("SET GLOBAL group_replication_communication_stack = 'XCOM';"
              f"SET GLOBAL group_replication_group_name = '{GROUP}';"
              "SET GLOBAL group_replication_local_address = '127.0.0.1:33061';"
              "SET GLOBAL group_replication_group_seeds = '127.0.0.1:33061';"
              "SET GLOBAL group_replication_bootstrap_group = ON;"
              "START GROUP_REPLICATION;"
              "SET GLOBAL group_replication_bootstrap_group = OFF;", db=None)
        deadline = time.time() + 60
        while member_state() != "ONLINE" and time.time() < deadline:
            time.sleep(1)
        return member_state()

    def stop_group():
        # Leaving the group turns super_read_only on.
        N.sql("STOP GROUP_REPLICATION;"
              "SET GLOBAL super_read_only = OFF; SET GLOBAL read_only = OFF;", db=None)
        return member_state()

    def has_row(t):
        return bool(N.sql("SELECT 1 FROM myvector.index_meta WHERE index_name = "
                          f"'{t.idx}' AND state = 'active';", db=None))

    def load(t):
        rc, out, err = N.run(f"CALL mysql.myvector_index_load('{t.idx}');")
        return out or err

    try:
        N.srv.wait_ready()
        idle.install_component(N.srv, args.component_dir)
        N.sql("INSTALL PLUGIN group_replication SONAME 'group_replication.so';"
              "SET PERSIST group_replication_start_on_boot = OFF;", db=None)
        N.set_config(myvector_index_replication="ON")
        N.restart()
        N.sql("CREATE DATABASE vtest;", db=None)

        # ---- G1: the plugin is there, the server is in no group ----
        a = repl.Table(N, "t_a", ",storage=innodb")
        a.insert(ROWS)
        state = member_state()
        d = repl.Table(N, "t_d", ",storage=innodb")
        d.insert(ROWS)
        outd = d.build()
        out = a.build()
        record("G1 plugin installed, not started: replicated mode works",
               state in ("OFFLINE", "(no row)") and "SUCCESS" in out and has_row(a),
               f"member {state}; {out[:70]}; stored: {has_row(a)}")

        # ---- G2-G4: a member of a group ----
        state = start_group()
        b = repl.Table(N, "t_b", ",storage=innodb")
        b.insert(ROWS)
        out = b.build()
        record("G2 ONLINE member: a storage=innodb build is refused, nothing stored",
               state == "ONLINE" and "SUCCESS" not in out and "Group Replication" in out
               and not has_row(b),
               f"member {state}; {out[:220]}; stored: {has_row(b)}")
        out = load(a)
        record("G3 ONLINE member: a load of a stored index is refused, with the whole "
               "message",
               "SUCCESS" not in out and "Group Replication" in out
               and "docs/usage.md)" in out and "could not be read" not in out,
               out[:260])
        # An index stored before the server joined: its stored row can't be
        # given up here either, so storage=file in the comment is no way out
        # while the server is in the group (G5b is).
        N.sql("ALTER TABLE t_d MODIFY v VARBINARY(96) NULL COMMENT "
              f"'MYVECTOR COLUMN type=hnsw,dim={repl.DIM},size={repl.SIZE},idcol=id,"
              "dist=L2,storage=file';")
        out = d.build()
        N.sql("ALTER TABLE t_d MODIFY v VARBINARY(96) NULL COMMENT "
              f"'MYVECTOR COLUMN type=hnsw,dim={repl.DIM},size={repl.SIZE},idcol=id,"
              "dist=L2,storage=innodb';")
        record("G3b ONLINE member: a stored index is not rebuilt with storage=file",
               "SUCCESS" in outd and "SUCCESS" not in out and "Group Replication" in out
               and has_row(d),
               f"innodb build: {outd[:40]}; file build: {out[:200]}; stored row: {has_row(d)}")
        f = repl.Table(N, "t_f", "")
        f.insert(ROWS)
        out = f.build()
        record("G4 ONLINE member: a storage=file index builds", "SUCCESS" in out, out[:70])

        # ---- G5: out of the group again ----
        state = stop_group()
        outl, outb = load(a), b.build()
        record("G5 group left: the stored index loads and the refused build succeeds",
               state == "OFFLINE" and "SUCCESS" in outl and "SUCCESS" in outb and has_row(b),
               f"member {state}; load: {outl[:60]}; build: {outb[:60]}")

        # The way out for a stored index: moved to files while no group runs.
        rc, outm, errm = N.run(f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{d.idx}', 'file');")
        state = start_group()
        rc, found, err = N.run(
            "SELECT myvector_ann_set('vtest.t_d.v','id',(SELECT v FROM t_d WHERE id = 7),"
            "'nn=1');")
        record("G5b a stored index moved to files with no group running is searched in "
               "the next one",
               "SUCCESS" in outm and state == "ONLINE"
               and found.strip().strip("[]").split(",")[0].strip() == "7",
               f"migrate: {(outm or errm)[:120]}; member {state}; search: "
               f"{found[:40]}{err[:120]}")
        stop_group()

        # ---- G6: standalone mode is not affected ----
        N.set_config(myvector_index_replication="OFF")
        N.restart()
        state = start_group()
        c = repl.Table(N, "t_c", ",storage=innodb")
        c.insert(ROWS)
        out = c.build()
        record("G6 standalone mode on an ONLINE member: a storage=innodb index builds",
               state == "ONLINE" and "SUCCESS" in out and has_row(c),
               f"member {state}; {out[:70]}; stored: {has_row(c)}")
    except Exception as e:  # noqa: BLE001 - report and fail
        record("test ran to completion", False, repr(e))
    finally:
        if not all(results):
            log = idle.sh(["docker", "logs", "--tail", "60", N.name], check=False)
            print("--- server log (tail) ---")
            print((log.stdout + log.stderr)[-6000:])
        if args.keep:
            print(f"container kept: {N.name}")
        else:
            idle.sh(["docker", "rm", "-f", N.name], check=False)
            idle.sh(["docker", "network", "rm", tag], check=False)

    ok = all(results) and results
    print(f"\n{'ALL PASSED' if ok else 'FAILED'} ({sum(results)}/{len(results)})")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
