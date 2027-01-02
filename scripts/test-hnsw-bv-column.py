#!/usr/bin/env python3
"""A MYVECTOR(type=HNSW_BV,...) column holds bit vectors on every MySQL version (#397).

On MySQL 9.0 and later the MYVECTOR(...) DDL makes a native VECTOR(dim) column.
It did so for type=HNSW_BV too, whose value is dim/8 bytes of bits, not dim
floats: the VECTOR column refused most bit vectors (ERROR 6136: a length that
is not a multiple of 4 bytes, or bytes that read as a NaN or infinite float)
and the index could not be filled. The DDL now makes a VARBINARY column for
type=HNSW_BV on every version.

Checks, on the plugin or a component:
  1. DDL: CREATE TABLE and ALTER TABLE ... ADD COLUMN with type=HNSW_BV (in
     any case) make a VARBINARY column of the size of one bit vector; a float
     column in the same table keeps the server's type (VECTOR on MySQL 9.0
     and later, VARBINARY before).
  2. Insert: bit vectors from myvector_construct(...,'i=string,o=bv') and
     'i=bv,o=bv' are stored byte for byte, also the ones a VECTOR column
     refuses (NaN bytes; dim=40, 5 bytes); so is one from 'i=float,o=bv'.
  3. Build, status and search: MYVECTOR_INDEX_BUILD indexes every row,
     MYVECTOR_INDEX_STATUS shows HNSW_BV and Hamming, and myvector_ann_set and
     MYVECTOR_IS_ANN return the rows that are nearest by Hamming distance.
     (The dim=40 index is only built: see the comment at that check.)
     myvector_display() prints the bytes before MySQL 9.0; on 9.0 and later a
     stored value has no type marker and it prints them as floats (see
     docs/LIMITATIONS.md), so there only HEX() is checked.
  4. online=Y: rows inserted, updated and deleted after the build reach the
     index.
  5. Components: storage=innodb builds and searches, and
     MYVECTOR_INDEX_MIGRATE to InnoDB and back keeps the column and the rows.
  6. MySQL 9.0 and later: a column an earlier version made, VECTOR(dim) with
     type=HNSW_BV in its comment, takes the bit vectors that read as floats
     and refuses the others (ERROR 6136); its index still builds and searches
     with the rows it took.
  7. After a server restart the online index is back by itself and the
     others after MYVECTOR_INDEX_LOAD, with the same search results; so is
     the index over the VECTOR column of check 6.
  8. MySQL 9.0 and later: ALTER TABLE ... MODIFY with
     MYVECTOR(type=HNSW_BV,...) turns the VECTOR column of check 6 into a
     VARBINARY column that keeps its rows and takes every bit vector.

Usage:
  python3 scripts/test-hnsw-bv-column.py --plugin-dir dist/plugin-8.4
  python3 scripts/test-hnsw-bv-column.py \\
      --component-dir dist/component-9.7 --image mysql:9.7

Exit 0 = all checks passed.
"""

import argparse
import importlib.util
import os
import re
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "online_idle", os.path.join(HERE, "test-online-updates-idle.py"))
idle = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(idle)

DIM = 64
# id -> the 8 bytes of its bit vector. Ids 2 and 3 read as NaN floats and id 4
# as ordinary small floats: a VECTOR column took id 1 and 4 and refused 2 and 3.
ROWS = {
    1: [255, 0, 0, 0, 0, 0, 0, 0],
    2: [255, 255, 255, 255, 0, 0, 0, 0],
    3: [255, 255, 255, 255, 255, 255, 255, 255],
    4: [1, 2, 3, 4, 5, 6, 7, 8],
}
QUERY = [255, 255, 255, 0, 0, 0, 0, 0]


def bv(b):
    """SQL for a bit vector from its byte values."""
    return "myvector_construct('[" + ",".join(map(str, b)) + "]','i=string,o=bv')"


def hexbytes(b):
    return "".join(f"{x:02X}" for x in b)


def hamming(a, b):
    return sum(bin(x ^ y).count("1") for x, y in zip(a, b))


def nearest_ids(rows, query, k):
    """The k ids nearest to query by Hamming distance (no ties in the data used)."""
    return sorted(rows, key=lambda i: hamming(rows[i], query))[:k]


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

    srv = idle.Server(args.image, f"myv-bvcol-{os.getpid()}")
    component = bool(args.component_dir)
    results = []

    def record(name, ok, detail=""):
        results.append(bool(ok))
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}")

    def run(q, db="vtest"):
        """(rows, error text) of one statement batch; error text is '' on success."""
        r = idle.sh(["docker", "exec", "-i", srv.name, "mysql", "-uroot",
                     f"-p{idle.PW}", "-N", "-B"] + ([db] if db else []),
                    inp=q, check=False)
        rows = [line.split("\t") for line in r.stdout.splitlines() if line]
        err = "\n".join(l for l in r.stderr.splitlines() if "password" not in l)
        return rows, err

    def column_type(table, column="v"):
        rows, _ = run("SELECT column_type FROM information_schema.columns WHERE "
                      f"table_schema='vtest' AND table_name='{table}' AND "
                      f"column_name='{column}';")
        return rows[0][0].lower() if rows and rows[0] else ""

    def insert(table, rows):
        """Insert row by row; returns {id: error} for the rows that failed."""
        failed = {}
        for i, b in rows.items():
            _, err = run(f"INSERT INTO {table} (id, v) VALUES ({i}, {bv(b)});")
            if err:
                failed[i] = err
        return failed

    def stored(table):
        rows, _ = run(f"SELECT id, HEX(v) FROM {table} ORDER BY id;")
        return {int(r[0]): r[1] for r in rows if len(r) == 2}

    def build(table):
        rows, err = run(f"CALL mysql.myvector_index_build('vtest.{table}.v','id');")
        return rows[0][0] if rows and rows[0] else err

    def status(table):
        rows, err = run(f"CALL mysql.myvector_index_status('vtest.{table}.v');")
        return (rows[0][0] if rows and rows[0] else err).replace("\\n", "\n")

    def ann(table, query=QUERY, k=2):
        rows, err = run(f"SELECT myvector_ann_set('vtest.{table}.v','id',"
                        f"{bv(query)},'nn={k}');")
        if err or not rows or not rows[0]:
            return err or "no result"
        return [int(x) for x in re.findall(r"\d+", rows[0][0])]

    def wait_ann(table, want, query=QUERY, k=2, timeout=30):
        got = None
        deadline = time.time() + timeout
        while time.time() < deadline:
            got = ann(table, query, k)
            if got == want:
                break
            time.sleep(1)
        return got

    def alive():
        rows, err = run("SELECT 1;")
        return rows == [["1"]] and not err

    try:
        srv.wait_ready()
        if component:
            idle.install_component(srv, args.component_dir)
        else:
            idle.install_plugin(srv, args.plugin_dir)
        srv.sql("SET PERSIST myvector_index_dir='/var/lib/mysql';", db=None, check=False)
        srv.sql("CREATE DATABASE vtest;", db=None)
        version = srv.sql("SELECT VERSION();", db=None)[0][0]
        native = int(version.split(".")[0]) >= 9  # the server has VECTOR
        # One stored bit vector: dim/8 bytes, and before MySQL 9.0 the 8 bytes
        # of metadata and checksum every MyVector value has there.
        extra = 0 if native else 8
        bv_type = f"varbinary({DIM // 8 + extra})"
        print(f"server {version}: expecting {bv_type} for type=HNSW_BV,dim={DIM}")

        # --- 1. DDL ---------------------------------------------------------
        _, err = run(f"CREATE TABLE b (id INT PRIMARY KEY, "
                     f"v MYVECTOR(type=HNSW_BV,dim={DIM},size=100,dist=Hamming), "
                     f"f MYVECTOR(type=HNSW,dim=4,size=100));")
        record("1. CREATE TABLE with type=HNSW_BV makes a VARBINARY column",
               not err and column_type("b") == bv_type,
               err or f"column type {column_type('b')!r}, want {bv_type!r}")
        want_f = "vector(4)" if native else f"varbinary({4 * 4 + extra})"
        record("1. a float column in the same table keeps the server's type",
               column_type("b", "f") == want_f,
               f"column type {column_type('b', 'f')!r}, want {want_f!r}")
        _, err = run(f"CREATE TABLE b_lower (id INT PRIMARY KEY, "
                     f"v MYVECTOR(type=hnsw_bv,dim={DIM},size=100));")
        record("1. type=hnsw_bv (lower case) makes a VARBINARY column",
               not err and column_type("b_lower") == bv_type,
               err or f"column type {column_type('b_lower')!r}")
        run("CREATE TABLE b_alter (id INT PRIMARY KEY);")
        _, err = run(f"ALTER TABLE b_alter ADD COLUMN v MYVECTOR(type=HNSW_BV,dim={DIM},size=100);")
        record("1. ALTER TABLE ... ADD COLUMN with type=HNSW_BV makes a VARBINARY column",
               not err and column_type("b_alter") == bv_type,
               err or f"column type {column_type('b_alter')!r}")

        # --- 2. insert ------------------------------------------------------
        failed = insert("b", ROWS)
        got = stored("b")
        want = {i: hexbytes(b) for i, b in ROWS.items()}
        record("2. every bit vector is inserted",
               not failed, "; ".join(f"id {i}: {e}" for i, e in failed.items()) or
               f"{len(ROWS)} rows")
        record("2. the stored values start with the bytes of the bit vectors",
               len(got) == len(want) and
               all(got[i][:2 * DIM // 8] == want[i] and
                   len(got[i]) == 2 * (DIM // 8 + extra) for i in want),
               f"HEX(v) = {got}")
        _, err = run("INSERT INTO b_lower VALUES (1, myvector_construct("
                     "0x0102030405060708,'i=bv,o=bv'));")
        got = stored("b_lower")
        record("2. a bit vector from 'i=bv,o=bv' (raw bytes) is inserted",
               not err and got.get(1, "")[:16] == "0102030405060708", err or f"HEX(v) = {got}")
        # 'i=float,o=bv' makes one bit a float (1 if it is positive), in words
        # of 64 bits: the first bit of a word is the top bit of its last byte.
        floats = "[" + ",".join(["1"] + ["0"] * 62 + ["1"]) + "]"
        _, err = run("INSERT INTO b_lower VALUES (2, myvector_construct("
                     f"myvector_construct('{floats}'),'i=float,o=bv'));")
        got = stored("b_lower")
        record("2. a bit vector from 'i=float,o=bv' (64 floats) is inserted",
               not err and got.get(2, "")[:16] == "0100000000000080", err or f"HEX(v) = {got}")
        # 5 bytes: not a whole number of floats, so a VECTOR column refused it.
        _, err = run("CREATE TABLE b40 (id INT PRIMARY KEY, "
                     "v MYVECTOR(type=HNSW_BV,dim=40,size=100));")
        b40 = {1: [1, 2, 3, 4, 5], 2: [255, 255, 255, 255, 255], 3: [0, 0, 0, 0, 0]}
        failed = insert("b40", b40)
        record("2. dim=40 (5 bytes a vector): the column and the rows are accepted",
               not err and not failed and column_type("b40") == f"varbinary({5 + extra})",
               err or "; ".join(f"id {i}: {e}" for i, e in failed.items()) or
               f"column type {column_type('b40')!r}")

        # --- 3. build, status, search ---------------------------------------
        out = build("b")
        st = status("b")
        record("3. MYVECTOR_INDEX_BUILD indexes every row",
               out.startswith("SUCCESS") and f"rows : {len(ROWS)}." in out and
               f"Current Rows : {len(ROWS)}" in st, f"{out} | {st.split()}"[:300])
        record("3. MYVECTOR_INDEX_STATUS shows HNSW_BV and Hamming",
               "Type : HNSW_BV" in st and "Distance : Hamming" in st and
               f"Dimension : {DIM}" in st, " ".join(st.split())[:200])
        want = nearest_ids(ROWS, QUERY, 2)
        got = ann("b")
        record("3. myvector_ann_set returns the nearest rows by Hamming distance",
               got == want, f"got {got}, want {want}")
        want1 = nearest_ids(ROWS, [1, 2, 3, 4, 5, 6, 7, 9], 1)
        got1 = ann("b", [1, 2, 3, 4, 5, 6, 7, 9], 1)
        record("3. ... and for a second query", got1 == want1, f"got {got1}, want {want1}")
        rows, err = run(f"SET @q = {bv(QUERY)}; "
                        "SELECT id FROM b WHERE MYVECTOR_IS_ANN('vtest.b.v','id',@q,2);")
        got = sorted(int(r[0]) for r in rows) if not err else err
        record("3. MYVECTOR_IS_ANN returns the same rows",
               got == sorted(want), f"got {got}, want {sorted(want)}")
        # Only the build and the row count: the Hamming distance is taken over
        # whole 64-bit words, so which row is nearest is not defined for a dim
        # that is not a multiple of 64 (on every MySQL version; not part of #397).
        out40 = build("b40")
        st40 = status("b40")
        record("3. the dim=40 index builds with every row",
               out40.startswith("SUCCESS") and "rows : 3." in out40 and
               "Current Rows : 3" in st40, out40)
        rows, err = run("SELECT myvector_display(v) FROM b WHERE id = 1;")
        shown = rows[0][0] if rows and rows[0] else err
        if native:
            record("3. myvector_display() of a bit vector returns (floats on "
                   "MySQL 9.0 and later: a known limit)", not err and bool(rows), shown)
        else:
            record("3. myvector_display() of a bit vector prints its bytes",
                   shown == "[255, 0, 0, 0, 0, 0, 0, 0]", shown)

        # --- 4. online=Y ----------------------------------------------------
        _, err = run(f"CREATE TABLE o (id INT PRIMARY KEY, "
                     f"v MYVECTOR(type=HNSW_BV,dim={DIM},size=100,online=Y,idcol=id));")
        first = {1: ROWS[1]}
        insert("o", first)
        out = build("o")
        record("4. an online=Y HNSW_BV index builds",
               not err and column_type("o") == bv_type and out.startswith("SUCCESS"),
               err or f"{column_type('o')} | {out}")
        online = dict(ROWS)
        failed = insert("o", {i: b for i, b in ROWS.items() if i not in first})
        want = nearest_ids(online, QUERY, 4)
        got = wait_ann("o", want, k=4)
        record("4. rows inserted after the build reach the index",
               not failed and got == want, f"got {got}, want {want}; insert errors {failed}")
        online[2] = [0, 0, 0, 0, 0, 0, 0, 255]
        del online[1]
        run(f"UPDATE o SET v = {bv(online[2])} WHERE id = 2; DELETE FROM o WHERE id = 1;")
        want = nearest_ids(online, QUERY, 4)
        got = wait_ann("o", want, k=4)
        record("4. an UPDATE and a DELETE reach the index",
               got == want, f"got {got}, want {want}")

        # --- 5. storage=innodb and MYVECTOR_INDEX_MIGRATE (components) -------
        if component:
            # storage=innodb needs GTID mode (off by default on MySQL 8.4).
            # PERSIST: the restart below must keep it on.
            if srv.sql("SELECT @@GLOBAL.gtid_mode;", db=None)[0][0] != "ON":
                srv.sql("SET PERSIST enforce_gtid_consistency = ON;", db=None)
                for m in ("OFF_PERMISSIVE", "ON_PERMISSIVE", "ON"):
                    srv.sql(f"SET PERSIST gtid_mode = {m};", db=None)
            _, err = run(f"CREATE TABLE i (id INT PRIMARY KEY, "
                         f"v MYVECTOR(type=HNSW_BV,dim={DIM},size=100,storage=innodb));")
            failed = insert("i", ROWS)
            out = build("i")
            st = status("i")
            want = nearest_ids(ROWS, QUERY, 2)
            got = ann("i")
            record("5. a storage=innodb HNSW_BV index builds and searches",
                   not err and not failed and out.startswith("SUCCESS") and
                   "Storage : innodb" in st and got == want,
                   err or f"{out} | got {got}, want {want}")
            for target in ("innodb", "file"):
                rows, err = run(f"CALL mysql.myvector_index_migrate('vtest.b.v','{target}');")
                out = rows[0][0] if rows and rows[0] else err
                st = status("b")
                got = ann("b")
                record(f"5. MYVECTOR_INDEX_MIGRATE to {target} keeps the column and the rows",
                       out.startswith("SUCCESS") and f"Storage : {target}" in st and
                       column_type("b") == bv_type and got == want,
                       f"{out} | {column_type('b')} | got {got}, want {want}")

        # --- 6. a VECTOR column with type=HNSW_BV from an earlier version -----
        kept = {}
        if native:
            comment = f"MYVECTOR Column |type=HNSW_BV,dim={DIM},size=100,dist=Hamming"
            _, err = run(f"CREATE TABLE old (id INT PRIMARY KEY, "
                         f"v VECTOR({DIM}) COMMENT '{comment}');")
            failed = insert("old", ROWS)
            record("6. a VECTOR column refuses the bit vectors that read as NaN floats",
                   not err and sorted(failed) == [2, 3] and
                   all("6136" in e for e in failed.values()),
                   err or f"refused ids {sorted(failed)}: "
                          f"{next(iter(failed.values()), '')}")
            out = build("old")
            kept = {i: b for i, b in ROWS.items() if i not in failed}
            want = nearest_ids(kept, QUERY, 2)
            got = ann("old")
            record("6. its index still builds and searches with the rows it took",
                   out.startswith("SUCCESS") and got == want and alive(),
                   f"{out} | got {got}, want {want}")

        # --- 7. restart -----------------------------------------------------
        idle.sh(["docker", "restart", srv.name])
        srv.wait_ready()
        want_o = nearest_ids(online, QUERY, 4)
        got_o = wait_ann("o", want_o, k=4, timeout=60)
        record("7. after a restart the online index is back by itself",
               got_o == want_o, f"got {got_o}, want {want_o}")
        want = nearest_ids(ROWS, QUERY, 2)
        for t in ["b"] + (["i"] if component else []):
            rows, err = run(f"CALL mysql.myvector_index_load('vtest.{t}.v');")
            got = ann(t)
            record(f"7. after a restart and MYVECTOR_INDEX_LOAD, index {t} "
                   f"gives the same rows",
                   not err and got == want, err or f"got {got}, want {want}")

        if native:
            rows, err = run("CALL mysql.myvector_index_load('vtest.old.v');")
            want = nearest_ids(kept, QUERY, 2)
            got = ann("old")
            record("7. the index over the VECTOR column loads and gives the same rows",
                   not err and got == want and alive(), err or f"got {got}, want {want}")

        # --- 8. the VECTOR column becomes a VARBINARY column -----------------
        if native:
            comment_opts = f"type=HNSW_BV,dim={DIM},size=100,dist=Hamming"
            _, err = run(f"ALTER TABLE old MODIFY v MYVECTOR({comment_opts});")
            got = stored("old")
            record("8. ALTER TABLE ... MODIFY makes it VARBINARY and keeps its rows",
                   not err and column_type("old") == bv_type and
                   got == {i: hexbytes(b) for i, b in kept.items()},
                   err or f"{column_type('old')} | HEX(v) = {got}")
            failed = insert("old", {i: ROWS[i] for i in (2, 3)})
            out = build("old")
            want = nearest_ids(ROWS, QUERY, 2)
            got = ann("old")
            record("8. the column then takes every bit vector, and a rebuild finds them",
                   not failed and out.startswith("SUCCESS") and
                   f"rows : {len(ROWS)}." in out and got == want,
                   f"{out} | got {got}, want {want}; insert errors {failed}")
        record("the server is still running", alive(), "SELECT 1")
    except Exception as e:  # noqa: BLE001
        record("test ran to completion", False, repr(e))

    if not all(results):
        print("\n".join(ln[:300] for ln in srv.log().splitlines()[-40:]))
    if args.keep:
        print(f"container kept: {srv.name}")
    else:
        srv.remove()
    ok = bool(results) and all(results)
    print(f"\n{'ALL PASSED' if ok else 'FAILED'} ({sum(results)}/{len(results)})")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
