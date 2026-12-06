#!/usr/bin/env python3
"""Replicated mode for indexes stored in InnoDB (RFC-005 Phase 2b, section
4.10): with myvector_index_replication = ON the index rows go through the
binlog, the primary writes them and a replica loads and follows them.

Two servers on a Docker network: a primary and a replica (GTID replication,
the component on both, the replica with super_read_only = ON). Every
comparison is between the two servers: a search with a fixed probe must return
the same keys on both once the replica is at the primary's checkpoint, because
it has the primary's graph, not one of its own.

  R0. Standalone first: an index built before the setting is turned on stays
      on its server. Turned on, it is refused until it is built again, and
      building it again puts it on the replica (its old rows are deleted
      without logging it, the new ones are logged).
  R1. A build on the primary: the replica loads the primary's graph, also an
      index that is not online and that the replica never opened. Both servers
      say who writes it.
  R2. Checkpoints under inserts, updates and deletes: the replica applies each
      one to the graph in memory, without reloading it.
  R3. A rebuild (new generation) reloads the replica's graph; a drop unloads
      it; a build after the drop loads it again.
  R4. A restart of the replica: it loads the primary's graph and follows on.
  R5. The replica never writes: with read_only off, and again with its SQL
      thread stopped, build, refresh, drop and migrate are refused there, nothing
      of the myvector schema is logged under its own server id, and
      replication keeps running.
  R6. A replica creates no index rows.
  R7. The requirements: without replica_preserve_commit_order under parallel
      appliers, and with a replication filter on myvector.*, the replica says
      so and stops following; it catches up when the cause is gone.
  R8. A checkpoint whose rows have not all arrived is not loaded: the replica
      keeps serving the previous one and reports it after
      myvector_follower_wait_timeout.
  R9. Binlog volume: what a checkpoint adds to the primary's binlog is close
      to the bytes of the rows it wrote.
  R10. A replica left at OFF refuses the primary's index, changes nothing, and
      replication keeps running.
  R11. A server at OFF does not build over a row that replicated mode dropped.
Also: a build that would move a replica's file-backed index to InnoDB (R6),
filters whose names only look like the schema's (R7), and a reload that fails
(R8).
Plugin build: nothing to test (storage=innodb needs the component).

Usage:
  python3 scripts/test-innodb-replicated.py --component-dir dist/component-8.4 \\
      --image mysql:8.4
  ... --soak 600     # also: a write load with the replica restarted and its
                     # applier stopped at random, for that many seconds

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
    "online_idle", os.path.join(HERE, "test-online-updates-idle.py"))
idle = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(idle)

DIM = 8
ROWS = 2000
SIZE = 60000
WAIT_TIMEOUT = 6  # myvector_follower_wait_timeout in the test, seconds
CONFIGS = ("/var/lib/mysql/myvector.cnf", "/myvector.cnf")
PROBES = 25


def vec_text(row_id, version):
    rnd = random.Random(row_id * 1000 + version)
    return "[" + ",".join(f"{rnd.uniform(-1, 1):.5f}" for _ in range(DIM)) + "]"


class Node:
    """One mysqld in a container on the test's network."""

    def __init__(self, image, name, net, server_id):
        self.name = name
        idle.sh(["docker", "run", "-d", "--name", name, "--network", net,
                 "-e", f"MYSQL_ROOT_PASSWORD={idle.PW}", "-e", "MYSQL_ROOT_HOST=%",
                 image, "--gtid-mode=ON", "--enforce-gtid-consistency=ON",
                 f"--server-id={server_id}", "--max-allowed-packet=67108864"])
        self.srv = object.__new__(idle.Server)
        self.srv.name = name

    def sql(self, q, db="vtest", check=True):
        return self.srv.sql(q, db=db, check=check)

    def run(self, q, db="vtest"):
        """(rc, stdout, stderr): for statements that may fail."""
        cmd = ["docker", "exec", "-i", self.name, "mysql", "-uroot",
               f"-p{idle.PW}", "-N", "-B"]
        if db:
            cmd.append(db)
        r = idle.sh(cmd, inp=q, check=False)
        err = "\n".join(l for l in r.stderr.splitlines() if "Using a password" not in l)
        return r.returncode, r.stdout.strip(), err.strip()

    def set_config(self, **settings):
        """The component reads myvector.cnf when it starts."""
        for path in CONFIGS:
            for key, value in settings.items():
                idle.sh(["docker", "exec", self.name, "bash", "-c",
                         f"sed -i '/{key}/d' {path} && echo '{key}={value}' >> {path}"])

    def restart(self):
        idle.sh(["docker", "restart", self.name])
        self.srv.wait_ready()

    def uuid(self):
        return self.sql("SELECT @@server_uuid;", db=None)[0][0]

    def status(self, idx):
        rc, out, err = self.run(f"CALL mysql.myvector_index_status('{idx}');")
        return out.replace("\\n", "\n") + err

    def log(self):
        return self.srv.log()


class Unlogged:
    """A server whose statements are not written to its binlog."""

    def __init__(self, srv):
        self.srv = srv
        self.name = srv.name

    def sql(self, q, db="vtest", check=True):
        return self.srv.sql("SET SESSION sql_log_bin = 0;\n" + q, db=db, check=check)


class Table:
    """A table on the primary with a vector index, and what the test did."""

    def __init__(self, node, name, opts):
        self.node = node
        self.name = name
        self.idx = f"vtest.{name}.v"
        self.next_id = 1
        self.version = {}
        node.sql(f"CREATE TABLE {name} (id INT PRIMARY KEY, v VARBINARY({DIM * 4 + 64}) "
                 f"NULL COMMENT 'MYVECTOR COLUMN type=hnsw,dim={DIM},size={SIZE},"
                 f"idcol=id,dist=L2{opts}', ts TIMESTAMP NOT NULL DEFAULT "
                 "CURRENT_TIMESTAMP ON UPDATE CURRENT_TIMESTAMP);")

    def insert(self, n, check=True):
        ids = list(range(self.next_id, self.next_id + n))
        self.next_id += n
        vals = ", ".join(f"({i}, myvector_construct('{vec_text(i, 0)}'))" for i in ids)
        self.node.sql(f"INSERT INTO {self.name} (id, v) VALUES {vals};", check=check)
        for i in ids:
            self.version[i] = 0

    def update(self, n, check=True):
        ids = random.sample(sorted(self.version), min(n, len(self.version)))
        q = "".join(f"UPDATE {self.name} SET v = myvector_construct("
                    f"'{vec_text(i, self.version[i] + 1)}') WHERE id = {i};" for i in ids)
        self.node.sql("BEGIN;" + q + "COMMIT;", check=check)
        for i in ids:
            self.version[i] += 1

    def delete(self, n, check=True):
        ids = random.sample(sorted(self.version), min(n, len(self.version)))
        self.node.sql(f"DELETE FROM {self.name} WHERE id IN ({','.join(map(str, ids))});",
                      check=check)
        for i in ids:
            self.version.pop(i)

    def build(self):
        rc, out, err = self.node.run(f"CALL mysql.myvector_index_build('{self.idx}','id');")
        return out or err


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
    tag = f"myv-repl-{os.getpid()}"
    net = tag
    idle.sh(["docker", "network", "create", net])
    P = Node(args.image, tag + "-p", net, 1)
    R = Node(args.image, tag + "-r", net, 2)

    def record(what, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {what}: {detail}"[:600], flush=True)

    def meta(node, t):
        rows = node.sql("SELECT index_id, generation, ckpt_seq, state, format_version, "
                        "writer_uuid, node_count FROM myvector.index_meta "
                        f"WHERE index_name = '{t.idx}';", db=None)
        if not rows:
            return None
        r = rows[0]
        return {"id": r[0], "gen": int(r[1]), "seq": int(r[2]), "state": r[3],
                "format": int(r[4]), "writer": r[5], "nodes": int(r[6])}

    def following(node, t):
        """(generation, checkpoint) of the graph the node has in memory as a
        follower, or None."""
        m = re.search(r"Following : generation (\d+), checkpoint (\d+)", node.status(t.idx))
        return (int(m.group(1)), int(m.group(2))) if m else None

    def index_rows(node, t):
        m = re.search(r"Current Rows : (\d+)", node.status(t.idx))
        return int(m.group(1)) if m else -1

    def probes(node, t, seed=7):
        rnd = random.Random(seed)
        q = ""
        for _ in range(PROBES):
            v = "[" + ",".join(f"{rnd.uniform(-1, 1):.5f}" for _ in range(DIM)) + "]"
            q += (f"SELECT myvector_ann_set('{t.idx}','id',myvector_construct('{v}'),"
                  "'nn=10,ef_search=200');")
        rc, out, err = node.run(q)
        return out.splitlines() if rc == 0 else [f"error: {err[:200]}"]

    def wait_checkpoint(t, before, timeout=40):
        """Wait until the primary's stored checkpoint moves on from `before`."""
        deadline = time.time() + timeout
        while time.time() < deadline:
            m = meta(P, t)
            if m and (m["gen"], m["seq"]) != (before["gen"], before["seq"]):
                return m
            time.sleep(0.5)
        return None

    def wait_follow(t, timeout=60):
        """Wait until the replica's graph is the primary's published one."""
        deadline = time.time() + timeout
        f = None
        while time.time() < deadline:
            m = meta(P, t)
            f = following(R, t)
            if m and m["state"] == "active" and f == (m["gen"], m["seq"]):
                return True, f
            time.sleep(0.5)
        return False, f

    def same(t, what):
        """(ok, detail): the replica follows and answers as the primary does."""
        ok, f = wait_follow(t)
        m = meta(P, t)
        if not ok:
            return False, f"{what}: replica at {f}, primary at ({m['gen']}, {m['seq']})"
        # The primary's graph in memory is ahead of its last checkpoint while
        # it takes writes: compare only when the callers have stopped them and
        # the checkpoint holds everything, which wait_settled() arranges.
        a, b = probes(P, t), probes(R, t)
        rp, rr = index_rows(P, t), index_rows(R, t)
        table = int(P.sql(f"SELECT COUNT(*) FROM {t.name};")[0][0])
        ok = a == b and rp == rr == table and not a[0].startswith("error")
        diff = sum(1 for x, y in zip(a, b) if x != y)
        return ok, (f"{what}: generation {m['gen']} checkpoint {m['seq']}; table {table} "
                    f"rows, primary index {rp}, replica index {rr}; {len(a)} probes, "
                    f"{diff} differ {a[0][:60] if diff or not ok else ''}")

    def wait_settled(t, timeout=60):
        """Writes have stopped: wait until the primary's checkpoint holds them
        (its node count stops changing over two timer intervals) and the
        primary's index has the table's rows."""
        deadline = time.time() + timeout
        table = int(P.sql(f"SELECT COUNT(*) FROM {t.name};")[0][0])
        last, since = None, time.time()
        while time.time() < deadline:
            m = meta(P, t)
            key = (m["gen"], m["seq"]) if m else None
            if key != last:
                last, since = key, time.time()
            elif time.time() - since > 6 and index_rows(P, t) == table:
                return m
            time.sleep(0.5)
        return meta(P, t)

    def replica_ok():
        rows = R.sql("SHOW REPLICA STATUS;", db=None)
        if not rows:
            return False, "no replication channel"
        text = "\t".join(rows[0])
        # Replica_IO_Running, Replica_SQL_Running are the 11th and 12th columns
        io, sql_ = rows[0][10], rows[0][11]
        err = R.sql("SELECT LAST_ERROR_NUMBER, LAST_ERROR_MESSAGE FROM "
                    "performance_schema.replication_applier_status_by_worker "
                    "WHERE LAST_ERROR_NUMBER <> 0;", db=None)
        return io == "Yes" and sql_ == "Yes" and not err, f"IO {io}, SQL {sql_} {err[:1]}"

    def wait_replica_caught_up(timeout=60):
        deadline = time.time() + timeout
        while time.time() < deadline:
            g = P.sql("SELECT @@GLOBAL.gtid_executed;", db=None)[0][0].replace("\\n", "")
            r = R.sql(f"SELECT GTID_SUBSET('{g}', @@GLOBAL.gtid_executed);", db=None)[0][0]
            if r == "1":
                return True
            time.sleep(0.5)
        return False

    def own_myvector_events(node, server_id):
        """Binlog events of the myvector schema that the node logged under its
        own server id."""
        n = 0
        for lg in [r[0] for r in node.sql("SHOW BINARY LOGS;", db=None)]:
            for r in node.sql(f"SHOW BINLOG EVENTS IN '{lg}';", db=None):
                if len(r) >= 6 and r[3] == str(server_id) and "myvector." in r[5]:
                    n += 1
        return n

    try:
        for n in (P, R):
            n.srv.wait_ready()
            # Each server was initialized on its own: forget those transactions.
            n.sql("RESET BINARY LOGS AND GTIDS;", db=None)
            # The install script's objects are each server's own: installed
            # without logging, so the replica does not get them a second time.
            idle.install_component(Unlogged(n.srv), args.component_dir)
        for n in (P, R):
            n.set_config(myvector_checkpoint_interval=2)
            n.restart()
        R.sql(f"CHANGE REPLICATION SOURCE TO SOURCE_HOST='{P.name}', SOURCE_USER='root', "
              f"SOURCE_PASSWORD='{idle.PW}', SOURCE_AUTO_POSITION=1, "
              "GET_SOURCE_PUBLIC_KEY=1; START REPLICA;", db=None)
        P.sql("CREATE DATABASE vtest;", db=None)
        puuid, ruuid = P.uuid(), R.uuid()

        # ---- R0: an index from standalone mode ----
        old = Table(P, "t_old", ",online=Y,storage=innodb")
        old.insert(ROWS)
        out = old.build()
        m0 = meta(P, old)
        wait_replica_caught_up()
        record("R0 standalone: the index is stored on the primary only",
               "SUCCESS" in out and m0 and m0["format"] == 1 and meta(R, old) is None,
               f"{out[:60]}; primary row {m0}; replica row {meta(R, old)}")

        for n in (P, R):
            n.set_config(myvector_index_replication="ON", myvector_follower_wait_timeout=WAIT_TIMEOUT)
        R.sql("SET PERSIST super_read_only = ON;", db=None)
        P.restart()
        R.restart()
        time.sleep(5)
        rc, out, err = P.run(f"CALL mysql.myvector_index_load('{old.idx}');")
        record("R0 turned on: the standalone index is refused, not used",
               "myvector_index_replication" in (out + err) and meta(P, old)["format"] == 1,
               (out + err)[:200])
        out = old.build()
        m1 = meta(P, old)
        ok, detail = same(old, "after the rebuild")
        record("R0 built again: it is stored in replicated mode and the replica has it",
               "SUCCESS" in out and m1["format"] == 2 and m1["gen"] == m0["gen"] + 1 and ok
               and replica_ok()[0],
               f"{out[:40]}; format {m1['format']}, generation {m0['gen']} -> {m1['gen']}; "
               f"{detail}; replication {replica_ok()[1]}")

        # ---- R1: build, load on the replica ----
        a = Table(P, "t_a", ",online=Y,storage=innodb")
        a.insert(ROWS)
        # Not online: built, never checkpointed. With a tracking column, so
        # that a refresh gets as far as the index (R5).
        b = Table(P, "t_b", ",track=ts,storage=innodb")
        b.insert(500)
        outa, outb = a.build(), b.build()
        ok, detail = same(a, "online index")
        record("R1 a build on the primary reaches the read-only replica",
               "SUCCESS" in outa and ok, f"{outa[:40]}; {detail}")
        ok, detail = same(b, "index that is not online")
        record("R1 an index the replica never opened is loaded there",
               "SUCCESS" in outb and ok, f"{outb[:40]}; {detail}")
        sp, sr = P.status(a.idx), R.status(a.idx)
        mr = meta(R, a)
        record("R1 both servers say who writes the index",
               "Replication : writer" in sp and f"Replication : follower of {puuid}" in sr
               and mr["writer"] == puuid and mr["format"] == 2,
               f"primary: {re.findall(r'Replication : .*', sp)}; replica: "
               f"{re.findall(r'Replication : .*', sr)}; replica's row writer {mr['writer']}")

        # ---- R2: checkpoints under a write load ----
        reloads_before = R.log().count(f"Index {a.idx}: loaded generation")
        rounds_ok, details = 0, []
        for i in range(5):
            before = meta(P, a)
            a.insert(300)
            a.update(120)
            a.delete(80)
            wait_checkpoint(a, before)
            wait_settled(a)
            ok, detail = same(a, f"round {i + 1}")
            rounds_ok += ok
            details.append(detail)
        log = R.log()
        applied = log.count(f"Index {a.idx}: applied checkpoint")
        reloads = log.count(f"Index {a.idx}: loaded generation") - reloads_before
        record("R2 the replica applies each checkpoint to the graph in memory",
               rounds_ok == 5 and applied >= 5 and reloads == 0,
               f"{rounds_ok}/5 rounds equal; {applied} checkpoints applied, {reloads} "
               f"reloads; {details[-1]}")

        # ---- R3: rebuild, drop, build again ----
        g0 = meta(P, a)["gen"]
        a.insert(200)
        out = a.build()
        ok, detail = same(a, "after a rebuild")
        record("R3 a rebuild is a new generation, which the replica loads whole",
               "SUCCESS" in out and ok and meta(P, a)["gen"] == g0 + 1, f"{out[:40]}; {detail}")
        rc, out, err = P.run(f"CALL mysql.myvector_index_drop('{a.idx}');")
        deadline = time.time() + 30
        gone = False
        while time.time() < deadline and not gone:
            gone = following(R, a) is None and probes(R, a)[0].startswith("error")
            time.sleep(0.5)
        mr = meta(R, a)
        record("R3 a drop on the primary unloads the replica's graph",
               gone and mr["state"] == "dropped",
               f"{(out + err)[:60]}; replica row {mr['state']}; search there: "
               f"{probes(R, a)[0][:120]}")
        out = a.build()
        ok, detail = same(a, "built again")
        record("R3 a build after the drop loads it on the replica again",
               "SUCCESS" in out and ok, f"{out[:40]}; {detail}")

        # ---- R4: restart of the replica ----
        R.restart()
        ok1, d1 = same(a, "online index after the restart")
        ok2, d2 = same(b, "index that is not online")
        before = meta(P, a)
        a.insert(250)
        a.delete(50)
        wait_checkpoint(a, before)
        wait_settled(a)
        ok3, d3 = same(a, "next checkpoint")
        record("R4 a restarted replica loads the primary's graphs and follows on",
               ok1 and ok2 and ok3 and "super_read_only" not in R.status(a.idx)
               and R.sql("SELECT @@GLOBAL.super_read_only;", db=None)[0][0] == "1",
               f"{d1}; {d2}; {d3}")

        # ---- R5: the replica never writes ----
        R.sql("SET GLOBAL super_read_only = OFF; SET GLOBAL read_only = OFF;", db=None)
        wait_replica_caught_up()
        events_before = own_myvector_events(R, 2)
        row_before = meta(R, a)

        def refused():
            outs = []
            for call in (f"CALL mysql.myvector_index_build('{a.idx}','id');",
                         f"CALL mysql.myvector_index_refresh('{b.idx}','id');",
                         f"CALL mysql.myvector_index_migrate('{a.idx}','file');",
                         f"CALL mysql.myvector_index_drop('{a.idx}');"):
                rc, out, err = R.run(call)
                outs.append((out + err).replace("\n", " ")[:150])
            return outs

        outs = refused()
        ok_a = (all("follows" in o for o in (outs[0], outs[1], outs[3]))
                and "not available" in outs[2])
        R.sql("STOP REPLICA SQL_THREAD;", db=None)
        outs2 = refused()
        ok_b = (all("follows" in o for o in (outs2[0], outs2[1], outs2[3]))
                and "not available" in outs2[2])
        still = following(R, a)
        R.sql("START REPLICA SQL_THREAD;", db=None)
        before = meta(P, a)
        a.insert(100)
        wait_checkpoint(a, before)
        wait_settled(a)
        ok_c, detail = same(a, "afterwards")
        events_after = own_myvector_events(R, 2)
        row_after = meta(R, a)
        record("R5 build, refresh, migrate and drop are refused on the replica",
               ok_a and ok_b and still is not None, f"{outs}; SQL thread stopped: {outs2[:1]}")
        record("R5 the replica logged nothing of the myvector schema itself and still "
               "follows",
               events_after == events_before == 0 and ok_c and replica_ok()[0]
               and row_after["writer"] == puuid == row_before["writer"],
               f"own events {events_before} -> {events_after}; {detail}; replication "
               f"{replica_ok()[1]}")

        # ---- R6: a replica creates no rows ----
        c = Table(P, "t_c", ",storage=innodb")
        c.insert(50)
        wait_replica_caught_up()
        rc, out, err = R.run(f"CALL mysql.myvector_index_build('{c.idx}','id');")
        record("R6 an index is not built on a replica",
               "is a replica" in (out + err) and meta(R, c) is None, (out + err)[:200])
        # An index this replica keeps in a file of its own, whose column then
        # asks for InnoDB: building it here would create the rows, so it is
        # refused before anything changes, and the file-backed index stays.
        f = Table(P, "t_f", "")
        f.insert(300)
        f.build()
        wait_replica_caught_up()
        rc, out, err = R.run(f"CALL mysql.myvector_index_build('{f.idx}','id');")
        answers = probes(R, f)
        P.sql(f"ALTER TABLE {f.name} MODIFY v VARBINARY({DIM * 4 + 64}) NULL COMMENT "
              f"'MYVECTOR COLUMN type=hnsw,dim={DIM},size={SIZE},idcol=id,dist=L2,"
              "storage=innodb';")
        wait_replica_caught_up()
        rc2, out2, err2 = R.run(f"CALL mysql.myvector_index_build('{f.idx}','id');")
        same_graph = probes(R, f) == answers
        # The file too, not only the graph in memory: with the column a
        # file-backed one again, the index loads from it.
        P.sql(f"ALTER TABLE {f.name} MODIFY v VARBINARY({DIM * 4 + 64}) NULL COMMENT "
              f"'MYVECTOR COLUMN type=hnsw,dim={DIM},size={SIZE},idcol=id,dist=L2';")
        wait_replica_caught_up()
        rc3, out3, err3 = R.run(f"CALL mysql.myvector_index_load('{f.idx}');")
        from_file = probes(R, f) == answers
        record("R6 a build that would move a replica's file-backed index to InnoDB is "
               "refused, and the index stays",
               "SUCCESS" in out and "is a replica" in (out2 + err2) and meta(R, f) is None
               and same_graph and not answers[0].startswith("error") and from_file
               and "ERROR" not in (out3 + err3) and replica_ok()[0],
               f"in its file: {out[:40]}; then: {(out2 + err2)[:200]}; row on the replica: "
               f"{meta(R, f)}; same answers: {same_graph}; loaded from its file again "
               f"({(out3 + err3)[:60]}): {from_file}")
        R.sql("SET GLOBAL super_read_only = ON;", db=None)

        # ---- R7: the requirements ----
        def wait_status(node, t, needle, present=True, timeout=50):
            deadline = time.time() + timeout
            s = ""
            while time.time() < deadline:
                s = node.status(t.idx)
                if (needle in s) == present:
                    return True, s
                time.sleep(1)
            return False, s

        R.sql("STOP REPLICA; SET GLOBAL replica_parallel_workers = 4; "
              "SET GLOBAL replica_preserve_commit_order = OFF; START REPLICA;", db=None)
        ok, s = wait_status(R, a, "replica_preserve_commit_order")
        before = meta(P, a)
        at = following(R, a)
        a.insert(100)
        published = wait_checkpoint(a, before)
        wait_settled(a)
        # The checkpoint must be there to apply: its header row on the replica.
        arrived = False
        deadline = time.time() + 60
        while published is not None and time.time() < deadline and not arrived:
            mr, mp = meta(R, a), meta(P, a)
            arrived = bool(mr) and mr["seq"] == mp["seq"] and mp["seq"] > before["seq"]
            time.sleep(0.5)
        time.sleep(3)  # three polls of the follower
        held = arrived and following(R, a) == at
        R.sql("STOP REPLICA; SET GLOBAL replica_preserve_commit_order = ON; START REPLICA;",
              db=None)
        ok2, _ = wait_status(R, a, "Not following", present=False)
        ok3, detail = same(a, "caught up")
        record("R7 parallel appliers without commit order: the replica stops following "
               "and says why",
               ok and held and ok2 and ok3,
               f"{re.findall(r'Not following : .*', s)}; held at {at}: {held}; {detail}")

        R.sql("STOP REPLICA SQL_THREAD; CHANGE REPLICATION FILTER "
              "REPLICATE_WILD_IGNORE_TABLE = ('myvector.%'); START REPLICA SQL_THREAD;",
              db=None)
        filters = R.sql("SELECT FILTER_NAME, FILTER_RULE FROM "
                        "performance_schema.replication_applier_filters;", db=None)
        ok, s = wait_status(R, a, "replication filter")
        # A load of the whole index is refused for the same reason, and the
        # graph being served stays.
        at = following(R, a)
        rc, lout, lerr = R.run(f"CALL mysql.myvector_index_load('{a.idx}');")
        ok = ok and "replication filter" in (lout + lerr) and following(R, a) == at
        R.sql("STOP REPLICA SQL_THREAD; CHANGE REPLICATION FILTER "
              "REPLICATE_WILD_IGNORE_TABLE = (); START REPLICA SQL_THREAD;", db=None)
        ok2, _ = wait_status(R, a, "Not following", present=False)
        record("R7 a replication filter on myvector.*: the replica says so",
               ok and ok2, f"{filters}; {re.findall(r'Not following : .*', s)}")

        # Names that only look like the schema's: another case (the server
        # compares names exactly, lower_case_table_names = 0) and a rewrite
        # rule for a database whose name contains it.
        lctn = R.sql("SELECT @@lower_case_table_names;", db=None)[0][0]
        R.sql("STOP REPLICA SQL_THREAD; CHANGE REPLICATION FILTER "
              "REPLICATE_WILD_IGNORE_TABLE = ('MyVector.%'), "
              "REPLICATE_REWRITE_DB = ((archive_myvector, archive_other)); "
              "START REPLICA SQL_THREAD;", db=None)
        filters = R.sql("SELECT FILTER_NAME, FILTER_RULE FROM "
                        "performance_schema.replication_applier_filters;", db=None)
        time.sleep(35)  # the requirements are asked again every half minute
        s = R.status(a.idx)
        before = meta(P, a)
        a.insert(100)
        wait_checkpoint(a, before)
        wait_settled(a)
        ok, detail = same(a, "under those filters")
        R.sql("STOP REPLICA SQL_THREAD; CHANGE REPLICATION FILTER "
              "REPLICATE_WILD_IGNORE_TABLE = (), REPLICATE_REWRITE_DB = (); "
              "START REPLICA SQL_THREAD;", db=None)
        record("R7 a filter on MyVector.* and a rewrite of archive_myvector are not "
               "filters on the schema",
               lctn == "0" and "Not following" not in s and ok and len(filters) >= 2,
               f"lower_case_table_names {lctn}; {filters}; "
               f"{re.findall(r'Not following : .*', s)}; {detail}")

        # ---- R8: a checkpoint whose rows have not all arrived ----
        wait_settled(a)
        ok0, _ = same(a, "before")
        R.sql("STOP REPLICA SQL_THREAD;", db=None)
        at = following(R, a)
        answers = probes(R, a)
        chunks = R.sql("SELECT ckpt_chunks FROM myvector.index_meta WHERE index_name = "
                       f"'{a.idx}';", db=None)[0][0]
        # What a replica would see if the header row's change were committed
        # before the chunk rows': a checkpoint that claims rows not here yet.
        R.sql("SET GLOBAL super_read_only = OFF;", db=None)
        R.sql("SET SESSION sql_log_bin = 0; UPDATE myvector.index_meta SET "
              f"ckpt_seq = ckpt_seq + 1, ckpt_chunks = 7 WHERE index_name = '{a.idx}';",
              db=None)
        # Reported after myvector_follower_wait_timeout, not at the first poll.
        t0 = time.monotonic()
        time.sleep(max(1, WAIT_TIMEOUT - 3))
        early = "have arrived" in R.status(a.idx)
        ok, s = wait_status(R, a, "have arrived", timeout=30)
        ok = ok and not early and time.monotonic() - t0 >= WAIT_TIMEOUT
        # A load of the whole index must not take the incomplete checkpoint either.
        rc, lout, lerr = R.run(f"CALL mysql.myvector_index_load('{a.idx}');")
        ok = ok and "have arrived by replication" in (lout + lerr)
        unchanged = following(R, a) == at and probes(R, a) == answers
        R.sql("SET SESSION sql_log_bin = 0; UPDATE myvector.index_meta SET "
              f"ckpt_seq = ckpt_seq - 1, ckpt_chunks = {chunks} WHERE index_name = "
              f"'{a.idx}';", db=None)
        R.sql("SET GLOBAL super_read_only = ON; START REPLICA SQL_THREAD;", db=None)
        before = meta(P, a)
        a.insert(100)
        wait_checkpoint(a, before)
        wait_settled(a)
        ok2, detail = same(a, "afterwards")
        record("R8 an incomplete checkpoint is not loaded, and is reported after the "
               "timeout",
               ok0 and ok and unchanged and ok2,
               f"{re.findall(r'Not following : .*', s)}; still at {at} with the same "
               f"answers: {unchanged}; {detail}")

        # A generation whose rows are not here (as far as this replica can
        # tell, a rebuild whose rows never arrive): the reload fails, and the
        # graph being served stays.
        wait_settled(a)
        ok0, _ = same(a, "before")
        R.sql("STOP REPLICA SQL_THREAD;", db=None)
        at = following(R, a)
        answers = probes(R, a)
        R.sql("SET GLOBAL super_read_only = OFF;", db=None)
        R.sql("SET SESSION sql_log_bin = 0; UPDATE myvector.index_meta SET "
              f"generation = generation + 1 WHERE index_name = '{a.idx}';", db=None)
        # The reload's own report, not any reason for not following.
        failed, s = wait_status(R, a, f"still serving checkpoint {at[1]} of generation "
                                      f"{at[0]}", timeout=60)
        unchanged = failed and following(R, a) == at and probes(R, a) == answers
        R.sql("SET SESSION sql_log_bin = 0; UPDATE myvector.index_meta SET "
              f"generation = generation - 1 WHERE index_name = '{a.idx}';", db=None)
        R.sql("SET GLOBAL super_read_only = ON; START REPLICA SQL_THREAD;", db=None)
        before = meta(P, a)
        a.insert(100)
        wait_checkpoint(a, before)
        wait_settled(a)
        ok2, detail = same(a, "afterwards")
        ok3, _ = wait_status(R, a, "Not following", present=False)
        record("R8 a reload that fails leaves the graph being served, and says why",
               ok0 and unchanged and "Not following" in s and ok2 and ok3,
               f"{re.findall(r'Not following : .*', s)}; still at {at} with the same "
               f"answers: {unchanged}; {detail}")

        # ---- R9: binlog volume of a checkpoint ----
        # One transaction, so one checkpoint: a second one would write some
        # chunks again, and the replaced rows are gone when they are measured.
        before = meta(P, a)
        a.insert(400)
        wait_checkpoint(a, before)
        wait_settled(a)
        time.sleep(3)
        P.sql("FLUSH BINARY LOGS;", db=None)
        lg = P.sql("SHOW BINARY LOGS;", db=None)[-1][0]
        before = meta(P, a)
        a.update(300)
        after = wait_checkpoint(a, before)
        wait_settled(a)
        time.sleep(3)  # the deletes of replaced versions follow the publish
        in_trx, trx_bytes, index_bytes, user_bytes = [], 0, 0, 0
        touched = False
        for r in P.sql(f"SHOW BINLOG EVENTS IN '{lg}';", db=None):
            pos, kind, end, info = int(r[1]), r[2], int(r[4]), r[5] if len(r) > 5 else ""
            if kind in ("Gtid", "Anonymous_Gtid"):
                trx_bytes, touched = 0, False
            trx_bytes += end - pos
            if kind == "Table_map" and "myvector." in info:
                touched = True
            if kind == "Xid":
                if touched:
                    index_bytes += trx_bytes
                else:
                    user_bytes += trx_bytes
        m = meta(P, a)
        stored = P.sql(
            "SELECT (SELECT COALESCE(SUM(LENGTH(data)), 0) FROM myvector.index_vectors "
            f"WHERE index_id = {m['id']} AND generation = {m['gen']} AND version > "
            f"{before['seq']}) + (SELECT COALESCE(SUM(LENGTH(level0)), 0) FROM "
            f"myvector.index_links WHERE index_id = {m['id']} AND generation = {m['gen']} "
            f"AND version > {before['seq']}) + (SELECT COALESCE(SUM(LENGTH(links)), 0) "
            f"FROM myvector.index_upper WHERE index_id = {m['id']} AND generation = "
            f"{m['gen']} AND version > {before['seq']});", db=None)[0][0]
        stored = int(stored)
        ratio = index_bytes / stored if stored else 0
        record("R9 a checkpoint's binlog volume is close to the rows it wrote",
               after is not None and int(m["seq"]) == int(before["seq"]) + 1 and stored > 0
               and 1.0 <= ratio < 1.25,
               f"checkpoints {before['seq']} -> {m['seq']}: {stored} bytes of rows, "
               f"{index_bytes} bytes of binlog for them (x{ratio:.2f}); the user "
               f"transactions: {user_bytes} bytes")

        # An idle primary: the checkpoints' own rows are transactions too, and
        # recording them must not be a reason for another logged one.
        time.sleep(6)  # the round after the last logged publish

        def executed():
            return P.sql("SELECT @@GLOBAL.gtid_executed;", db=None)[0][0].replace("\\n", "")

        g0, m0 = executed(), meta(P, a)
        time.sleep(8)  # four checkpoint intervals
        g1, m1 = executed(), meta(P, a)
        covered = P.sql("SELECT GTID_SUBSET(@@GLOBAL.gtid_executed, ckpt_gtids) FROM "
                        f"myvector.index_meta WHERE index_id = {m1['id']};", db=None)[0][0]
        record("R9 an idle primary logs nothing, and its row records every transaction",
               g0 == g1 and m0["seq"] == m1["seq"] and str(covered) == "1",
               f"gtid_executed unchanged over 8 s: {g0 == g1}; checkpoint {m0['seq']} -> "
               f"{m1['seq']}; ckpt_gtids covers gtid_executed: {covered}")
        ok, detail = same(a, "after the idle time")
        record("R9 the follower still matches", ok, detail)

        # ---- soak ----
        if args.soak:
            stop = [False]
            wrote = {"ok": 0, "failed": 0}
            seq0 = meta(P, a)["seq"]

            def load():
                # The primary is never restarted: its writes must succeed.
                while not stop[0]:
                    for op in (
                            # Every node ever inserted counts towards the
                            # index's size= limit, deleted or not: stay below.
                            (lambda: a.insert(random.randint(5, 40))
                             if a.next_id < SIZE - 2000 else None),
                            lambda: a.update(random.randint(5, 60)),
                            lambda: a.delete(random.randint(5, 40))):
                        try:
                            op()
                            wrote["ok"] += 1
                        except Exception:
                            wrote["failed"] += 1
                    time.sleep(random.uniform(0.05, 0.5))

            th = threading.Thread(target=load, daemon=True)
            th.start()
            end = time.time() + args.soak
            events = {"restart": 0, "applier": 0}
            while time.time() < end:
                time.sleep(random.uniform(5, 20))
                if random.random() < 0.4:
                    R.restart()
                    events["restart"] += 1
                else:
                    R.sql("STOP REPLICA SQL_THREAD;", db=None)
                    time.sleep(random.uniform(2, 12))
                    R.sql("START REPLICA SQL_THREAD;", db=None)
                    events["applier"] += 1
            stop[0] = True
            th.join()
            present = {int(r[0]) for r in P.sql(f"SELECT id FROM {a.name};")}
            for i in list(a.version):
                if i not in present:
                    a.version.pop(i)
            wait_settled(a, timeout=120)
            ok, detail = same(a, "after the soak")
            log = R.log()
            record("soak: the replica equals the primary after a write load with "
                   "restarts and a stopped applier",
                   ok and replica_ok()[0] and "could not be applied" not in log
                   and wrote["ok"] > 0 and wrote["failed"] == 0
                   and meta(P, a)["seq"] > seq0,
                   f"{args.soak} s, {events}; statements {wrote}; checkpoint {seq0} -> "
                   f"{meta(P, a)['seq']}; {detail}; "
                   f"{log.count('applied checkpoint')} checkpoints applied in all; "
                   f"replication {replica_ok()[1]}")

        # ---- R10: a replica left at OFF ----
        R.set_config(myvector_index_replication="OFF")
        R.sql("SET PERSIST super_read_only = OFF; SET PERSIST read_only = OFF;", db=None)
        R.restart()
        time.sleep(8)
        row_before = meta(R, a)
        rc, out, err = R.run(f"CALL mysql.myvector_index_load('{a.idx}');")
        rc2, out2, err2 = R.run(f"CALL mysql.myvector_index_build('{a.idx}','id');")
        before = meta(P, a)
        a.insert(100)
        wait_checkpoint(a, before)
        wait_settled(a)
        wait_replica_caught_up()
        events = own_myvector_events(R, 2)
        row_after = meta(R, a)
        record("R10 a replica left at OFF refuses the index and leaves its rows alone",
               "replicated mode" in (out + err) and "replicated mode" in (out2 + err2)
               and row_after["writer"] == puuid and events == 0 and replica_ok()[0]
               and row_after["seq"] == meta(P, a)["seq"] and row_before["format"] == 2,
               f"load: {(out + err)[:150]}; build: {(out2 + err2)[:150]}; own events "
               f"{events}; replication {replica_ok()[1]}")

        # ---- R11: a dropped index of replicated mode, on a standalone server ----
        P.run(f"CALL mysql.myvector_index_drop('{a.idx}');")
        wait_replica_caught_up()
        tomb = meta(R, a)
        rc, out, err = R.run(f"CALL mysql.myvector_index_build('{a.idx}','id');")
        after = meta(R, a)
        record("R11 a server at OFF does not build over a row that replicated mode "
               "dropped",
               tomb and tomb["state"] == "dropped" and tomb["format"] == 2
               and "replicated mode" in (out + err) and after == tomb
               and own_myvector_events(R, 2) == 0 and replica_ok()[0],
               f"row {tomb['state']}, format {tomb['format']}; build: {(out + err)[:200]}; "
               f"row unchanged: {after == tomb}; replication {replica_ok()[1]}")

        for n, who in ((P, "primary"), (R, "replica")):
            log = n.log()
            bad = [l for l in log.splitlines()
                   if "Assertion" in l or "signal 11" in l or "mysqld got signal" in l]
            record(f"the {who}'s log has no crash", not bad, f"{bad[:2]}")
    finally:
        if args.keep:
            print(f"kept: {P.name} {R.name} (network {net})")
        else:
            for n in (P, R):
                n.srv.remove()
            idle.sh(["docker", "network", "rm", net], check=False)

    passed = sum(results)
    print(f"\n{'ALL PASSED' if passed == len(results) else 'FAILED'} "
          f"({passed}/{len(results)})")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
