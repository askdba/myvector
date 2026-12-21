#!/usr/bin/env python3
"""Moving an index between files and InnoDB (RFC-005 Phase 2, section 4.11).

CALL mysql.MYVECTOR_INDEX_MIGRATE('db.t.v', 'innodb' | 'file') does three things:
the component saves the index to the target storage (step 1), ALTER TABLE changes
storage= in the column comment (step 2), the component removes the old copy
(step 3). A load picks the copy that is complete from the comment, the row in
myvector.index_meta and the files.

  M1. An index that is not online: file -> innodb -> file gives the same search
      results, with the rows and files each state should have, also after a
      restart. Moving it where it already is changes nothing.
  M2. An online index, both directions, under a write load: the table and the
      index agree afterwards, and after a kill -9 (the index then resumes by
      GTID from InnoDB, by position from its files).
  M3. kill -9 after step 1 and after step 2, in both directions: the index
      loads from the complete copy, a move the comment names is finished, and
      the procedure completes one the comment does not name yet.
  M4. A drop between two steps leaves no rows and no files.
  M5. Files that were not written for the row's generation are refused: files
      from before a round trip, and files of an earlier export. A rebuild as a
      file index then loads again after a restart (M9).
  M6. Only the comment is changed (as on a server that got the ALTER TABLE by
      replication): after a restart the index moves itself, and the file index
      exported that way follows the binlog from where the server stands.
  M10. Run time: a comment changed by hand plus MYVECTOR_INDEX_LOAD moves the
       index in memory; an online index reloaded from files is not moved until
       a restart; a comment with a quote and a backslash is restated exactly.
  M8. Refusals: an unknown target, a KNN index, a read-only server, a column
      the procedure does not restate (and the way around it); an invisible
      column stays invisible.

  --soak SECONDS adds a loop of moves under a write load with kill -9 at random
  moments; after each, the procedure is called again and the index compared
  with the table.

Plugin build: nothing to test (storage=innodb needs the component).

Usage:
  python3 scripts/test-innodb-migrate.py --component-dir dist/component-8.4 \\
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


def _load(name, filename):
    spec = importlib.util.spec_from_file_location(name, os.path.join(HERE, filename))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


idle = _load("online_idle", "test-online-updates-idle.py")
online = _load("innodb_online", "test-innodb-online.py")

DIM = online.DIM
DATADIR = "/var/lib/mysql"


class Table(online.Table):
    """online.Table with a choice of options and column definition."""

    def __init__(self, srv, name, opts, online_updates=True, size=online.SIZE,
                 coldef=None):
        self.srv = srv
        self.name = name
        self.idx = f"vtest.{name}.v"
        self.next_id = 1
        self.version = {}
        self.deleted = {}
        self.touched = []
        self.base = (f"MYVECTOR COLUMN type=hnsw,dim={DIM},size={size},idcol=id,dist=L2"
                     f"{',online=Y' if online_updates else ''}")
        self.coltype = f"VARBINARY({DIM * 4 + 64})"
        coldef = coldef or f"{self.coltype} NULL"
        srv.sql(f"CREATE TABLE {name} (id INT PRIMARY KEY, v {coldef} "
                f"COMMENT '{self.base}{opts}');")

    def alter(self, storage):
        """What step 2 of the procedure does, by hand."""
        self.srv.sql(f"ALTER TABLE {self.name} MODIFY COLUMN v {self.coltype} NULL "
                     f"COMMENT '{self.base},storage={storage}';")


def main():
    ap = argparse.ArgumentParser()
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--component-dir")
    mode.add_argument("--plugin-dir")
    ap.add_argument("--image", default="mysql:8.4")
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--soak", type=int, default=0, metavar="SECONDS",
                    help="afterwards, move an online index back and forth under a "
                         "write load for this long, with kill -9 at random moments")
    args = ap.parse_args()
    if not args.component_dir:
        print("[PASS] plugin build: storage=innodb needs the component; nothing to test")
        print("\nALL PASSED (1/1)")
        return 0

    results = []
    name = f"myv-imigrate-{os.getpid()}"
    idle.sh(["docker", "run", "-d", "--name", name,
             "-e", f"MYSQL_ROOT_PASSWORD={idle.PW}", "-e", "MYSQL_ROOT_HOST=%",
             args.image, "--gtid-mode=ON", "--enforce-gtid-consistency=ON"])
    srv = object.__new__(idle.Server)
    srv.name = name

    def record(what, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {what}: {detail}"[:600], flush=True)

    def run(q, db="vtest"):
        cmd = ["docker", "exec", "-i", srv.name, "mysql", "-uroot",
               f"-p{idle.PW}", "-N", "-B"]
        if db:
            cmd.append(db)
        r = idle.sh(cmd, inp=q, check=False)
        err = "\n".join(l for l in r.stderr.splitlines() if "Using a password" not in l)
        return r.returncode, r.stdout.strip(), err.strip()

    def bash(cmd):
        return idle.sh(["docker", "exec", srv.name, "bash", "-c", cmd],
                       check=False).stdout.strip()

    def set_interval(seconds):
        for path in online.CONFIGS:
            idle.sh(["docker", "exec", srv.name, "bash", "-c",
                     f"sed -i '/myvector_checkpoint_interval/d' {path} && "
                     f"echo 'myvector_checkpoint_interval={seconds}' >> {path}"])
        restart()

    def restart():
        idle.sh(["docker", "restart", srv.name])
        srv.wait_ready()

    def crash():
        idle.sh(["docker", "kill", "-s", "KILL", srv.name])
        idle.sh(["docker", "start", srv.name])
        srv.wait_ready()

    def call(q):
        rc, out, err = run(q)
        return (out or err).replace("\\n", "\n")

    def migrate(t, target):
        return call(f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{t.idx}', '{target}');")

    def step(t, action, target):
        """One step of the procedure, as the procedure calls it."""
        return call(f"SELECT myvector_search_open_udf('{t.idx}', '', '', '{action}', "
                    f"'{target}');")

    def build(t):
        return call(f"CALL mysql.myvector_index_build('{t.idx}','id');")

    def load(t):
        return call(f"CALL mysql.myvector_index_load('{t.idx}');")

    def status(t):
        return call(f"CALL mysql.myvector_index_status('{t.idx}');")

    def storage(t):
        m = re.search(r"Storage : (\w+)", status(t))
        return m.group(1) if m else None

    def comment(t):
        return srv.sql("SELECT column_comment FROM information_schema.columns WHERE "
                       f"table_schema = 'vtest' AND table_name = '{t.name}' AND "
                       "column_name = 'v';", db=None)[0][0]

    def row(t):
        """(state, generation, chunk rows) of the index's row, or None."""
        r = srv.sql("SELECT state, generation, index_id FROM myvector.index_meta WHERE "
                    f"index_name = '{t.idx}';", db=None)
        if not r:
            return None
        chunks = sum(int(srv.sql(f"SELECT COUNT(*) FROM myvector.{tb} WHERE index_id = "
                                 f"{r[0][2]};", db=None)[0][0])
                     for tb in ("index_vectors", "index_links", "index_upper"))
        return r[0][0], int(r[0][1]), chunks

    def files(t):
        out = bash(f"ls {DATADIR}/{t.idx}.hnsw.index* 2>/dev/null")
        return sorted(os.path.basename(f) for f in out.split())

    def marker(t):
        """The export generation in the files' status record, or None."""
        line = bash(f"head -c 255 {DATADIR}/{t.idx}.hnsw.index.status 2>/dev/null")
        m = re.search(r"export=(\d+)", line)
        return int(m.group(1)) if m else None

    def ckptid(t):
        line = bash(f"head -c 255 {DATADIR}/{t.idx}.hnsw.index.status 2>/dev/null")
        m = re.search(r"ckptid=Checkpoint:binlog:([^:,]+):(\d+)", line)
        return (m.group(1), int(m.group(2))) if m else None

    def state(t):
        r = row(t)
        return (f"comment {'innodb' if 'storage=innodb' in comment(t) else 'file'}, "
                f"in memory {storage(t)}, row {r}, files {len(files(t))}, "
                f"marker {marker(t)}")

    def wait_for(fn, timeout=60):
        deadline = time.time() + timeout
        while time.time() < deadline:
            if fn():
                return True
            time.sleep(0.5)
        return False

    def settled(t, where):
        """The index is on `where` with nothing of the other copy left."""
        r = row(t)
        if storage(t) != where or "Migration" in status(t):
            return False
        if where == "innodb":
            return r is not None and r[0] == "active" and r[2] > 0 and not files(t)
        return (r is None or (r[0] == "dropped" and r[2] == 0)) and len(files(t)) >= 4

    def index_rows(t):
        m = re.search(r"Current Rows : (\d+)", status(t))
        return int(m.group(1)) if m else -1

    def verify(t, timeout=90):
        """(ok, detail): the index holds exactly the table's rows."""
        present = t.resync()
        deadline = time.time() + timeout
        rows = -1
        while time.time() < deadline:
            rows = index_rows(t)
            if rows == len(present):
                break
            time.sleep(1)
        ids = list(dict.fromkeys(
            t.touched[-60:] + random.sample(sorted(present), min(20, len(present)))))
        gone = random.sample(sorted(t.deleted), min(30, len(t.deleted)))
        q = "".join(f"SELECT myvector_ann_set('{t.idx}','id',(SELECT v FROM {t.name} "
                    f"WHERE id = {i}),'nn=1,ef_search=400');" for i in ids)
        q += "".join(f"SELECT myvector_ann_set('{t.idx}','id',myvector_construct("
                     f"'{t.deleted[i]}'),'nn=1,ef_search=400');" for i in gone)
        missing, returned = ids, []
        for _ in range(max(1, int(deadline - time.time()))):
            rc, out, err = run(q)
            got = out.splitlines()
            if rc != 0 or len(got) != len(ids) + len(gone):
                missing, returned = ids, [err[:120]]
            else:
                missing = [i for i, g in zip(ids, got) if g != f"[{i}]"]
                returned = [i for i, g in zip(gone, got[len(ids):]) if g == f"[{i}]"]
            if not missing and not returned:
                break
            time.sleep(1)
        ok = not missing and not returned and rows == len(present)
        return ok, (f"table {len(present)} rows, index {rows}; {len(ids)} present rows "
                    f"checked ({len(missing)} not found), {len(gone)} deleted rows "
                    f"checked ({len(returned)} still returned) "
                    f"{returned[:1] if missing else ''}")

    def probes(t, n=20):
        """Search results for fixed queries: equal before and after a move."""
        q = "".join(f"SELECT myvector_ann_set('{t.idx}','id',myvector_construct("
                    f"'{online.vec_text(900000 + i, 0)}'),'nn=10,ef_search=200');"
                    for i in range(n))
        rc, out, err = run(q)
        if rc != 0 or len(out.splitlines()) != n:
            raise RuntimeError(f"probe searches on {t.idx} failed: {err[:200]} {out[:200]}")
        return out

    class Writer(threading.Thread):
        def __init__(self, t):
            super().__init__(daemon=True)
            self.t, self.stop_flag, self.batches = t, False, 0

        def run(self):
            while not self.stop_flag:
                try:
                    self.t.insert(50, check=False)
                    self.t.update(10, check=False)
                    self.t.delete(5, check=False)
                    self.batches += 1
                except Exception:
                    time.sleep(0.2)

        def stop(self):
            self.stop_flag = True
            self.join(timeout=120)

    def filled(tname, opts, rows=1500, **kw):
        t = Table(srv, tname, opts, **kw)
        for _ in range(rows // 500):
            t.insert(500)
        out = build(t)
        if not out.startswith("SUCCESS"):
            raise RuntimeError(f"build of {tname} failed: {out}")
        return t

    try:
        srv.wait_ready()
        idle.install_component(srv, args.component_dir)
        srv.sql("CREATE DATABASE vtest;", db=None)
        set_interval(2)

        # ================= M1: an index that is not online =================
        n1 = filled("n1", "", online_updates=False)
        before = probes(n1)
        out = migrate(n1, "innodb")
        record("M1. file -> innodb, not online",
               out.startswith("SUCCESS") and "storage=innodb" in comment(n1) and
               settled(n1, "innodb") and probes(n1) == before,
               f"{out[:80]} | {state(n1)}")
        restart()
        out = load(n1)
        record("M1. loaded from InnoDB after a restart, same search results",
               out.startswith("SUCCESS") and probes(n1) == before and settled(n1, "innodb"),
               f"{out[:80]} | {state(n1)}")
        gen = row(n1)[1]
        out = migrate(n1, "file")
        record("M1. innodb -> file, not online",
               out.startswith("SUCCESS") and "storage=file" in comment(n1) and
               settled(n1, "file") and marker(n1) == gen and probes(n1) == before,
               f"{out[:80]} | {state(n1)}")
        restart()
        out = load(n1)
        record("M1. loaded from its files after a restart, same search results",
               out.startswith("SUCCESS") and probes(n1) == before and settled(n1, "file"),
               f"{out[:80]} | {state(n1)}")
        s0 = state(n1)
        out = migrate(n1, "file")
        record("M1. moving it where it already is changes nothing",
               out.startswith("SUCCESS") and state(n1) == s0 and probes(n1) == before,
               f"{out[:80]} | {state(n1)}")

        # ================= M2: an online index under a write load =================
        o1 = filled("o1", "")
        w = Writer(o1)
        w.start()
        time.sleep(2)
        out = migrate(o1, "innodb")
        time.sleep(2)
        w.stop()
        ok, detail = verify(o1)
        record("M2. file -> innodb under a write load",
               out.startswith("SUCCESS") and ok and settled(o1, "innodb") and w.batches > 0,
               f"{out[:80]} | {detail} | {state(o1)}")
        o1.insert(200)
        o1.update(50)
        o1.delete(20)
        time.sleep(4)  # at least one checkpoint
        o1.insert(100)
        crash()
        ok, detail = verify(o1)
        record("M2. after a kill -9 the index resumes from InnoDB by GTID",
               ok and settled(o1, "innodb"), f"{detail} | {state(o1)}")
        w = Writer(o1)
        w.start()
        time.sleep(2)
        out = migrate(o1, "file")
        time.sleep(2)
        w.stop()
        ok, detail = verify(o1)
        record("M2. innodb -> file under a write load",
               out.startswith("SUCCESS") and ok and settled(o1, "file") and w.batches > 0,
               f"{out[:80]} | {detail} | {state(o1)}")
        o1.insert(200)
        o1.update(50)
        o1.delete(20)
        crash()
        ok, detail = verify(o1)
        record("M2. after a kill -9 the file index resumes from its position",
               ok and settled(o1, "file"), f"{detail} | {state(o1)}")

        # ================= M3: kill -9 between the steps =================
        # to innodb, killed after step 1: the comment still says file
        a = filled("k1", "")
        out = step(a, "migrate", "innodb")
        r = row(a)
        a.insert(100)
        a.update(30)
        mid = (out.startswith("SUCCESS") and storage(a) == "innodb" and r is not None and
               r[0] == "migrating_from_file" and len(files(a)) >= 4)
        crash()
        ok, detail = verify(a)
        r2 = row(a)
        record("M3. to innodb, killed after step 1: loaded from its files, the stored "
               "copy is retired",
               mid and ok and storage(a) == "file" and r2[0] == "dropped" and r2[2] == 0
               and marker(a) == r2[1],
               f"{out[:60]} | {detail} | {state(a)}")
        restart()
        ok, detail = verify(a)
        record("M3. ... and the files load again after another restart", ok, detail)
        out = migrate(a, "innodb")
        ok, detail = verify(a)
        record("M3. ... and the procedure then moves it",
               out.startswith("SUCCESS") and ok and settled(a, "innodb"),
               f"{out[:60]} | {detail} | {state(a)}")

        # to innodb, killed after step 2: the comment says innodb
        b = filled("k2", "")
        out = step(b, "migrate", "innodb")
        b.insert(100)
        b.alter("innodb")
        b.update(30)
        b.delete(10)
        crash()
        done = wait_for(lambda: settled(b, "innodb"))
        ok, detail = verify(b)
        record("M3. to innodb, killed after step 2: loaded from its files and moved",
               out.startswith("SUCCESS") and done and ok,
               f"{out[:60]} | {detail} | {state(b)}")
        out = migrate(b, "innodb")
        record("M3. ... and the procedure has nothing left to do",
               out.startswith("SUCCESS") and settled(b, "innodb"), f"{out[:60]} | {state(b)}")

        # to file, killed after step 1: the comment still says innodb
        c = filled("k3", ",storage=innodb")
        c.insert(100)
        out = step(c, "migrate", "file")
        mid = out.startswith("SUCCESS") and storage(c) == "file" and len(files(c)) >= 4
        c.insert(100)
        c.update(30)
        c.delete(10)
        crash()
        ok, detail = verify(c)
        r = row(c)
        record("M3. to file, killed after step 1: loaded from InnoDB",
               mid and ok and storage(c) == "innodb" and r[0] == "active",
               f"{out[:60]} | {detail} | {state(c)}")
        out = migrate(c, "file")
        ok, detail = verify(c)
        record("M3. ... and the procedure then moves it",
               out.startswith("SUCCESS") and ok and settled(c, "file"),
               f"{out[:60]} | {detail} | {state(c)}")

        # to file, killed after step 2: the comment says file
        d = filled("k4", ",storage=innodb")
        out = step(d, "migrate", "file")
        d.insert(100)
        d.alter("file")
        d.update(30)
        d.delete(10)
        crash()
        done = wait_for(lambda: settled(d, "file"))
        ok, detail = verify(d)
        log = idle.sh(["docker", "logs", srv.name], check=False)
        log = log.stdout + log.stderr
        again = [l for l in log.splitlines() if d.idx in l and "moving it" in l]
        record("M3. to file, killed after step 2: the export is loaded (it is the newer "
               "copy) and the stored one retired, with no second export",
               out.startswith("SUCCESS") and done and ok and marker(d) == row(d)[1] and
               not again and "moved from its files to InnoDB" in log,
               f"{out[:60]} | {detail} | {state(d)} | {again[:1]}")
        d.insert(100)
        crash()
        ok, detail = verify(d)
        record("M3. ... and the exported files resume after another kill -9",
               ok and settled(d, "file"), f"{detail} | {state(d)}")

        # ================= M4: a drop between two steps =================
        for tname, opts, target in (("d1", "", "innodb"), ("d2", ",storage=innodb", "file")):
            t = filled(tname, opts, rows=500)
            out = step(t, "migrate", target)
            both = (row(t) is not None and row(t)[2] > 0) and len(files(t)) >= 4
            dout = call(f"CALL mysql.myvector_index_drop('{t.idx}');")
            r = row(t)
            record(f"M4. a drop after step 1 of a move to {target} leaves nothing",
                   out.startswith("SUCCESS") and both and dout.startswith("SUCCESS") and
                   r[0] == "dropped" and r[2] == 0 and not files(t),
                   f"{out[:40]} | {dout[:40]} | row {r}, files {files(t)}")

        # ================= M5: stale files are refused =================
        s = filled("s1", "", rows=500)
        bash(f"mkdir -p /tmp/keep0 /tmp/keep1 && cp {DATADIR}/{s.idx}.hnsw.index* /tmp/keep0/")
        o_in = migrate(s, "innodb")
        o_out = migrate(s, "file")
        g1 = row(s)[1]
        bash(f"cp {DATADIR}/{s.idx}.hnsw.index* /tmp/keep1/")
        record("M5. a round trip leaves files marked with the row's generation",
               o_in.startswith("SUCCESS") and o_out.startswith("SUCCESS") and
               marker(s) == g1 and settled(s, "file"), state(s))

        def with_stale(src):
            """Put kept files in place of the index's and start mysqld anew."""
            bash(f"rm -f {DATADIR}/{s.idx}.hnsw.index* && cp -p /tmp/{src}/* {DATADIR}/ && "
                 f"chown mysql:mysql {DATADIR}/{s.idx}.hnsw.index*")
            crash()
            out = load(s)
            st = status(s)
            return out, st

        out, st = with_stale("keep0")
        record("M5. files from before the round trip are refused",
               out.startswith("ERROR") and "generation" in out and
               "Current Rows" not in st,
               f"{out[:160]}")
        out = build(s)
        ok, detail = verify(s)
        record("M9. a rebuild as a file index writes the marker",
               out.startswith("SUCCESS") and ok and marker(s) == row(s)[1],
               f"{out[:60]} | {detail} | {state(s)}")
        crash()
        ok, detail = verify(s)
        record("M9. ... and loads after a kill -9", ok and settled(s, "file"),
               f"{detail} | {state(s)}")
        o_in = migrate(s, "innodb")
        o_out = migrate(s, "file")
        g2 = row(s)[1]
        out, st = with_stale("keep1")
        record("M5. files of an earlier export are refused",
               o_in.startswith("SUCCESS") and o_out.startswith("SUCCESS") and g2 > g1 and
               out.startswith("ERROR") and "generation" in out,
               f"generations {g1} -> {g2} | {out[:160]}")

        # ================= M6: only the comment changes =================
        e = filled("c1", "")
        e.insert(100)
        e.alter("innodb")
        e.insert(100)
        e.update(30)
        still = storage(e) == "file"
        restart()
        done = wait_for(lambda: settled(e, "innodb"))
        ok, detail = verify(e)
        record("M6. comment changed to innodb by hand: the index moves at the next load",
               still and done and ok, f"{detail} | {state(e)}")

        set_interval(3600)  # the stored copy stays at its build from here on
        f = filled("c2", ",storage=innodb")
        f.insert(100)
        f.update(30)
        f.delete(10)
        f.alter("file")
        still = storage(f) == "innodb"
        crash()
        done = wait_for(lambda: settled(f, "file"))
        ok, detail = verify(f)
        pos = srv.sql("SHOW BINARY LOG STATUS;" if not args.image.endswith(":8.0")
                      else "SHOW MASTER STATUS;", db=None)[0]
        ck = ckptid(f)
        record("M6. comment changed to file by hand: the server exports its own index "
               "with the changes made after its last checkpoint",
               still and done and ok, f"{detail} | {state(f)}")
        record("M6. the exported index resumes in the current binlog file, not past "
               "the server's position",
               ck is not None and ck[0] == pos[0] and 4 <= ck[1] <= int(pos[1]),
               f"ckptid {ck}, server at {pos[0]}:{pos[1]}")
        f.insert(100)
        crash()
        ok, detail = verify(f)
        record("M6. ... and follows the binlog from there after a kill -9",
               ok and settled(f, "file"), f"{detail} | {state(f)}")

        # ================= M8: refusals =================
        rc, out, err = run(f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{n1.idx}', 'tape');")
        record("M8. an unknown target is refused",
               rc != 0 and "innodb" in err and "file" in err, err[:150])
        srv.sql(f"CREATE TABLE kn (id INT PRIMARY KEY, v VARBINARY({DIM * 4 + 64}) "
                f"COMMENT 'MYVECTOR COLUMN type=KNN,dim={DIM},size=1000,idcol=id');")
        out = call("CALL mysql.MYVECTOR_INDEX_MIGRATE('vtest.kn.v', 'innodb');")
        record("M8. a KNN index is refused",
               out.startswith("ERROR") and "KNN" in out and
               "storage=innodb" not in srv.sql(
                   "SELECT column_comment FROM information_schema.columns WHERE "
                   "table_name = 'kn' AND column_name = 'v';", db=None)[0][0],
               out[:160])
        s0 = state(n1)
        srv.sql("SET GLOBAL read_only = ON;", db=None)
        out = migrate(n1, "innodb")
        srv.sql("SET GLOBAL read_only = OFF;", db=None)
        record("M8. a read-only server refuses a move to innodb and changes nothing",
               out.startswith("ERROR") and "read_only" in out and state(n1) == s0,
               f"{out[:160]} | {state(n1)}")

        g = Table(srv, "g1", "", coldef=f"VARBINARY({DIM * 4 + 64}) DEFAULT (x'00')")
        g.srv.sql(f"INSERT INTO g1 VALUES " + ", ".join(
            f"({i}, myvector_construct('{online.vec_text(i, 0)}'))" for i in range(1, 301)))
        build(g)
        rc, out, err = run(f"CALL mysql.MYVECTOR_INDEX_MIGRATE('{g.idx}', 'innodb');")
        refused = rc != 0 and "ALTER TABLE" in err and storage(g) == "file" and row(g) is None
        g.srv.sql(f"ALTER TABLE g1 MODIFY COLUMN v VARBINARY({DIM * 4 + 64}) DEFAULT (x'00') "
                  f"COMMENT '{g.base},storage=innodb';")
        out = migrate(g, "innodb")
        default = srv.sql("SELECT column_default FROM information_schema.columns WHERE "
                          "table_name = 'g1' AND column_name = 'v';", db=None)[0][0]
        record("M8. a column with a default is refused untouched; after a hand-made "
               "ALTER the procedure completes the move",
               refused and out.startswith("SUCCESS") and wait_for(
                   lambda: settled(g, "innodb")) and default not in ("NULL", None),
               f"{err[:120]} | {out[:60]} | {state(g)} | default {default}")

        h = Table(srv, "h1", "", online_updates=False,
                  coldef=f"VARBINARY({DIM * 4 + 64}) NOT NULL INVISIBLE")
        h.srv.sql("INSERT INTO h1 (id, v) VALUES " + ", ".join(
            f"({i}, myvector_construct('{online.vec_text(i, 0)}'))" for i in range(1, 301)))
        build(h)
        out = migrate(h, "innodb")
        col = srv.sql("SELECT is_nullable, extra FROM information_schema.columns WHERE "
                      "table_name = 'h1' AND column_name = 'v';", db=None)[0]
        record("M8. an invisible NOT NULL column keeps both attributes",
               out.startswith("SUCCESS") and col[0] == "NO" and "INVISIBLE" in col[1] and
               settled(h, "innodb"),
               f"{out[:60]} | nullable {col[0]}, extra {col[1]} | {state(h)}")

        # ================= M10: moves and loads at run time =================
        a = filled("r1", "", online_updates=False)
        before = probes(a)
        a.alter("innodb")
        out = load(a)
        record("M10. not online, comment changed by hand, then MYVECTOR_INDEX_LOAD: the "
               "index in memory is moved",
               out.startswith("SUCCESS") and settled(a, "innodb") and probes(a) == before,
               f"{out[:80]} | {state(a)}")

        b = filled("r2", "")
        w = Writer(b)
        w.start()
        time.sleep(1)
        b.alter("innodb")
        out = load(b)
        done = wait_for(lambda: settled(b, "innodb"))
        time.sleep(1)
        w.stop()
        ok, detail = verify(b)
        record("M10. online, the same under a write load: moved at the listener's next "
               "safe point, nothing lost or applied twice",
               out.startswith("SUCCESS") and done and ok and w.batches > 0,
               f"{out[:80]} | {w.batches} batches | {detail} | {state(b)}")
        b.alter("file")
        out = load(b)
        done = wait_for(lambda: settled(b, "file"))
        b.insert(100)
        b.delete(10)
        ok, detail = verify(b)
        record("M10. ... and back to its files the same way",
               out.startswith("SUCCESS") and done and ok, f"{out[:80]} | {detail} | {state(b)}")

        c = filled("r3", "")
        c.insert(100)
        lo = load(c)  # from the files, while the listener is past their checkpoint
        out = migrate(c, "innodb")
        refused = (out.startswith("ERROR") and "restart" in out and storage(c) == "file"
                   and row(c) is None and "storage=innodb" not in comment(c))
        restart()
        out2 = migrate(c, "innodb")
        c.insert(100)
        ok, detail = verify(c)
        record("M10. an online index reloaded from its files at run time is not moved "
               "(changes may be missing); after a restart it is",
               lo.startswith("SUCCESS") and refused and out2.startswith("SUCCESS") and ok and
               settled(c, "innodb"),
               f"{lo[:40]} | {out[:200]} | {out2[:60]} | {detail} | {state(c)}")

        # a comment with a quote and a backslash survives the ALTER
        q = Table(srv, "q1", "", online_updates=False)
        q.srv.sql(f"ALTER TABLE q1 MODIFY COLUMN v {q.coltype} NULL COMMENT "
                  f"'MYVECTOR COLUMN it''s a\\\\b storage=innodb|{q.base[len('MYVECTOR COLUMN '):]}';")
        q.srv.sql("INSERT INTO q1 VALUES " + ", ".join(
            f"({i}, myvector_construct('{online.vec_text(i, 0)}'))" for i in range(1, 301)))
        c0 = comment(q)
        bo = build(q)
        out = migrate(q, "innodb")
        c1 = comment(q)
        record("M10. a comment with a quote, a backslash and storage= in its free text "
               "is restated as it was, with the option added",
               bo.startswith("SUCCESS") and out.startswith("SUCCESS") and
               "it's a" in c0 and "\\" in c0 and c1 == c0 + ",storage=innodb" and
               c0.count("storage=") == 1 and
               settled(q, "innodb"),
               f"{bo[:40]} | {out[:80]} | {c0!r} -> {c1!r}")

        # step 3 called alone on an index this server never loaded
        u = filled("u1", ",storage=innodb", online_updates=False)
        u.alter("file")
        crash()  # not online: nothing loads it at startup
        r0 = row(u)
        out = step(u, "migrate_finish", "file")
        r1 = row(u)
        o2 = migrate(u, "file")
        ok, detail = verify(u)
        record("M10. step 3 alone on an index that is not loaded removes nothing; the "
               "procedure then moves it",
               out.startswith("ERROR") and "not loaded" in out and r0 == r1 and
               r0[0] == "active" and r0[2] > 0 and o2.startswith("SUCCESS") and ok and
               settled(u, "file"),
               f"{out[:120]} | {r0} -> {r1} | {o2[:60]} | {detail} | {state(u)}")

        # ================= soak (--soak) =================
        if args.soak:
            set_interval(2)
            z = filled("z1", "")
            target, rounds, kills, failures = "innodb", 0, 0, []
            end = time.time() + args.soak
            while time.time() < end:
                w = Writer(z)
                w.start()
                killer = None
                if random.random() < 0.6:
                    killer = threading.Timer(
                        random.uniform(0, 6),
                        lambda: idle.sh(["docker", "kill", "-s", "KILL", srv.name],
                                        check=False))
                    killer.start()
                migrate(z, target)
                time.sleep(random.uniform(0, 2))
                if killer:
                    killer.join()
                w.stop()
                if killer:
                    idle.sh(["docker", "start", srv.name])
                    srv.wait_ready()
                    kills += 1
                # Whatever the kill interrupted, calling it again completes it.
                moved = wait_for(lambda: migrate(z, target).startswith("SUCCESS"), 90)
                ok, detail = verify(z)
                if not (moved and ok and wait_for(lambda: settled(z, target))):
                    failures.append(f"round {rounds} to {target}: {detail} | {state(z)}")
                rounds += 1
                target = "file" if target == "innodb" else "innodb"
            record(f"soak: {rounds} moves under a write load, {kills} with a kill -9",
                   not failures and rounds > 0, str(failures[:2]))

        log = srv.log()
        bad = [l for l in log.splitlines()
               if "Assertion" in l or "signal 11" in l or "signal 6" in l]
        record("no crash of mysqld that the test did not cause", not bad, str(bad[:2]))
    except Exception as ex:  # a broken harness is a failure, with its reason
        record("test ran to the end", False, repr(ex)[:400])
    finally:
        if args.keep:
            print(f"container kept: {name}")
        else:
            srv.remove()

    passed = sum(results)
    print(f"\n{'ALL PASSED' if passed == len(results) else 'FAILED'} "
          f"({passed}/{len(results)})")
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
