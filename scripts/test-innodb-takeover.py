#!/usr/bin/env python3
"""MYVECTOR_INDEX_TAKEOVER and the role changes of replicated mode (RFC-005
Phase 2b, section 4.10): after a failover, or on a copy of the primary, one
call makes the server the writer of every index stored in InnoDB; a server
that stops being the writer follows the new one without a restart.

Two servers on a Docker network, A and B (GTID replication, the component on
both, myvector_index_replication = ON). An online index and one that is not
online. A promoted server's index is compared with its table: the row count,
searches for rows written after the old primary's last checkpoint, and recall
against an exact search.

  T1. Refusals: on a read-only replica, on a replica whose channel is still
      configured, and for an account without REPLICATION_SLAVE_ADMIN. Nothing
      changes.
  T2. Failover: rows are written on A after its last checkpoint, A is made
      read-only, B is promoted and takes over. B's online index has every
      row, none twice; the other index is its to build; B checkpoints its own
      writes; a second call changes nothing.
  T3. A rejoins as B's replica: it becomes a follower without a restart and
      answers as B does.
  T4. Failover back to A, and B rejoins.
  T5. log_replica_updates = OFF on the replica: the takeover says the online
      index needs MYVECTOR_INDEX_BUILD, and the build works; the index that is
      not online is taken over as it is.
  T6. A copy of the primary (a new server_uuid): its indexes name a server
      that is gone and builds are refused; after the takeover it writes them.
  T7. A restart after the takeover: the indexes load as the writer's.
  T8. With the setting OFF the call is refused.
  T9. A listener that has not reached its stream when the takeover stops
      waiting (as with large indexes): the online index is reported as not
      resumed yet, not as one to rebuild; it resumes once the listener starts.
  T10. A listener that gave up (it cannot log in): the online index is
      reported with "online index updates are off on this server" and the
      line points to the error log, which has the reason; it names no
      procedure that does not exist (#383). With the password back, the next
      takeover resumes the index.
Plugin build: nothing to test (storage=innodb needs the component).

Usage:
  python3 scripts/test-innodb-takeover.py --component-dir dist/component-8.4 \\
      --image mysql:8.4
  ... --soak 600     # also: failovers back and forth under a write load, for
                     # that many seconds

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
MAX_ROWS = rep.SIZE - 5000  # the index's size option, with room to spare


class Table(rep.Table):
    """rep.Table, plus what it deleted and a batch in one client call."""

    def __init__(self, node, name, opts):
        super().__init__(node, name, opts)
        self.deleted = {}

    def batch(self, ins, upd, dele, then=""):
        """Inserts, updates and deletes, then `then`, in one mysql call.
        Returns the ids touched: (inserted, updated, deleted)."""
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
        self.node.sql(q + then)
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
    ap.add_argument("--soak", type=int, default=0, help="seconds of soak after the checks")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    if not args.component_dir:
        print("[PASS] plugin build: storage=innodb needs the component; nothing to test")
        print("\nALL PASSED (1/1)")
        return 0

    results = []
    tag = f"myv-take-{os.getpid()}"
    net = tag
    idle.sh(["docker", "network", "create", net])
    A = rep.Node(args.image, tag + "-a", net, 1)
    B = rep.Node(args.image, tag + "-b", net, 2)

    def record(what, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {what}: {detail}"[:700], flush=True)

    def meta(node, t):
        rows = node.sql("SELECT generation, ckpt_seq, state, format_version, writer_uuid "
                        f"FROM myvector.index_meta WHERE index_name = '{t.idx}';", db=None)
        if not rows:
            return None
        r = rows[0]
        return {"gen": int(r[0]), "seq": int(r[1]), "state": r[2], "format": int(r[3]),
                "writer": r[4]}

    def writers(node):
        return sorted(r[0] + "=" + r[1] for r in node.sql(
            "SELECT index_name, writer_uuid FROM myvector.index_meta "
            "WHERE state = 'active';", db=None))

    def following(node, t):
        m = re.search(r"Following : generation (\d+), checkpoint (\d+)", node.status(t.idx))
        return (int(m.group(1)), int(m.group(2))) if m else None

    def role(node, t):
        m = re.search(r"Replication : (.*)", node.status(t.idx))
        return m.group(1).strip() if m else "none"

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
        # A search that fails at run time gives NULL, not an error.
        if rc != 0 or len(lines) != len(vectors) or \
                not all(l.startswith("r=[") and l.endswith("]") for l in lines):
            return None
        return [[x for x in line[2:].strip("[]").split(",") if x] for line in lines]

    def probe_vectors(seed=7):
        rnd = random.Random(seed)
        return ["[" + ",".join(f"{rnd.uniform(-1, 1):.5f}" for _ in range(DIM)) + "]"
                for _ in range(PROBES)]

    def wait_settled(node, t, timeout=90):
        """Writes have stopped: wait until the writer's checkpoint holds them
        (it stops moving over three timer intervals) and its index has the
        table's rows."""
        deadline = time.time() + timeout
        table = table_rows(node, t)
        last, since = None, time.time()
        while time.time() < deadline:
            m = meta(node, t)
            key = (m["gen"], m["seq"]) if m else None
            if key != last:
                last, since = key, time.time()
            elif time.time() - since > 6 and index_rows(node, t) == table:
                return m
            time.sleep(0.5)
        raise RuntimeError(f"{node.name}: the checkpoint of {t.idx} did not settle in "
                           f"{timeout} s (row {meta(node, t)}, index {index_rows(node, t)} "
                           f"rows, table {table})")

    def caught_up(src, dst, timeout=60):
        deadline = time.time() + timeout
        while time.time() < deadline:
            g = src.sql("SELECT @@GLOBAL.gtid_executed;", db=None)[0][0].replace("\\n", "")
            if dst.sql(f"SELECT GTID_SUBSET('{g}', @@GLOBAL.gtid_executed);",
                       db=None)[0][0] == "1":
                return True
            time.sleep(0.3)
        return False

    def follows(prim, repl, t, timeout=90):
        """(ok, detail): `repl` follows `prim`'s index and answers as it does.
        Call it with the writes stopped and the checkpoint settled."""
        deadline = time.time() + timeout
        f = m = None
        while time.time() < deadline:
            m = meta(prim, t)
            f = following(repl, t)
            if m and f == (m["gen"], m["seq"]):
                break
            time.sleep(0.5)
        if not m or f != (m["gen"], m["seq"]):
            return False, (f"{repl.name} at {f}, {prim.name}'s row {m}; "
                           f"role {role(repl, t)}")
        a, b = ann(prim, t, probe_vectors()), ann(repl, t, probe_vectors())
        rp, rr, table = index_rows(prim, t), index_rows(repl, t), table_rows(prim, t)
        ok = a is not None and a == b and rp == rr == table
        return ok, (f"generation {m['gen']} checkpoint {m['seq']}; table {table}, writer's "
                    f"index {rp}, follower's {rr}; answers "
                    f"{'equal' if a == b else 'differ'}; role {role(repl, t)}")

    def index_matches_table(node, t, focus=((), (), ()), timeout=60):
        """(ok, detail): the index on `node` holds the table's rows as they
        are now. `focus`: (inserted, updated, deleted) ids to look up by their
        own vector, on top of a sample."""
        rnd = random.Random(len(t.version))
        present = list(focus[0]) + list(focus[1])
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

    def takeover(node, user=None):
        """(lines, error text)."""
        if user:
            cmd = ["docker", "exec", "-i", node.name, "mysql", f"-u{user}", "-ppw", "-N", "-B"]
            r = idle.sh(cmd, inp="CALL mysql.MYVECTOR_INDEX_TAKEOVER();", check=False)
            rc, out, err = r.returncode, r.stdout.strip(), r.stderr.strip()
        else:
            rc, out, err = node.run("CALL mysql.MYVECTOR_INDEX_TAKEOVER();", db=None)
        return (out.splitlines() if rc == 0 else []), err

    def line_for(lines, t):
        return next((l for l in lines if l.startswith(t.idx + ":")), "")

    def writable(node, on):
        v = "OFF" if on else "ON"
        node.sql(f"SET GLOBAL super_read_only = {v}; SET GLOBAL read_only = {v};", db=None)

    def replicate(node, source):
        node.sql(f"CHANGE REPLICATION SOURCE TO SOURCE_HOST='{source.name}', "
                 f"SOURCE_USER='root', SOURCE_PASSWORD='{idle.PW}', SOURCE_AUTO_POSITION=1, "
                 "GET_SOURCE_PUBLIC_KEY=1; START REPLICA;", db=None)

    def replica_ok(node):
        rows = node.sql("SHOW REPLICA STATUS;", db=None)
        if not rows:
            return False, "no replication channel"
        err = node.sql("SELECT LAST_ERROR_NUMBER, LAST_ERROR_MESSAGE FROM "
                       "performance_schema.replication_applier_status_by_worker "
                       "WHERE LAST_ERROR_NUMBER <> 0;", db=None)
        io, sql_ = rows[0][10], rows[0][11]
        return io == "Yes" and sql_ == "Yes" and not err, f"IO {io}, SQL {sql_} {err[:1]}"

    def tail_writes(prim, repl, t, ins=40, upd=25, dele=15):
        """Write rows on `prim` that its last checkpoint does not hold, and
        make it read-only. Returns (ids touched, the checkpoint `repl` has),
        or (None, ...) when a checkpoint slipped in every time."""
        for _ in range(6):
            wait_settled(prim, t)
            follows(prim, repl, t)
            before = meta(repl, t)
            ids = t.batch(ins, upd, dele, then="SET GLOBAL super_read_only = ON;")
            if not caught_up(prim, repl):
                raise RuntimeError(f"{repl.name} did not receive {prim.name}'s last "
                                   "transactions: nothing to promote")
            time.sleep(3)  # longer than a checkpoint interval: none may come
            after = meta(repl, t)
            if (after["gen"], after["seq"]) == (before["gen"], before["seq"]):
                return ids, after
            writable(prim, True)
        return None, None

    def failover(old, new, tables, online, what):
        """`old` stops taking writes with rows its checkpoint does not hold;
        `new` is promoted and takes over. Returns (ok, detail, lines)."""
        ids, at = tail_writes(old, new, online)
        if ids is None:
            return False, "no write could be placed after the last checkpoint", []
        new.sql("STOP REPLICA; RESET REPLICA ALL;", db=None)
        writable(new, True)
        lines, err = takeover(new)
        for t in tables:
            t.node = new
        uuid = new.uuid()
        mine = all(w.endswith("=" + uuid) for w in writers(new))
        ok, detail = index_matches_table(new, online, ids)
        resumed = f"resumed from generation {at['gen']}, checkpoint {at['seq']}"
        good = ok and mine and resumed in line_for(lines, online) and not err
        return good, (f"{what}: {len(ids[0])} inserts, {len(ids[1])} updates, "
                      f"{len(ids[2])} deletes after checkpoint {at['seq']}; takeover: "
                      f"{line_for(lines, online)!r} {err[:200]}; every row names "
                      f"{new.name}: {mine}; {detail}"), lines

    def rejoin(old, new, online, what):
        """`old` (read-only) becomes a replica of `new`. (ok, detail)."""
        before = old.log().count("this server follows")
        replicate(old, new)
        new_m = wait_settled(new, online)
        ok, detail = follows(new, old, online)
        demoted = old.log().count("this server follows") - before
        r_ok, r_detail = replica_ok(old)
        return (ok and r_ok and role(old, online) == "follower of " + new.uuid()), (
            f"{what}: {detail}; {demoted} index(es) changed to follower in its log; "
            f"replication {r_detail}; writer's checkpoint {new_m['seq']}")

    try:
        for n in (A, B):
            n.srv.wait_ready()
            n.sql("RESET BINARY LOGS AND GTIDS;", db=None)
            idle.install_component(rep.Unlogged(n.srv), args.component_dir)
        for n in (A, B):
            n.set_config(myvector_checkpoint_interval=2, myvector_index_replication="ON",
                         myvector_follower_wait_timeout=rep.WAIT_TIMEOUT)
            n.restart()
        replicate(B, A)
        writable(B, False)
        A.sql("CREATE DATABASE vtest;", db=None)
        auuid, buuid = A.uuid(), B.uuid()

        on = Table(A, "t_on", ",online=Y,storage=innodb")
        off = Table(A, "t_off", ",storage=innodb")
        tables = [on, off]
        for t in tables:
            t.insert(ROWS)
            out = t.build()
            if "SUCCESS" not in out:
                raise RuntimeError(f"build of {t.idx} failed: {out}")
        wait_settled(A, on)
        ok, detail = follows(A, B, on)
        ok2, detail2 = follows(A, B, off)
        record("T0 setup: B follows both of A's indexes", ok and ok2, f"{detail} | {detail2}")

        # ---- T1: refusals ----
        w0 = writers(B)
        lines, err = takeover(B)
        record("T1 refused on a read-only server", not lines and "read_only" in err
               and writers(B) == w0, err[:200])
        writable(B, True)
        lines, err = takeover(B)
        record("T1 refused while a replication channel is configured",
               not lines and "RESET REPLICA ALL" in err and writers(B) == w0, err[:250])
        rep.Unlogged(B.srv).sql("CREATE USER 'plain'@'localhost' IDENTIFIED BY 'pw'; "
                                "GRANT EXECUTE ON *.* TO 'plain'@'localhost';", db=None)
        lines, err = takeover(B, user="plain")
        record("T1 refused without REPLICATION_SLAVE_ADMIN",
               not lines and "REPLICATION_SLAVE_ADMIN" in err and writers(B) == w0, err[:250])
        writable(B, False)
        record("T1 nothing changed: A writes every index, replication runs",
               all(w.endswith("=" + auuid) for w in writers(A)) and replica_ok(B)[0],
               f"{writers(A)}; replication {replica_ok(B)[1]}")

        # ---- T2: failover A -> B ----
        ok, detail, lines = failover(A, B, tables, on, "A -> B")
        record("T2 failover: B resumes the online index with every row", ok, detail)
        record("T2 the report names the other index and warns about the old primary",
               "writer, not online" in line_for(lines, off)
               and any("old primary must be stopped or read-only" in l for l in lines),
               " | ".join(lines)[:500])
        before = meta(B, on)
        ids = on.batch(60, 30, 20)
        m = wait_settled(B, on)
        ok, detail = index_matches_table(B, on, ids)
        record("T2 B checkpoints its own writes",
               ok and m["seq"] > before["seq"] and m["writer"] == buuid,
               f"checkpoint {before['seq']} -> {m['seq']}; {detail}")
        # A second call (an operator who is not sure the first one ran): the
        # rows are this server's already, and what it applied since its last
        # checkpoint is read again from its binlog.
        ids = on.batch(30, 15, 10)
        lines, err = takeover(B)
        ok, detail = index_matches_table(B, on, ids)
        record("T2 a second takeover changes nothing and loses nothing",
               ok and "resumed from" in line_for(lines, on) and not err
               and any("(0 taken over)" in l for l in lines),
               f"{' | '.join(lines)[:260]} {err[:150]}; {detail}")
        off.insert(100)
        out = off.build()
        ok, detail = index_matches_table(B, off)
        record("T2 B builds the index that is not online", "SUCCESS" in out and ok
               and role(B, off) == "writer", f"{out[:60]}; {detail}")

        # ---- T3: the old primary rejoins ----
        ok, detail = rejoin(A, B, on, "A follows B")
        ok2, detail2 = follows(B, A, off)
        record("T3 the old primary follows the new one without a restart",
               ok and ok2 and "this server follows" in A.log(), f"{detail} | {detail2}")

        # ---- T4: failover back ----
        ok, detail, lines = failover(B, A, tables, on, "B -> A")
        record("T4 failover back: A resumes with every row", ok, detail)
        ok, detail = rejoin(B, A, on, "B follows A")
        record("T4 B follows A again without a restart", ok, detail)

        # ---- T5: log_replica_updates = OFF on the replica ----
        B.sql("SET PERSIST_ONLY log_replica_updates = OFF;", db=None)
        B.restart()
        on.batch(50, 20, 10)
        wait_settled(A, on)
        ok0, detail0 = follows(A, B, on)
        ids, at = tail_writes(A, B, on)
        B.sql("STOP REPLICA; RESET REPLICA ALL;", db=None)
        writable(B, True)
        lines, err = takeover(B)
        for t in tables:
            t.node = B
        buuid = B.uuid()
        l_on, l_off = line_for(lines, on), line_for(lines, off)
        record("T5 without log_replica_updates the online index needs a build",
               ok0 and ids is not None and "needs MYVECTOR_INDEX_BUILD" in l_on
               and "log_replica_updates" in l_on and "writer, not online" in l_off
               and all(w.endswith("=" + buuid) for w in writers(B)),
               f"{detail0}; {l_on!r}; {l_off!r} {err[:200]}")
        rc, out, err = B.run(f"SELECT myvector_ann_set('{on.idx}','id',myvector_construct("
                             f"'{rep.vec_text(1, 0)}'),'nn=1');")
        record("T5 the index that needs a build is not searched",
               rc != 0 and "not loaded" in err and on.idx in err, (out + err)[:200])
        out = on.build()
        ok, detail = index_matches_table(B, on, ids)
        ids2 = on.batch(30, 10, 5)
        wait_settled(B, on)
        ok2, detail2 = index_matches_table(B, on, ids2)
        ok3, detail3 = index_matches_table(B, off)
        record("T5 the build works, the index is online again, the other one is intact",
               "SUCCESS" in out and ok and ok2 and ok3,
               f"{out[:50]}; {detail} | {detail2} | {detail3}")
        ok, detail = rejoin(A, B, on, "A follows B")
        record("T5 A follows the rebuilt index", ok, detail)

        # ---- T6: a copy of the primary ----
        ids0 = on.batch(40, 20, 10)
        m_before = wait_settled(B, on)
        idle.sh(["docker", "stop", B.name])
        idle.sh(["docker", "run", "--rm", "--volumes-from", B.name, "--entrypoint", "rm",
                 args.image, "-f", "/var/lib/mysql/auto.cnf"])
        idle.sh(["docker", "start", B.name])
        B.srv.wait_ready()
        cuuid = B.uuid()
        time.sleep(4)
        out = off.build()
        r_on = role(B, on)
        record("T6 a copy of the primary: its indexes name the server it was copied from",
               cuuid != buuid and r_on == "follower of " + buuid
               and "this server follows " + buuid in out,
               f"new server_uuid: {cuuid != buuid}; online index: {r_on}; build: {out[:160]}")
        lines, err = takeover(B)
        ok0, detail0 = index_matches_table(B, on, ids0)  # what it had when copied
        ids = on.batch(40, 20, 10)
        m = wait_settled(B, on)
        ok, detail = index_matches_table(B, on, ids)
        ok, detail = ok and ok0, f"{detail0} | {detail}"
        out = off.build()
        record("T6 after the takeover the copy writes them",
               "resumed from" in line_for(lines, on) and ok and m["writer"] == cuuid
               and any("copied from another one" in l for l in lines)
               and m["seq"] > m_before["seq"] and "SUCCESS" in out
               and all(w.endswith("=" + cuuid) for w in writers(B)),
               f"{line_for(lines, on)!r} {err[:150]}; checkpoint {m_before['seq']} -> "
               f"{m['seq']}; {detail}; build of the other: {out[:40]}")
        ok, detail = follows(B, A, on)
        record("T6 its replica follows on", ok and replica_ok(A)[0]
               and role(A, on) == "follower of " + cuuid,
               f"{detail}; replication {replica_ok(A)[1]}")

        # ---- T7: a restart after the takeover ----
        B.restart()
        time.sleep(4)
        ok0 = role(B, on) == "writer" and role(B, off) == "writer"
        ids = on.batch(40, 20, 10)
        m2 = wait_settled(B, on)
        ok, detail = index_matches_table(B, on, ids)
        ok2, detail2 = follows(B, A, on)
        # An index that is not online is loaded on request, as after any restart.
        rc, lout, lerr = B.run(f"CALL mysql.myvector_index_load('{off.idx}');")
        ok3, detail3 = index_matches_table(B, off)
        ok3 = ok3 and role(B, off) == "writer"
        detail3 = f"load: {(lout + lerr)[:40]}; {detail3}"
        record("T7 after a restart the indexes load as the writer's",
               ok0 and ok and ok2 and ok3 and m2["seq"] > m["seq"],
               f"roles {role(B, on)}, {role(B, off)}; checkpoint {m['seq']} -> {m2['seq']}; "
               f"{detail} | {detail2} | the other index: {detail3}")

        # ---- T9: a listener that is not at its stream when the wait ends ----
        # (as with online indexes too large to load within the wait). Made
        # here with a port the listener cannot connect to: it keeps trying.
        B.set_config(myvector_port=1)
        t0 = time.monotonic()
        lines, err = takeover(B)
        waited = time.monotonic() - t0
        l_on, l_off = line_for(lines, on), line_for(lines, off)
        ids = on.batch(30, 15, 10)  # nothing reads the binlog meanwhile
        # (MYVECTOR_INDEX_STATUS uses the same connection settings, so it is
        # of no use here; searches do not.)
        answered = ann(B, on, probe_vectors()) is not None
        record("T9 a listener still starting is not reported as an index to rebuild",
               "not resumed yet" in l_on and "needs MYVECTOR_INDEX_BUILD" not in l_on
               and "writer, not online" in l_off and not err and answered,
               f"after {waited:.0f} s: {l_on!r}; {l_off!r} {err[:150]}; searches answered: "
               f"{answered}")
        B.set_config(myvector_port=3306)
        before = meta(B, on)
        lines, err = takeover(B)
        m3 = wait_settled(B, on)
        ok, detail = index_matches_table(B, on, ids)
        ok2, detail2 = follows(B, A, on)
        record("T9 once the listener starts, the index resumes with what was written "
               "meanwhile",
               "resumed from" in line_for(lines, on) and ok and ok2
               and m3["seq"] > before["seq"],
               f"{line_for(lines, on)!r} {err[:150]}; checkpoint {before['seq']} -> "
               f"{m3['seq']}; {detail} | {detail2}")

        # ---- T10: a listener that gave up ----
        # A wrong password: the listener's login is refused, and it stops.
        B.set_config(myvector_user_password="not-the-password")
        lines, err = takeover(B)
        l_on, l_off = line_for(lines, on), line_for(lines, off)
        ids = on.batch(30, 15, 10)  # nothing reads the binlog meanwhile
        answered = ann(B, on, probe_vectors()) is not None
        record("T10 with the listener off, the line says so and points to the error log",
               "needs MYVECTOR_INDEX_BUILD: online index updates are off on this server: "
               "the binlog listener is not running (the error log says why)" in l_on
               and "writer, not online" in l_off and not err and answered
               and not any("MYVECTOR_BINLOG_STATUS" in l for l in lines)
               and "binlog listener cannot log in as" in B.log(),
               f"{l_on!r}; {l_off!r} {err[:150]}; searches answered: {answered}")
        B.set_config(myvector_user_password=idle.PW)
        before = meta(B, on)
        lines, err = takeover(B)
        m4 = wait_settled(B, on)
        ok, detail = index_matches_table(B, on, ids)
        ok2, detail2 = follows(B, A, on)
        record("T10 with the password back, the index resumes with what was written "
               "meanwhile",
               "resumed from" in line_for(lines, on) and ok and ok2
               and m4["seq"] > before["seq"],
               f"{line_for(lines, on)!r} {err[:150]}; checkpoint {before['seq']} -> "
               f"{m4['seq']}; {detail} | {detail2}")

        # ---- soak: failovers back and forth under a write load ----
        if args.soak:
            # T5 left B without log_replica_updates: with it OFF nothing resumes.
            A.sql("STOP REPLICA;", db=None)
            B.sql("RESET PERSIST log_replica_updates;", db=None)
            B.restart()
            A.sql("START REPLICA;", db=None)
            prim, repl = B, A
            end = time.time() + args.soak
            rounds, bad, writes = 0, [], 0
            # Searches on both servers all the while: through the takeover's
            # listener restart on one and the change to follower on the other.
            searched = {"ok": 0, "failed": 0, "last": ""}
            stop = [False]

            def search():
                vectors = probe_vectors(23)[:5]
                while not stop[0]:
                    for node in (A, B):
                        try:
                            r = ann(node, on, vectors)
                        except Exception as e:  # a docker exec that failed
                            r, searched["last"] = None, repr(e)[:200]
                        searched["ok" if r and all(r) else "failed"] += 1
                    time.sleep(0.2)

            reader = threading.Thread(target=search, daemon=True)
            reader.start()
            while time.time() < end:
                load_end = time.time() + random.uniform(8, 25)
                while time.time() < load_end:
                    room = MAX_ROWS - on.next_id
                    on.batch(random.randint(1, 60) if room > 100 else 0,
                             random.randint(0, 30), random.randint(0, 25))
                    writes += 1
                    time.sleep(random.uniform(0, 0.3))
                ok, detail, lines = failover(prim, repl, tables, on,
                                             f"round {rounds} {prim.name[-1]} -> {repl.name[-1]}")
                if not ok:
                    bad.append(detail)
                    break
                prim, repl = repl, prim
                ok, detail = rejoin(repl, prim, on, f"round {rounds}")
                if not ok:
                    bad.append(detail)
                    break
                rounds += 1
                print(f"  soak: {rounds} failovers, {writes} write batches, "
                      f"{len(on.version)} rows", flush=True)
            stop[0] = True
            reader.join()
            record(f"soak {args.soak}s: failovers back and forth under a write load",
                   not bad and rounds >= 2 and writes > 0,
                   f"{rounds} failovers, {writes} write batches, {len(on.version)} rows "
                   f"{bad[:1]}")
            record("soak: searches on both servers were answered throughout",
                   searched["ok"] > 0 and searched["failed"] == 0,
                   f"{searched['ok']} answered, {searched['failed']} failed "
                   f"{searched['last']}")
        else:
            prim, repl = B, A

        # ---- T8: the setting OFF ----
        w0 = writers(repl)
        repl.set_config(myvector_index_replication="OFF")
        repl.restart()
        repl.sql("STOP REPLICA; RESET REPLICA ALL;", db=None)
        writable(repl, True)
        lines, err = takeover(repl)
        record("T8 refused with myvector_index_replication = OFF",
               not lines and "myvector_index_replication" in err and writers(repl) == w0,
               err[:250])
        for n in (A, B):
            bad = [l for l in n.log().splitlines()
                   if "Assertion" in l or "signal 11" in l or "mysqld got signal" in l]
            record(f"{n.name[-1].upper()}'s log has no crash", not bad, f"{bad[:2]}")
    except Exception as e:  # a failed step is a failed test, with what was learned
        record("the test ran to its end", False, repr(e)[:500])
        for n in (A, B):
            tail = [l for l in n.log().splitlines() if "MyVector" in l or "ERROR" in l][-25:]
            print(f"--- {n.name} log ---\n" + "\n".join(tail), flush=True)
    finally:
        if args.keep:
            print(f"kept: {A.name} {B.name} (network {net})")
        else:
            for n in (A, B):
                n.srv.remove()
            idle.sh(["docker", "network", "rm", net], check=False)

    passed = sum(results)
    print(f"\n{'ALL PASSED' if passed == len(results) else 'FAILED'} "
          f"({passed}/{len(results)})")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
