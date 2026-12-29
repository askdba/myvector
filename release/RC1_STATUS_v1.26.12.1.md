# RC1 Status - v1.26.12.1

RC tag: `v1.26.12.1-rc1` (to be pushed on the merge commit of the release preparation)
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
