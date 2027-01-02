#!/usr/bin/env python3
"""The MYVECTOR(...) DDL accepts only a dist= the index type supports (#381).

Each index type acts on its own list of metrics:
  KNN      L2, Euclidean (the same as L2), Cosine, IP
  HNSW     L2, Euclidean (the same as L2), Cosine, CosineNorm, Angular
  HNSW_BV  Hamming (a bit-vector index has no other metric)
The DDL used to check dist against one list for all types, so
`MYVECTOR(type=HNSW,...,dist=IP)` created the table and the index was then
built with L2; the only sign was a line in the error log.

Checks, on the plugin or a component:
  A. Every supported combination is accepted by CREATE TABLE, as written, in
     lower case and in upper case; the index builds, MYVECTOR_INDEX_STATUS
     shows the metric, and a search returns the row that is nearest by that
     metric (L2, Cosine and IP each have a different nearest row in the data).
     On MySQL 9 and later an HNSW_BV index is built empty and not searched:
     the DDL makes a VECTOR column there, which cannot hold a bit vector.
  B. Every unsupported combination is refused, in any case, by CREATE TABLE
     and by ALTER TABLE: the error names the value, the index type and the
     values the type accepts, and no table or column is created. A refusal in
     the second MYVECTOR(...) column of a statement refuses the statement.
  C. A column that already exists with type=HNSW,dist=IP in its comment (made
     by an earlier version, or with a hand-written COMMENT) still builds: the
     index uses L2, says so in MYVECTOR_INDEX_STATUS and in the error log, and
     the server keeps running. With dist=L2 written in the comment instead, a
     rebuild gives the same index without the log line.

Usage:
  python3 scripts/test-ddl-dist-per-type.py --plugin-dir dist/plugin-8.4
  python3 scripts/test-ddl-dist-per-type.py \\
      --component-dir dist/component-9.7 --image mysql:9.7

Exit 0 = all checks passed.
"""

import argparse
import importlib.util
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
_spec = importlib.util.spec_from_file_location(
    "online_idle", os.path.join(HERE, "test-online-updates-idle.py"))
idle = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(idle)

# type -> the dist values it accepts, and the metric MYVECTOR_INDEX_STATUS
# shows for each.
SUPPORTED = {
    "KNN": {"L2": "L2", "Euclidean": "L2", "Cosine": "Cosine", "IP": "IP"},
    "HNSW": {"L2": "L2", "Euclidean": "L2", "Cosine": "Cosine",
             "CosineNorm": "CosineNorm", "Angular": "Angular"},
    "HNSW_BV": {"Hamming": "Hamming"},
}
ALL_VALUES = ["L2", "Euclidean", "Cosine", "CosineNorm", "Angular", "IP", "Hamming"]
ACCEPTS_TEXT = {
    "KNN": "L2, Euclidean, Cosine or IP",
    "HNSW": "L2, Euclidean, Cosine, CosineNorm or Angular",
    "HNSW_BV": "Hamming",
}

# For the query [1,1,0,0] each metric has a different nearest row:
#   id 1 by L2, id 2 by cosine (same direction), id 3 by inner product.
FLOAT_ROWS = ("(1, myvector_construct('[1,0.8,0,0]')), "
              "(2, myvector_construct('[10,10,0,0]')), "
              "(3, myvector_construct('[30,0,0,0]'))")
QUERY = "myvector_construct('[1,1,0,0]')"
NEAREST = {"L2": 1, "Cosine": 2, "Angular": 2, "IP": 3}
BV_ROWS = ("(1, myvector_construct('[255,0,0,0,0,0,0,0]','i=string,o=bv')), "
           "(2, myvector_construct('[255,255,255,255,0,0,0,0]','i=string,o=bv')), "
           "(3, myvector_construct('[255,255,255,255,255,255,255,255]','i=string,o=bv'))")
BV_QUERY = "myvector_construct('[255,255,255,0,0,0,0,0]','i=string,o=bv')"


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

    srv = idle.Server(args.image, f"myv-ddldist-{os.getpid()}")
    results = []

    def record(name, ok, detail=""):
        results.append(ok)
        print(f"[{'PASS' if ok else 'FAIL'}] {name}: {detail}")

    def run(q, db="vtest"):
        """(rows, error text) of one statement batch; error text is '' on success."""
        r = idle.sh(["docker", "exec", "-i", srv.name, "mysql", "-uroot",
                     f"-p{idle.PW}", "-N", "-B"] + ([db] if db else []),
                    inp=q, check=False)
        rows = [line.split("\t") for line in r.stdout.splitlines() if line]
        err = "\n".join(l for l in r.stderr.splitlines() if "password" not in l)
        return rows, err

    def log():
        out = idle.sh(["docker", "logs", srv.name], check=False)
        return out.stdout + out.stderr

    def exists(table, column="v"):
        rows, _ = run("SELECT COUNT(*) FROM information_schema.columns WHERE "
                      f"table_schema='vtest' AND table_name='{table}' AND "
                      f"column_name='{column}';")
        return rows == [["1"]]

    def comment(table):
        rows, _ = run("SELECT column_comment FROM information_schema.columns WHERE "
                      f"table_schema='vtest' AND table_name='{table}' AND column_name='v';")
        return rows[0][0] if rows and rows[0] else ""

    def data_type(table):
        rows, _ = run("SELECT data_type FROM information_schema.columns WHERE "
                      f"table_schema='vtest' AND table_name='{table}' AND column_name='v';")
        return rows[0][0].lower() if rows and rows[0] else ""

    def options(itype, dist):
        """Column options for an index type; dist None = no dist option."""
        opts = []
        if itype:
            opts.append(f"type={itype}")
        opts.append("dim=64" if (itype or "").upper() == "HNSW_BV" else "dim=4")
        if (itype or "KNN").upper() != "KNN":
            opts.append("size=100")
        if dist is not None:
            opts.append(f"dist={dist}")
        return ",".join(opts)

    def build_and_status(table):
        rows, err = run(f"CALL mysql.myvector_index_build('vtest.{table}.v','id');")
        out = rows[0][0] if rows and rows[0] else err
        rows, err = run(f"CALL mysql.myvector_index_status('vtest.{table}.v');")
        st = (rows[0][0] if rows and rows[0] else err).replace("\\n", "\n")
        m = re.search(r"Distance : (\S+)", st)
        return out, (m.group(1) if m else None)

    def nearest(table, query=QUERY):
        rows, err = run(f"SELECT myvector_ann_set('vtest.{table}.v','id',{query},'nn=1');")
        ids = re.findall(r"\d+", rows[0][0]) if rows and rows[0] else []
        return int(ids[0]) if ids else (err or None)

    def refused(err, itype, dist):
        """The error names the value, the type and what the type accepts."""
        return (f"dist option invalid: {dist} " in err and
                f"type={itype} accepts {ACCEPTS_TEXT[itype]}" in err)

    try:
        srv.wait_ready()
        if args.component_dir:
            idle.install_component(srv, args.component_dir)
        else:
            idle.install_plugin(srv, args.plugin_dir)
        srv.sql("SET PERSIST myvector_index_dir='/var/lib/mysql';", db=None, check=False)
        srv.sql("CREATE DATABASE vtest;", db=None)

        # --- A. every supported combination is accepted and works ----------
        n = 0
        for itype, dists in SUPPORTED.items():
            for dist, metric in dists.items():
                for written in (dist, dist.lower(), dist.upper()):
                    n += 1
                    t = f"a{n}"
                    _, err = run(f"CREATE TABLE {t} (id INT PRIMARY KEY, "
                                 f"v MYVECTOR({options(itype, written)}));")
                    ok = not err and f"dist={written}" in comment(t)
                    detail = err or comment(t)
                    if ok:
                        bv = itype == "HNSW_BV"
                        # On MySQL 9 and later the DDL makes a VECTOR column,
                        # which cannot hold a bit vector (its bytes are not
                        # floats: ERROR 6136): there the HNSW_BV index is
                        # built empty and only its status is checked.
                        bv_no_rows = bv and data_type(t) == "vector"
                        run(f"INSERT INTO {t} VALUES {BV_ROWS if bv else FLOAT_ROWS};")
                        out, shown = build_and_status(t)
                        got = nearest(t, BV_QUERY if bv else QUERY)
                        # CosineNorm expects unit vectors: only its status is checked.
                        want = 2 if bv else NEAREST.get(metric)
                        if bv_no_rows:
                            want, got = None, "not checked (VECTOR column)"
                        ok = (out.startswith("SUCCESS") and shown == metric and
                              (want is None or got == want))
                        detail = (f"build {out[:40]!r} | Distance : {shown} | "
                                  f"nearest id {got}")
                    record(f"A. type={itype},dist={written} is accepted and "
                           f"uses {metric}", ok, detail)

        # No dist: the type's default (L2; Hamming for a bit-vector index).
        for itype, metric in (("KNN", "L2"), ("HNSW", "L2"), ("HNSW_BV", "Hamming")):
            n += 1
            t = f"a{n}"
            _, err = run(f"CREATE TABLE {t} (id INT PRIMARY KEY, "
                         f"v MYVECTOR({options(itype, None)}));")
            run(f"INSERT INTO {t} VALUES {BV_ROWS if itype == 'HNSW_BV' else FLOAT_ROWS};")
            out, shown = build_and_status(t)
            record(f"A. type={itype} with no dist is accepted and uses {metric}",
                   not err and out.startswith("SUCCESS") and shown == metric,
                   err or f"build {out[:40]!r} | Distance : {shown}")

        # No type is a KNN index: it takes KNN's values, in a lower-case type too.
        _, err = run(f"CREATE TABLE a_notype (id INT PRIMARY KEY, v MYVECTOR({options(None, 'IP')}));")
        run(f"INSERT INTO a_notype VALUES {FLOAT_ROWS};")
        out, shown = build_and_status("a_notype")
        record("A. no type with dist=IP is a KNN index with IP",
               not err and out.startswith("SUCCESS") and shown == "IP" and
               nearest("a_notype") == 3,
               err or f"build {out[:40]!r} | Distance : {shown} | comment {comment('a_notype')}")
        _, err = run("CREATE TABLE a_lower (id INT PRIMARY KEY, "
                     "v MYVECTOR(type=hnsw,dim=4,size=100,dist=cosine));")
        record("A. type=hnsw,dist=cosine (lower-case type) is accepted",
               not err and exists("a_lower"), err or comment("a_lower"))

        # --- B. every unsupported combination is refused --------------------
        n = 0
        for itype, dists in SUPPORTED.items():
            known = {d.upper() for d in dists}
            bad = [d for d in ALL_VALUES if d.upper() not in known] + ["Manhattan"]
            for dist in bad:
                for written in (dist, dist.lower()):
                    n += 1
                    t = f"b{n}"
                    _, err = run(f"CREATE TABLE {t} (id INT PRIMARY KEY, "
                                 f"v MYVECTOR({options(itype, written)}));")
                    record(f"B. type={itype},dist={written} is refused",
                           refused(err, itype, written) and not exists(t),
                           err or f"no error; table created: {exists(t)}, "
                                  f"comment {comment(t)!r}")

        _, err = run(f"CREATE TABLE b_notype (id INT PRIMARY KEY, v MYVECTOR({options(None, 'Angular')}));")
        record("B. no type (KNN) with dist=Angular is refused",
               refused(err, "KNN", "Angular") and not exists("b_notype"),
               err or "no error")
        _, err = run("CREATE TABLE b_lower (id INT PRIMARY KEY, "
                     "v MYVECTOR(type=hnsw,dim=4,size=100,dist=ip));")
        record("B. type=hnsw,dist=ip (lower-case type) is refused",
               refused(err, "HNSW", "ip") and not exists("b_lower"), err or "no error")

        _, err = run("CREATE TABLE b_two (id INT PRIMARY KEY, "
                     "v MYVECTOR(type=KNN,dim=4,dist=IP), "
                     "w MYVECTOR(type=HNSW,dim=4,size=100,dist=IP));")
        record("B. dist=IP on the HNSW column of a two-column CREATE TABLE is refused",
               refused(err, "HNSW", "IP") and not exists("b_two"), err or "no error")

        run("CREATE TABLE b_alter (id INT PRIMARY KEY);")
        _, err = run("ALTER TABLE b_alter ADD COLUMN v MYVECTOR(type=HNSW,dim=4,size=100,dist=IP);")
        record("B. ALTER TABLE ... ADD COLUMN with type=HNSW,dist=IP is refused",
               refused(err, "HNSW", "IP") and not exists("b_alter"), err or "no error")
        _, err = run("ALTER TABLE b_alter ADD COLUMN v MYVECTOR(type=HNSW,dim=4,size=100,dist=Cosine);")
        record("B. ALTER TABLE ... ADD COLUMN with type=HNSW,dist=Cosine is accepted",
               not err and exists("b_alter"), err or comment("b_alter"))

        long_value = "X" * 60
        _, err = run("CREATE TABLE b_long (id INT PRIMARY KEY, "
                     f"v MYVECTOR(type=HNSW,dim=4,size=100,dist={long_value}));")
        record("B. a long unknown dist is refused with the same message",
               "dist option invalid: " + "X" * 20 + "... (type=HNSW accepts" in err and
               not exists("b_long"), err or "no error")

        # --- C. a column that already has type=HNSW,dist=IP -----------------
        # The comment form is what such a column looks like in the schema (the
        # DDL rewrites MYVECTOR(...) to it), and is not checked by the DDL.
        _, err = run("CREATE TABLE c_old (id INT PRIMARY KEY, v VARBINARY(100) COMMENT "
                     "'MYVECTOR Column |type=HNSW,dim=4,size=100,dist=IP');")
        run(f"INSERT INTO c_old VALUES {FLOAT_ROWS};")
        out, shown = build_and_status("c_old")
        got = nearest("c_old")
        record("C. an existing type=HNSW,dist=IP column still builds, with L2",
               not err and out.startswith("SUCCESS") and shown == "L2" and got == 1,
               err or f"build {out[:40]!r} | Distance : {shown} | nearest id {got}")
        record("C. the error log says the index uses L2",
               "unknown dist option 'IP' for index vtest.c_old.v, using L2" in log(),
               "looked for: unknown dist option 'IP' for index vtest.c_old.v, using L2")
        # What docs/LIMITATIONS.md says to do about the log line.
        line = "unknown dist option 'IP' for index vtest.c_old.v"
        before = log().count(line)
        _, err = run("ALTER TABLE c_old MODIFY v VARBINARY(100) COMMENT "
                     "'MYVECTOR Column |type=HNSW,dim=4,size=100,dist=L2';")
        out, shown = build_and_status("c_old")
        got = nearest("c_old")
        after = log().count(line)
        record("C. with dist=L2 in the comment, a rebuild gives the same index "
               "and no log line",
               not err and out.startswith("SUCCESS") and shown == "L2" and got == 1 and
               before > 0 and after == before,
               err or f"build {out[:40]!r} | Distance : {shown} | nearest id {got} | "
                      f"log lines {before} -> {after}")
        rows, err = run("SELECT 1;")
        record("C. the server is still running", rows == [["1"]] and not err, err or "SELECT 1")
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
