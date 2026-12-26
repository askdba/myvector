# RC1 Checklist - v1.26.12

Target RC: `v1.26.12-rc1`
Previous release: `v1.26.9`
RC1 tag planned: 2026-12-25. The final `v1.26.12` tag follows the RC soak and is not part of this checklist.
Policy: minor line. Indexes stored in InnoDB (RFC-005, component only; replicated mode
experimental), filtered search, the query rewrite on component builds, online-update and crash
fixes, and MySQL 26.10 Innovation support (component only) in place of 26.7.
26.10 is a **blocking** gate for this RC, as 26.7 was for v1.26.9: any 26.10 failure = No-Go.

CI treats 26.10 as non-blocking (`continue-on-error` on `build-component-26-10` and
`test-component-26-10` in `ci.yml`, `blocking: false` in `pre-release-gate.yml`), so a green
workflow does not prove the 26.10 jobs passed. Open each run and read the 26.10 job's own result.

## 1) RC1 scope lock

- [ ] Confirm release scope is `v1.26.9..HEAD` on `main`:
  ```bash
  git fetch origin --tags
  git log v1.26.9..origin/main --no-merges --oneline | wc -l
  ```
- [ ] RFC-005 scope is as decided: Phases 0, 1a, 1b, 2, 2b and the Phase 3 measurements;
  replicated mode labelled experimental; Group Replication refused in replicated mode (PR #346); `storage=file` the default; no plugin port.
- [ ] RFC-005 Phase 2b's fifth part (replicas write `online=Y` indexes to their own files
  after a move to files) is in (PR #360), and the release notes say so under "Replicated mode".
- [ ] RFC-005 Phase 2c (catch-up in memory on followers) is in (PR #350): the release notes
  ("Replicated mode" under Added, "Replica freshness" under Known limitations) and
  `docs/RFC-005-INNODB-INDEX-STORAGE.md` describe it as built, for `online=Y` indexes.
- [ ] No open PR that is meant for this release is unmerged (`gh pr list --base main`).
- [ ] The behaviour changes in `release/RELEASE_NOTES_v1.26.12.md` ("Upgrade notes / behaviour
  changes") are accepted for a minor release.
- [ ] Hard freeze active (only blocker fixes allowed).

## 2) Branch and tag prep

- [ ] Verify `main` is clean and CI is green.
- [ ] `CHANGELOG.md` has the release's entries under `## [1.26.12] - TBD`, below an empty
  `## [Unreleased]` (done in PR #353); the date replaces `TBD` at the final tag.
- [ ] `release/RELEASE_NOTES_v1.26.12.md` keeps "Release date: TBD" for the RC.
- [ ] Record the commit SHA of `main` that the gates run on in `RC1_STATUS_v1.26.12.md`. If
  commits that change documents only follow it, the tag goes on the last of them, the head of
  `main`: check that `git diff --stat <gate SHA> origin/main` lists no file outside `release/`,
  `docs/`, `CHANGELOG.md` and `CLAUDE.md`. That commit's SHA cannot be written into a file it
  contains: it is the tag itself, and goes into the status file with the post-tag update.
- [ ] Create and push RC tag (**only after the pre-tag checks of section 3 and sections 4-5
  pass and Go/No-Go is recorded**; the checks under "After the RC tag is pushed" in section 3,
  and sections 6 and 7, come after the tag). Tag the head of `main` as fetched, not whatever is checked
  out:
  ```bash
  git fetch origin
  git diff --stat <gate SHA> origin/main   # documents only, or the gates run again
  git rev-parse origin/main                # the commit that is tagged
  git tag -a v1.26.12-rc1 -m "Release candidate 1 for v1.26.12" <that SHA>
  git push origin v1.26.12-rc1
  ```
- [ ] **Precondition: PR #352 is in the commit that is tagged.** It is on `main` as `5aa1e57`
  (`git merge-base --is-ancestor 5aa1e57 origin/main && echo yes` prints `yes`). With it, a tag with
  a suffix (`v1.26.12-rc1`) creates a GitHub prerelease and pushes its images under their own
  tags (`mysql8.4-v1.26.12-rc1` and so on); `latest` and the public tags stay on v1.26.9.
  Without it the RC tag publishes like a final release and moves them. Check before tagging:
  ```bash
  grep -n "prerelease:" .github/workflows/release.yml
  grep -n "Choose the image tag suffix" .github/workflows/docker-publish.yml
  grep -n "TAG_SUFFIX" scripts/smoke-published-images.sh
  ```
  Each command must print at least one line (two for `docker-publish.yml`: the plugin job and
  the component job).

## 3) Build and CI gates

On the RC1 commit on `main`:

```bash
gh run list --branch main --workflow ci.yml --limit 1
gh run list --branch main --workflow integration-scripts.yml --limit 1
gh run list --branch main --workflow pre-release-gate.yml --limit 1
```

The last two run only for commits that touch their paths. If the newest run is not for the RC1
commit, start one:

```bash
gh workflow run integration-scripts.yml --ref main
gh workflow run pre-release-gate.yml --ref main
```

- [ ] **MyVector CI** green, and the jobs `build-component-26-10` and `test-component-26-10`
  each succeeded (**blocking**; they are `continue-on-error`, so check them by name).
- [ ] **Integration scripts** green for all four jobs: `scripts (plugin 8.4)`,
  `scripts (component 8.4)`, `scripts (component 9.7)`, `scripts (component 26.10)`
  (**blocking**). This is the gate for RFC-005: it runs `test-innodb-storage.py`,
  `test-innodb-online.py`, `test-innodb-migrate.py`, `test-innodb-replicated.py`,
  `test-innodb-takeover.py`, `test-innodb-migrate-replicated.py`,
  `test-innodb-tofile-replicated.py`, `test-innodb-replicated-gr.py` and
  `test-innodb-catchup.py`, next to the older scripts.
- [ ] **Pre-release gate** green, and the job `gate (26.10)` succeeded (**blocking**; it is
  non-blocking in the workflow).
- [ ] `unit-tests` job of MyVector CI green (`tests/test_myvector_options.cc`,
  `tests/test_myvector_gtid.cc`).
- [ ] No lint failures (**Lint Code Base**).

After the RC tag is pushed:

- [ ] `release.yml` triggered by the RC tag: all twelve `Build Plugin (...)` and
  `Build Component (...)` jobs pass, and the release has twelve archives and `checksums.txt`:
  `myvector-plugin-mysql{8.0.46,8.4.13,9.7.4}-linux-{amd64,arm64}.tar.gz` and
  `myvector-component-mysql{8.4.13,9.7.4,26.10.0}-linux-{amd64,arm64}.tar.gz`. (For
  `v1.26.12-rc1` it was two component archives, for 8.4.8 and 9.7.0 on amd64; rc2 is the first
  tag with the twelve.) In a folder with the downloaded files, `sha256sum -c checksums.txt`
  reports `OK` for each.
- [ ] The GitHub release of the RC is a prerelease, and v1.26.9 is still the latest release:
  ```bash
  gh release view v1.26.12-rc1 --json isPrerelease,tagName
  gh release view --json tagName
  ```
  Expected: `"isPrerelease":true` from the first command, `"tagName":"v1.26.9"` from the second.
- [ ] `docker-publish.yml` dispatched by `release.yml`: all jobs pass, the step
  `Choose the image tag suffix` prints `Image tag suffix: '-v1.26.12-rc1'` in both jobs, the
  step `Tag and push latest` is skipped, and these tags are pushed to GHCR:
  - plugin: `mysql8.0-v1.26.12-rc1`, `mysql8.0.46-v1.26.12-rc1`, `mysql8.4-v1.26.12-rc1`,
    `mysql8.4.13-v1.26.12-rc1`, `mysql9.7-v1.26.12-rc1`, `mysql9.7.4-v1.26.12-rc1`;
  - component: `mysql8.4-component-v1.26.12-rc1`, `mysql8.4.13-component-v1.26.12-rc1`,
    `mysql9.7-component-v1.26.12-rc1`, `mysql9.7.4-component-v1.26.12-rc1`,
    `mysql26.10-v1.26.12-rc1`, `mysql26.10.0-v1.26.12-rc1`.
- [ ] `latest` and the public tags did not move. Record their digests before the tag is pushed
  and compare after the publish run has ended:
  ```bash
  for t in latest mysql8.0 mysql8.4 mysql9.7 mysql8.4-component mysql9.7-component; do
    echo "$t $(docker buildx imagetools inspect "ghcr.io/askdba/myvector:$t" | grep -m1 Digest)"
  done
  ```
  The six digests are the same before and after. `mysql26.10` and the exact-release tags of
  this release (`mysql8.0.46`, `mysql8.4.13`, `mysql9.7.4`, `mysql26.10.0`, and the
  `-component` ones) are first published by the final tag: after the RC they do not exist
  unless an earlier publish made them.

## 4) Pre-release test gate

`pre-release-test.sh` with no argument runs **8.4 and 9.7 only**; 26.10 is opt-in and must be
run explicitly. Both invocations are required for this RC.

Build and test the gate commit: check out the SHA recorded in section 2, with a clean tree
(`git status --short` prints nothing), and build the components again from it. A gate run on
another checkout says nothing about the tag. The tagged commit may be a later one only if
nothing but documents changed in between (the `git diff --stat` check of section 2); any other
change means this section runs again on the commit to tag.

```bash
./scripts/build-component-8.4-docker.sh   mysql-8.4.8   dist/component-8.4
./scripts/build-component-9.7-docker.sh   mysql-9.7.0   dist/component-9.7
./scripts/build-component-26.10-docker.sh mysql-26.10.0 dist/component-26.10
./scripts/pre-release-test.sh          # 8.4 + 9.7
./scripts/pre-release-test.sh 26.10    # 26.10 (BLOCKING)
```

- [ ] Phase 1 (smoke): PASS on 8.4, 9.7, 26.10
- [ ] Phase 2 (RFC-004 + edge cases): PASS on 8.4, 9.7, 26.10
- [ ] Phase 3 (lifecycle regression): PASS on 8.4
- [ ] Phase 3 (lifecycle regression): PASS on 9.7
- [ ] Phase 3 (lifecycle regression): PASS on 26.10 (**blocking**)
- [ ] Phase 3 subtests 3.1-3.10 all executed on every version; none aborted. New since
  v1.26.9: 3.6 (online updates resume after a restart), 3.7 (online DELETE and UPDATE), 3.8
  (binlog connection killed), 3.9 (build during a listener backlog), 3.10 (other sessions
  block UNINSTALL).
- [ ] Exit 0 on both invocations.
- [ ] Read the `SKIP:` lines of Phase 3 on every version; the script exits 0 with skips. Four
  of them mean the subtest did not test what it is there for, and the run is then repeated
  until the `PASS` line appears, or the gap is recorded as not passed:
  - 3.5: `SKIP: in-flight UDF: UNINSTALL succeeded on MySQL <version>, no refusal to verify`.
    That a refused UNINSTALL leaves the UDFs usable was not checked on that version.
  - 3.9: `SKIP: build during a binlog backlog: ... (overlap not reached)`. The build did not
    meet the listener's backlog, so #187 was not exercised.
  - 3.4: `SKIP: binlog cleanup: no binlog listener in PROCESSLIST before UNINSTALL`. The
    UNINSTALL check of section 6 did not run.
  - 3.10: `SKIP: 3.10: no binlog listener running, so 'listener left running' was not checked`.

## 5) Integration scripts on 26.10 (blocking)

The workflow in section 3 is the gate. Run the RFC-005 scripts by hand as well on the 26.10
artifact built in section 4 if the workflow's 26.10 job was retried or flaky:

```bash
failed=""
for t in test-innodb-storage.py test-innodb-online.py test-innodb-migrate.py \
         test-innodb-replicated.py test-innodb-takeover.py \
         test-innodb-migrate-replicated.py test-innodb-tofile-replicated.py \
         test-innodb-replicated-gr.py test-innodb-catchup.py; do
  python3 "scripts/$t" --component-dir dist/component-26.10 --image mysql:26.10 || failed="$failed $t"
done
if [ -n "$failed" ]; then echo "FAILED:$failed"; false; else echo "all scripts passed"; fi
```

- [ ] Every script ends with `ALL PASSED`, and the last line printed is `all scripts passed`.
- [ ] Optional soak of the failover path:
  ```bash
  python3 scripts/test-innodb-takeover.py --component-dir dist/component-8.4 \
      --image mysql:8.4 --soak 600
  ```

## 6) Functional validation (after the images are published)

The RC images carry the suffix `-v1.26.12-rc1`. A command without it tests v1.26.9.

- [ ] `TAG_SUFFIX=-v1.26.12-rc1 ./scripts/smoke-published-images.sh` passes for its six tags
  (`mysql8.0`, `mysql8.4`, `mysql9.7`, `mysql8.4-component`, `mysql9.7-component`,
  `mysql26.10`, each with the suffix).
- [ ] `bash scripts/smoke-readme.sh ghcr.io/askdba/myvector:mysql8.4-v1.26.12-rc1`
- [ ] `bash scripts/smoke-readme.sh ghcr.io/askdba/myvector:mysql9.7-v1.26.12-rc1`
- [ ] `bash scripts/smoke-readme.sh ghcr.io/askdba/myvector:mysql26.10-v1.26.12-rc1` (**blocking**)
- [ ] `bash scripts/smoke-readme.sh ghcr.io/askdba/myvector:mysql26.10.0-v1.26.12-rc1` (the
  release-named tags are not in `smoke-published-images.sh`; check at least this one)
- [ ] `./scripts/test-online-updates.sh ghcr.io/askdba/myvector:mysql8.4-v1.26.12-rc1`
- [ ] Component image exposes the full SQL surface (`sql/myvector_install_component.sql`),
  including the procedures added in this release:
  ```sql
  SELECT ROUTINE_NAME FROM information_schema.ROUTINES
   WHERE ROUTINE_SCHEMA = 'mysql'
     AND ROUTINE_NAME IN ('MYVECTOR_ANN_FILTERED', 'MYVECTOR_INDEX_MIGRATE',
                          'MYVECTOR_INDEX_TAKEOVER', 'MYVECTOR_BINLOG_STOP',
                          'MYVECTOR_UNINSTALL_CHECK', 'MYVECTOR_PREPARE_UNINSTALL');  -- 6 rows
  SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA = 'myvector';  -- 4
  ```
- [ ] `sql/myvector_uninstall_component.sql` completes with no ERROR 3538 or 3540 on 8.4, 9.7,
  26.10 when no other session is connected (covered by Phase 3 subtests 3.1, 3.4 and 3.10).
- [ ] Upgrade from v1.26.9 on a component server, by the steps in the release notes ("Component:
  upgrading a v1.26.9 installation"): the v1.26.9 uninstall script, the new library, a server
  restart, the RC's install script, `MYVECTOR_INDEX_BUILD` for each `online=Y` index,
  `MYVECTOR_INDEX_LOAD` for the others; then search each index. Run it with an `online=Y` index
  so that the v1.26.9 binlog listener is running. It was run once before the RC on MySQL 8.4.11
  (arm64) with a build of `main`; run it again with the RC's own library. Check after the
  restart that `myvector_binlog_stop` is in `performance_schema.user_defined_functions`: if it
  is not, the server still runs the v1.26.9 library.
  No script in the repository does this; it is a manual check.
- [ ] Reinstall after uninstall works (Phase 3 subtest 3.3; `test-innodb-storage.py` check 7
  for an index stored in InnoDB).

## 7) Benchmark gate (against the v1.26.9 baselines)

The baselines are the `baseline.json` files on the `benchmarks` branch (`8.4/plugin`,
`8.4/component`, `9.7/component`, `26.7/component`), promoted from `main` at `d597399` on
GitHub runners; `release/BENCHMARK_v1.26.9.md` describes them. Only results from the same
runner type are comparable, so the comparison that counts is the one the `myvectorbench`
workflow makes on the RC tag.

- [ ] `myvectorbench` workflow run for the `v1.26.12-rc1` tag: the compare step passes for
  plugin 8.4, component 8.4 and component 9.7, OR each exceeded threshold is explained.
  ```bash
  gh run list --workflow myvectorbench.yml --limit 3
  ```
- [ ] In the component results of that run, `knn_ann_qps` is above 0 and `knn_ann_p50_ms` is
  not null. The workflow does not pass `--ann-gate`: with the query rewrite inactive a cell
  reports 0 and null there, and the compare step skips a metric that is null, so it can pass
  without any ANN measurement.
  Expected differences from the baselines, none of them a regression: component KNN is faster
  (#214), the harness no longer pays a `docker exec` per query (#148), recall is higher (more
  links per node), and component cells have the query rewrite since #156, so they can report
  ANN QPS and recall, which their baselines lack.
  **Index build time is the open point**: on the workflow's x86 runners it was above the
  baselines in the run on `main` before the RC (plugin 8.4 and component 26.7 past the
  threshold), while one arm64 machine built faster than v1.26.9. Expect the compare step to
  fail on it for the RC tag as well; `RC1_STATUS_v1.26.12.md` has the figures, and the cause is
  to be found before the final tag.
- [ ] **26.10 is not in the workflow**: `myvectorbench.yml` (both the workflow and the config
  file) still lists 26.7, built with `scripts/build-component-26.7-docker.sh`. Run 26.10 by
  hand on the artifact from section 4 and record the result; there is no 26.10 baseline, so
  this run establishes it:
  ```bash
  python3 scripts/myvectorbench.py \
      --mysql-version 26.10 --build-path component --ann-gate \
      --artifact-dir dist/component-26.10 \
      --output results/rc1-bench-component-26.10.json
  ```
- [ ] Local comparison for 8.4 and 9.7 (informational: another machine than the baselines'):
  ```bash
  git fetch origin benchmarks
  git show FETCH_HEAD:8.4/component/baseline.json > results/baseline-component-8.4.json
  python3 scripts/myvectorbench.py \
      --mysql-version 8.4 --build-path component \
      --artifact-dir dist/component-8.4 \
      --output results/rc1-bench-component-8.4.json
  python3 scripts/myvectorbench-compare.py \
      results/baseline-component-8.4.json results/rc1-bench-component-8.4.json
  ```
  Repeat with `9.7`. `myvectorbench-compare.py` exits 1 when a threshold of `myvectorbench.yml`
  is exceeded and warns when the two results come from different machines.
- [ ] recall@10 on plugin 8.4 is not below the baseline's 0.978 by more than 0.05.
- [ ] Record results in `RC1_STATUS_v1.26.12.md`, and whether the baselines are to be promoted
  after the release.

## 8) Concurrent stress gate (optional for RC1)

```bash
python3 scripts/bench-concurrent-stress.py \
    --mysql-version 26.10 --build component \
    --artifact-dir dist/component-26.10 \
    --threads-knn 50 --threads-write 50 --threads-ann 20 \
    --duration 60 --output results/rc1-stress-26.10.json
```

- [ ] `passed=true` in output JSON.

## 9) Documentation and release notes gates

- [ ] `release/RELEASE_NOTES_v1.26.12.md` reviewed and accurate; its "Upgrade notes / behaviour
  changes" and "Known limitations" sections match what was merged last (PR #346, Phase 2c).
- [ ] `CHANGELOG.md`, section `[1.26.12]`, reviewed; `[Unreleased]` above it is empty.
- [ ] `docs/DOCKER_IMAGES.md` tag table matches published tags.
- [ ] `docs/RFC-005-INNODB-INDEX-STORAGE.md` status line and revision 3 match what ships.
- [ ] `docs/usage.md` replicated-mode section carries the "experimental" notice.
- [ ] No stale version references in README or docs (`grep -rn '26\.7' README.md docs/ mkdocs.yml`;
  the remaining hits should be statements about what was verified on 26.7.0, and the benchmark
  pages).

## 10) RC1 decision

- [ ] Blocker count = 0 (including 26.10).
- [ ] Go/No-Go review completed.
- [ ] RC tag pushed (step 2).
- [ ] Results recorded in `RC1_STATUS_v1.26.12.md`.

## 11) Post-RC

Follow `release/POST_RC_DOCKER_SMOKE_PLAN.md` on the images published for `v1.26.12-rc1` and
record the results in `RC1_STATUS_v1.26.12.md`. Use its release-candidate commands: the smoke
with `TAG_SUFFIX=-v1.26.12-rc1`, and `-v1.26.12-rc1` at the end of every image tag. `latest`
and the public tags move at the final tag, which is decided after the RC soak.
