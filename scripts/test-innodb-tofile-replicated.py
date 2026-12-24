#!/usr/bin/env python3
"""MYVECTOR_INDEX_MIGRATE to 'file' in replicated mode (RFC-005 4.11, Phase 2b
fourth part): the primary moves an index back to its files and keeps the copy
in InnoDB for myvector_migration_retain_seconds; each replica writes the
index to its own files meanwhile. An online=Y index is written once the
replica has applied the changes since the primary's last checkpoint from its
own binary log (fifth part), and stays on the copy where it cannot do that.

A primary P and two replicas R1, R2 (log_replica_updates = ON), every index
stored in InnoDB in replicated mode at the start.

  T1. The move on P with searches running on R1: no search fails; R1 and R2
      each have files of their own for the row's generation, answer as P
      does, and wrote nothing; the row is 'migrating_to_file' everywhere.
  T2. Refused on a replica and on a read-only primary; nothing changed.
  T3. kill -9 of P after the first step (the column still says innodb: the
      stored copy stays the index) and after the ALTER TABLE (the files are
      the index, and the move is finished).
  T4. A replica restarted during the retention period keeps its files; one
      that was stopped before the move and started during it writes them.
  T5. An online=Y index, changed just before the move and after it: P
      serves it from its files; each replica writes it to its own files
      with every change, under a write load on the primary and with
      searches running, goes on applying changes from its own binary log,
      also after a restart, and writes nothing to the tables; a build on R1
      leaves the row alone.
  T6. A round trip: back to InnoDB during the period. The replicas follow
      the new generation and their files are gone. A replica that did not
      replicate during a round trip replaces its older files and graph. A
      drop on the primary during the period removes the copy at once.
  T7. A build on a replica in flight while the move arrives.
  T8. Expiry: the row is 'dropped' and its chunks are gone on every server;
      the replicas' files load after a restart; an online index on R2,
      which runs without log_replica_updates meanwhile and so cannot write
      it, is unloaded; R2 says to build it, and a build there works. A
      replica that
      was stopped for the whole period has no index until it is built there.
      With myvector_migration_retain_seconds = 0 the copy is removed at once.
  T9. A takeover on R1 during the period, for an index and an online index
      it has exported: it keeps its own files of both, writes them
      again after losing them, and removes the copies when their time has
      come.

Usage:
  python3 scripts/test-innodb-tofile-replicated.py \\
      --component-dir dist/component-8.4 --image mysql:8.4

Exit 0 = all checks passed.
"""

import argparse
import importlib.util
import os
import re
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "migr", os.path.join(HERE, "test-innodb-migrate-replicated.py"))
mg = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(mg)
rep, idle = mg.rep, mg.idle

DIM = rep.DIM
ROWS = 1200
LONG = 3600   # a retention period that does not end during the test
SHORT = 70    # R1's: the takeover test waits for it
EXPIRE = 5    # P's, once the expiry test starts
meta, status, storage, role = mg.meta, mg.status, mg.storage, mg.role
ann, files, comment, call, build = mg.ann, mg.files, mg.comment, mg.call, mg.build
wait_for, caught_up, writable = mg.wait_for, mg.caught_up, mg.writable
probe_vectors, index_rows, table_rows = mg.probe_vectors, mg.index_rows, mg.table_rows


def migrate(node, t, target="file"):
    return call(node, f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{t.idx}', '{target}');")


def step1(node, t):
    """The procedure's first step alone: the index is written to files, and
    the column comment still says storage=innodb."""
    return call(node, f"SELECT myvector_search_open_udf('{t.idx}', '', '', 'migrate', "
                      "'file');")


def alter(node, t):
    """The procedure's second step alone."""
    c = comment(node, t).replace(",storage=innodb", "")
    node.sql(f"ALTER TABLE {t.name} MODIFY COLUMN v VARBINARY({DIM * 4 + 64}) NULL "
             f"COMMENT '{c}';")


def load(node, *tables):
    """MYVECTOR_INDEX_LOAD: an index that is not online is loaded when it is
    asked for, not when the server starts."""
    return [call(node, f"CALL mysql.myvector_index_load('{t.idx}');") for t in tables]


def answers(node, t, vectors):
    """A search on `node` works and finds rows: ann() gives [] for an index
    that is loaded and empty, and None only for one that is not loaded."""
    r = ann(node, t, vectors)
    return r is not None and all(r)


def marker(node, t):
    """The generation the files on `node` were written for ('' if none)."""
    r = idle.sh(["docker", "exec", node.name, "bash", "-c",
                 f"head -c 256 {mg.DATADIR}/{t.idx}.hnsw.index.status 2>/dev/null"],
                check=False)
    m = re.search(r"export=(\d+)", r.stdout.split("|")[0])
    return m.group(1) if m else ""


def chunks(node, t):
    """Rows of the index's chunk tables on `node`."""
    return int(node.sql(
        "SELECT (SELECT COUNT(*) FROM myvector.index_vectors v WHERE v.index_id = m.index_id)"
        " + (SELECT COUNT(*) FROM myvector.index_links l WHERE l.index_id = m.index_id)"
        " + (SELECT COUNT(*) FROM myvector.index_upper u WHERE u.index_id = m.index_id) "
        f"FROM myvector.index_meta m WHERE m.index_name = '{t.idx}';", db=None)[0][0])


def own_file_index(node, prim, t, gen):
    """(ok, detail): `node` serves the index from files it wrote for
    generation `gen`, and answers as `prim` does."""
    a, b = ann(prim, t, probe_vectors()), ann(node, t, probe_vectors())
    st = status(node, t)
    rows, table = index_rows(node, t), table_rows(prim, t)
    ok = (storage(node, t) == "file" and "Replication :" not in st and bool(files(node, t))
          and marker(node, t) == str(gen) and a is not None and a == b and rows == table)
    return ok, (f"{node.name}: storage {storage(node, t)}, files for generation "
                f"{marker(node, t)!r} (row {gen}), {rows} rows (table {table}), answers "
                f"{'equal' if a is not None and a == b else 'differ'}")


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
    tag = f"myv-tofile-{os.getpid()}"
    net = tag
    idle.sh(["docker", "network", "create", net])
    P = rep.Node(args.image, tag + "-p", net, 1)
    R1 = rep.Node(args.image, tag + "-r1", net, 2)
    R2 = rep.Node(args.image, tag + "-r2", net, 3)
    nodes = (P, R1, R2)

    def record(what, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {what}: {detail}"[:1500], flush=True)

    def exported(prim, repls, t, gen, timeout=90):
        res = []
        for r in repls:
            wait_for(lambda: storage(r, t) == "file" and marker(r, t) == str(gen), timeout)
            res.append(own_file_index(r, prim, t, gen))
        return all(o for o, _ in res), " | ".join(d for _, d in res)

    def follow_all(prim, repls, t):
        res = [mg.follows(prim, r, t) for r in repls]
        return all(o for o, _ in res), " | ".join(d for _, d in res)

    def states(t):
        return [(meta(n, t) or {}).get("state") for n in nodes]

    try:
        for n in nodes:
            for attempt in range(3):  # three servers initialize at once
                try:
                    n.srv.wait_ready()
                    break
                except RuntimeError:
                    if attempt == 2:
                        raise
            if not wait_for(lambda: n.run("RESET BINARY LOGS AND GTIDS;", db=None)[0] == 0,
                            120, 3):
                raise RuntimeError(f"{n.name} did not come up")
            idle.install_component(rep.Unlogged(n.srv), args.component_dir)
        for n in nodes:
            n.set_config(myvector_checkpoint_interval=2, myvector_index_replication="ON",
                         myvector_follower_wait_timeout=rep.WAIT_TIMEOUT,
                         myvector_migration_retain_seconds=SHORT if n is R1 else LONG)
            n.restart()
        for r in (R1, R2):
            mg.replicate(r, P)
            writable(r, False)
        P.sql("CREATE DATABASE vtest;", db=None)
        puuid = P.uuid()

        names = {"a": "", "ref": "", "c1": "", "c2": "", "s": "", "on": ",online=Y",
                 "rt": "", "bf": "", "x": "", "xon": ",online=Y", "gone": "",
                 "k": "", "kon": ",online=Y", "son": ",online=Y"}
        T = {}
        for name, opts in names.items():
            t = T[name] = rep.Table(P, "t_" + name, opts + ",storage=innodb")
            t.insert(ROWS)
            out = build(P, t)
            if "SUCCESS" not in out:
                raise RuntimeError(f"build of {t.idx} failed: {out}")
        for t in T.values():
            ok, d = follow_all(P, (R1, R2), t)
            if not ok:
                raise RuntimeError(f"{t.idx} is not followed at the start: {d}")
        gtid0 = {r: r.sql("SELECT @@GLOBAL.gtid_executed;", db=None)[0][0] for r in (R1, R2)}

        def wrote_nothing(r):
            return r.uuid() not in r.sql("SELECT @@GLOBAL.gtid_executed;", db=None)[0][0]

        # ---- T1: the move, with searches running on R1 ----
        a = T["a"]
        gen = meta(P, a)["gen"]
        stop, fails, done = threading.Event(), [], [0]

        def searcher():
            while not stop.is_set():
                try:
                    if not answers(R1, a, probe_vectors()[:5]):
                        fails.append("a search failed or found nothing")
                except Exception as e:  # noqa: BLE001
                    fails.append(f"{type(e).__name__}: {e}")
                    return
                done[0] += 1

        th = threading.Thread(target=searcher, daemon=True)
        th.start()
        try:
            time.sleep(2)
            out = migrate(P, a)
            ok_r, d_r = exported(P, (R1, R2), a, gen)
            time.sleep(2)
        finally:
            stop.set()
            th.join(120)
        if th.is_alive():
            fails.append("the searches did not end")
        st_p = status(P, a)
        record("T1 the primary moved the index to its files and keeps the stored copy",
               "SUCCESS" in out and storage(P, a) == "file" and marker(P, a) == str(gen)
               and "storage=innodb" not in comment(P, a) and chunks(P, a) > 0
               and re.search(r"Stored copy : kept until \d{4}-\d\d-\d\d \d\d:\d\d:\d\d UTC "
                             r"for replicas", st_p) is not None,
               f"{out.strip()!r}; storage {storage(P, a)}; files for generation "
               f"{marker(P, a)!r}; {chunks(P, a)} chunk rows; status: "
               f"{[l for l in st_p.splitlines() if 'Stored copy' in l]}")
        record("T1 each replica wrote the index to its own files and answers as P",
               ok_r, d_r)
        record("T1 no search on R1 failed during the move", not fails and done[0] > 5,
               f"{done[0]} rounds of searches, {len(fails)} failed {fails[:1]}")
        record("T1 the row is 'migrating_to_file' on every server; the replicas wrote "
               "nothing",
               states(a) == ["migrating_to_file"] * 3 and wrote_nothing(R1)
               and wrote_nothing(R2) and meta(R1, a)["writer"] == puuid,
               f"states {states(a)}; R1 wrote nothing: {wrote_nothing(R1)}, R2: "
               f"{wrote_nothing(R2)}")

        # ---- T2: refusals ----
        ref = T["ref"]
        before = meta(P, ref)
        writable(R1, True)
        out_r = migrate(R1, ref)
        writable(R1, False)
        P.sql("SET GLOBAL read_only = ON;", db=None)
        out_ro = migrate(P, ref)
        P.sql("SET GLOBAL read_only = OFF;", db=None)
        record("T2 refused on a replica and on a read-only primary; nothing changed",
               "ERROR" in out_r and "ERROR" in out_ro and meta(P, ref) == before
               and "storage=innodb" in comment(P, ref) and storage(P, ref) == "innodb"
               and storage(R1, ref) == "innodb" and not files(P, ref)
               and wrote_nothing(R1),
               f"replica: {out_r.strip()!r} | read-only: {out_ro.strip()!r} | row "
               f"{meta(P, ref)}")

        # ---- T3: kill -9 of P in mid-move ----
        c1, c2 = T["c1"], T["c2"]
        g1, g2 = meta(P, c1)["gen"], meta(P, c2)["gen"]
        o1 = step1(P, c1)
        o2 = step1(P, c2)
        alter(P, c2)
        mg.crash(P)
        offline = [t for n, t in T.items() if "online" not in names[n]]
        load(P, *offline)
        wait_for(lambda: storage(P, c1) == "innodb" and index_rows(P, c1) == ROWS, 60)
        ok_f, d_f = follow_all(P, (R1, R2), c1)
        record("T3 killed after the first step: the stored copy stays the index, and "
               "the files written for the move are not used",
               "ERROR" not in o1 and storage(P, c1) == "innodb"
               and meta(P, c1)["state"] == "active" and not files(P, c1) and ok_f,
               f"step: {o1.strip()!r}; storage {storage(P, c1)}; row {meta(P, c1)}; "
               f"files {files(P, c1)}; {d_f}")
        wait_for(lambda: (meta(P, c2) or {}).get("state") == "migrating_to_file", 60)
        ok_e, d_e = exported(P, (R1, R2), c2, g2)
        okp, dp = mg.matches_table(P, c2)
        record("T3 killed after the ALTER TABLE: the files are the index after the "
               "restart, the move is finished, and the replicas write their files",
               "ERROR" not in o2 and storage(P, c2) == "file" and marker(P, c2) == str(g2)
               and states(c2) == ["migrating_to_file"] * 3 and okp and ok_e,
               f"storage {storage(P, c2)}; states {states(c2)}; P: {dp}; {d_e}")
        out = migrate(P, c1)
        ok_e, d_e = exported(P, (R1, R2), c1, g1)
        record("T3 the move that was cut short is made again",
               "SUCCESS" in out and storage(P, c1) == "file" and ok_e,
               f"{out.strip()!r}; {d_e}")

        # ---- T4: replicas restarted and stopped during the period ----
        s = T["s"]
        gs = meta(P, s)["gen"]
        idle.sh(["docker", "stop", R2.name])
        out = migrate(P, s)
        ok1, d1 = exported(P, (R1,), s, gs)
        R1.restart()
        wait_for(lambda: index_rows(R1, s) == ROWS, 60)
        ok1b, d1b = own_file_index(R1, P, s, gs)
        idle.sh(["docker", "start", R2.name])
        R2.srv.wait_ready()
        ok2, d2 = exported(P, (R2,), s, gs)
        ok2a, d2a = exported(P, (R2,), a, gen)
        record("T4 a replica restarted during the period loads the files it wrote; one "
               "that was stopped during the move writes them when it is back",
               "SUCCESS" in out and ok1 and ok1b and ok2 and ok2a and wrote_nothing(R1)
               and wrote_nothing(R2),
               f"R1 before its restart: {d1} | after: {d1b} | R2: {d2} | R2, the index "
               f"of T1 after its restart: {d2a}")

        # ---- T5: an online index ----
        on = T["on"]
        gon = meta(P, on)["gen"]
        # Changes the primary's last checkpoint may not have: the copy the
        # replicas follow is that checkpoint, the primary's files have all.
        on.insert(120)
        on.update(30)
        on.delete(25)
        sfails, sdone, sstop = [], [0], threading.Event()

        def on_searcher():
            while not sstop.is_set():
                try:
                    if not answers(R1, on, probe_vectors()[:5]):
                        sfails.append("a search failed or found nothing")
                except Exception as e:  # noqa: BLE001
                    sfails.append(f"{type(e).__name__}: {e}")
                    return
                sdone[0] += 1

        # Writes go on while the replicas catch up and write the index: each
        # checkpoint of another index restarts a replica's stream, so some
        # of these are read twice there, and none may be lost or doubled.
        wfails, wdone = [], [0]

        def on_writer():
            while not sstop.is_set():
                try:
                    on.insert(4)
                    if wdone[0] % 3 == 2:
                        on.delete(2)
                except Exception as e:  # noqa: BLE001
                    wfails.append(f"{type(e).__name__}: {e}")
                    return
                wdone[0] += 1
                time.sleep(0.05)

        sth = threading.Thread(target=on_searcher, daemon=True)
        wth = threading.Thread(target=on_writer, daemon=True)
        sth.start()
        wth.start()
        try:
            time.sleep(1)
            out = migrate(P, on)
            wait_for(lambda: all(storage(r, on) == "file" and marker(r, on) == str(gon)
                                 for r in (R1, R2)), 120)
            time.sleep(3)   # writes right after the switch too
        finally:
            sstop.set()
            sth.join(120)
            wth.join(120)
        if sth.is_alive() or wth.is_alive():
            raise RuntimeError("a search or a write of T5 did not end within 120 s")
        wait_for(lambda: index_rows(P, on) == table_rows(P, on), 60)
        caught_up(P, R1)
        caught_up(P, R2)
        wait_for(lambda: all(index_rows(r, on) == table_rows(P, on) for r in (R1, R2)), 60)
        okp, dp = mg.matches_table(P, on)
        first = [own_file_index(r, P, on, gon) for r in (R1, R2)]
        firstm = [mg.matches_table(r, on) for r in (R1, R2)]
        record("T5 online=Y: P serves it from its files and applies later changes",
               "SUCCESS" in out and storage(P, on) == "file" and marker(P, on) == str(gon)
               and okp and meta(P, on)["state"] == "migrating_to_file",
               f"{out.strip()!r}; storage {storage(P, on)}; {dp}")
        record("T5 each replica wrote the online index to its own files, with the "
               "changes made just before the move, and wrote nothing to the tables",
               all(o for o, _ in first) and all(o for o, _ in firstm)
               and wrote_nothing(R1) and wrote_nothing(R2)
               and states(on) == ["migrating_to_file"] * 3
               and meta(R1, on)["writer"] == puuid
               and "Move to files" not in status(R1, on)
               and not wfails and wdone[0] > 5,
               " | ".join(d for _, d in first) + " | " + " | ".join(d for _, d in firstm)
               + f"; states {states(on)}; {wdone[0]} write rounds on the primary "
               f"meanwhile, failures: {wfails[:2]}")
        record("T5 searches on R1 went on while it wrote the online index",
               not sfails and sdone[0] > 0, f"{sdone[0]} searches, failures: {sfails[:2]}")
        # From here on each replica applies the changes from its own binary
        # log, as any file-backed online index does.
        on.insert(150)
        on.update(40)
        on.delete(30)
        caught_up(P, R1)
        caught_up(P, R2)
        wait_for(lambda: all(index_rows(r, on) == table_rows(P, on) for r in (R1, R2)), 60)
        later = [mg.matches_table(r, on) for r in (R1, R2)]
        R2.restart()
        on.insert(40)
        on.delete(10)
        caught_up(P, R2)
        wait_for(lambda: index_rows(R2, on) == table_rows(P, on), 90)
        ok2r, d2r = own_file_index(R2, P, on, gon)
        ok2m, d2m = mg.matches_table(R2, on)
        record("T5 the replicas go on applying changes to their own online index, "
               "R2 also after a restart",
               all(o for o, _ in later) and ok2r and ok2m and wrote_nothing(R2),
               " | ".join(d for _, d in later) + f" | R2 after its restart: {d2r}; {d2m}")
        # A replica that was not running when the index moved: it loads the
        # copy when it starts, applies what its binary log has since the
        # checkpoint (and what arrives), and writes the index.
        son = T["son"]
        gson = meta(P, son)["gen"]
        caught_up(P, R2)
        idle.sh(["docker", "stop", R2.name])
        son.insert(90)
        son.delete(20)
        out_s = migrate(P, son)
        son.insert(70)
        son.update(25)
        idle.sh(["docker", "start", R2.name])
        R2.srv.wait_ready()
        wait_for(lambda: storage(R2, son) == "file" and marker(R2, son) == str(gson), 120)
        son.insert(30)
        caught_up(P, R2)
        wait_for(lambda: index_rows(R2, son) == table_rows(P, son), 90)
        oks, ds = own_file_index(R2, P, son, gson)
        oksm, dsm = mg.matches_table(R2, son)
        record("T5 a replica that was stopped when an online index moved writes it to "
               "its own files after its start, with the changes made meanwhile",
               "SUCCESS" in out_s and oks and oksm and wrote_nothing(R2),
               f"{out_s.strip()[:80]!r}; {ds}; {dsm}")
        if not caught_up(P, R1):
            raise RuntimeError("R1 did not catch up")
        writable(R1, True)
        out_b = build(R1, on)
        writable(R1, False)
        on.insert(60)
        caught_up(P, R1)
        wait_for(lambda: index_rows(R1, on) == table_rows(P, on), 60)
        okr, dr = mg.matches_table(R1, on)
        record("T5 a build on R1 of its own online index leaves the row alone",
               "SUCCESS" in out_b and storage(R1, on) == "file"
               and marker(R1, on) == str(gon) and okr
               and meta(R1, on)["state"] == "migrating_to_file"
               and meta(R1, on)["writer"] == puuid and wrote_nothing(R1)
               and "Not following" not in status(R1, on),
               f"build: {out_b.strip()!r}; storage {storage(R1, on)}; files for "
               f"generation {marker(R1, on)!r}; {dr}; row {meta(R1, on)}")

        # ---- T6: back to InnoDB during the period ----
        rt = T["rt"]
        g0 = meta(P, rt)["gen"]
        out_f = migrate(P, rt)
        ok_e, d_e = exported(P, (R1, R2), rt, g0)
        out_i = migrate(P, rt, "innodb")
        ok_f, d_f = follow_all(P, (R1, R2), rt)
        m = meta(P, rt)
        record("T6 back to InnoDB during the period: a new generation, which the "
               "replicas follow; their files are gone",
               "SUCCESS" in out_f and ok_e and "SUCCESS" in out_i and ok_f
               and m["gen"] > g0 and m["state"] == "active" and not files(R1, rt)
               and not files(R2, rt) and not files(P, rt),
               f"to file: {d_e} | to innodb: {out_i.strip()!r}; generation {g0} -> "
               f"{m['gen']}; {d_f}; files on R1 {files(R1, rt)}, R2 {files(R2, rt)}")
        R1.restart()
        ok_f, d_f = follow_all(P, (R1,), rt)
        record("T6 after a restart R1 follows the new generation", ok_f, d_f)

        # ---- T6, continued: a replica that was not replicating while the
        # index went back to InnoDB, changed, and was moved to files again ----
        out_f = migrate(P, rt)
        g2 = meta(P, rt)["gen"]
        ok_e, d_e = exported(P, (R1, R2), rt, g2)
        R2.sql("STOP REPLICA;", db=None)
        out_i = migrate(P, rt, "innodb")
        rt.insert(300)
        out_b = build(P, rt)
        out_f2 = migrate(P, rt)
        g3 = meta(P, rt)["gen"]
        stale = marker(R2, rt)
        R2.sql("START REPLICA;", db=None)
        ok_3, d_3 = exported(P, (R2, R1), rt, g3)
        record("T6 a replica that still has the files and the graph of an earlier "
               "generation in memory replaces them with the copy that is kept",
               "SUCCESS" in out_f and ok_e and "SUCCESS" in out_i and "SUCCESS" in out_b
               and "SUCCESS" in out_f2 and g3 > g2 and stale == str(g2) and ok_3
               and wrote_nothing(R2),
               f"generation {g2} -> {g3}; R2 had files for generation {stale!r} while it "
               f"did not replicate; then: {d_3}")

        # ---- T5, continued: the index is built from other options on the
        # primary during the period (it is closed and opened again) ----
        opts = comment(P, on)
        P.sql(f"ALTER TABLE {on.name} MODIFY COLUMN v VARBINARY({DIM * 4 + 64}) NULL "
              f"COMMENT '{opts},ef=120';")
        out_o = build(P, on)
        caught_up(P, R2)
        time.sleep(3)   # a poll of R2
        okp, dp = mg.matches_table(P, on)
        b2 = answers(R2, on, probe_vectors())
        record("T5 a build from other options on the primary during the period leaves "
               "the kept copy, and R2's own online index",
               "ef=" not in opts and "SUCCESS" in out_o and okp and storage(P, on) == "file"
               and meta(P, on)["state"] == "migrating_to_file" and chunks(P, on) > 0
               and marker(P, on) == str(gon) and b2
               and storage(R2, on) == "file" and marker(R2, on) == str(gon),
               f"build: {out_o.strip()!r}; P: {dp}, row {meta(P, on)['state']}, "
               f"{chunks(P, on)} chunk rows; R2: storage {storage(R2, on)}, searches "
               f"{'answer' if b2 else 'fail'}")

        # ---- T6, continued: a drop on the primary during the period ----
        before = meta(P, c2)["state"]
        out_d = call(P, f"CALL mysql.myvector_index_drop('{c2.idx}');")
        after = meta(P, c2)["state"]
        back = load(P, c2)[0]
        caught_up(P, R1)
        ok1, d1 = (storage(R1, c2) == "file" and bool(files(R1, c2))
                   and answers(R1, c2, probe_vectors()[:2])), storage(R1, c2)
        record("T6 MYVECTOR_INDEX_DROP on the primary during the period removes the copy "
               "at once, and a load does not bring the index back; a replica keeps the "
               "files it wrote",
               before == "migrating_to_file" and after == "dropped" and chunks(P, c2) == 0
               and "ERROR" in back and not files(P, c2)
               and ann(P, c2, probe_vectors()[:2]) is None and ok1,
               f"drop: {out_d.strip()!r}; row {before} -> {after}; a load on P says "
               f"{back.strip()[:120]!r}; R1: storage {d1}, searches "
               f"{'answer' if ok1 else 'fail'}")

        # ---- T7: a build on a replica that races the replica's own export ----
        bf = T["bf"]
        bf.insert(6000)
        out_p = build(P, bf)
        if not (caught_up(P, R1) and caught_up(P, R2)):
            raise RuntimeError("the replicas did not catch up")
        ok_f, d_f = follow_all(P, (R1, R2), bf)
        gb = meta(P, bf)["gen"]
        res = {"refused": 0, "last": ""}

        def builder():
            # Refused while R1 follows the index; allowed from the moment its
            # column says files, which is when R1 starts to write its files.
            deadline = time.time() + 90
            while time.time() < deadline and not halt.is_set():
                res["last"] = build(R1, bf)
                if "follows" not in res["last"]:
                    return
                res["refused"] += 1

        halt = threading.Event()
        writable(R1, True)
        th = threading.Thread(target=builder, daemon=True)
        th.start()
        try:
            time.sleep(1)
            out = migrate(P, bf)
            th.join(180)
        finally:
            # Also when the move raised: the worker has ended before R1 is
            # touched again or cleaned up (a build call ends within 600 s).
            halt.set()
            th.join(660)
        if th.is_alive():
            raise RuntimeError("the build on R1 did not end")
        writable(R1, False)
        wait_for(lambda: storage(R1, bf) == "file" and marker(R1, bf) == str(gb), 90)
        ok1, d1 = own_file_index(R1, P, bf, gb)
        ok2, d2 = exported(P, (R2,), bf, gb)
        R1.restart()
        wait_for(lambda: index_rows(R1, bf) == table_rows(P, bf), 60)
        ok1r, d1r = own_file_index(R1, P, bf, gb)
        record("T7 a build on R1 that starts as soon as it is allowed, while R1 writes "
               "its files: R1 has a complete index on its own files, also after a "
               "restart",
               "SUCCESS" in out_p and ok_f and "SUCCESS" in out and res["refused"] > 0
               and "SUCCESS" in res["last"] and ok1 and ok2 and ok1r and wrote_nothing(R1)
               and meta(R1, bf)["state"] == "migrating_to_file",
               f"{res['refused']} builds refused while R1 followed, then: "
               f"{res['last'].strip()[:160]!r}; {d1} | {d2} | after R1's restart: {d1r}")

        # ---- T8: expiry ----
        x, xon, gone = T["x"], T["xon"], T["gone"]
        gx, gg = meta(P, x)["gen"], meta(P, gone)["gen"]
        # R2 does not log what it replicates for a while: the changes since
        # the primary's last checkpoint are not in its binary log, so it
        # cannot bring an online index up to date and write it.
        R2.sql("SET PERSIST_ONLY log_replica_updates = OFF;", db=None)
        R2.restart()
        caught_up(P, R2)
        o_x, o_on = migrate(P, x), migrate(P, xon)
        ok_e, d_e = exported(P, (R1, R2), x, gx)
        wait_for(lambda: "cannot be written" in status(R2, xon), 60)
        st_off = status(R2, xon)
        b_off = ann(R2, xon, probe_vectors()[:2])
        record("T8 without log_replica_updates R2 does not write the online index: it "
               "says why and answers from the stored copy",
               "cannot be written" in st_off and "log_replica_updates" in st_off
               and "MYVECTOR_INDEX_BUILD" in st_off and storage(R2, xon) == "innodb"
               and b_off is not None and all(b_off) and not files(R2, xon)
               and wait_for(lambda: storage(R1, xon) == "file", 90),
               f"R2: storage {storage(R2, xon)}, searches "
               f"{'answer' if b_off is not None and all(b_off) else 'fail'}; status: "
               f"{[l for l in st_off.splitlines() if 'Not following' in l]}; R1: "
               f"storage {storage(R1, xon)}")
        caught_up(P, R1)
        idle.sh(["docker", "stop", R1.name])   # R1 misses the whole period of `gone`
        o_g = migrate(P, gone)
        ok_g, d_g = exported(P, (R2,), gone, gg)
        P.set_config(myvector_migration_retain_seconds=EXPIRE)
        P.restart()
        load(P, *offline)
        wait_for(lambda: all((meta(P, t) or {}).get("state") == "dropped"
                             for t in (x, xon, gone, a)), 60)
        caught_up(P, R2)
        record("T8 when the time is up the rows are 'dropped' and the chunks are gone, "
               "on the primary and on a replica",
               "SUCCESS" in o_x and "SUCCESS" in o_on and "SUCCESS" in o_g and ok_e
               and ok_g
               and all(meta(n, t)["state"] == "dropped" and chunks(n, t) == 0
                       for n in (P, R2) for t in (x, xon, gone, a))
               and "Stored copy" not in status(P, x) and wrote_nothing(R2),
               f"states on P {[meta(P, t)['state'] for t in (x, xon, gone, a)]}, chunk "
               f"rows {[chunks(P, t) for t in (x, xon, gone, a)]}; on R2 "
               f"{[chunks(R2, t) for t in (x, xon, gone, a)]}; {d_e}; {d_g}")
        okp, dp = mg.matches_table(P, x)
        okon, don = mg.matches_table(P, xon)
        record("T8 the primary's file indexes are unaffected", okp and okon
               and storage(P, x) == "file" and storage(P, xon) == "file",
               f"{dp} | online: {don}")
        wait_for(lambda: "MYVECTOR_INDEX_BUILD" in status(R2, xon)
                 and ann(R2, xon, probe_vectors()[:2]) is None, 60)
        st2 = status(R2, xon)
        R2.sql("RESET PERSIST log_replica_updates;", db=None)
        R2.restart()
        load(R2, x, gone)
        # The listener loads the online indexes after the server is ready.
        wait_for(lambda: "MYVECTOR_INDEX_BUILD" in status(R2, xon)
                 and ann(R2, xon, probe_vectors()[:2]) is None, 60)
        time.sleep(5)   # and it stays that way: not started empty a moment later
        st2r, empty = status(R2, xon), ann(R2, xon, probe_vectors()[:2])
        wait_for(lambda: index_rows(R2, x) == ROWS, 60)
        ok2, d2 = own_file_index(R2, P, x, gx)
        ok2g, d2g = own_file_index(R2, P, gone, gg)
        record("T8 the replica's own files load after a restart",
               ok2 and ok2g, f"{d2} | {d2g}")
        record("T8 the online index is unloaded on R2, which says to build it there; "
               "a restart does not start it empty",
               "MYVECTOR_INDEX_BUILD" in st2 and "MYVECTOR_INDEX_BUILD" in st2r
               and empty is None and not files(R2, xon),
               f"status: {[l for l in st2.splitlines() if 'BUILD' in l][:2]}; after the "
               f"restart: {[l for l in st2r.splitlines() if 'BUILD' in l][:2]}, searches "
               f"{'fail' if empty is None else 'answer'}")
        writable(R2, True)
        out_b = build(R2, xon)
        writable(R2, False)
        xon.insert(50)
        caught_up(P, R2)
        wait_for(lambda: index_rows(R2, xon) == table_rows(P, xon), 60)
        okb, db = mg.matches_table(R2, xon)
        R2.restart()
        wait_for(lambda: index_rows(R2, xon) == table_rows(P, xon), 60)
        okb2, db2 = mg.matches_table(R2, xon)
        record("T8 a build on R2 gives it the online index on its own files, also "
               "after a restart",
               "SUCCESS" in out_b and okb and okb2 and storage(R2, xon) == "file"
               and wrote_nothing(R2),
               f"build: {out_b.strip()!r}; {db}; after the restart: {db2}")
        idle.sh(["docker", "start", R1.name])
        R1.srv.wait_ready()
        if not caught_up(P, R1):
            raise RuntimeError("R1 did not catch up after its stop")
        time.sleep(5)
        st1 = load(R1, gone, x)[0]
        lost = ann(R1, gone, probe_vectors()[:2])
        had = files(R1, gone)
        ok1x, d1x = own_file_index(R1, P, x, gx)
        writable(R1, True)
        out_b = build(R1, gone)
        writable(R1, False)
        okg, dg = mg.matches_table(R1, gone)
        R1.restart()
        load(R1, gone)
        wait_for(lambda: index_rows(R1, gone) == ROWS, 60)
        okg2, dg2 = mg.matches_table(R1, gone)
        record("T8 a replica that was stopped for the whole period has no index, and "
               "keeps the ones it wrote before",
               lost is None and not had and ok1x and "MYVECTOR_INDEX_BUILD" in st1,
               f"searches {'fail' if lost is None else 'answer'}; files "
               f"{had}; a load says: {st1.strip()[-250:]!r}; {d1x}")
        record("T8 a build there gives it the index, also after a restart",
               "SUCCESS" in out_b and okg and okg2 and storage(R1, gone) == "file"
               and marker(R1, gone) == str(gg) and wrote_nothing(R1),
               f"build: {out_b.strip()!r}; {dg}; after the restart: {dg2}; files for "
               f"generation {marker(R1, gone)!r} (row {gg})")

        # ---- T8, continued: no retention period at all ----
        P.set_config(myvector_migration_retain_seconds=0)
        P.restart()
        load(P, *offline)
        ok_f, d_f = follow_all(P, (R2,), ref)
        out = migrate(P, ref)
        at_once = meta(P, ref)["state"]
        caught_up(P, R2)
        wait_for(lambda: ann(R2, ref, probe_vectors()[:2]) is None, 60)
        okp, dp = mg.matches_table(P, ref)
        lost = ann(R2, ref, probe_vectors()[:2]) is None and not files(R2, ref)
        writable(R2, True)
        out_b = build(R2, ref)   # with no load before it
        writable(R2, False)
        okb, db = mg.matches_table(R2, ref)
        record("T8 with myvector_migration_retain_seconds = 0 the copy is removed at "
               "once; a replica that followed it has no index until it is built there",
               ok_f and "SUCCESS" in out and at_once == "dropped" and chunks(P, ref) == 0
               and storage(P, ref) == "file" and okp and lost and "SUCCESS" in out_b
               and okb and storage(R2, ref) == "file" and wrote_nothing(R2),
               f"{out.strip()!r}; row {at_once!r} when the call returned; P: {dp}; R2: "
               f"no index: {lost}; build there: {out_b.strip()!r}; {db}")

        # ---- T8, continued: with no period, a replica that did not replicate
        # while the index went back to InnoDB and to files again ----
        load(R1, rt)
        served = answers(R1, rt, probe_vectors()[:2])
        g_old = marker(R1, rt)
        R1.sql("STOP REPLICA;", db=None)
        o_i = migrate(P, rt, "innodb")
        o_f = migrate(P, rt)
        g_new, s_new = meta(P, rt)["gen"], meta(P, rt)["state"]
        R1.sql("START REPLICA;", db=None)
        caught_up(P, R1)
        unloaded = wait_for(lambda: ann(R1, rt, probe_vectors()[:2]) is None, 60)
        st1 = status(R1, rt)
        writable(R1, True)
        out_b = build(R1, rt)
        writable(R1, False)
        okb, db = mg.matches_table(R1, rt)
        record("T8 a replica that has the graph of an earlier generation, and finds the "
               "current one already removed, stops answering from it until it is "
               "built there",
               served and "SUCCESS" in o_i and "SUCCESS" in o_f and s_new == "dropped"
               and g_old != str(g_new) and unloaded and "MYVECTOR_INDEX_BUILD" in st1
               and "SUCCESS" in out_b and okb and marker(R1, rt) == str(g_new)
               and wrote_nothing(R1),
               f"R1 had files for generation {g_old!r}; the row is {s_new} at generation "
               f"{g_new}; searches on R1 {'fail' if unloaded else 'still answer'}; "
               f"status: {[l for l in st1.splitlines() if 'BUILD' in l][:1]}; build: "
               f"{out_b.strip()!r}; {db}")

        # ---- T9: a takeover during the period ----
        k, kon = T["k"], T["kon"]
        P.set_config(myvector_migration_retain_seconds=LONG)
        P.restart()
        load(P, *offline)
        gk, gkon = meta(P, k)["gen"], meta(P, kon)["gen"]
        o_k = migrate(P, k)
        moved = time.time()
        o_kon = migrate(P, kon)
        ok_e, d_e = exported(P, (R1, R2), k, gk)
        kon_pre = wait_for(lambda: storage(R1, kon) == "file"
                           and marker(R1, kon) == str(gkon), 90)
        if not (caught_up(P, R1) and caught_up(P, R2)):
            raise RuntimeError("the replicas did not catch up")
        # Late enough that the time counted from the takeover would end
        # clearly after the time counted from the move.
        time.sleep(max(0, moved + 30 - time.time()))
        writable(P, False)
        R1.sql("STOP REPLICA; RESET REPLICA ALL;", db=None)
        writable(R1, True)
        # Edited, and not in force before the component starts again: the
        # takeover starts the listener, not the component.
        R1.set_config(myvector_migration_retain_seconds=0)
        rc, lines, err = R1.run("CALL mysql.MYVECTOR_INDEX_TAKEOVER();", db=None)
        took = time.time()
        for r in (P, R2):
            mg.replicate(r, R1)
        kon.node = k.node = R1
        wait_for(lambda: storage(R1, kon) == "file" and marker(R1, kon) == str(gkon), 90)
        mk = meta(R1, k)
        kon.insert(80)
        wait_for(lambda: index_rows(R1, kon) == table_rows(R1, kon), 60)
        okk, dk = mg.matches_table(R1, k)
        okkon, dkon = mg.matches_table(R1, kon)
        record("T9 after a takeover in the period R1 writes the rows and keeps the files "
               "it wrote, of the online index too",
               "SUCCESS" in o_k and "SUCCESS" in o_kon and ok_e and kon_pre and rc == 0
               and "a move to files is under way" in lines and mk["writer"] == R1.uuid()
               and storage(R1, k) == "file" and marker(R1, k) == str(gk) and okk
               and storage(R1, kon) == "file" and marker(R1, kon) == str(gkon) and okkon,
               f"takeover: {[l for l in lines.splitlines() if 't_k' in l]} {err}; row "
               f"{mk}; {dk}; online: storage {storage(R1, kon)}, files for generation "
               f"{marker(R1, kon)!r} (row {gkon}), {dkon}")
        time.sleep(max(0, took + 15 - time.time()))   # an expiry check has run
        early = meta(R1, k)["state"]
        record("T9 a period edited in myvector.cnf is not put in force by the takeover",
               early == "migrating_to_file" and chunks(R1, k) > 0,
               f"15 s after the takeover with 0 in the file: row {early}, "
               f"{chunks(R1, k)} chunk rows")
        R1.set_config(myvector_migration_retain_seconds=SHORT)
        # The new writer loses its files of one index and is restarted: it
        # writes them again from the copy, by itself.
        idle.sh(["docker", "exec", R1.name, "bash", "-c",
                 f"rm -f {mg.DATADIR}/{k.idx}.hnsw.index*"])
        R1.restart()
        again = wait_for(lambda: marker(R1, k) == str(gk) and storage(R1, k) == "file", 40)
        state_then = meta(R1, k)["state"]
        okk, dk = mg.matches_table(R1, k)
        record("T9 the new writer, restarted without its files of an index, writes "
               "them again from the copy while it is kept",
               again and okk and state_then == "migrating_to_file",
               f"files for generation {marker(R1, k)!r} (row {gk}); row {state_then}; {dk}")
        wait_for(lambda: meta(R1, k)["state"] == "dropped"
                 and meta(R1, kon)["state"] == "dropped", SHORT + 60)
        dropped = time.time()
        caught_up(R1, R2)
        ok2, d2 = own_file_index(R2, R1, k, gk)
        okk, dk = mg.matches_table(R1, k)
        record("T9 R1 removes the copies when their time is up, counted from the move",
               early == "migrating_to_file" and meta(R1, k)["state"] == "dropped"
               and chunks(R1, k) == 0 and chunks(R1, kon) == 0
               and SHORT - 2 <= dropped - moved <= SHORT + 25
               and dropped - took < SHORT and okk and ok2 and chunks(R2, k) == 0,
               f"dropped {dropped - moved:.0f} s after the move and {dropped - took:.0f} "
               f"s after the takeover (period {SHORT} s); R1: {dk}; {d2}")

        # ---- T9, continued: the new writer has no files of an index, and
        # its first look at the row comes after twice the period ----
        out_i = migrate(R1, x, "innodb")
        out_f = migrate(R1, x)
        gx2 = meta(R1, x)["gen"]
        had = marker(R1, x) == str(gx2) and meta(R1, x)["state"] == "migrating_to_file"
        idle.sh(["docker", "exec", R1.name, "bash", "-c",
                 f"rm -f {mg.DATADIR}/{x.idx}.hnsw.index*"])
        R1.set_config(myvector_migration_retain_seconds=1)
        idle.sh(["docker", "stop", R1.name])
        time.sleep(3)   # more than twice the period, with no server to look
        idle.sh(["docker", "start", R1.name])
        R1.srv.wait_ready()
        again = wait_for(lambda: marker(R1, x) == str(gx2) and storage(R1, x) == "file", 60)
        gone_then = wait_for(lambda: meta(R1, x)["state"] == "dropped", 60)
        okx, dx = mg.matches_table(R1, x)
        R1.restart()
        load(R1, x)
        okx2, dx2 = mg.matches_table(R1, x)
        record("T9 a new writer without files of an index, whose first look comes after "
               "twice the period, writes them before the copy is removed",
               "SUCCESS" in out_i and "SUCCESS" in out_f and had and again and gone_then
               and okx and okx2 and chunks(R1, x) == 0 and marker(R1, x) == str(gx2),
               f"generation {gx2}; files written again: {again}; then row "
               f"{meta(R1, x)['state']}; {dx}; after a restart: {dx2}")

        for n in nodes:
            okr, dr = (True, "") if n is R1 else mg.replica_ok(n)
            log = n.log()
            bad = [l for l in log.splitlines()
                   if "Assertion" in l or "signal 11" in l or "signal 6" in l]
            if bad or not okr:
                record(f"{n.name}: no crash, replication running", False,
                       (bad or [dr])[0][:300])
    except Exception as e:  # noqa: BLE001
        record("the test ran to its end", False, f"{type(e).__name__}: {e}")
        for n in nodes:
            try:
                lines = n.log().splitlines()
                tail = [l for l in lines if "MyVector" in l or "Index " in l]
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
