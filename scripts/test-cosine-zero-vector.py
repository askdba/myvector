#!/usr/bin/env python3
"""A cosine index never holds a zero vector, however the row got there (#334).

A zero vector has no direction. The online path already skipped such a row;
the build added it, so whether a row was in the index depended on when it was
inserted. Checks, on the plugin or a component:
  1. A build of a cosine index skips zero vectors, says how many in its result
     and in the log, and a search never returns them.
  2. An online INSERT of a zero vector is skipped the same way; a rebuild gives
     the same index.
  3. An L2 index keeps zero vectors (they are ordinary points there).
  4. A bit-vector index (HNSW_BV, Hamming distance over dim/8 bytes) keeps
     all-zero rows even with dist=Cosine in its options.

Usage:
  python3 scripts/test-cosine-zero-vector.py --component-dir dist/component-8.4
  python3 scripts/test-cosine-zero-vector.py --plugin-dir dist/plugin-8.4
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

ZERO = "myvector_construct('[0,0,0,0]')"


def main():
    ap = argparse.ArgumentParser()
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument("--plugin-dir", default="dist/plugin-8.4")
    mode.add_argument("--component-dir")
    ap.add_argument("--image", default="mysql:8.4")
    ap.add_argument("--keep", action="store_true")
    args = ap.parse_args()

    srv = idle.Server(args.image, f"myv-zero-{os.getpid()}")
    results = []

    def record(name, ok, detail=""):
        results.append(ok)
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}")

    def build(t):
        r = srv.sql(f"CALL mysql.myvector_index_build('vtest.{t}.v','id');", check=False)
        return r[0][0] if r and r[0] else str(r)

    def found(t):
        """Ids a search for the 3 nearest rows returns."""
        r = srv.sql(f"SELECT myvector_ann_set('vtest.{t}.v','id',"
                    "myvector_construct('[0,1,0,0]'),'nn=10');", check=False)
        return sorted(int(x) for x in re.findall(r"\d+", r[0][0])) if r and r[0] else None

    def log():
        out = idle.sh(["docker", "logs", srv.name], check=False)
        return out.stdout + out.stderr

    try:
        srv.wait_ready()
        if args.component_dir:
            idle.install_component(srv, args.component_dir)
        else:
            idle.install_plugin(srv, args.plugin_dir)
        srv.sql("SET PERSIST myvector_index_dir='/var/lib/mysql';", db=None, check=False)
        srv.sql("CREATE DATABASE vtest;", db=None)
        for t, dist in (("c", "Cosine"), ("l", "L2")):
            srv.sql(f"CREATE TABLE {t} (id INT PRIMARY KEY, v VARBINARY(100) NULL COMMENT "
                    f"'MYVECTOR COLUMN type=hnsw,dim=4,size=1000,idcol=id,dist={dist},"
                    "online=Y');")
            srv.sql(f"INSERT INTO {t} VALUES (1, myvector_construct('[1,0,0,0]')), "
                    f"(2, {ZERO}), (3, myvector_construct('[0,1,0,0]')), (4, {ZERO});")

        out = build("c")
        rows = idle.current_rows(srv, "vtest.c.v")
        record("1. a cosine build skips zero vectors and says so",
               out.startswith("SUCCESS") and "rows : 2." in out and
               "Skipped 2 zero-magnitude vectors" in out and rows == 2 and
               found("c") == [1, 3] and "skipped 2 zero-magnitude vectors" in log(),
               f"{out} | index rows {rows} | search {found('c')}")

        srv.sql(f"INSERT INTO c VALUES (5, {ZERO}), (6, myvector_construct('[0,0,1,0]'));")
        deadline = time.time() + 30
        while time.time() < deadline and idle.current_rows(srv, "vtest.c.v") != 3:
            time.sleep(1)
        time.sleep(2)  # a zero vector applied late would show up as a fourth row
        rows = idle.current_rows(srv, "vtest.c.v")
        record("2. an online insert of a zero vector is skipped too",
               rows == 3 and found("c") == [1, 3, 6], f"index rows {rows} | search {found('c')}")
        out = build("c")
        rows = idle.current_rows(srv, "vtest.c.v")
        record("2. a rebuild gives the same index",
               out.startswith("SUCCESS") and "rows : 3." in out and
               "Skipped 3 zero-magnitude vectors" in out and rows == 3 and
               found("c") == [1, 3, 6], f"{out} | index rows {rows}")

        out = build("l")
        rows = idle.current_rows(srv, "vtest.l.v")
        record("3. an L2 index keeps zero vectors",
               out.startswith("SUCCESS") and "rows : 4." in out and "Skipped" not in out and
               rows == 4 and found("l") == [1, 2, 3, 4], f"{out} | search {found('l')}")

        # A bit-vector index is dim/8 bytes per row and always uses Hamming
        # distance; with dist=Cosine in its options the zero check must not
        # read its rows as floats.
        srv.sql("CREATE TABLE b (id INT PRIMARY KEY, v VARBINARY(100) NULL COMMENT "
                "'MYVECTOR COLUMN type=hnsw_bv,dim=64,size=1000,idcol=id,dist=Cosine');")
        zero_bits = "myvector_construct('[0,0,0,0,0,0,0,0]','i=string,o=bv')"
        srv.sql(f"INSERT INTO b VALUES (1, {zero_bits}), (2, myvector_construct("
                f"'[255,0,0,0,0,0,0,1]','i=string,o=bv')), (3, {zero_bits});")
        out = build("b")
        rows = idle.current_rows(srv, "vtest.b.v")
        record("4. a bit-vector index with dist=Cosine keeps all-zero rows",
               out.startswith("SUCCESS") and "rows : 3." in out and "Skipped" not in out and
               rows == 3, f"{out} | index rows {rows}")
    except Exception as e:  # noqa: BLE001
        record("test ran to completion", False, repr(e))

    if not all(results):
        print("\n".join(ln[:300] for ln in log().splitlines()[-40:]))
    if args.keep:
        print(f"container kept: {srv.name}")
    else:
        srv.remove()
    ok = bool(results) and all(results)
    print(f"\n{'ALL PASSED' if ok else 'FAILED'} ({sum(results)}/{len(results)})")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
