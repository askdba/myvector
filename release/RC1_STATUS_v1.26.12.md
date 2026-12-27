# RC1 Status - v1.26.12

RC tag: `v1.26.12-rc1`, pushed 2026-12-25 on `6d96247` (`main`). The sections up to "Benchmark"
record the state before the tag; "After the tag" records what ran on it.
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

## After the tag (2026-12-25)

Tag `v1.26.12-rc1` → `6d96247310e4c8e762bcafefc0c65ba3f1ed6f32`. `git diff --name-only b207d65
6d96247` lists `CHANGELOG.md` and three files under `release/`.

### Release and images

- `release.yml` ([run 51723952815](https://github.com/askdba/myvector/actions/runs/51723952815)):
  success. The GitHub release is a **prerelease**; v1.26.9 is still the latest release. Assets:
  `myvector-component-mysql8.4.8-linux-amd64.tar.gz`,
  `myvector-component-mysql9.7.0-linux-amd64.tar.gz`, `checksums.txt`.
- One job of it failed: `Build Plugin (in-tree)` for 9.7.0, at MySQL's own CMake configuration
  (`cmake/curl.cmake`), before MyVector is compiled. The job is `continue-on-error` and nothing
  it builds is attached to the release; the plugin for 9.7 builds and passes its tests in
  MyVector CI and in the image publish. The 9.7.0 leg replaced 9.0.0 after v1.26.9 and had not
  run on a tag before. To be fixed or removed before the final tag.
- `docker-publish.yml` ([run 51724433174](https://github.com/askdba/myvector/actions/runs/51724433174)),
  dispatched by `release.yml` on the tag: success for all six images. Every job printed
  `Image tag suffix: '-v1.26.12-rc1'`, and `Tag and push latest` was skipped.
- The twelve tags exist on GHCR: `mysql8.0`, `mysql8.0.46`, `mysql8.4`, `mysql8.4.13`,
  `mysql9.7`, `mysql9.7.4`, `mysql8.4-component`, `mysql8.4.13-component`, `mysql9.7-component`,
  `mysql9.7.4-component`, `mysql26.10`, `mysql26.10.0`, each with `-v1.26.12-rc1`.
- The public tags did not move: the manifests of `latest`, `mysql8.0`, `mysql8.4`, `mysql9.7`,
  `mysql8.4-component`, `mysql9.7-component` and `mysql26.7` were fetched before the tag and
  after the publish and are identical. `mysql26.10` and `mysql8.4.13` without the suffix do not
  exist.

### Smoke tests on the RC images (arm64)

- `TAG_SUFFIX=-v1.26.12-rc1 ./scripts/smoke-published-images.sh`: all six passed.
- `smoke-readme.sh` on `mysql26.10.0-v1.26.12-rc1` and `mysql9.7-v1.26.12-rc1`: passed.
- `test-online-updates.sh` on `mysql8.4-v1.26.12-rc1`: passed.
- `mysql8.4-component-v1.26.12-rc1` (MySQL 8.4.13): the six procedures of checklist section 6
  and the four tables of the `myvector` schema are there.
- Not run: the images on amd64 (the publish workflow smoke-tests both architectures before it
  pushes).

### Upgrade from v1.26.9 with the RC's library (run twice, same result)

Published v1.26.9 image `mysql8.4-component` (MySQL 8.4.11, arm64), `gtid_mode = ON`, one
`online=Y` HNSW index with its listener running and one HNSW index that is not online; the
component built from the tag for mysql-8.4.11. (The release archives are for 8.4.8 on amd64,
so they could not be used on this image.) By the steps of the release notes:

- The v1.26.9 uninstall script ended without an error with the listener running; no component
  was left registered.
- After the library was replaced, the server restarted and the RC's install script run,
  `myvector_binlog_stop` is registered: the new library is the one loaded.
- The online index written by v1.26.9 loaded with all its rows, including the one inserted
  after its last build. In the run before the tag that row was missing, so the advice to
  rebuild every online index stands.
- `MYVECTOR_INDEX_BUILD` of the online index and `MYVECTOR_INDEX_LOAD` of the other succeeded,
  and both answered. A row inserted afterwards was in the online index within seconds, and
  after another restart. The index that is not online needs `MYVECTOR_INDEX_LOAD` after each
  restart, as before.
- Error log: two lines, both MySQL's report that a connection without a client session ended
  (`MY-001159 Got timeout reading communication packets`, `MY-001158 Got an error reading
  communication packets`), at the times the binlog listener's connection was closed. Nothing
  from MyVector.
- Not tested: 9.7, x86_64, a replica, a real ERROR 3540.

### Benchmark on the tag ([run 51723952721](https://github.com/askdba/myvector/actions/runs/51723952721))

| Cell | index build (s), baseline → RC | Runner CPU | Compare |
|------|-------------------------------|------------|---------|
| plugin 8.4 | 2.75 → 3.26 (+18.6%) | Intel Xeon Platinum 8573C | pass |
| component 8.4 | 2.79 → 3.47 (+24.5%) | AMD EPYC 7763 | pass |
| component 9.7 | 2.67 → 1.93 (−27.7%) | AMD EPYC 9V45 | pass |
| component 26.7 | 2.36 → 3.48 (+47.6%) | AMD EPYC 7763 | **FAIL** (index build) |

recall@10 is 0.98 in every cell; ANN QPS 1264 to 2974.

**What this says about the open point.** The four cells of one run were given three different
CPU models, and the baselines do not record theirs. The same component code built the index
in 1.93 s on one runner and 3.47 s on another, a larger difference than the one being judged.
So the workflow's comparison with the baselines is not between like machines, and neither
this run nor the one on `main` shows that the build is slower on x86. It does not show the
opposite either: both libraries on one x86 machine are still to be measured before the final
tag.

### v1.26.9 and `v1.26.12-rc1` on the same x86 runner ([run 51896294207](https://github.com/askdba/myvector/actions/runs/51896294207))

One job builds both components (mysql-8.4.8) and runs the benchmark of the RC's harness on
each, alternating, three times; two such jobs ran, on two CPU models.

| Runner CPU | v1.26.9 index build (s) | rc1 index build (s) | Change | insert QPS, v1.26.9 → rc1 |
|------------|-------------------------|---------------------|--------|---------------------------|
| AMD EPYC 9V45 | 1.59, 1.51, 1.57 | 1.91, 1.90, 1.87 | about +21% | 7120, 6988, 6625 → 7009, 6797, 6757 |
| AMD EPYC 9V74 | 2.30, 2.42, 2.27 | 3.00, 3.00, 2.97 | about +28% | 4588, 4510, 4419 → 4672, 4352, 4653 |

Brute-force KNN: 13–15 QPS → 211–329 QPS. rc1 recall@10 0.98 and ANN QPS 1535–3000 (v1.26.9's
component has no query rewrite, so no ANN figure to compare).

**This settles the open point: on x86 the index build is slower than v1.26.9, by about 20% to
28% in this benchmark,** and faster on arm64 (above). The cause was isolated afterwards (below); the release
notes state the figures. Whether it is acceptable for the final release is the maintainer's
decision.

### Cause of the x86 slowdown ([run 51934874953](https://github.com/askdba/myvector/actions/runs/51934874953))

One x86 runner builds four components (against mysql-8.4.8, as the benchmark workflow does;
the server is the `mysql:8.4` image, 8.4.13) and benchmarks them alternately, three times: v1.26.9, `v1.26.12-rc2`, rc2 without the fill of a node's links from pruned candidates
(`keepPrunedConnections`, `include/hnswdisk.h`), and rc2 without the vectorization pragma on
the scalar distance loops (`include/space_l2.h`, `include/space_ip.h`). Index build time,
median of three, and its change against v1.26.9 on that runner:

| Runner CPU, rows | v1.26.9 | rc2 | rc2 without the fill | rc2 without the pragma |
|------------------|---------|-----|----------------------|------------------------|
| AMD EPYC 9V74, 10,000 | 2.40 s | 3.03 s (+26%) | 2.40 s (0%) | 3.15 s (+31%) |
| AMD EPYC 7763, 10,000 | 2.71 s | 3.53 s (+30%) | 2.75 s (+1%) | 3.56 s (+31%) |
| AMD EPYC 9V45, 50,000 | 13.89 s | 15.54 s (+12%) | 13.30 s (−4%) | 16.11 s (+16%) |

**In this benchmark (L2, 128 dimensions, the component on MySQL 8.4) the denser graphs account
for the whole x86 slowdown:** without the fill, rc2 builds as fast as v1.26.9. This does not
rule out other changes that are slower and faster by amounts that cancel, and it says nothing
about other metrics, dimensions or the plugin, which were not measured.
The pragma changes nothing measurable on x86: the L2 distance for 128 dimensions runs
hnswlib's hand-written SSE function in every one of the four libraries. The 50,000-row job is
noisier (rc2's three runs: 19.5, 15.5 and 14.8 s; the first round was the slowest for every
library).

What the denser graphs buy in this benchmark (random vectors, the benchmark's `ef_search`):
recall@10 is 0.98 with and without the fill at 10,000 rows, and 0.914 against 0.900 at 50,000
rows. The larger gain measured for the change itself was on fashion-mnist-784 (release notes).
Insert throughput does not differ between the four beyond run-to-run variation, nor do ANN
queries per second between the three rc2 builds (v1.26.9's component has no ANN figure).

## `v1.26.12-rc2` (2026-12-26)

Tag `v1.26.12-rc2` on `5ba8526f5f982f3cb38e7050e9d69292d6bd0f6f`. Against rc1 it changes no
product source: the release workflow and its archives (#369, which also adds one package to
`scripts/build-plugin-8.4-docker.sh` and removes the unused `scripts/build-release.sh`),
release documents (#362, #367, #368), an RFC document (#281) and stored benchmark dashboard
results (#366). The gates on
`b207d65` above therefore still describe the code; on the tagged commit **MyVector CI**
([run 51909863075](https://github.com/askdba/myvector/actions/runs/51909863075)) and
**Integration scripts** ([run 51909863011](https://github.com/askdba/myvector/actions/runs/51909863011),
plugin 8.4, component 8.4, 9.7 and 26.10) passed.

### Release and images

- `release.yml` ([run 51916958787](https://github.com/askdba/myvector/actions/runs/51916958787)):
  success, all twelve build jobs and the release step. The release is a prerelease with
  twelve archives and `checksums.txt`; v1.26.9 is still the latest release. Downloaded:
  `sha256sum -c checksums.txt` reports `OK` for all twelve.
- `docker-publish.yml` ([run 51917686546](https://github.com/askdba/myvector/actions/runs/51917686546)):
  success. The twelve tags ending in `-v1.26.12-rc2` exist; `Tag and push latest` was skipped
  in all three jobs; the manifests of `latest`, `mysql8.0`, `mysql8.4`, `mysql9.7`,
  `mysql8.4-component`, `mysql9.7-component` and `mysql26.7` are the same before and after.

### Smoke tests (arm64)

- `TAG_SUFFIX=-v1.26.12-rc2 ./scripts/smoke-published-images.sh`: all six passed.
- Each downloaded `linux-arm64` archive in the stock `mysql:<release>` image: the component
  for 8.4.13, 9.7.4 and 26.10.0 passes `smoke-component.sh` (no warning) and
  `test-ef-search.py`; the plugin for 8.0.46, 8.4.13 and 9.7.4 passes `test-ef-search.py` and
  `test-online-dml.py`.
- The `linux-amd64` archives were not loaded by hand (no x86 machine here). Their evidence is
  the release run, which ran these tests (and, for the component, `test-online-dml.py` too,
  which the check by hand above left out) on each job's build output and then packed that
  output; it does not unpack and test the archive itself.

### Benchmark on the tag ([run 51916958746](https://github.com/askdba/myvector/actions/runs/51916958746))

Failed in two of four jobs, on index build time against the v1.26.9 baselines only: plugin 8.4
2.749 s → 3.547 s (+29.0%), component 26.7 2.357 s → 3.468 s (+47.2%). Component 8.4 and 9.7
stayed within the threshold, and so did every other metric that was compared. Recall and the ANN
figures were compared for the plugin only: all three component comparisons (8.4, 9.7, 26.7)
show `N/A` for them. rc2's code is rc1's, so this is no new change. It is
consistent with the x86 slowdown measured above, but that measurement covers the component on
MySQL 8.4 only: for the plugin and for 26.7 there is no same-runner pair, and these figures
compare against baselines whose CPU model was not recorded (#364).

### Not repeated for rc2

The upgrade from v1.26.9 and `test-online-updates.sh` were run on rc1 and not again: the
libraries are built from the same source. `smoke-readme.sh` did run on rc2, as part of
`smoke-published-images.sh` (above) for its six images and in the publish run's own smoke
steps; the separate runs by hand on `mysql26.10.0-…` and `mysql9.7-…` were not repeated.

### Closed by rc2

The in-tree plugin job that failed on the rc1 tag (#363) no longer exists: #369 replaced it
with the six plugin jobs, and all six passed on the rc2 tag.

## `v1.26.12` final (2026-12-26)

Tag `v1.26.12` on `0f0d0971013c796f2c84dab263f0e598be114e66`, pushed on the maintainer's
word. Against rc2 it changes documents only (#370, #371, #372, #373); MyVector CI passed on
the tagged commit.

- `release.yml` ([run 51963968898](https://github.com/askdba/myvector/actions/runs/51963968898)):
  success. The release is final and the latest release, with twelve archives and
  `checksums.txt`; downloaded, `sha256sum -c checksums.txt` reports `OK` for all twelve.
- `docker-publish.yml` ([run 51964809721](https://github.com/askdba/myvector/actions/runs/51964809721)):
  success. `latest`, `mysql8.0`, `mysql8.4`, `mysql9.7`, `mysql8.4-component` and
  `mysql9.7-component` moved; `mysql26.10` is new; `mysql26.7` did not change. The tags with
  the full MySQL release (`mysql8.0.46`, `mysql8.4.13`, `mysql9.7.4`,
  `mysql8.4.13-component`, `mysql9.7.4-component`, `mysql26.10.0`) exist.
- Smoke tests on the public tags (arm64): `./scripts/smoke-published-images.sh` passed for all
  six images; `./scripts/test-online-updates.sh ghcr.io/askdba/myvector:mysql8.4` passed.
- Not repeated on the final tag: loading the downloaded archives by hand and the upgrade from
  v1.26.9 (the product source is that of rc1 and rc2).

### Benchmark baselines and the run on the tag

Before the tag the baselines on the `benchmarks` branch were replaced by release-candidate
results (commit `7f48559`), per cell the one from the slowest runner CPU seen: plugin 8.4,
component 8.4 and component 26.7 from an AMD EPYC 7763; component 9.7 from an Intel Xeon
Platinum 8573C, because none of 15 runs of that cell landed on a 7763. The compare step
therefore no longer measures v1.26.12 against v1.26.9; that comparison is in the sections
above. Baselines and runs still come from different CPUs (#364).

`myvectorbench` on the tag ([run 51963968909](https://github.com/askdba/myvector/actions/runs/51963968909)):
index build time was within the threshold in all four cells. The first attempt failed in one
cell, component 8.4 on an AMD EPYC 9V74, on insert throughput only (3,950 → 2,727 rows/s,
−31.0%, threshold −25%); the re-run of that cell passed.

## `v1.26.12-rc3` (2026-12-26), a candidate after the release

Tag on `02c987d`: v1.26.12 plus the listener heartbeat fix (#358, PR #375, the only change in
the product source), the Percona Server 8.4 build and gate job (#359, PR #376) and a
documentation sweep (PR #377). It does not change v1.26.12, which stays as released and as the
latest release: on 2026-12-27 the maintainer decided not to cut a final from this candidate.
Its changes stay under Unreleased in the changelog and ship with the next release; until
then they are available as the rc3 prerelease archives and the `-v1.26.12-rc3` images.

### Before the tag

- Local pre-release gate (aarch64, components built from PR #376's head, whose tree is that of
  `aca711e`): 8.4 and 9.7 `109 passed, 0 failed, 11 skipped`; 26.10 `55 passed, 0 failed,
  5 skipped`; the symbol check passed for all three. The same totals as on the commit of
  v1.26.12.
- On `aca711e`: MyVector CI, Pre-release gate and Integration scripts green. On `02c987d`
  (documents only on top): MyVector CI green.
- The new `gate (percona-8.4)` job, x86_64, not blocking: `53 passed, 0 failed, 7 skipped`.
- v1.26.12 and `main` at `1a8195d` on the same x86 runner
  ([run 51982602615](https://github.com/askdba/myvector/actions/runs/51982602615), component
  8.4, two attempts of two jobs): index build +2.0%, −1.8%, −0.8%, +0.8%; insert throughput
  −6.7%, +0.1%, −4.6%, +4.4%; KNN within about 3%; recall 0.98. No measurable change.

### Release and images

- Release run [52002670033](https://github.com/askdba/myvector/actions/runs/52002670033):
  success. Prerelease with twelve archives and `checksums.txt`; `sha256sum -c` OK for all
  twelve; v1.26.12 stayed the latest release.
- Image run [52003643575](https://github.com/askdba/myvector/actions/runs/52003643575):
  success. The twelve `-v1.26.12-rc3` tags exist; the manifests of the 14 public tags were the
  same before and after; no suffixed `latest`.

### Smoke tests (arm64)

- `TAG_SUFFIX=-v1.26.12-rc3 ./scripts/smoke-published-images.sh`: all six images OK. This
  script does not build an index (#378).
- The downloaded arm64 archives, each in the stock `mysql:<release>` image of its name:
  plugin 8.0.46, 8.4.13 and 9.7.4 `test-ef-search.py` and `test-online-dml.py` passed, and
  `test-online-updates-idle.py` on 8.4.13; component 8.4.13, 9.7.4 and 26.10.0
  `smoke-component.sh`, `test-ef-search.py`, `test-online-dml.py` and
  `test-online-updates-idle.py` passed. In the idle test of each component the binlog dump
  session asked for a heartbeat period of 500000000 ns, kept its connection id through the
  idle stages, and the server log had no `MY-001159`.
- Not run: the amd64 archives by hand (the release run tests each build output on its own
  architecture), and the upgrade from v1.26.9.

### Benchmark on the tag ([run 52002670066](https://github.com/askdba/myvector/actions/runs/52002670066))

Plugin 8.4, component 8.4 and component 9.7 passed. Component 26.7 failed the first attempt
on one metric, ANN p99 latency (0.919 → 1.236 ms, +34.5%, threshold +30%), on an AMD EPYC
9V74 against a baseline from an EPYC 7763; every other metric of that cell was better than
the baseline (index build −12.6%, insert throughput +5.3%, ANN queries per second +21.5%).
The re-run of that cell passed.

## Not done

- Concurrent stress gate (optional for RC1).
- The upgrade on 9.7 or x86_64, or with a replica.
- `mysql26.10` in the benchmark workflow (it still runs 26.7).

## Decision

Go for RC1: the tag was pushed on the maintainer's word on 2026-12-25. rc2 followed on
2026-12-26, also on the maintainer's word. The final `v1.26.12` followed on 2026-12-26 on the maintainer's word, with the index build
time on x86 accepted as documented (its cause is known, above) and no soak period beyond the
day between rc1 and the final. The in-tree plugin job of `release.yml`,
open after rc1, is closed by rc2 (above).
