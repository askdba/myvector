# RC1 Status - v1.26.12

RC tag: `v1.26.12-rc1` — **not pushed yet**; this file records the state before the tag.
Source under test: `b207d65` (`main` after PR #360, the last code change). The commits after it
change documents only (`git diff --stat b207d65 <tag commit>` lists `CHANGELOG.md` and files
under `release/`); the tag goes on the last of them. The gates had passed on `811bc26` (after
PR #350) before; they were run again on `b207d65`, and the figures below are from that run.
The upgrade test and the benchmarks were not repeated: PR #360 changes only what a replica in
replicated mode does after an index is moved to files.
Final release tag: `v1.26.12`
Date: 2026-12-24

Gate policy: MySQL 26.10 is **blocking** for this RC.

## Local pre-release gate (artifacts built from `b207d65`, aarch64, Docker)

- Component builds for mysql-8.4.8, mysql-9.7.0 and mysql-26.10.0: all built.
  `scripts/check-component-symbols.sh` passes on each (no `mysql_service_` placeholder exported).
- `./scripts/pre-release-test.sh` (8.4 + 9.7): **109 passed, 0 failed, 11 skipped**, exit 0.
- `./scripts/pre-release-test.sh 26.10`: **55 passed, 0 failed, 5 skipped**, exit 0.
- Skips on 8.4 and 9.7 are the standing ones: `myvector_max_vector_dim` (plugin-only variable,
  and its DDL check on 8.4), two `myvector_construct` parser notes, crash injection (needs a
  debug build). No lifecycle check (3.4, 3.5, 3.9, 3.10) was skipped there.
- 26.10 has the same standing skips and no lifecycle skip. (In the run on `811bc26` its "build
  during a binlog backlog" check did not reach the overlap and was skipped; this time it ran.)

## CI on `b207d65`

| Workflow | Result |
|----------|--------|
| MyVector CI ([run 51645286865](https://github.com/askdba/myvector/actions/runs/51645286865)) | success: plugin builds and tests 8.0 / 8.4 / 9.7, component builds and tests 8.4 / 9.7 / 26.10, unit tests, lint |
| Pre-release gate ([run 51645286882](https://github.com/askdba/myvector/actions/runs/51645286882)) | success: 8.4, 9.7, 26.10 |
| Integration scripts ([run 51645286828](https://github.com/askdba/myvector/actions/runs/51645286828)) | success: plugin 8.4, component 8.4 / 9.7 / 26.10 |

The 26.10 jobs are still marked non-blocking in `ci.yml` and `pre-release-gate.yml`; they were
checked by name and passed.

## Upgrade from v1.26.9 (manual, run once)

On the published v1.26.9 image `mysql8.4-component` (MySQL 8.4.11, arm64), with an `online=Y`
index and its binlog listener running, and a component built from `main` at `0428490`. The
steps and what was seen are in the release notes ("Component: upgrading a v1.26.9
installation"). In short: the v1.26.9 uninstall script ended without an error; the server has to
be restarted after the library is replaced, or it keeps running the v1.26.9 code; an online
index written by v1.26.9 was missing a row and has to be rebuilt. To be run again with the RC's
own library.

## Benchmark

### `myvectorbench` workflow on `main` at `811bc26` ([run 51527833828](https://github.com/askdba/myvector/actions/runs/51527833828)), against the v1.26.9 baselines

| Cell | index build (s) | insert QPS | KNN QPS | KNN p99 (ms) | Compare |
|------|-----------------|------------|---------|--------------|---------|
| plugin 8.4 | 2.749 → 3.915 (+42.4%) | 3840 → 3247 | 12.98 → 127.9 | 80.0 → 9.3 | **FAIL** (index build) |
| component 8.4 | 2.786 → 3.448 (+23.7%) | 3812 → 4004 | 5.9 → 173.9 | 173.2 → 6.4 | pass |
| component 9.7 | 2.671 → 2.996 (+12.1%) | 3844 → 4590 | 5.7 → 324.7 | 191.7 → 3.6 | pass |
| component 26.7 | 2.357 → 3.577 (+51.8%) | 4397 → 3765 | 6.4 → 248.7 | 161.8 → 4.5 | **FAIL** (index build) |

Plugin 8.4 also: recall@10 0.9778 → 0.98, ANN QPS 14 → 1072, ANN p50 71.4 → 0.8 ms. The
component baselines have no ANN or recall figures to compare with. The workflow still runs
26.7, not 26.10.

**Open: index build time on the x86 runners.** It is above the baseline in all four cells, and
over the threshold in two. On one arm64 machine the same benchmark (10,000 synthetic rows,
component, MySQL 8.4, the current harness for both libraries) gives the opposite:

| Library | index build (s), runs |
|---------|-----------------------|
| v1.26.9 | 6.77, 6.38 (and 6.32, 6.34, 6.37 with the v1.26.9 harness) |
| `main` at `811bc26` | 4.75, 4.90, 4.76 |

So on arm64 the build is about 25% faster than v1.26.9, and nothing here says why the x86
runners show it slower: the baselines are three months old and from other runner instances, and
no v1.26.9 library was measured on an x86 runner in this round. A run of both libraries on one
x86 runner would settle it. Not explained yet; to be decided before the final tag.

### 26.10 (manual, aarch64; no baseline exists, this is the first figure)

`python3 scripts/myvectorbench.py --mysql-version 26.10 --build-path component --ann-gate
--artifact-dir dist/component-26.10 --output results/rc1-bench-component-26.10.json`: index build
4.78 s, insert 3527 QPS, KNN 188.5 QPS (p99 5.6 ms), ANN 941.7 QPS (p50 1.0 ms, p99 1.6 ms),
recall@10 0.98.

### 8.4 and 9.7 (manual, aarch64; another machine than the baselines')

| Cell | index build (s) | insert QPS | KNN QPS | KNN p99 (ms) |
|------|-----------------|------------|---------|--------------|
| component 8.4 | 4.852 | 3463 | 121.8 | 8.5 |
| component 9.7 | 4.818 | 3536 | 190.0 | 5.4 |

## Not done before the tag

- Release workflow, image publish and image smoke tests: they run on the tag (checklist
  sections 3 and 6). `v1.26.12-rc1` is the first tag published as a prerelease with suffixed
  image tags (PR #352); a dry run of `docker-publish.yml` built and smoke-tested all six images
  ([run 51416099775](https://github.com/askdba/myvector/actions/runs/51416099775)).
- Concurrent stress gate (optional for RC1).
- The upgrade run with the RC's own library.

## Decision

Not taken. The tag is the maintainer's to push.
