#!/usr/bin/env python3
"""Catch-up in memory on followers (RFC-005 Phase 2c, section 4.10): a replica
applies the row changes of its own binary log on top of the checkpoint it
loaded from the primary, so searches there see what was written since that
checkpoint. Nothing of it is stored; the next checkpoint puts the primary's
graph back, and a takeover starts from the stored checkpoint.

Two servers on a Docker network, A (primary) and B (replica; GTID
replication, the component on both, myvector_index_replication = ON). Two
online indexes stored in InnoDB. A's checkpoint interval is one hour while
the test wants no checkpoint, and two seconds when it wants them (the
component reads it when it starts, so A is restarted in between). B's index
is compared with B's table: the row count, searches for the rows written
after the checkpoint, and recall against an exact search; and after a
checkpoint with the writes stopped, with A's index, answer for answer.

  C1. Inserts, updates and deletes after the last checkpoint reach B's index
      while the checkpoint it follows stays the same. So do a delete and
      re-insert of one key and a row inserted and deleted again.
  C2. A restart of B: it loads the checkpoint and applies the changes after
      it again, and those written while it was down.
  C3. Two clients write to two tables at once (B applies them with parallel
      workers): both indexes on B follow.
  C4. A new checkpoint: B applies it to the graph in memory, without loading
      the index whole, and then answers exactly as A does.
  C5. Checkpoints that arrive while changes are being applied: after a write
      load with a checkpoint every two seconds B answers exactly as A does,
      and no checkpoint failed to apply.
      An online index that B keeps in its own files, written at the same
      time, has every row too.
  C6. A replication filter on another table: the index of a table B does
      replicate still catches up.
      A second vector column added to a table that B's listener already
      follows: the index built on it catches up as well.
  C7. log_replica_updates = OFF on B: B says that catch-up is off and follows
      the checkpoints as before; turned on again, catch-up is on again from
      the next checkpoint.
  C8. Takeover: rows written on A after its last checkpoint are in B's index
      in memory; B is promoted and takes over, has every row once, stores
      its own checkpoints, and after a restart loads an index that matches
      its table. A rejoins as B's replica and answers as B does.
Plugin build: nothing to test (storage=innodb needs the component).

Usage:
  python3 scripts/test-innodb-catchup.py --component-dir dist/component-8.4 \\
      --image mysql:8.4

Exit 0 = all checks passed.
"""

import argparse
import importlib.util
import os
import random
import re
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "replicated", os.path.join(HERE, "test-innodb-replicated.py"))
rep = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(rep)
idle = rep.idle

DIM = rep.DIM
ROWS = 2000
PROBES = 25
NEVER = 3600  # a checkpoint interval the test never reaches


class Table(rep.Table):
    """rep.Table, plus what it deleted and a batch in one client call."""

    def __init__(self, node, name, opts):
        super().__init__(node, name, opts)
        self.deleted = {}

    def batch(self, ins, upd, dele):
        """Inserts, updates and deletes in one mysql call. Returns the ids
        touched: (inserted, updated, deleted)."""
        ins_ids = list(range(self.next_id, self.next_id + ins))
        self.next_id += ins
        live = sorted(self.version)
        upd_ids = random.sample(live, min(upd, len(live)))
        rest = sorted(set(live) - set(upd_ids))
        del_ids = random.sample(rest, min(dele, len(rest)))
        q = ""
        if ins_ids:
            vals = ", ".join(f"({i}, myvector_construct('{rep.vec_text(i, 0)}'))"
                             for i in ins_ids)
            q += f"INSERT INTO {self.name} (id, v) VALUES {vals};"
        for i in upd_ids:
            q += (f"UPDATE {self.name} SET v = myvector_construct("
                  f"'{rep.vec_text(i, self.version[i] + 1)}') WHERE id = {i};")
        if del_ids:
            q += f"DELETE FROM {self.name} WHERE id IN ({','.join(map(str, del_ids))});"
        self.node.sql(q)
        for i in ins_ids:
            self.version[i] = 0
        for i in upd_ids:
            self.version[i] += 1
        for i in del_ids:
            self.deleted[i] = self.version.pop(i)
        return ins_ids, upd_ids, del_ids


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
    tag = f"myv-catch-{os.getpid()}"
    net = tag
    idle.sh(["docker", "network", "create", net])
    nodes = []

    def record(what, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {what}: {detail}"[:800], flush=True)

    def meta(node, t):
        rows = node.sql("SELECT generation, ckpt_seq, state, writer_uuid FROM "
                        f"myvector.index_meta WHERE index_name = '{t.idx}';", db=None)
        if not rows:
            return None
        r = rows[0]
        return {"gen": int(r[0]), "seq": int(r[1]), "state": r[2], "writer": r[3]}

    def at(node, t):
        m = meta(node, t)
        return (m["gen"], m["seq"]) if m else None

    def following(node, t):
        m = re.search(r"Following : generation (\d+), checkpoint (\d+)", node.status(t.idx))
        return (int(m.group(1)), int(m.group(2))) if m else None

    def role(node, t):
        m = re.search(r"Replication : (.*)", node.status(t.idx))
        return m.group(1).strip() if m else "none"

    def catchup(node, t):
        m = re.search(r"Catch-up : (.*)", node.status(t.idx))
        return m.group(1).strip() if m else "no Catch-up line"

    def wait_catchup(node, t, want, timeout=40):
        deadline = time.time() + timeout
        c = ""
        while time.time() < deadline:
            c = catchup(node, t)
            if c.startswith(want):
                return True, c
            time.sleep(1)
        return False, c

    def index_rows(node, t):
        m = re.search(r"Current Rows : (\d+)", node.status(t.idx))
        return int(m.group(1)) if m else -1

    def table_rows(node, t):
        return int(node.sql(f"SELECT COUNT(*) FROM {t.name};")[0][0])

    def ann(node, t, vectors, nn=10):
        """One list of ids per vector, or None when the search fails."""
        q = "".join(f"SELECT CONCAT('r=', myvector_ann_set('{t.idx}','id',"
                    f"myvector_construct('{v}'),'nn={nn},ef_search=200'));" for v in vectors)
        rc, out, err = node.run(q)
        lines = out.splitlines()
        if rc != 0 or len(lines) != len(vectors) or \
                not all(l.startswith("r=[") and l.endswith("]") for l in lines):
            return None
        return [[x for x in line[2:].strip("[]").split(",") if x] for line in lines]

    def probe_vectors(seed=7):
        rnd = random.Random(seed)
        return ["[" + ",".join(f"{rnd.uniform(-1, 1):.5f}" for _ in range(DIM)) + "]"
                for _ in range(PROBES)]

    def caught_up(src, dst, timeout=90):
        deadline = time.time() + timeout
        while time.time() < deadline:
            g = src.sql("SELECT @@GLOBAL.gtid_executed;", db=None)[0][0].replace("\\n", "")
            if dst.sql(f"SELECT GTID_SUBSET('{g}', @@GLOBAL.gtid_executed);",
                       db=None)[0][0] == "1":
                return True
            time.sleep(0.3)
        return False

    def wait_settled(node, t, timeout=90):
        """Writes have stopped: wait until the writer's checkpoint holds them
        (it stops moving over three timer intervals) and its index has the
        table's rows."""
        deadline = time.time() + timeout
        table = table_rows(node, t)
        last, since = None, time.time()
        while time.time() < deadline:
            key = at(node, t)
            if key != last:
                last, since = key, time.time()
            elif time.time() - since > 6 and index_rows(node, t) == table:
                return key
            time.sleep(0.5)
        raise RuntimeError(f"{node.name}: the checkpoint of {t.idx} did not settle in "
                           f"{timeout} s (row {meta(node, t)}, index {index_rows(node, t)} "
                           f"rows, table {table})")

    def follows(prim, repl, t, timeout=90):
        """(ok, detail): `repl` has `prim`'s graph and answers as it does.
        Call it with the writes stopped and the checkpoint settled. The
        answers are compared until they agree: after a checkpoint the
        follower reads its binary log again from before it."""
        deadline = time.time() + timeout
        ok, detail = False, ""
        while True:
            m, f = at(prim, t), following(repl, t)
            if m and f == m:
                a, b = ann(prim, t, probe_vectors()), ann(repl, t, probe_vectors())
                rp, rr, table = index_rows(prim, t), index_rows(repl, t), table_rows(prim, t)
                ok = a is not None and a == b and rp == rr == table
                detail = (f"generation {m[0]} checkpoint {m[1]}; table {table}, writer's "
                          f"index {rp}, follower's {rr}; answers "
                          f"{'equal' if a == b else 'differ'}; catch-up {catchup(repl, t)}")
            else:
                detail = f"{repl.name} at {f}, {prim.name}'s row at {m}; {role(repl, t)}"
            if ok or time.time() > deadline:
                return ok, detail
            time.sleep(1)

    def index_matches_table(node, t, focus=((), (), ()), timeout=60):
        """(ok, detail): the index on `node` holds the rows of the table on
        `node` as they are now. `focus`: (inserted, updated, deleted) ids to
        look up by their own vector, on top of a sample."""
        rnd = random.Random(len(t.version))
        present = [i for i in list(focus[0]) + list(focus[1]) if i in t.version]
        present += rnd.sample(sorted(t.version), min(20, len(t.version)))
        gone = list(focus[2]) + rnd.sample(sorted(t.deleted), min(10, len(t.deleted)))
        gone = [i for i in gone if i not in t.version]
        detail = ""
        deadline = time.time() + timeout
        while True:
            table, rows = table_rows(node, t), index_rows(node, t)
            hit = ann(node, t, [rep.vec_text(i, t.version[i]) for i in present], nn=1)
            miss = ann(node, t, [rep.vec_text(i, t.deleted[i]) for i in gone], nn=1) \
                if gone else []
            approx = ann(node, t, probe_vectors(11))
            if hit is None or miss is None or approx is None:
                ok, detail = False, f"a search failed; role {role(node, t)}"
            else:
                wrong = [i for i, r in zip(present, hit) if r[:1] != [str(i)]]
                back = [i for i, r in zip(gone, miss) if r[:1] == [str(i)]]
                q = "".join(
                    f"SELECT GROUP_CONCAT(id) FROM (SELECT id FROM {t.name} ORDER BY "
                    f"myvector_distance(v, myvector_construct('{v}'), 'L2') LIMIT 10) x;"
                    for v in probe_vectors(11))
                exact = [r[0].split(",") for r in node.sql(q)]
                found = sum(len(set(a) & set(e)) for a, e in zip(approx, exact))
                recall = found / max(1, sum(len(e) for e in exact))
                ok = rows == table and not wrong and not back and recall >= 0.95
                detail = (f"table {table} rows, index {rows}; {len(present)} rows looked "
                          f"up by their vector, {len(wrong)} not found {wrong[:5]}; "
                          f"{len(gone)} deleted rows, {len(back)} still found {back[:5]}; "
                          f"recall {recall:.3f}")
            if ok or time.time() > deadline:
                return ok, detail
            time.sleep(1)

    def writable(node, on):
        v = "OFF" if on else "ON"
        node.sql(f"SET GLOBAL super_read_only = {v}; SET GLOBAL read_only = {v};", db=None)

    def replicate(node, source):
        node.sql(f"CHANGE REPLICATION SOURCE TO SOURCE_HOST='{source.name}', "
                 f"SOURCE_USER='root', SOURCE_PASSWORD='{idle.PW}', SOURCE_AUTO_POSITION=1, "
                 "GET_SOURCE_PUBLIC_KEY=1, SOURCE_CONNECT_RETRY=1, SOURCE_RETRY_COUNT=3600; "
                 "START REPLICA;", db=None)

    def replica_ok(node):
        rows = node.sql("SHOW REPLICA STATUS;", db=None)
        if not rows:
            return False, "no replication channel"
        err = node.sql("SELECT LAST_ERROR_NUMBER, LAST_ERROR_MESSAGE FROM "
                       "performance_schema.replication_applier_status_by_worker "
                       "WHERE LAST_ERROR_NUMBER <> 0;", db=None)
        io, sql_ = rows[0][10], rows[0][11]
        return io == "Yes" and sql_ == "Yes" and not err, f"IO {io}, SQL {sql_} {err[:1]}"

    def checkpoints(node, interval):
        """Restart `node` with that checkpoint interval."""
        node.set_config(myvector_checkpoint_interval=interval)
        node.restart()

    def whole_loads(node, t):
        return node.log().count(f"Index {t.idx}: loaded generation")

    def applied(node, t):
        return node.log().count(f"Index {t.idx}: applied checkpoint")

    try:
        A = rep.Node(args.image, tag + "-a", net, 1)
        nodes.append(A)
        B = rep.Node(args.image, tag + "-b", net, 2)
        nodes.append(B)
        for n in (A, B):
            n.srv.wait_ready()
            n.sql("RESET BINARY LOGS AND GTIDS;", db=None)
            idle.install_component(rep.Unlogged(n.srv), args.component_dir)
        A.set_config(myvector_checkpoint_interval=NEVER, myvector_index_replication="ON",
                     myvector_follower_wait_timeout=rep.WAIT_TIMEOUT)
        B.set_config(myvector_checkpoint_interval=2, myvector_index_replication="ON",
                     myvector_follower_wait_timeout=rep.WAIT_TIMEOUT)
        for n in (A, B):
            n.restart()
        replicate(B, A)
        writable(B, False)
        A.sql("CREATE DATABASE vtest;", db=None)

        t1 = Table(A, "t_one", ",online=Y,storage=innodb")
        t2 = Table(A, "t_two", ",online=Y,storage=innodb")
        for t in (t1, t2):
            t.insert(ROWS)
            out = t.build()
            if "SUCCESS" not in out:
                raise RuntimeError(f"build of {t.idx} failed: {out}")
        ok1, d1 = follows(A, B, t1)
        ok2, d2 = follows(A, B, t2)
        okc, c = wait_catchup(B, t1, "on")
        record("C0 setup: B follows A's indexes, with catch-up on", ok1 and ok2 and okc,
               f"{d1} | {d2} | Catch-up : {c}")

        # ---- C1: changes after the last checkpoint ----
        cp = at(A, t1)
        ids = t1.batch(120, 60, 40)
        ok, detail = index_matches_table(B, t1, ids)
        record("C1 inserts, updates and deletes after the checkpoint reach B's index",
               ok and at(A, t1) == cp and following(B, t1) == cp,
               f"{len(ids[0])} inserts, {len(ids[1])} updates, {len(ids[2])} deletes; A's "
               f"checkpoint {cp} -> {at(A, t1)}, B follows {following(B, t1)}; {detail}")
        # One key deleted and inserted again with another vector, and a row
        # that comes and goes, each statement its own transaction.
        again = sorted(t1.version)[5]
        t1.node.sql(f"DELETE FROM {t1.name} WHERE id = {again};")
        t1.version[again] += 1
        t1.node.sql(f"INSERT INTO {t1.name} (id, v) VALUES ({again}, myvector_construct("
                    f"'{rep.vec_text(again, t1.version[again])}'));")
        brief = t1.next_id
        t1.next_id += 1
        t1.node.sql(f"INSERT INTO {t1.name} (id, v) VALUES ({brief}, myvector_construct("
                    f"'{rep.vec_text(brief, 0)}'));")
        t1.node.sql(f"DELETE FROM {t1.name} WHERE id = {brief};")
        t1.deleted[brief] = 0
        ok, detail = index_matches_table(B, t1, ((), (again,), (brief,)))
        record("C1 a key deleted and inserted again, and a row inserted and deleted",
               ok and at(A, t1) == cp, detail)

        # ---- C2: a restart of B ----
        B.restart()
        ok, detail = index_matches_table(B, t1, ids)
        okc, c = wait_catchup(B, t1, "on")
        record("C2 a restarted B has the changes after the checkpoint again",
               ok and okc and following(B, t1) == cp and at(A, t1) == cp,
               f"B follows {following(B, t1)}; Catch-up : {c}; {detail}")
        idle.sh(["docker", "stop", B.name])
        ids = t1.batch(80, 40, 30)
        idle.sh(["docker", "start", B.name])
        B.srv.wait_ready()
        ok, detail = index_matches_table(B, t1, ids, timeout=90)
        record("C2 and those written while it was down",
               ok and following(B, t1) == cp and at(A, t1) == cp and replica_ok(B)[0],
               f"B follows {following(B, t1)}; {detail}; replication {replica_ok(B)[1]}")

        # ---- C3: two clients, two tables ----
        cp2 = at(A, t2)
        touched = {t1: ([], [], []), t2: ([], [], [])}
        errors = []

        def writer(t):
            try:
                for _ in range(25):
                    got = t.batch(12, 6, 4)
                    for k in range(3):
                        touched[t][k].extend(got[k])
            except Exception as e:  # reported below
                errors.append(repr(e)[:200])

        threads = [threading.Thread(target=writer, args=(t,)) for t in (t1, t2)]
        for th in threads:
            th.start()
        for th in threads:
            th.join()
        ok1, d1 = index_matches_table(B, t1, touched[t1], timeout=90)
        ok2, d2 = index_matches_table(B, t2, touched[t2], timeout=90)
        workers = B.sql("SELECT @@GLOBAL.replica_parallel_workers, "
                        "@@GLOBAL.replica_preserve_commit_order;", db=None)[0]
        record("C3 two tables written at once: both of B's indexes follow",
               ok1 and ok2 and not errors and at(A, t1) == cp and at(A, t2) == cp2
               and int(workers[0]) > 1,
               f"replica_parallel_workers {workers[0]}, commit order {workers[1]}; "
               f"{d1} | {d2} {errors[:1]}")

        # ---- C4: a new checkpoint ----
        loads = whole_loads(B, t1), whole_loads(B, t2)
        deltas = applied(B, t1)
        checkpoints(A, 2)
        new = wait_settled(A, t1)
        wait_settled(A, t2)
        ok1, d1 = follows(A, B, t1)
        ok2, d2 = follows(A, B, t2)
        loads_after = whole_loads(B, t1), whole_loads(B, t2)
        log = B.log()
        record("C4 a new checkpoint is applied to the graph in memory, and B answers as "
               "A does",
               ok1 and ok2 and new != cp and loads_after == loads
               and applied(B, t1) > deltas and "could not be applied" not in log,
               f"A's checkpoint {cp} -> {new}; {applied(B, t1) - deltas} checkpoint(s) "
               f"applied, {loads_after[0] - loads[0]} whole load(s); {d1} | {d2}")
        ok, detail = index_matches_table(B, t1)
        record("C4 and B's index still has its table's rows", ok, detail)

        # ---- C5: checkpoints while changes are being applied ----
        # With them, an online index that each server keeps in its own files:
        # the listener's restarts for the other two must not cost it a row.
        t3 = Table(A, "t_file", ",online=Y")
        t3.insert(500)
        out3 = t3.build()
        caught_up(A, B)
        rc, out3b, err = B.run(f"CALL mysql.myvector_index_build('{t3.idx}','id');")
        deltas = applied(B, t1)
        loads = whole_loads(B, t1)
        seq0 = at(A, t1)
        errors.clear()
        stop = [False]
        failed_searches = [0]

        def load(t):
            try:
                while not stop[0]:
                    t.batch(15, 8, 5)
                    time.sleep(0.1)
            except Exception as e:
                errors.append(repr(e)[:200])

        searches = [0]

        def searcher():
            try:
                while not stop[0]:
                    if ann(B, t1, probe_vectors(3)[:5]) is None:
                        failed_searches[0] += 1
                    searches[0] += 1
                    time.sleep(0.5)
            except Exception as e:
                errors.append(repr(e)[:200])

        threads = [threading.Thread(target=load, args=(t,)) for t in (t1, t2, t3)]
        threads.append(threading.Thread(target=searcher))
        for th in threads:
            th.start()
        # At least 25 s, and until B has applied three checkpoints under
        # the load (a slow machine takes longer over each).
        began = time.time()
        under_load = 0
        try:
            while time.time() - began < 25 or \
                    (applied(B, t1) - deltas < 3 and time.time() - began < 120):
                time.sleep(1)
            under_load = applied(B, t1) - deltas
        finally:
            stop[0] = True
            for th in threads:
                th.join()
        wrote = int(time.time() - began)
        wait_settled(A, t1)
        wait_settled(A, t2)
        ok1, d1 = follows(A, B, t1)
        ok2, d2 = follows(A, B, t2)
        ok3, d3 = index_matches_table(B, t1)
        log = B.log()
        caught_up(A, B)
        ok4, d4 = index_matches_table(B, t3)
        record("C5 an online index in B's own files has its table's rows after the "
               "listener's restarts",
               "SUCCESS" in out3 and "SUCCESS" in out3b and ok4
               and "Catch-up" not in B.status(t3.idx),
               f"build on B: {out3b.strip()[:60]!r}; {d4}")
        A.sql(f"CALL mysql.myvector_index_drop('{t3.idx}'); DROP TABLE {t3.name};")
        caught_up(A, B)
        record("C5 checkpoints arriving under a write load: B ends with A's graphs",
               ok1 and ok2 and ok3 and not errors and failed_searches[0] == 0
               and searches[0] > 0 and under_load >= 3 and whole_loads(B, t1) == loads
               and "could not be applied" not in log and replica_ok(B)[0],
               f"{wrote} s of writes, A's checkpoint {seq0} -> {at(A, t1)}; "
               f"{under_load} checkpoints applied on B under the load, "
               f"{whole_loads(B, t1) - loads} whole loads, {failed_searches[0]} of "
               f"{searches[0]} searches failed; {d1} | {d2} | {d3} {errors[:1]}")

        # ---- C6: a replication filter on another table ----
        checkpoints(A, NEVER)
        caught_up(A, B)
        B.sql("STOP REPLICA SQL_THREAD; CHANGE REPLICATION FILTER "
              "REPLICATE_WILD_IGNORE_TABLE = ('vtest.t_skip%'); START REPLICA SQL_THREAD;",
              db=None)
        skip = Table(A, "t_skipped", ",online=Y,storage=innodb")
        skip.insert(300)
        out = skip.build()
        cp = at(A, t1)
        skip.batch(30, 10, 5)
        ids = t1.batch(60, 30, 20)
        skip.batch(30, 10, 5)
        caught_up(A, B)
        ok, detail = index_matches_table(B, t1, ids)
        there = B.sql("SELECT COUNT(*) FROM information_schema.tables WHERE table_schema = "
                      "'vtest' AND table_name = 't_skipped';", db=None)[0][0]
        s = B.status(t1.idx)
        record("C6 with a filter on another table, the replicated table's index catches up",
               "SUCCESS" in out and ok and there == "0" and "Not following" not in s
               and at(A, t1) == cp and replica_ok(B)[0],
               f"t_skipped on B: {there} table(s); {detail}; "
               f"{re.findall(r'Not following : .*', s)}; replication {replica_ok(B)[1]}")
        A.sql(f"CALL mysql.myvector_index_drop('{skip.idx}'); DROP TABLE {skip.name};")
        caught_up(A, B)
        B.sql("STOP REPLICA SQL_THREAD; CHANGE REPLICATION FILTER "
              "REPLICATE_WILD_IGNORE_TABLE = (); START REPLICA SQL_THREAD;", db=None)

        # ---- C6: a second vector column, added to a table B's listener knows ----
        t4 = Table(A, "t_cols", ",online=Y,storage=innodb")
        t4.insert(300)
        out = t4.build()
        ok0, d0 = follows(A, B, t4)
        w = Table.__new__(Table)
        w.name, w.idx = t4.name, f"vtest.{t4.name}.w"
        A.sql(f"ALTER TABLE {t4.name} ADD COLUMN w VARBINARY({DIM * 4 + 64}) NULL COMMENT "
              f"'MYVECTOR COLUMN type=hnsw,dim={DIM},size={rep.SIZE},idcol=id,dist=L2,"
              f"online=Y,storage=innodb'; UPDATE {t4.name} SET w = v;")
        rc, outw, err = A.run(f"CALL mysql.myvector_index_build('{w.idx}','id');")
        caught_up(A, B)
        okc, c = wait_catchup(B, w, "on")
        vals = ", ".join(f"({i}, myvector_construct('{rep.vec_text(i, 0)}'), "
                         f"myvector_construct('{rep.vec_text(i, 1)}'))"
                         for i in range(1000, 1060))
        A.sql(f"INSERT INTO {t4.name} (id, v, w) VALUES {vals};"
              f"DELETE FROM {t4.name} WHERE id <= 10;")
        caught_up(A, B)
        deadline = time.time() + 60
        while time.time() < deadline and not (
                index_rows(B, w) == index_rows(B, t4) == table_rows(B, t4)):
            time.sleep(1)
        record("C6 a second vector column added later: both of the table's indexes "
               "catch up on B",
               "SUCCESS" in out and "SUCCESS" in (outw or err) and ok0 and okc
               and index_rows(B, w) == index_rows(B, t4) == table_rows(B, t4) == 350,
               f"build: {(outw or err).strip()[:50]!r}; Catch-up : {c}; table "
               f"{table_rows(B, t4)} rows, index on v {index_rows(B, t4)}, on w "
               f"{index_rows(B, w)}")
        A.sql(f"CALL mysql.myvector_index_drop('{w.idx}'); "
              f"CALL mysql.myvector_index_drop('{t4.idx}'); DROP TABLE {t4.name};")
        caught_up(A, B)

        # ---- C7: log_replica_updates = OFF ----
        B.sql("SET PERSIST_ONLY log_replica_updates = OFF;", db=None)
        B.restart()
        okc, c = wait_catchup(B, t1, "off")
        cp = at(A, t1)
        before_rows = index_rows(B, t1)
        t1.batch(50, 20, 10)
        caught_up(A, B)
        time.sleep(5)
        stale = index_rows(B, t1) == before_rows and following(B, t1) == cp
        checkpoints(A, 2)
        wait_settled(A, t1)
        ok, detail = follows(A, B, t1)
        record("C7 log_replica_updates = OFF: B says catch-up is off and follows the "
               "checkpoints",
               okc and "log_replica_updates" in c and stale and ok and replica_ok(B)[0],
               f"Catch-up : {c}; index unchanged before the checkpoint: {stale}; {detail}")
        # What B replicated meanwhile is in none of its binary logs, the last
        # checkpoint's own rows included: catch-up starts again with the
        # first checkpoint taken after the setting is back on.
        B.sql("SET PERSIST_ONLY log_replica_updates = ON;", db=None)
        B.restart()
        t1.batch(20, 10, 5)
        wait_settled(A, t1)
        checkpoints(A, NEVER)
        wait_settled(A, t1)
        ok0, d0 = follows(A, B, t1)
        okc, c = wait_catchup(B, t1, "on")
        cp = at(A, t1)
        ids = t1.batch(50, 20, 10)
        ok, detail = index_matches_table(B, t1, ids)
        record("C7 turned on again, catch-up is on again from the next checkpoint",
               ok0 and okc and ok and at(A, t1) == cp, f"Catch-up : {c}; {d0}; {detail}")

        # ---- C8: takeover ----
        cp = at(A, t1)
        ids = t1.batch(70, 35, 25)
        ids2 = t2.batch(40, 20, 10)
        A.sql("SET GLOBAL super_read_only = ON;", db=None)
        caught_up(A, B)
        ok, detail = index_matches_table(B, t1, ids)
        held = at(B, t1) == cp and following(B, t1) == cp
        record("C8 before the takeover: A's last writes are in B's index, in memory only",
               ok and held, f"B's row and graph at {at(B, t1)} / {following(B, t1)}, A's "
               f"checkpoint {cp}; {detail}")
        B.sql("STOP REPLICA; RESET REPLICA ALL;", db=None)
        writable(B, True)
        rc, out, err = B.run("CALL mysql.MYVECTOR_INDEX_TAKEOVER();", db=None)
        for t in (t1, t2):
            t.node = B
        line = next((l for l in out.splitlines() if l.startswith(t1.idx + ":")), "")
        ok1, d1 = index_matches_table(B, t1, ids)
        ok2, d2 = index_matches_table(B, t2, ids2)
        record("C8 B takes over from the stored checkpoint and has every row once",
               rc == 0 and f"resumed from generation {cp[0]}, checkpoint {cp[1]}" in line
               and ok1 and ok2 and role(B, t1) == "writer"
               and "Catch-up" not in B.status(t1.idx),
               f"{line!r} {err[:200]}; {d1} | {d2}; role {role(B, t1)}")
        more = t1.batch(60, 30, 20)
        new = wait_settled(B, t1)
        wait_settled(B, t2)
        B.restart()
        ok1, d1 = index_matches_table(B, t1, more)
        ok2, d2 = index_matches_table(B, t2, ids2)
        m = meta(B, t1)
        record("C8 B's own checkpoints are sound: after a restart its indexes match its "
               "tables",
               ok1 and ok2 and new != cp and m["writer"] == B.uuid()
               and role(B, t1) == "writer",
               f"B's checkpoint {cp} -> {new}; {d1} | {d2}")
        replicate(A, B)
        wait_settled(B, t1)
        ok1, d1 = follows(B, A, t1)
        ok2, d2 = follows(B, A, t2)
        record("C8 A rejoins as B's replica and answers as B does",
               ok1 and ok2 and role(A, t1) == "follower of " + B.uuid()
               and replica_ok(A)[0],
               f"{d1} | {d2}; role {role(A, t1)}; replication {replica_ok(A)[1]}")

        for n, who in ((A, "A"), (B, "B")):
            log = n.log()
            bad = [l for l in log.splitlines()
                   if "Assertion" in l or "signal 11" in l or "mysqld got signal" in l]
            record(f"{who}'s log has no crash", not bad, f"{bad[:2]}")
    finally:
        if args.keep:
            print(f"kept: {' '.join(n.name for n in nodes)} (network {net})")
        else:
            for n in nodes:
                n.srv.remove()
            idle.sh(["docker", "network", "rm", net], check=False)

    passed = sum(results)
    print(f"\n{'ALL PASSED' if passed == len(results) else 'FAILED'} "
          f"({passed}/{len(results)})")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
