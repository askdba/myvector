#!/usr/bin/env python3
"""MYVECTOR_INDEX_MIGRATE to InnoDB in replicated mode (RFC-005 Phase 2b,
section 4.11), and the "replicas are connected" warning (4.8).

Three servers on a Docker network: P (the primary), R1 (a replica that has its
own file index of every table) and R2 (a replica that never built the indexes
that are not online). GTID replication, the component on all three,
myvector_index_replication = ON.

  M0. Setup: every index is file-backed; R1 answers from its own files.
  M1. MYVECTOR_INDEX_MIGRATE(..., 'innodb') on P, for an online index and one
      that is not: R1 and R2 follow P's index without a restart, R1's files
      are removed, and later writes on P reach both. No replica wrote
      anything.
  M2. Searches on R1 run through M1: none fails.
  M3. Refused, with nothing changed: on a replica and on a read-only
      primary. (The move to 'file': test-innodb-tofile-replicated.py.)
  M4. The primary is killed (kill -9) after the first step, and after the
      ALTER TABLE: after its restart the move is taken back (the files stay
      the index, and the procedure moves it again) or finished by itself.
  M5. Replicas restarted while the move is unfinished, before and after the
      ALTER TABLE: R1 serves its own files, no replica writes, and both follow
      once the move is complete.
  M6. A takeover in the middle. On R1, which has files: the procedure there
      finishes the move from them, and an index it switched to as a follower
      is its own to rebuild. Then on R2, which has none: the copy the old
      primary stored is used. The other servers follow the new primary.
  M8. The move starts while a build of R1's own file index is adding rows
      (checked): R1 ends up following P's index, with P's answers.
  M7. Without replicated mode: a build or a move to storage=innodb warns
      while replicas are connected, and not otherwise; MyVector's own
      listener is not taken for a replica.
Plugin build: nothing to test (storage=innodb needs the component).

Usage:
  python3 scripts/test-innodb-migrate-replicated.py \\
      --component-dir dist/component-8.4 --image mysql:8.4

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
ROWS = 1500
PROBES = 20
DATADIR = "/var/lib/mysql"
BASE = f"MYVECTOR COLUMN type=hnsw,dim={DIM},size={rep.SIZE},idcol=id,dist=L2"


def probe_vectors(seed=7):
    rnd = random.Random(seed)
    return ["[" + ",".join(f"{rnd.uniform(-1, 1):.5f}" for _ in range(DIM)) + "]"
            for _ in range(PROBES)]


def call(node, q):
    rc, out, err = node.run(q)
    return (out or err).replace("\\n", "\n")


def meta(node, t):
    rows = node.sql("SELECT generation, ckpt_seq, state, format_version, writer_uuid "
                    f"FROM myvector.index_meta WHERE index_name = '{t.idx}';", db=None)
    if not rows:
        return None
    r = rows[0]
    return {"gen": int(r[0]), "seq": int(r[1]), "state": r[2], "format": int(r[3]),
            "writer": r[4]}


def status(node, t):
    return node.status(t.idx)


def storage(node, t):
    m = re.search(r"Storage : (\w+)", status(node, t))
    return m.group(1) if m else None


def role(node, t):
    m = re.search(r"Replication : (.*)", status(node, t))
    return m.group(1).strip() if m else "none"


def following(node, t):
    m = re.search(r"Following : generation (\d+), checkpoint (\d+)", status(node, t))
    return (int(m.group(1)), int(m.group(2))) if m else None


def index_rows(node, t):
    m = re.search(r"Current Rows : (\d+)", status(node, t))
    return int(m.group(1)) if m else -1


def table_rows(node, t):
    return int(node.sql(f"SELECT COUNT(*) FROM {t.name};")[0][0])


def ann(node, t, vectors, nn=10):
    """One list of ids per vector, or None when the search fails."""
    q = "".join(f"SELECT CONCAT('r=', myvector_ann_set('{t.idx}','id',"
                f"myvector_construct('{v}'),'nn={nn},ef_search=200'));" for v in vectors)
    rc, out, err = node.run(q)
    lines = out.splitlines()
    # A search that fails at run time gives NULL, not an error.
    if rc != 0 or len(lines) != len(vectors) or \
            not all(l.startswith("r=[") and l.endswith("]") for l in lines):
        return None
    return [[x for x in line[2:].strip("[]").split(",") if x] for line in lines]


def files(node, t):
    r = idle.sh(["docker", "exec", node.name, "bash", "-c",
                 f"ls {DATADIR}/{t.idx}.hnsw.index* 2>/dev/null"], check=False)
    return sorted(os.path.basename(f) for f in r.stdout.split())


def comment(node, t):
    return node.sql("SELECT column_comment FROM information_schema.columns WHERE "
                    f"table_schema = 'vtest' AND table_name = '{t.name}' AND "
                    "column_name = 'v';", db=None)[0][0]


def migrate(node, t, target="innodb"):
    return call(node, f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{t.idx}', '{target}');")


def step1(node, t):
    """The procedure's first step alone: the index is saved to InnoDB, and the
    column comment still names the files."""
    return call(node, f"SELECT myvector_search_open_udf('{t.idx}', '', '', 'migrate', "
                      "'innodb');")


def alter(node, t):
    """The procedure's second step alone."""
    node.sql(f"ALTER TABLE {t.name} MODIFY COLUMN v VARBINARY({DIM * 4 + 64}) NULL "
             f"COMMENT '{comment(node, t)},storage=innodb';")


def build(node, t):
    return call(node, f"CALL mysql.myvector_index_build('{t.idx}','id');")


def writable(node, on):
    v = "OFF" if on else "ON"
    node.sql(f"SET GLOBAL super_read_only = {v}; SET GLOBAL read_only = {v};", db=None)


def replicate(node, source):
    node.sql("STOP REPLICA;", db=None)
    node.sql(f"CHANGE REPLICATION SOURCE TO SOURCE_HOST='{source.name}', "
             f"SOURCE_USER='root', SOURCE_PASSWORD='{idle.PW}', SOURCE_AUTO_POSITION=1, "
             "SOURCE_CONNECT_RETRY=2, SOURCE_RETRY_COUNT=1000, GET_SOURCE_PUBLIC_KEY=1; "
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


def caught_up(src, dst, timeout=90):
    deadline = time.time() + timeout
    while time.time() < deadline:
        g = src.sql("SELECT @@GLOBAL.gtid_executed;", db=None)[0][0].replace("\\n", "")
        if dst.sql(f"SELECT GTID_SUBSET('{g}', @@GLOBAL.gtid_executed);",
                   db=None)[0][0] == "1":
            return True
        time.sleep(0.3)
    return False


def wrote_nothing(node):
    """No transaction of the node's own: a replica that only read."""
    g = node.sql("SELECT @@GLOBAL.gtid_executed;", db=None)[0][0]
    return node.uuid() not in g


def wait_for(cond, timeout=90, step=0.5):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if cond():
            return True
        time.sleep(step)
    return bool(cond())


def wait_settled(node, t, timeout=120):
    """Writes have stopped: the writer's checkpoint stops moving and its
    index has the table's rows."""
    deadline = time.time() + timeout
    table = table_rows(node, t)
    last, since = None, time.time()
    while time.time() < deadline:
        m = meta(node, t)
        key = (m["gen"], m["seq"], m["state"]) if m else None
        if key != last:
            last, since = key, time.time()
        elif time.time() - since > 6 and index_rows(node, t) == table:
            return m
        time.sleep(0.5)
    raise RuntimeError(f"{node.name}: the checkpoint of {t.idx} did not settle in "
                       f"{timeout} s (row {meta(node, t)}, index {index_rows(node, t)} "
                       f"rows, table {table})")


def follows(prim, repl, t, timeout=120):
    """(ok, detail): `repl` follows `prim`'s index and answers as it does."""
    deadline = time.time() + timeout
    f = m = None
    while time.time() < deadline:
        m = meta(prim, t)
        f = following(repl, t)
        if m and m["state"] == "active" and f == (m["gen"], m["seq"]):
            break
        time.sleep(0.5)
    if not m or f != (m["gen"], m["seq"]):
        return False, (f"{repl.name} at {f}, {prim.name}'s row {m}; role {role(repl, t)}; "
                       f"storage {storage(repl, t)}")
    a, b = ann(prim, t, probe_vectors()), ann(repl, t, probe_vectors())
    rp, rr, table = index_rows(prim, t), index_rows(repl, t), table_rows(prim, t)
    want = "follower of " + prim.uuid()
    ok = a is not None and a == b and rp == rr == table and role(repl, t) == want
    return ok, (f"{repl.name}: generation {m['gen']} checkpoint {m['seq']}; table {table}, "
                f"writer's index {rp}, follower's {rr}; answers "
                f"{'equal' if a == b else 'differ'}; role {role(repl, t)}")


def matches_table(node, t):
    """(ok, detail): the index on `node` has the table's rows and finds them."""
    rnd = random.Random(len(t.version))
    ids = rnd.sample(sorted(t.version), min(25, len(t.version)))
    hit = ann(node, t, [rep.vec_text(i, t.version[i]) for i in ids], nn=1)
    table, rows = table_rows(node, t), index_rows(node, t)
    if hit is None:
        return False, "a search failed"
    wrong = [i for i, r in zip(ids, hit) if r[:1] != [str(i)]]
    return rows == table and not wrong, (f"table {table} rows, index {rows}; {len(ids)} "
                                         f"rows looked up, {len(wrong)} not found")


def crash(node):
    idle.sh(["docker", "kill", "-s", "KILL", node.name])
    idle.sh(["docker", "start", node.name])
    node.srv.wait_ready()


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
    tag = f"myv-migr-{os.getpid()}"
    net = tag
    idle.sh(["docker", "network", "create", net])
    P = rep.Node(args.image, tag + "-p", net, 1)
    R1 = rep.Node(args.image, tag + "-r1", net, 2)
    R2 = rep.Node(args.image, tag + "-r2", net, 3)
    nodes = (P, R1, R2)

    def record(what, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {what}: {detail}"[:800], flush=True)

    def both(prim, repls, t):
        """follows() for every replica: (ok, detail)."""
        res = [follows(prim, r, t) for r in repls]
        return all(o for o, _ in res), " | ".join(d for _, d in res)

    try:
        for n in nodes:
            for attempt in range(3):  # three servers initialize at once
                try:
                    n.srv.wait_ready()
                    break
                except RuntimeError:
                    if attempt == 2:
                        raise
            # On a busy host the entrypoint's own restart can come later than
            # wait_ready() allows for.
            if not wait_for(lambda: n.run("RESET BINARY LOGS AND GTIDS;", db=None)[0] == 0,
                            120, 3):
                raise RuntimeError(f"{n.name} did not come up")
            idle.install_component(rep.Unlogged(n.srv), args.component_dir)
        for n in nodes:
            n.set_config(myvector_checkpoint_interval=2, myvector_index_replication="ON",
                         myvector_follower_wait_timeout=rep.WAIT_TIMEOUT)
            n.restart()
        for r in (R1, R2):
            replicate(r, P)
            writable(r, False)
        P.sql("CREATE DATABASE vtest;", db=None)
        puuid, r1uuid, r2uuid = P.uuid(), R1.uuid(), R2.uuid()

        names = {"on": ",online=Y", "off": "", "ref": "", "k1": ",online=Y",
                 "k2": ",online=Y", "t3on": ",online=Y", "t3off": "", "n1": "", "n2": ""}
        T = {}
        for name, opts in names.items():
            t = T[name] = rep.Table(P, "t_" + name, opts)
            t.insert(ROWS)
            out = build(P, t)
            if "SUCCESS" not in out:
                raise RuntimeError(f"build of {t.idx} failed: {out}")
        if not (caught_up(P, R1) and caught_up(P, R2)):
            raise RuntimeError("the replicas did not catch up")
        # R1 has its own file index of every table; R2 builds none (an online
        # index it has anyway, from its own binlog).
        for t in T.values():
            out = build(R1, t)
            if "SUCCESS" not in out:
                raise RuntimeError(f"build of {t.idx} on R1 failed: {out}")
        on, off = T["on"], T["off"]

        # ---- M0 ----
        ok_on, d_on = matches_table(R1, on)
        ok_off, d_off = matches_table(R1, off)
        record("M0 setup: file-backed everywhere, R1 answers from its own files",
               ok_on and ok_off and storage(R1, on) == "file" and storage(P, on) == "file"
               and files(R1, on) and files(R1, off) and not files(R2, off)
               and meta(P, on) is None,
               f"{d_on} | {d_off}; R1 files of {off.name}: {len(files(R1, off))}, R2's: "
               f"{len(files(R2, off))}")

        # ---- M1, M2 ----
        stop = threading.Event()
        searched = {"n": 0, "failed": 0}

        def searcher():
            v = probe_vectors(3)[:3]
            while not stop.is_set():
                try:
                    r = ann(R1, on, v)
                except Exception:  # noqa: BLE001  (a client that timed out)
                    r = None
                searched["n"] += 1
                if r is None or any(not x for x in r):
                    searched["failed"] += 1

        th = threading.Thread(target=searcher, daemon=True)
        th.start()
        out_on, out_off = migrate(P, on), migrate(P, off)
        ok1, d1 = both(P, (R1, R2), on)
        ok2, d2 = both(P, (R1, R2), off)
        stop.set()
        th.join()
        record("M1 migrate on P: R1 and R2 follow the online index without a restart",
               "SUCCESS" in out_on and ok1 and storage(P, on) == "innodb"
               and "storage=innodb" in comment(R1, on), f"{out_on.strip()!r}; {d1}")
        record("M1 ... and the index that is not online (R2 never had it)",
               "SUCCESS" in out_off and ok2, f"{out_off.strip()!r}; {d2}")
        r1log = R1.log()
        record("M1 R1's own files are removed, and no replica wrote anything",
               not files(R1, on) and not files(R1, off) and not files(P, on)
               and r1log.count("its own files are removed") == 2
               and wrote_nothing(R1) and wrote_nothing(R2)
               and replica_ok(R1)[0] and replica_ok(R2)[0],
               f"R1 files {files(R1, on) + files(R1, off)}; "
               f"{r1log.count('its own files are removed')} switches in R1's log; "
               f"replication {replica_ok(R1)[1]} / {replica_ok(R2)[1]}")
        record("M2 searches on R1 during the move: none failed",
               searched["n"] > 5 and searched["failed"] == 0,
               f"{searched['n']} rounds of 3 searches, {searched['failed']} failed")
        before = meta(P, on)
        on.insert(80)
        on.update(40)
        on.delete(20)
        m = wait_settled(P, on)
        ok1, d1 = both(P, (R1, R2), on)
        okt, dt = matches_table(R1, on)
        record("M1 later writes on P reach both replicas at the next checkpoint",
               ok1 and okt and m["seq"] > before["seq"] and m["writer"] == puuid,
               f"checkpoint {before['seq']} -> {m['seq']}; {d1}; R1: {dt}")

        # ---- M3: refusals ----
        ref = T["ref"]
        writable(R1, True)
        out_r = migrate(R1, ref)
        writable(R1, False)
        P.sql("SET GLOBAL read_only = ON;", db=None)
        out_ro = migrate(P, ref)
        P.sql("SET GLOBAL read_only = OFF;", db=None)
        record("M3 refused on a replica and on a read-only primary",
               "ERROR" in out_r and "replica" in out_r
               and "ERROR" in out_ro and "read-only" in out_ro,
               f"replica: {out_r.strip()!r} | read-only: {out_ro.strip()!r}")
        record("M3 nothing changed",
               meta(P, ref) is None and meta(R1, ref) is None
               and "storage=innodb" not in comment(P, ref) and storage(P, ref) == "file"
               and storage(P, on) == "innodb" and meta(P, on)["state"] == "active"
               and wrote_nothing(R1),
               f"{ref.name}: row {meta(P, ref)}, storage {storage(P, ref)}; {on.name}: "
               f"{meta(P, on)}")

        # ---- M8: a build of the replica's own file index while the move arrives ----
        big = rep.Table(P, "t_big", "")
        for _ in range(4):
            big.insert(5000)
        out = build(P, big)
        caught_up(P, R1), caught_up(P, R2)
        res = {}

        def build_on_r1():
            res["out"] = build(R1, big)

        th = threading.Thread(target=build_on_r1, daemon=True)
        th.start()
        # The move starts only when R1's build is adding rows: its graph has
        # some of the table's rows and not all, which is after the build made
        # the graph and before it ends.
        total = table_rows(P, big)
        seen = {}

        def in_flight():
            seen["rows"] = index_rows(R1, big)
            return 0 < seen["rows"] < total

        flying = wait_for(in_flight, timeout=60, step=0.05)
        out_m = migrate(P, big)
        th.join()
        r1_out = res.get("out", "").strip()
        ok1, d1 = both(P, (R1, R2), big)
        okt, dt = matches_table(R1, big)
        # The build ended before the move reached R1 (its files, then given
        # up for P's index), or its save was refused because P writes the
        # index by then. Either way R1 has P's index and wrote nothing.
        ended = "SUCCESS" in r1_out or "this server follows" in r1_out
        record("M8 the move arrives while a build of R1's file index is adding rows: "
               "R1 ends up following P's index, with P's answers",
               "SUCCESS" in out and "SUCCESS" in out_m and flying and ended and ok1 and okt
               and not files(R1, big) and wrote_nothing(R1),
               f"R1's index had {seen.get('rows')} of {total} rows when the move began; "
               f"R1's build: {r1_out[:140]!r}; {d1}; R1: {dt}")

        # ---- M4, M5: stops after the first step ----
        k1 = T["k1"]
        out = step1(P, k1)
        m1 = meta(P, k1)
        caught_up(P, R1), caught_up(P, R2)
        record("M4 the first step alone: the row is 'migrating_from_file' on every "
               "server, the comment names files",
               "SUCCESS" in out and m1 and m1["state"] == "migrating_from_file"
               and meta(R1, k1) == m1 and meta(R2, k1) == m1
               and "storage=innodb" not in comment(P, k1),
               f"{out.strip()!r}; P {m1}; R1 {meta(R1, k1)}")
        R1.restart()
        R2.restart()
        okt, dt = matches_table(R1, k1)
        if not okt:  # an online index catches up from its binlog after a restart
            wait_for(lambda: matches_table(R1, k1)[0], 60)
            okt, dt = matches_table(R1, k1)
        record("M5 replicas restarted before the ALTER: R1 serves its files, nobody "
               "but P writes",
               okt and storage(R1, k1) == "file" and files(R1, k1) and meta(R1, k1) == m1
               and meta(R2, k1) == m1 and wrote_nothing(R1) and wrote_nothing(R2)
               and replica_ok(R1)[0] and replica_ok(R2)[0],
               f"R1: {dt}, storage {storage(R1, k1)}; rows R1 {meta(R1, k1)}, R2 "
               f"{meta(R2, k1)}; replication {replica_ok(R1)[1]} / {replica_ok(R2)[1]}")
        crash(P)
        wait_for(lambda: (meta(P, k1) or {}).get("state") == "dropped", 60)
        okt, dt = matches_table(P, k1)
        if not okt:
            wait_for(lambda: matches_table(P, k1)[0], 60)
            okt, dt = matches_table(P, k1)
        record("M4 P killed after the first step: its files stay the index, the stored "
               "copy is retired",
               okt and storage(P, k1) == "file" and meta(P, k1)["state"] == "dropped"
               and files(P, k1),
               f"{dt}; storage {storage(P, k1)}; row {meta(P, k1)}")
        out = migrate(P, k1)
        ok1, d1 = both(P, (R1, R2), k1)
        record("M4 ... and the procedure then moves it: both replicas follow",
               "SUCCESS" in out and ok1 and meta(P, k1)["gen"] > m1["gen"]
               and not files(R1, k1), f"{out.strip()!r}; {d1}")

        # ---- M4, M5: stops after the ALTER ----
        k2 = T["k2"]
        out = step1(P, k2)
        alter(P, k2)
        m2 = meta(P, k2)
        caught_up(P, R1), caught_up(P, R2)
        R1.restart()
        R2.restart()
        okt, dt = matches_table(R1, k2)
        if not okt:
            wait_for(lambda: matches_table(R1, k2)[0], 60)
            okt, dt = matches_table(R1, k2)
        time.sleep(4)  # several polls of the follower thread: it must not act yet
        record("M5 replicas restarted after the ALTER: R1 still serves its files, "
               "nobody but P writes",
               "SUCCESS" in out and m2["state"] == "migrating_from_file" and okt
               and storage(R1, k2) == "file" and files(R1, k2)
               and "storage=innodb" in comment(R1, k2)
               and meta(R1, k2) == m2 and meta(R2, k2) == m2
               and wrote_nothing(R1) and wrote_nothing(R2)
               and replica_ok(R1)[0] and replica_ok(R2)[0],
               f"R1: {dt}, storage {storage(R1, k2)}; rows R1 {meta(R1, k2)}, R2 "
               f"{meta(R2, k2)}; replication {replica_ok(R1)[1]} / {replica_ok(R2)[1]}")
        crash(P)
        done = wait_for(lambda: (meta(P, k2) or {}).get("state") == "active", 90)
        ok1, d1 = both(P, (R1, R2), k2) if done else (False, f"row {meta(P, k2)}")
        record("M4 P killed after the ALTER: it finishes the move by itself, and both "
               "replicas follow",
               done and ok1 and storage(P, k2) == "innodb" and not files(P, k2)
               and not files(R1, k2) and matches_table(P, k2)[0],
               f"row {meta(P, k2)} (was generation {m2['gen']}); {d1}")

        # ---- M6a: a takeover on R1, which has files ----
        t3on, t3off = T["t3on"], T["t3off"]
        o1, o2 = step1(P, t3on), step1(P, t3off)
        alter(P, t3off)  # one stopped before the ALTER, one after it
        caught_up(P, R1), caught_up(P, R2)
        writable(P, False)
        R1.sql("STOP REPLICA; RESET REPLICA ALL;", db=None)
        writable(R1, True)
        rc, tk, err = R1.run("CALL mysql.MYVECTOR_INDEX_TAKEOVER();", db=None)
        for t in T.values():
            t.node = R1
        replicate(R2, R1)
        replicate(P, R1)
        m_on, m_off = migrate(R1, t3on), migrate(R1, t3off)
        ok1, d1 = both(R1, (R2, P), t3on)
        ok2, d2 = both(R1, (R2, P), t3off)
        okt, dt = matches_table(R1, t3on)
        record("M6 takeover on R1 in the middle of two moves: the procedure there "
               "finishes both",
               "SUCCESS" in o1 and "SUCCESS" in o2 and rc == 0 and "SUCCESS" in m_on
               and "SUCCESS" in m_off and okt and storage(R1, t3on) == "innodb"
               and meta(R1, t3on)["writer"] == r1uuid and meta(R1, t3off)["writer"] == r1uuid
               and not files(R1, t3on) and not files(R1, t3off),
               f"takeover: {tk[:300]!r} {err[:150]}; migrate: {m_on.strip()!r}, "
               f"{m_off.strip()!r}; {dt}")
        record("M6 ... and R2 and the old primary follow R1", ok1 and ok2
               and replica_ok(P)[0] and replica_ok(R2)[0], f"{d1} || {d2}")
        ok1, d1 = both(R1, (R2, P), on)
        record("M6 ... as they do for the indexes moved before the takeover", ok1, d1)
        g0 = meta(R1, off)
        out = build(R1, off)
        ok1, d1 = both(R1, (R2, P), off)
        record("M6 an index R1 switched to as a follower is its own to rebuild now",
               "SUCCESS" in out and ok1 and meta(R1, off)["gen"] > g0["gen"]
               and meta(R1, off)["writer"] == r1uuid
               and "options changed" not in R1.log(),
               f"{out.strip()!r}; generation {g0['gen']} -> {meta(R1, off)['gen']}; {d1}")

        # ---- M6b: a takeover on R2, which has no files of these indexes ----
        n1, n2 = T["n1"], T["n2"]
        o1, o2 = step1(R1, n1), step1(R1, n2)
        alter(R1, n2)
        g1, g2 = meta(R1, n1), meta(R1, n2)
        caught_up(R1, R2), caught_up(R1, P)
        writable(R1, False)
        R2.sql("STOP REPLICA; RESET REPLICA ALL;", db=None)
        writable(R2, True)
        rc, tk, err = R2.run("CALL mysql.MYVECTOR_INDEX_TAKEOVER();", db=None)
        for t in T.values():
            t.node = R2
        replicate(R1, R2)
        replicate(P, R2)
        m_1, m_2 = migrate(R2, n1), migrate(R2, n2)
        a1, a2 = meta(R2, n1), meta(R2, n2)
        okt1, dt1 = matches_table(R2, n1)
        okt2, dt2 = matches_table(R2, n2)
        record("M6 takeover on R2, which has no files: the copy the old primary "
               "stored is used",
               "SUCCESS" in o1 and "SUCCESS" in o2 and rc == 0
               and "call MYVECTOR_INDEX_MIGRATE" in tk
               and "SUCCESS" in m_1 and "SUCCESS" in m_2 and okt1 and okt2
               and a1["state"] == a2["state"] == "active"
               and a1["gen"] == g1["gen"] and a2["gen"] == g2["gen"]
               and a1["writer"] == a2["writer"] == r2uuid
               and "storage=innodb" in comment(R2, n1) and storage(R2, n1) == "innodb",
               f"takeover: {tk[:300]!r} {err[:150]}; migrate: {m_1.strip()!r}, "
               f"{m_2.strip()!r}; rows {a1} (was generation {g1['gen']}), {a2}; {dt1}; "
               f"{dt2}")
        ok1, d1 = both(R2, (R1, P), n1)
        ok2, d2 = both(R2, (R1, P), n2)
        record("M6 ... and R1 and P follow R2; P's own files of them are removed",
               ok1 and ok2 and not files(P, n1) and not files(P, n2)
               and replica_ok(P)[0] and replica_ok(R1)[0],
               f"{d1} || {d2}; P's files {files(P, n1)} {files(P, n2)}; replication "
               f"P: {replica_ok(P)[1]}, R1: {replica_ok(R1)[1]}")

        # ---- M7: the warning, without replicated mode ----
        R2.set_config(myvector_index_replication="OFF")
        R2.restart()

        def dumps():
            """Sessions on R2 that read its binlog from another host."""
            return int(R2.sql("SELECT COUNT(*) FROM performance_schema.threads WHERE "
                              "PROCESSLIST_COMMAND LIKE 'Binlog Dump%' AND "
                              "PROCESSLIST_HOST NOT IN ('localhost', '127.0.0.1');",
                              db=None)[0][0])

        def own_dumps():
            return int(R2.sql("SELECT COUNT(*) FROM performance_schema.threads WHERE "
                              "PROCESSLIST_COMMAND LIKE 'Binlog Dump%' AND "
                              "PROCESSLIST_HOST IN ('localhost', '127.0.0.1');",
                              db=None)[0][0])

        wait_for(lambda: dumps() == 2, 60)
        w1 = rep.Table(R2, "t_w1", ",storage=innodb")
        w2 = rep.Table(R2, "t_w2", ",online=Y")
        w3 = rep.Table(R2, "t_w3", ",storage=innodb")
        for t in (w1, w2, w3):
            t.insert(300)
        out_b = call(R2, f"CALL mysql.myvector_index_build('{w1.idx}','id'); SHOW WARNINGS;")
        build(R2, w2)
        wait_for(lambda: own_dumps() >= 1, 30)
        out_m = call(R2, f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{w2.idx}', 'innodb'); "
                         "SHOW WARNINGS;")
        n_with = dumps()
        record("M7 without replicated mode, with replicas connected: a build and a move "
               "to InnoDB succeed with a warning",
               n_with == 2 and "SUCCESS" in out_b and "replicas are connected" in out_b
               and "SUCCESS" in out_m and "replicas are connected" in out_m
               and R2.log().count("read this server's binary log") == 2,
               f"{n_with} replicas connected; build: {out_b.strip()!r}; migrate: "
               f"{out_m.strip()!r}")
        for r in (R1, P):
            r.sql("STOP REPLICA;", db=None)
        ids = [x[0] for x in R2.sql(
            "SELECT PROCESSLIST_ID FROM performance_schema.threads WHERE "
            "PROCESSLIST_COMMAND LIKE 'Binlog Dump%' AND "
            "PROCESSLIST_HOST NOT IN ('localhost', '127.0.0.1');", db=None)]
        for i in ids:  # a dump session may outlive its replica for a while
            R2.sql(f"KILL {i};", db=None, check=False)
        wait_for(lambda: dumps() == 0, 30)
        out_n = call(R2, f"CALL mysql.myvector_index_build('{w3.idx}','id'); SHOW WARNINGS;")
        record("M7 with none connected there is no warning; MyVector's own listener "
               "is not counted",
               dumps() == 0 and own_dumps() >= 1 and "SUCCESS" in out_n
               and "replicas are connected" not in out_n,
               f"{dumps()} replicas, {own_dumps()} listener session(s); build: "
               f"{out_n.strip()!r}")

        for n in nodes:
            log = n.log()
            bad = [l for l in log.splitlines()
                   if "Assertion" in l or "signal 11" in l or "signal 6" in l]
            if bad:
                record(f"no crash in {n.name}'s log", False, bad[0][:300])
    except Exception as e:  # noqa: BLE001
        record("the test ran to its end", False, f"{type(e).__name__}: {e}")
        for n in nodes:
            try:
                lines = n.log().splitlines()
                tail = [l for l in lines if "MyVector" in l or "Index " in l]
                # The server's own last words too: one that never came up
                # (out of async I/O slots on a busy host, for example) has
                # nothing from MyVector.
                print(f"--- {n.name}: last log lines ---\n" +
                      "\n".join(tail[-25:] + ["..."] + lines[-8:]), flush=True)
            except Exception:  # noqa: BLE001
                pass
    finally:
        if not args.keep:
            for n in nodes:
                idle.sh(["docker", "rm", "-fv", n.name], check=False)
            idle.sh(["docker", "network", "rm", net], check=False)

    passed = sum(results)
    print(f"\n{'ALL PASSED' if passed == len(results) else 'FAILED'} "
          f"({passed}/{len(results)})")
    return 0 if results and passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
