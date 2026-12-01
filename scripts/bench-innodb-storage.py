#!/usr/bin/env python3
"""RFC-005 Phase 3: measure storage=innodb against storage=file.

One fresh MySQL server (Docker) per storage backend, the same data and the
same steps on both, results as JSON. The table has an online index
(online=Y), so builds, loads, checkpoints and restarts are all measured on the
kind of index that needs them.

Measurements (--measure, default all):
  build     build and save: time, stored bytes, InnoDB redo and data written
  load      MYVECTOR_INDEX_LOAD of the stored index (buffer pool warm), and
            whether searches return the same rows before and after
  search    queries per second with 1 and 8 sessions; recall@10 against exact
            neighbors (from the dataset, or a brute-force scan)
  ckpt      cost of a checkpoint after N inserts and after N vector updates
  stall     time from an insert's commit to the row being searchable (sampled
            about twenty times a second), under a steady insert load with a
            short checkpoint interval
  restart   time from server start to an index that is loaded and caught up,
            after a clean restart and after kill -9 with changes not yet
            checkpointed

Tiers (--tier): smoke 5k x 32, t1 100k x 128, t3 1M x 768 (synthetic), and
t2 = an ann-benchmarks HDF5 file (--hdf5), e.g. fashion-mnist-784-euclidean;
its distance (euclidean or angular) sets the index's metric.

The inserts and updates of the ckpt step are uniform random vectors by default.
--changes heldout builds the index on a random 1 - --holdout share of an HDF5
dataset and draws them from the rest (updates give existing rows held-out
vectors), which is what an application adding its own kind of data does.

Usage:
  python3 scripts/bench-innodb-storage.py --tier t1 \\
      --component-dir dist/component-8.4 --image mysql:8.4 \\
      --workdir /data/bench-p3 --output results/rfc005-phase3/t1-8.4.json

Needs numpy (and h5py for --hdf5). The work directory holds the data files the
server loads; it must be readable by the container.
"""

import argparse
import importlib.util
import json
import os
import random
import re
import struct
import subprocess
import sys
import threading
import time
import zlib

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "online_idle", os.path.join(HERE, "test-online-updates-idle.py"))
idle = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(idle)

TIERS = {
    "smoke": dict(rows=5000, dim=32, inserts=[500], updates=[200], behind=1000,
                  stall_rate=500),
    "t1": dict(rows=100000, dim=128, inserts=[1000, 10000, 100000],
               updates=[1000, 10000], behind=100000, stall_rate=500),
    "t2": dict(rows=None, dim=None, inserts=[1000, 10000], updates=[1000, 10000],
               behind=10000, stall_rate=100),
    "t3": dict(rows=1000000, dim=768, inserts=[1000, 10000, 100000],
               updates=[1000, 10000], behind=100000, stall_rate=200),
}
PROFILES = {
    "default": [],
    "sized": ["--innodb-buffer-pool-size=16G", "--innodb-redo-log-capacity=8G"],
}
CONFIGS = ("/var/lib/mysql/myvector.cnf", "/myvector.cnf")
FILES = "/var/lib/mysql-files"  # the image's secure_file_priv


def log(msg):
    print(f"[{time.strftime('%H:%M:%S')}] {msg}", flush=True)


class Client:
    """A mysql client that stays connected, for timings finer than the cost
    of starting one."""

    def __init__(self, container):
        self.p = subprocess.Popen(
            ["docker", "exec", "-i", container, "mysql", "-uroot", f"-p{idle.PW}",
             "-N", "-B", "-n", "vtest"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            text=True, bufsize=1)

    def query(self, sql):
        self.p.stdin.write(sql.rstrip(";") + ";\nSELECT '__end__';\n")
        self.p.stdin.flush()
        out = []
        for line in self.p.stdout:
            line = line.rstrip("\n")
            if line == "__end__":
                break
            out.append(line)
        return out

    def close(self):
        try:
            self.p.stdin.close()
            self.p.wait(timeout=10)
        except Exception:
            self.p.kill()


class Bench:
    def __init__(self, args, storage, tier):
        self.args, self.storage, self.tier = args, storage, tier
        self.name = f"myv-p3-{storage}-{os.getpid()}"
        self.dir = os.path.join(args.workdir, self.name)
        os.makedirs(self.dir, exist_ok=True)
        os.chmod(self.dir, 0o777)
        self.srv = None
        self.next_id = 0
        self.rows = 0
        self.res = {"storage": storage}
        self.trailer = None  # per-row trailer of the stored vector format
        self.rng = np.random.default_rng(42)
        self.dist = "L2"
        self.pool = None  # held-out vectors for the changes (--changes heldout)
        self.pool_at = 0

    # ---- server ---------------------------------------------------------
    def start(self):
        idle.sh(["docker", "run", "-d", "--name", self.name,
                 "-e", f"MYSQL_ROOT_PASSWORD={idle.PW}", "-e", "MYSQL_ROOT_HOST=%",
                 "-v", f"{self.dir}:{FILES}", self.args.image,
                 "--gtid-mode=ON", "--enforce-gtid-consistency=ON"]
                + PROFILES[self.args.profile])
        self.srv = object.__new__(idle.Server)
        self.srv.name = self.name
        self.srv.wait_ready()
        idle.install_component(self.srv, self.args.component_dir)
        self.srv.sql("CREATE DATABASE vtest;", db=None)
        self.configure(self.args.interval)
        version = self.srv.sql("SELECT VERSION();", db=None)[0][0]
        self.res["server"] = {"version": version, "image": self.args.image,
                              "profile": self.args.profile,
                              "args": PROFILES[self.args.profile]}
        # Before MySQL 9 a stored vector carries 4 bytes of metadata and a CRC.
        self.legacy = int(version.split(".")[0]) < 9

    def configure(self, interval, restart=True):
        lines = [f"myvector_checkpoint_interval={interval}"]
        if self.args.vec_chunk:
            lines.append(f"myvector_index_vec_chunk_bytes={self.args.vec_chunk}")
        if self.args.lnk_chunk:
            lines.append(f"myvector_index_lnk_chunk_bytes={self.args.lnk_chunk}")
        if self.args.ckpt_buffer is not None:
            lines.append(f"myvector_checkpoint_buffer_bytes={self.args.ckpt_buffer}")
        text = "\\n".join(lines) + "\\n"
        for path in CONFIGS:
            idle.sh(["docker", "exec", self.name, "bash", "-c",
                     f"sed -i '/checkpoint_interval/d;/_chunk_bytes/d;"
                     f"/checkpoint_buffer_bytes/d' {path} && "
                     f"printf '{text}' >> {path}"])
        if restart:
            self.restart()

    def restart(self):
        # A long stop timeout: docker's default 10 s kills a mysqld that is
        # still shutting down, which would make this a crash, not a restart.
        idle.sh(["docker", "restart", "-t", "900", self.name], timeout=1800)
        self.srv.wait_ready()

    def sql(self, q, db="vtest", timeout=7200):
        args = ["docker", "exec", "-i", self.name, "mysql", "-uroot", f"-p{idle.PW}",
                "-N", "-B"]
        if db:
            args.append(db)
        r = idle.sh(args, inp=q, timeout=timeout)
        return [ln.split("\t") for ln in r.stdout.splitlines() if ln]

    def status(self, name):
        return int(self.sql(f"SHOW GLOBAL STATUS LIKE '{name}';", db=None)[0][1])

    def counters(self):
        return {"redo": self.status("Innodb_os_log_written"),
                "data": self.status("Innodb_data_written")}

    def server_log(self):
        return self.srv.log()

    # ---- data -----------------------------------------------------------
    def encode(self, vecs):
        """Hex of the stored value of each vector."""
        out = []
        for v in vecs:
            b = v.astype("<f4").tobytes()
            if self.legacy:
                b += struct.pack("<I", 0x0101)
                b += struct.pack("<I", zlib.crc32(b) & 0xFFFFFFFF)
            out.append(b.hex())
        return out

    def load_rows(self, vecs, table="t"):
        """Append rows through LOAD DATA; returns their ids."""
        ids = list(range(self.next_id + 1, self.next_id + 1 + len(vecs)))
        self.next_id += len(vecs)
        step = 20000
        for a in range(0, len(vecs), step):
            fn = f"load-{ids[a]}.tsv"
            with open(os.path.join(self.dir, fn), "w") as f:
                for i, h in zip(ids[a:a + step], self.encode(vecs[a:a + step])):
                    f.write(f"{i}\t{h}\n")
            os.chmod(os.path.join(self.dir, fn), 0o644)
            self.sql(f"LOAD DATA INFILE '{FILES}/{fn}' INTO TABLE {table} (id, @h) "
                     "SET v = UNHEX(@h);")
            os.remove(os.path.join(self.dir, fn))
        self.rows += len(vecs)
        return ids

    def vectors(self, n):
        return self.rng.uniform(-1, 1, size=(n, self.dim)).astype("float32")

    def change_vectors(self, n):
        """Vectors for n inserts or updates: held-out rows of the dataset, each
        used once, or uniform random ones."""
        if self.pool is None:
            return self.vectors(n)
        if self.pool_at + n > len(self.pool):
            raise RuntimeError("the held-out vectors are used up")
        self.pool_at += n
        return self.pool[self.pool_at - n:self.pool_at]

    def exact_neighbors(self, base, queries, k):
        """Row indexes (0-based, in load order) of each query's k nearest rows
        of base, by a brute-force scan."""
        cosine = self.dist == "Cosine"

        def unit(a):
            return a / np.maximum(np.linalg.norm(a, axis=1, keepdims=True), 1e-30)
        q = unit(queries) if cosine else queries
        qq = (q * q).sum(axis=1)[:, None]
        best_d = np.full((len(q), k), np.inf)
        best_i = np.zeros((len(q), k), dtype=np.int64)
        for a in range(0, len(base), 100000):
            b = base[a:a + 100000]
            if cosine:
                d = 1.0 - q @ unit(b).T
            else:
                d = qq - 2.0 * (q @ b.T) + (b * b).sum(axis=1)[None, :]
            d_all = np.concatenate([best_d, d], axis=1)
            i_all = np.concatenate(
                [best_i, np.broadcast_to(np.arange(a, a + len(b)), d.shape)], axis=1)
            top = np.argpartition(d_all, k, axis=1)[:, :k]
            best_d = np.take_along_axis(d_all, top, axis=1)
            best_i = np.take_along_axis(i_all, top, axis=1)
        return best_i

    def create(self):
        t = self.tier
        if self.args.hdf5:
            import h5py
            with h5py.File(self.args.hdf5, "r") as f:
                self.train = np.array(f["train"], dtype="float32")
                self.test = np.array(f["test"], dtype="float32")[:200]
                self.truth = np.array(f["neighbors"])[:200, :10]
                distance = f.attrs.get("distance", "euclidean")
            if isinstance(distance, bytes):
                distance = distance.decode()
            if distance not in ("euclidean", "angular"):
                raise RuntimeError(f"unsupported dataset distance: {distance}")
            self.dist = "Cosine" if distance == "angular" else "L2"
            self.dim = self.train.shape[1]
            if self.dist == "Cosine":
                # A zero vector has no direction: it cannot be a row of a
                # cosine index. nytimes-256-angular has 239 of them.
                keep = np.linalg.norm(self.train, axis=1) > 0
                if not keep.all():
                    self.res["zero_vectors_dropped"] = int((~keep).sum())
                    self.train = self.train[keep]
                    self.truth = self.exact_neighbors(self.train, self.test, 10)
            base = self.train
            if self.args.changes == "heldout":
                # Build on one part of the dataset and keep the rest for the
                # inserts and updates: changes drawn from the data's own
                # distribution. The split is random (some files are ordered).
                perm = np.random.default_rng(7).permutation(len(self.train))
                hold = int(len(self.train) * self.args.holdout)
                # Only the ckpt step uses the held-out vectors.
                need = (sum(t["inserts"]) + sum(t["updates"])
                        if "ckpt" in self.args.measure.split(",") else 0)
                if hold < need:
                    raise RuntimeError(f"--holdout keeps {hold} vectors, the changes "
                                       f"need {need}")
                self.pool = self.train[perm[:hold]]
                base = self.train[perm[hold:]]
                self.truth = self.exact_neighbors(base, self.test, 10)
                self.res["heldout"] = hold
        else:
            self.dim = t["dim"]
            base = None
        rows = len(base) if base is not None else t["rows"]
        extra = sum(t["inserts"]) + t["behind"] + 200000
        opts = (f"type=hnsw,dim={self.dim},size={rows + extra},idcol=id,dist={self.dist},"
                f"M=16,ef=100,threads={self.args.threads},online=Y")
        if self.storage == "innodb":
            opts += ",storage=innodb"
        self.sql(f"CREATE TABLE t (id INT PRIMARY KEY, v VARBINARY({self.dim * 4 + 64}) "
                 f"NULL COMMENT 'MYVECTOR COLUMN {opts}');")
        self.res["index"] = {"rows": rows, "dim": self.dim, "options": opts}
        # The stored format computed here must be what myvector_construct makes.
        probe = self.vectors(1)
        text = "[" + ",".join(f"{x:.6f}" for x in probe[0]) + "]"
        got = self.sql(f"SELECT HEX(myvector_construct('{text}'));")[0][0].lower()
        want = self.encode(np.array([[float(f"{x:.6f}") for x in probe[0]]],
                                    dtype="float32"))[0]
        if got != want:
            raise RuntimeError("stored vector format differs from myvector_construct()")
        log(f"{self.storage}: loading {rows} x {self.dim}")
        t0 = time.time()
        if base is not None:
            self.load_rows(base)
            self.queries = self.test
        else:
            for a in range(0, rows, 100000):
                self.load_rows(self.vectors(min(100000, rows - a)))
            self.queries = self.vectors(200)
            self.truth = None
        self.res["data_load_s"] = round(time.time() - t0, 1)

    # ---- helpers --------------------------------------------------------
    def index_rows(self):
        out = self.sql("CALL mysql.myvector_index_status('vtest.t.v');")
        m = re.search(r"Current Rows : (\d+)", out[0][0].replace("\\n", "\n")) if out else None
        return int(m.group(1)) if m else -1

    def wait_applied(self, timeout=7200):
        """Until the index holds every row of the table; seconds waited."""
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self.index_rows() == self.rows:
                return time.time() - t0
            time.sleep(0.5)
        raise RuntimeError(f"index has {self.index_rows()} rows, table {self.rows}")

    def ckpt_lines(self):
        """(seq, ms, vector chunks, link chunks, upper rows, bytes, then what
        changed: vector nodes, link nodes, and the link groups those fall in
        at group sizes 1, 16, 64, 256, 2048) of every InnoDB checkpoint logged
        so far, and last how long online updates were paused. The changed part
        is 0 from a build that does not log it."""
        pat = re.compile(r"checkpoint (\d+) written to InnoDB in (\d+) ms"
                         r"(?: \(online updates paused (\d+) ms\))?: (\d+) vector "
                         r"chunks, (\d+) link chunks, (\d+) upper rows, (\d+) bytes"
                         r"(?:\. Changed: (\d+) vector nodes, (\d+) link nodes in "
                         r"(\d+)/(\d+)/(\d+)/(\d+)/(\d+) groups)?")
        out = []
        for m in pat.finditer(self.server_log()):
            g = list(m.groups())
            paused = g.pop(2)  # a build without the field paused for all of it
            row = [int(x or 0) for x in g]
            out.append(tuple(row + [int(paused) if paused is not None else row[1]]))
        return out

    def settled(self):
        """True when the stored index includes everything the server executed."""
        r = self.sql("SELECT GTID_SUBSET(@@GLOBAL.gtid_executed, ckpt_gtids) FROM "
                     "myvector.index_meta WHERE index_name = 'vtest.t.v' AND "
                     "state = 'active';", db=None)
        return bool(r) and r[0][0] == "1"

    def wait_settled(self, timeout=7200):
        t0 = time.time()
        while time.time() - t0 < timeout:
            if self.settled():
                return time.time() - t0
            time.sleep(1)
        raise RuntimeError("the stored index did not catch up")

    CKPT_STATUS = re.compile(r"ts=(\d+):(\d+),ckptid=[^,]*,status=(\d+)\|")

    def file_status_lines(self):
        return len(self.CKPT_STATUS.findall(self.server_log()))

    def file_checkpoint(self, seen=None):
        """Trigger the file backend's checkpoint (a binlog rotation) and wait
        for it. Returns (checkpoints, total ms) of every checkpoint since
        `seen` (a file_status_lines() value; default: now), from the log's own
        timestamps: the listener also checkpoints when it reconnects, so part
        of a change may already have been written before the rotation, and a
        rotation itself makes two (the second, at the new file's start, has
        nothing left to write)."""
        pat = self.CKPT_STATUS
        if seen is None:
            seen = self.file_status_lines()
        self.sql("FLUSH BINARY LOGS;", db=None)
        t0, last, quiet = time.time(), -1, 0
        while time.time() - t0 < 3600:
            ts = pat.findall(self.server_log())[seen:]
            done = sum(1 for x in ts if x[2] == "11000")
            if done and len(ts) == last:
                quiet += 1
                if quiet >= 4:  # nothing new for two seconds
                    total, begin, count = 0.0, None, 0
                    for sec, usec, st in ts:
                        t = int(sec) * 1e6 + int(usec)
                        if st == "10001":
                            begin = t
                        elif st == "11000" and begin is not None:
                            total += t - begin
                            count += 1
                            begin = None
                    return count, round(total / 1000, 1)
            else:
                quiet = 0
            last = len(ts)
            time.sleep(0.5)
        raise RuntimeError("no file checkpoint")

    def proc_write_bytes(self):
        r = idle.sh(["docker", "exec", "-u", "mysql", self.name, "cat", "/proc/1/io"])
        return int(re.search(r"^write_bytes: (\d+)", r.stdout, re.M).group(1))

    def stored_bytes(self):
        if self.storage == "innodb":
            r = idle.sh(["docker", "exec", self.name, "bash", "-c",
                         "du -sb /var/lib/mysql/myvector | cut -f1"])
        else:
            r = idle.sh(["docker", "exec", self.name, "bash", "-c",
                         "cat /var/lib/mysql/vtest.t.v.hnsw.index* | wc -c"])
        return int(r.stdout.split()[0])

    def qtext(self, v):
        return "myvector_construct('[" + ",".join(f"{x:.6f}" for x in v) + "]')"

    def search_all(self, nn=10, ef=None):
        opts = f"nn={nn}" + (f",ef_search={ef}" if ef else "")
        q = "".join(f"SELECT myvector_ann_set('vtest.t.v','id',{self.qtext(v)},'{opts}');"
                    for v in self.queries)
        return [r[0] for r in self.sql(q)]

    # ---- measurements ---------------------------------------------------
    def m_build(self):
        c0 = self.counters()
        t0 = time.time()
        out = self.sql("CALL mysql.myvector_index_build('vtest.t.v','id');")[0][0]
        dt = time.time() - t0
        if not out.startswith("SUCCESS"):
            raise RuntimeError(f"build failed: {out}")
        c1 = self.counters()
        r = {"build_s": round(dt, 1), "stored_bytes": self.stored_bytes(),
             "redo_bytes": c1["redo"] - c0["redo"], "data_bytes": c1["data"] - c0["data"]}
        m = re.findall(r"saved to InnoDB as generation \d+ in (\d+) ms: (\d+) vector "
                       r"chunks, (\d+) link chunks, (\d+) upper rows, (\d+) bytes",
                       self.server_log())
        if m:
            ms, vc, lc, ur, by = (int(x) for x in m[-1])
            r.update(save_ms=ms, vector_chunks=vc, link_chunks=lc, upper_rows=ur,
                     save_bytes=by)
        self.res["build"] = r
        log(f"{self.storage}: build {r}")

    def m_load(self):
        if self.storage == "innodb":
            self.wait_settled()
        before = self.search_all()
        times = []
        for _ in range(3):
            t0 = time.time()
            out = self.sql("CALL mysql.myvector_index_load('vtest.t.v');")
            times.append(time.time() - t0)
            if not out or out[0][0] != "SUCCESS":
                raise RuntimeError(f"load failed: {out}")
        after = self.search_all()
        self.res["load"] = {"load_s": [round(x, 2) for x in times],
                            "same_results": before == after}
        log(f"{self.storage}: load {self.res['load']}")

    def m_search(self):
        n = len(self.queries)
        q = "".join(f"SELECT myvector_ann_set('vtest.t.v','id',{self.qtext(v)},'nn=10');"
                    for v in self.queries) * max(1, 2000 // n)
        count = n * max(1, 2000 // n)
        idle.sh(["docker", "exec", "-i", self.name, "bash", "-c", "cat > /tmp/q.sql"], inp=q)
        r = {}
        for sessions in (1, 8):
            best = 0
            for _ in range(3):
                # Every session must run all its queries: a failed one would
                # otherwise be counted as fast.
                script = (f'M="mysql -uroot -p{idle.PW} -N -B vtest"; s=$(date +%s.%N); '
                          f'pids=""; for w in $(seq 1 {sessions}); do '
                          '( $M < /tmp/q.sql 2>/dev/null | wc -l > /tmp/q.$w.n ) & '
                          'pids="$pids $!"; done; bad=0; for p in $pids; do wait $p || bad=1; '
                          f'done; e=$(date +%s.%N); for w in $(seq 1 {sessions}); do '
                          f'[ "$(cat /tmp/q.$w.n)" = "{count}" ] || bad=1; done; echo "$s $e $bad"')
                o = idle.sh(["docker", "exec", self.name, "bash", "-c", script]).stdout.split()
                if o[2] != "0":
                    raise RuntimeError("a search session failed or returned too few rows")
                best = max(best, sessions * count / (float(o[1]) - float(o[0])))
            r[f"qps_{sessions}"] = round(best)
        got = [set(int(x) for x in re.findall(r"\d+", s)) for s in self.search_all()]
        if self.truth is not None:
            want = [set(int(i) + 1 for i in row) for row in self.truth]
        else:
            want = []
            for v in self.queries[:20]:
                rows = self.sql("SELECT id FROM t ORDER BY myvector_distance(v, "
                                f"{self.qtext(v)}, '{self.dist}') LIMIT 10;")
                want.append(set(int(x[0]) for x in rows))
        hits = sum(len(g & w) for g, w in zip(got, want))
        r["recall_at_10"] = round(hits / (10 * len(want)), 4)
        r["recall_queries"] = len(want)
        self.res["search"] = r
        log(f"{self.storage}: search {r}")

    def one_checkpoint(self, what, n, change):
        """Apply `change`, then measure the checkpoint that stores it."""
        if self.storage == "innodb":
            self.wait_settled()
        seen = len(self.ckpt_lines())
        file_seen = self.file_status_lines() if self.storage == "file" else 0
        c0 = self.counters()
        w_start = self.proc_write_bytes()
        t0 = time.time()
        change()
        apply_s = time.time() - t0 + self.wait_applied()
        r = {"change": what, "n": n, "apply_s": round(apply_s, 1)}
        if self.storage == "innodb":
            self.wait_settled()
            lines = self.ckpt_lines()[seen:]
            for _ in range(20):  # the log can trail the table by a moment
                time.sleep(0.5)
                again = self.ckpt_lines()[seen:]
                if lines and len(again) == len(lines):
                    break
                lines = again
            r.update(checkpoints=len(lines), ckpt_ms=sum(x[1] for x in lines),
                     vector_chunks=sum(x[2] for x in lines),
                     link_chunks=sum(x[3] for x in lines),
                     upper_rows=sum(x[4] for x in lines),
                     ckpt_bytes=sum(x[5] for x in lines),
                     vector_nodes=sum(x[6] for x in lines),
                     link_nodes=sum(x[7] for x in lines),
                     link_groups={str(g): sum(x[8 + i] for x in lines)
                                  for i, g in enumerate((1, 16, 64, 256, 2048))},
                     paused_ms=sum(x[13] for x in lines))
        else:
            r["checkpoints"], r["ckpt_ms"] = self.file_checkpoint(file_seen)
        c1 = self.counters()
        r["redo_bytes"] = c1["redo"] - c0["redo"]
        # Everything mysqld wrote for the change and its checkpoint together:
        # the one figure measured the same way for both backends.
        time.sleep(2)
        r["write_bytes_total"] = self.proc_write_bytes() - w_start
        log(f"{self.storage}: checkpoint {r}")
        return r

    def m_ckpt(self):
        out = []
        for n in self.tier["inserts"]:
            out.append(self.one_checkpoint(
                "insert", n, lambda n=n: self.load_rows(self.change_vectors(n))))
        for n in self.tier["updates"]:
            ids = self.rng.choice(np.arange(1, self.next_id + 1), size=n, replace=False)
            vecs = self.encode(self.change_vectors(n))

            def change(ids=ids, vecs=vecs):
                q = "".join(f"UPDATE t SET v = UNHEX('{h}') WHERE id = {i};"
                            for i, h in zip(ids, vecs))
                idle.sh(["docker", "exec", "-i", self.name, "mysql", "-uroot",
                         f"-p{idle.PW}", "vtest"], inp=q, timeout=7200)
                time.sleep(2)  # the row count does not change: let them apply
            out.append(self.one_checkpoint("update", n, change))
        self.res["checkpoint"] = out

    def m_stall(self):
        """Insert at a steady rate; about twenty times a second, time a marker
        row from its commit to its first appearance among the ten nearest
        results of a search with its own vector."""
        if self.storage == "innodb":
            self.configure(self.args.stall_interval)
            self.wait_up()  # the restart reloads the index: measure after that
            self.wait_settled()
        stop = threading.Event()
        rate = self.args.stall_rate or self.tier["stall_rate"]
        t_end = time.time() + self.args.stall_seconds

        def writer():
            c = Client(self.name)
            # Until the measurement's time is up, not until the last probe
            # returns: a probe that waits must not let the load pile up.
            while not stop.is_set() and time.time() < t_end:
                t0 = time.time()
                vecs = self.encode(self.vectors(rate // 10))
                base = self.next_id + 1
                self.next_id += len(vecs)
                self.rows += len(vecs)
                c.query("INSERT INTO t VALUES " + ", ".join(
                    f"({base + k}, UNHEX('{h}'))" for k, h in enumerate(vecs)))
                time.sleep(max(0, 0.1 - (time.time() - t0)))
            c.close()

        th = threading.Thread(target=writer, daemon=True)
        seen = len(self.ckpt_lines())
        th.start()
        probe = Client(self.name)
        lags, misses = [], []
        mrng = np.random.default_rng(7)
        marker = 2000000000
        while time.time() < t_end:
            t_loop = time.time()
            marker += 1
            # Far from the data and from each other, in no particular shape
            # (markers on a line get pruned out of each other's neighbor
            # lists, and a search then misses them although they are indexed).
            v = (mrng.standard_normal(self.dim) * 30.0).astype("float32")
            h = self.encode([v])[0]
            probe.query(f"INSERT INTO t VALUES ({marker}, UNHEX('{h}'))")
            t0 = time.time()
            q = f"SELECT myvector_ann_set('vtest.t.v','id',UNHEX('{h}'),'nn=10')"
            got = None
            while time.time() - t0 < self.args.stall_timeout:
                got = probe.query(q)
                if got and str(marker) in re.findall(r"\d+", got[0]):
                    break
                time.sleep(0.002)
            else:
                log(f"{self.storage}: marker {marker} not found after "
                    f"{self.args.stall_timeout}s; the search returns {got}; "
                    f"index rows {self.index_rows()}, expected {self.rows}")
                misses.append(marker)
            lags.append(time.time() - t0)
            self.rows += 1
            time.sleep(max(0, 0.05 - (time.time() - t_loop)))
        stop.set()
        th.join(timeout=60)
        probe.close()
        lags.sort()
        r = {"rate_rows_s": rate, "seconds": self.args.stall_seconds,
             "samples": len(lags), "not_found": len(misses),
             "lag_ms_p50": round(lags[len(lags) // 2] * 1000, 1),
             "lag_ms_p99": round(lags[min(len(lags) - 1, int(len(lags) * 0.99))] * 1000, 1),
             "lag_ms_max": round(lags[-1] * 1000, 1)}
        self.wait_applied()
        if self.storage == "innodb":
            self.wait_settled()
            lines = self.ckpt_lines()[seen:]
            r.update(interval_s=self.args.stall_interval, checkpoints=len(lines),
                     ckpt_ms_max=max([x[1] for x in lines] or [0]),
                     ckpt_ms_total=sum(x[1] for x in lines))
            self.configure(self.args.interval)
        self.res["stall"] = r
        log(f"{self.storage}: stall {r}")

    def wait_up(self):
        """Seconds from now until the index is loaded and holds every row."""
        t0 = time.time()
        while time.time() - t0 < 7200:
            r = idle.sh(["docker", "exec", self.name, "mysqladmin", "ping", "-uroot",
                         f"-p{idle.PW}", "--silent"], check=False)
            if r.returncode == 0:
                try:
                    if self.index_rows() == self.rows:
                        return time.time() - t0
                except Exception:
                    pass
            time.sleep(0.5)
        raise RuntimeError("index not caught up after restart")

    def m_restart(self):
        r = {}
        if self.storage == "innodb":
            self.wait_settled()
        else:
            self.file_checkpoint()
        idle.sh(["docker", "stop", "-t", "600", self.name], timeout=900)
        idle.sh(["docker", "start", self.name])
        r["clean_restart_s"] = round(self.wait_up(), 1)
        # Changes that no checkpoint holds: no timer checkpoint, no rotation.
        self.configure(3600)
        self.wait_up()
        n = self.tier["behind"]
        self.load_rows(self.vectors(n))
        self.wait_applied()
        idle.sh(["docker", "kill", "-s", "KILL", self.name])
        idle.sh(["docker", "start", self.name])
        r["behind_changes"] = n
        r["kill_restart_s"] = round(self.wait_up(), 1)
        self.configure(self.args.interval)
        self.wait_up()
        self.res["restart"] = r
        log(f"{self.storage}: restart {r}")

    def run(self):
        try:
            self.start()
            self.create()
            steps = self.args.measure.split(",")
            self.m_build()
            for s in ("load", "search", "ckpt", "stall", "restart"):
                if s in steps:
                    getattr(self, "m_" + s)()
        finally:
            if self.srv is not None and not self.args.keep:
                self.srv.remove()
                idle.sh(["docker", "run", "--rm", "-v", f"{self.args.workdir}:/w",
                         "alpine", "rm", "-rf", f"/w/{self.name}"], check=False)
        return self.res


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--component-dir", required=True)
    ap.add_argument("--image", default="mysql:8.4")
    ap.add_argument("--tier", choices=sorted(TIERS), default="smoke")
    ap.add_argument("--hdf5", help="ann-benchmarks HDF5 dataset (tier t2)")
    ap.add_argument("--storage", default="file,innodb")
    ap.add_argument("--measure", default="build,load,search,ckpt,stall,restart")
    ap.add_argument("--profile", choices=sorted(PROFILES), default="default")
    ap.add_argument("--threads", type=int, default=16, help="index build threads")
    ap.add_argument("--interval", type=int, default=15,
                    help="checkpoint interval in seconds, outside the stall step")
    ap.add_argument("--stall-interval", type=int, default=10)
    ap.add_argument("--stall-seconds", type=int, default=90)
    ap.add_argument("--stall-timeout", type=int, default=600,
                    help="give up on one marker row after this many seconds")
    ap.add_argument("--stall-rate", type=int, default=0,
                    help="rows inserted per second in the stall step (default: the "
                         "tier's, chosen below what the index can apply)")
    ap.add_argument("--vec-chunk", type=int, default=0, help="vector chunk bytes (innodb)")
    ap.add_argument("--lnk-chunk", type=int, default=0, help="link chunk bytes (innodb)")
    ap.add_argument("--ckpt-buffer", type=int, default=None,
                    help="myvector_checkpoint_buffer_bytes (innodb); 0 writes every "
                         "checkpoint with online updates paused")
    ap.add_argument("--changes", choices=("uniform", "heldout"), default="uniform",
                    help="vectors of the inserts and updates of the ckpt step: uniform "
                         "random, or (--hdf5) held-out rows of the dataset")
    ap.add_argument("--holdout", type=float, default=0.1,
                    help="share of the dataset kept out of the build for --changes heldout")
    ap.add_argument("--inserts", help="insert counts of the ckpt step, e.g. 1000,10000")
    ap.add_argument("--updates", help="update counts of the ckpt step")
    ap.add_argument("--workdir", default="/data/bench-p3")
    ap.add_argument("--output", default="bench-innodb-storage.json")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()
    if args.tier == "t2" and not args.hdf5:
        ap.error("--tier t2 needs --hdf5")
    if args.changes == "heldout" and not args.hdf5:
        ap.error("--changes heldout needs --hdf5")
    tier = dict(TIERS[args.tier])
    for key in ("inserts", "updates"):
        if getattr(args, key) is not None:
            tier[key] = [int(x) for x in getattr(args, key).split(",") if x]
    os.makedirs(args.workdir, exist_ok=True)
    result = {"tier": args.tier, "dataset": args.hdf5 or "synthetic uniform(-1, 1)",
              "settings": {k: getattr(args, k) for k in
                           ("threads", "interval", "stall_interval", "stall_seconds",
                            "stall_rate", "vec_chunk", "lnk_chunk", "profile",
                            "changes", "holdout", "ckpt_buffer")},
              "runs": []}
    for storage in args.storage.split(","):
        result["runs"].append(Bench(args, storage, tier).run())
        os.makedirs(os.path.dirname(os.path.abspath(args.output)), exist_ok=True)
        with open(args.output, "w") as f:
            json.dump(result, f, indent=1)
    log(f"wrote {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
