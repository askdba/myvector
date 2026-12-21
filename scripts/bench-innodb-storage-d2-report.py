#!/usr/bin/env python3
"""Tables of the RFC-005 D2 (link layout) measurement, as Markdown, from the
result files of scripts/bench-innodb-storage.py.

Usage:
  python3 scripts/bench-innodb-storage-d2-report.py results/rfc005-d2
"""

import glob
import json
import os
import sys

LINK_RECORD = 132  # bytes of a level-0 link record at M=16
GROUPS = ("1", "16", "64", "256", "2048")


def load(directory):
    runs = {}
    for path in sorted(glob.glob(os.path.join(directory, "*.json"))):
        with open(path) as f:
            d = json.load(f)
        r = d["runs"][0]
        r["settings"] = d["settings"]
        runs[os.path.basename(path)[:-5]] = r
    return runs


def n(x):
    return f"{x:,}"


def mb(x):
    return f"{x / 1e6:,.1f}"


def changes(r):
    return [c for c in r.get("checkpoint", [])]


def label(c):
    return f"{n(c['n'])} {c['change']}s"


def write_set(runs, names):
    print("| Dataset | Nodes | Change | Link nodes changed | Share of nodes | "
          "Groups of 16 | of 64 | of 256 | of 2,048 |")
    print("|---|---|---|---|---|---|---|---|---|")
    for name, title in names:
        r = runs.get(name)
        if not r:
            continue
        rows = r["index"]["rows"]
        for c in changes(r):
            g = c["link_groups"]
            if c["change"] == "insert":
                rows += c["n"]  # the index's nodes when the checkpoint ran
            print(f"| {title} | {n(rows)} | {label(c)} | {n(c['link_nodes'])} | "
                  f"{100 * c['link_nodes'] / rows:.1f}% | {n(g['16'])} | {n(g['64'])} | "
                  f"{n(g['256'])} | {n(g['2048'])} |")


def layouts(runs, prefix, targets):
    """One row per built layout: what the build and each change cost."""
    have = [(t, runs[f"{prefix}-lnk{t}"]) for t in targets if f"{prefix}-lnk{t}" in runs]
    if not have:
        return
    labels = [label(c) for c in changes(have[0][1])]
    print("| Nodes per link row | Link rows | Save (s) | Stored (MB) | Reload (s) | " +
          " | ".join(f"{x}: link rows, MB, s" for x in labels) + " |")
    print("|---|---|---|---|---|" + "---|" * len(labels))
    for t, r in have:
        b = r["build"]
        per = max(1, t // LINK_RECORD)
        cells = []
        for c in changes(r):
            cells.append(f"{n(c['link_chunks'])}, {mb(c['ckpt_bytes'])}, "
                         f"{c['ckpt_ms'] / 1000:.1f}")
        print(f"| {n(per)} | {n(b['link_chunks'])} | {b['save_ms'] / 1000:.1f} | "
              f"{mb(b['stored_bytes'])} | {min(r['load']['load_s']):.1f} | " +
              " | ".join(cells) + " |")


def link_bytes(runs, prefix, targets):
    """Link bytes alone for each change: rows written times the row size."""
    have = [(t, runs[f"{prefix}-lnk{t}"]) for t in targets if f"{prefix}-lnk{t}" in runs]
    if not have:
        return
    labels = [label(c) for c in changes(have[0][1])]
    print("| Nodes per link row | " + " | ".join(f"{x} (MB)" for x in labels) + " |")
    print("|---|" + "---|" * len(labels))
    for t, r in have:
        per = max(1, t // LINK_RECORD)
        print(f"| {n(per)} | " + " | ".join(
            mb(c["link_chunks"] * per * LINK_RECORD) for c in changes(r)) + " |")


def vectors(runs, pairs):
    print("| Dataset | Vector chunk | Vector chunks at build | Change | Vector nodes changed | "
          "Vector chunks written | Checkpoint (MB) | Checkpoint (s) |")
    print("|---|---|---|---|---|---|---|---|")
    for name, title, size in pairs:
        r = runs.get(name)
        if not r:
            continue
        for c in changes(r):
            print(f"| {title} | {size} | {n(r['build']['vector_chunks'])} | {label(c)} | "
                  f"{n(c['vector_nodes'])} | {n(c['vector_chunks'])} | "
                  f"{mb(c['ckpt_bytes'])} | {c['ckpt_ms'] / 1000:.1f} |")


def whole(runs, names):
    """Whole layouts side by side: everything a checkpoint wrote, the redo it
    generated and its time."""
    have = [(t, runs[k]) for k, t in names if k in runs]
    if not have:
        return
    labels = [label(c) for c in changes(have[0][1])]
    print("| Layout | Rows stored | Save (s) | Stored (MB) | Reload (s) | " +
          " | ".join(f"{x}: MB, redo MB, s" for x in labels) + " |")
    print("|---|---|---|---|---|" + "---|" * len(labels))
    for title, r in have:
        b = r["build"]
        rows = b["vector_chunks"] + b["link_chunks"] + b["upper_rows"]
        print(f"| {title} | {n(rows)} | {b['save_ms'] / 1000:.1f} | "
              f"{mb(b['stored_bytes'])} | {min(r['load']['load_s']):.1f} | " +
              " | ".join(f"{mb(c['ckpt_bytes'])}, {mb(c['redo_bytes'])}, "
                         f"{c['ckpt_ms'] / 1000:.1f}" for c in changes(r)) + " |")


def main():
    runs = load(sys.argv[1])
    datasets = [("fashion-lnk262144", "fashion-mnist 784"),
                ("nytimes-lnk262144", "nytimes 256"),
                ("sift-lnk262144", "sift 128"),
                ("uniform1m-lnk262144", "uniform 768")]
    print("### Write set at the default layout\n")
    write_set(runs, datasets)
    for prefix, title in (("sift", "sift 128"), ("nytimes", "nytimes 256"),
                          ("uniform1m", "uniform 768")):
        targets = (64, 2112, 8448, 262144)
        if not any(f"{prefix}-lnk{t}" in runs for t in targets):
            continue
        print(f"\n### Layouts built: {title}\n")
        layouts(runs, prefix, targets)
        print(f"\n### Link bytes written per change: {title}\n")
        link_bytes(runs, prefix, targets)
    print("\n### Whole layouts: sift 128\n")
    whole(runs, [("sift-lnk262144", "4 MB vector chunks, 256 KB link chunks (default)"),
                 ("sift-vec1m", "1 MB vector chunks, 256 KB link chunks"),
                 ("sift-lnk64", "4 MB vector chunks, one node per link row"),
                 ("sift-pernode", "one node per row, vectors and links")])
    print("\n### Vector chunks\n")
    vectors(runs, [("sift-lnk262144", "sift 128", "4 MB"),
                   ("sift-vec1m", "sift 128", "1 MB"),
                   ("nytimes-lnk262144", "nytimes 256", "4 MB"),
                   ("nytimes-vec1m", "nytimes 256", "1 MB")])
    return 0


if __name__ == "__main__":
    sys.exit(main())
