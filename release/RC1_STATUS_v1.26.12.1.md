# RC1 Status - v1.26.12.1

RC tag: `v1.26.12.1-rc1`, pushed 2026-12-29 on `039cc3f` (`main` after PR #389). The sections up to
"Not done before the tag" record the state before the tag; "After the tag" records what ran on it.
Source under test: `dbc1905` (`main` after PR #388, the last code change). The release
preparation on top of it changes documents only (`CHANGELOG.md` and files under `release/`).
Final release tag: `v1.26.12.1`
Previous release: `v1.26.12`
Date: 2026-12-29

A patch release for the security fix of #387 (PR #388). It also carries what was merged since
v1.26.12: the listener heartbeat fix (#358, PR #375), the Percona Server 8.4 build and gate job
(#359, PR #376), a documentation sweep (PR #377) and the security policy (PR #386). The first
three were in the `v1.26.12-rc3` prerelease, which did not become a release; #388 was not.

One release candidate comes first: its images carry the tag as a suffix and can be tested
without moving the public tags. The earlier patch releases differ here (v1.26.5.1 had no
candidate, v1.26.5.2 had one).

Gate policy: MySQL 26.10 is **blocking**, as for v1.26.12.

## Local pre-release gate (artifacts built from `dbc1905`, aarch64, Docker)

- Component builds for mysql-8.4.8, mysql-9.7.0 and mysql-26.10.0, one after the other from a
  plain copy of the tree: all built. `scripts/check-component-symbols.sh` passes on each.
- `./scripts/pre-release-test.sh` (8.4 + 9.7): **109 passed, 0 failed, 11 skipped**, exit 0.
- `./scripts/pre-release-test.sh 26.10`: **55 passed, 0 failed, 5 skipped**, exit 0.
- The same totals as on the commits of v1.26.12 and `v1.26.12-rc3`. The skips are the standing
  ones: `myvector_max_vector_dim` (plugin-only variable, and its DDL check on 8.4), two
  `myvector_construct` parser notes, crash injection (needs a debug build).
- `scripts/test-index-admin-privilege.py` on the same three components (`mysql:8.4`, `mysql:9.7`,
  `mysql:26.10`): passed on each.

## CI on `dbc1905`

| Workflow | Result |
|----------|--------|
| MyVector CI ([run 52550942846](https://github.com/askdba/myvector/actions/runs/52550942846)) | success |
| Pre-release gate ([run 52550942825](https://github.com/askdba/myvector/actions/runs/52550942825)) | success: 8.4, 9.7, 26.10, and the non-blocking `gate (percona-8.4)` |
| Integration scripts ([run 52550942865](https://github.com/askdba/myvector/actions/runs/52550942865)) | success: plugin 8.4, component 8.4 / 9.7 / 26.10. This run includes `scripts/test-index-admin-privilege.py`, the test of the security fix. |

The 26.10 jobs are still marked non-blocking in `ci.yml` and `pre-release-gate.yml`; they were
checked by name and passed.

## Not done before the tag

- Benchmarks. The `myvectorbench` workflow runs on the tag.
- The concurrent stress gate.
- A release checklist file: this status file and the release notes are the record.

## After the tag (2026-12-29)

Tag `v1.26.12.1-rc1` → `039cc3f68d7b1951202c430a08e266b688052e1a`. `git diff --name-only dbc1905
039cc3f` lists `CHANGELOG.md` and two files under `release/`. MyVector CI on the tagged commit
([run 52619493451](https://github.com/askdba/myvector/actions/runs/52619493451)): success.

### Release and images

- `release.yml` ([run 52619530004](https://github.com/askdba/myvector/actions/runs/52619530004)):
  success, all twelve build jobs and the release step. The release is a **prerelease** with
  twelve archives and `checksums.txt`; v1.26.12 is still the latest release. Downloaded:
  `sha256sum -c checksums.txt` reports `OK` for all twelve.
- `docker-publish.yml` ([run 52620932274](https://github.com/askdba/myvector/actions/runs/52620932274)),
  dispatched by `release.yml` on the tag: success for all six images. Every job printed
  `Image tag suffix: '-v1.26.12.1-rc1'`, and `Tag and push latest` was skipped in all three
  plugin jobs.
- The twelve tags exist on GHCR, each with `-v1.26.12.1-rc1`: `mysql8.0`, `mysql8.0.46`,
  `mysql8.4`, `mysql8.4.13`, `mysql9.7`, `mysql9.7.4`, `mysql8.4-component`,
  `mysql8.4.13-component`, `mysql9.7-component`, `mysql9.7.4-component`, `mysql26.10`,
  `mysql26.10.0`. There is no `latest-v1.26.12.1-rc1`.
- The public tags did not move: the manifest digests of the 14 public tags (`latest`, the
  twelve names above without the suffix, and `mysql26.7`) were fetched before the tag and after
  the publish and are identical.

### Smoke tests (arm64)

- `TAG_SUFFIX=-v1.26.12.1-rc1 ./scripts/smoke-published-images.sh`: all six images OK.
- The downloaded arm64 archives, each in the stock `mysql:<release>` image of its name:
  component 8.4.13, 9.7.4 and 26.10.0 `smoke-component.sh` (no warning), `test-ef-search.py`,
  `test-online-dml.py`, `test-online-updates-idle.py` and `test-index-admin-privilege.py`
  passed; plugin 8.0.46, 8.4.13 and 9.7.4 `test-ef-search.py`, `test-online-dml.py` and
  `test-index-admin-privilege.py` passed, and `test-online-updates-idle.py` on 8.4.13. 25 runs,
  none failed.
- Not run: the amd64 archives and images by hand (the release run tests each build output on
  its own architecture, and the publish run smoke-tests both architectures before it pushes).

### The security fix on the published images (#387)

Checked by hand on each of the six candidate images, with an account that has no privileges
(`CREATE USER` only) and a three-row HNSW index built by `root`:

- `MYVECTOR_ADMIN` is listed by `SHOW PRIVILEGES`.
- `SELECT myvector_search_open_udf(...)` with `status`, `drop`, `build` and `load` as that
  account: each refused with `requires the MYVECTOR_ADMIN privilege`. `CALL
  mysql.MYVECTOR_INDEX_DROP` as that account: denied. The index answered the same search
  afterwards.
- `root`: `MYVECTOR_INDEX_STATUS` and `MYVECTOR_INDEX_BUILD` work as before.
- After `GRANT MYVECTOR_ADMIN ON *.* TO` the account its direct call answers; after `REVOKE` it
  is refused again.
- The same checks on the v1.26.12 images `mysql9.7-component` and `mysql8.4` fail, as
  expected: there the account's direct `status`, `drop`, `build` and `load` calls succeed.

### Upgrade from v1.26.12 on the same data directory

For `mysql9.7-component`, `mysql8.4-component` and `mysql8.4` (plugin): a container of the
published v1.26.12 image with a data volume, `myvector.cnf` as in the quick start, an HNSW
index built by `root`; then the container replaced by one of the candidate image on the same
volume. Nothing else was done: the install script was not run again.

- The server started, and the library in the plugin directory is the candidate's.
- `MYVECTOR_INDEX_LOAD` of the index: `SUCCESS`, and the search answers as before.
- All the checks of the section above pass: the privilege is registered, the account without
  privileges is refused, `root`'s procedures work.
- The plugin images write `VectorIndexCollection::get() index not found` to the error log on
  the first build of an index; the v1.26.12 image does the same.
- Not tested: an upgrade from an earlier release, an `online=Y` or `storage=innodb` index, a
  replica, procedures installed by an account without `SUPER`.

### Benchmark on the tag ([run 52619530002](https://github.com/askdba/myvector/actions/runs/52619530002))

Plugin 8.4, component 9.7 and component 26.7 passed. Component 8.4 failed the first attempt
on one metric, ANN p99 latency (0.878 → 1.982 ms, threshold +30%), on an AMD EPYC 9V74 against
a baseline from an EPYC 7763; its other metrics were within the thresholds (index build
+10.9%, insert throughput −5.3%, ANN queries per second −15.3%, recall@10 0.98). The re-run of
that cell passed. Baseline and run come from different CPUs (#364): on the v1.26.12 tag this
cell failed once on the same CPU, on insert throughput, and on `v1.26.12-rc3` the 26.7 cell
failed once on this metric on the same CPU; both passed when run again.


## `v1.26.12.1` final (2026-12-29)

Tag `v1.26.12.1` on `d5281ba8c67d2d45ba7a7018183b90adfba5dd11`. Against rc1 it changes this file
only (#390); MyVector CI passed on the tagged commit
([run 52628088577](https://github.com/askdba/myvector/actions/runs/52628088577)).

- `release.yml` ([run 52628112692](https://github.com/askdba/myvector/actions/runs/52628112692)):
  success. The release is final and the latest release, with twelve archives and
  `checksums.txt`; downloaded, `sha256sum -c checksums.txt` reports `OK` for all twelve. The
  release page has the generated list of changes, and above it, added by hand, a summary of
  the security fix and the upgrade notes.
- The files in the six `linux-arm64` archives (libraries, SQL scripts, `myvector.json`) are
  byte for byte those of the rc1 archives, so the tests of rc1 above were not repeated on them.
- `docker-publish.yml` ([run 52629436363](https://github.com/askdba/myvector/actions/runs/52629436363)):
  success, no retry. `latest`, `mysql8.0`, `mysql8.4`, `mysql9.7`, `mysql8.4-component`,
  `mysql9.7-component`, `mysql26.10` and the six tags with the full MySQL release moved;
  `mysql26.7` did not change; the `-v1.26.12.1-rc1` tags are as they were.

| Image tag | Digest of the multi-arch image, v1.26.12 → v1.26.12.1 |
|-----------|--------------------------------------------------------|
| `latest` | `2593b49d6057` → `sha256:747209717b0f3ed5bd6217608ea593c9bd1454933c31c6f489d3baf35ef49175` |
| `mysql8.0`, `mysql8.0.46` | `224fa12ea0d1` → `sha256:bb4b0c8f2071c519572534cbbcbe2b7438ef4111fc69742bdecc5c1603450840` |
| `mysql8.4`, `mysql8.4.13` | `fae1ec4c0f1b` → `sha256:631944823423622aa75e3576fe40f2c85f0fea9597c9f92f2947bf7550723de1` |
| `mysql9.7`, `mysql9.7.4` | `fa90a4a5cc2f` → `sha256:8fefa41c79fe82cb256d0499af77147e46b28b35d7fa2384de6570f26420c50f` |
| `mysql8.4-component`, `mysql8.4.13-component` | `82056e472baa` → `sha256:00991ff62ff5d9ad504051c25e9bbde3648772feb4301daa2a875aa0b4dbf4e7` |
| `mysql9.7-component`, `mysql9.7.4-component` | `da038561332b` → `sha256:f5e7a23776ef8d5379ba8335a9522a1c06d55fe917775faf92e675d0bf9a4b62` |
| `mysql26.10`, `mysql26.10.0` | `54c86c74eb7b` → `sha256:c9a8aa184fb096aa8a03897c537bc92c8e075260ad598fd1b9ff70a5e2e8afbe` |

The tags with the full MySQL release are not release-specific: `mysql8.4.13` was the v1.26.12
image until this release. To stay on one MyVector release, use the digest.

### Smoke tests on the public tags (arm64)

- `./scripts/smoke-published-images.sh`: all six images OK. It pulls by tag; each pull reported
  the digest in the table above.
- `./scripts/test-online-updates.sh ghcr.io/askdba/myvector:mysql8.4`: passed.
- The checks of "The security fix on the published images" above, on the six public tags and
  on `latest`: all passed.
- The upgrade of "Upgrade from v1.26.12 on the same data directory" above, from the v1.26.12
  images (by digest) to the public tags `mysql9.7-component`, `mysql8.4-component` and
  `mysql8.4`: the same result. The library in each of these three images has the checksum of
  the one in the rc1 image.
- Not run: the images on amd64.

### Benchmark on the tag ([run 52628112569](https://github.com/askdba/myvector/actions/runs/52628112569))

All four cells passed on the first attempt.

## Not done

- The amd64 archives and images by hand.
- The concurrent stress gate.
- An upgrade from a release before v1.26.12, or of an `online=Y` or `storage=innodb` index, or
  with a replica.

## Decision

Go for rc1 and for the final tag, both on 2026-12-29, under the maintainer's instruction to
publish this patch release. No soak period: the candidate was tested for about an hour before
the final tag. **`v1.26.12.1` is released.**
