# RFC-005 D2 result files

Raw output of `scripts/bench-innodb-storage.py` (`storage=innodb` only), read by
`scripts/bench-innodb-storage-d2-report.py`; the report is
`docs/RFC-005-D2-LINK-LAYOUT.md`.

- `<dataset>-lnk<link chunk bytes>.json`: the dataset at that link chunk target
  (262144 is the default; 64 is one node per row, 2112 is 16 nodes, 8448 is 64).
- `<dataset>-vec1m.json`: 1 MB vector chunks, default link chunks.
- `sift-pernode.json`: one node per row for vectors and links.

fashion, nytimes and sift are the ann-benchmarks HDF5 files, run with
`--changes heldout` (fashion with `--holdout 0.4`); `uniform1m` is the synthetic
1,000,000 × 768 tier with uniform random changes.

Component built from `main` at 72c0327 (the build of #332). MySQL 8.4.13.
Host: OCI Ampere A1, 16 cores, 94 GB.
