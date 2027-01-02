# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Project overview

MyVector adds vector similarity search (ANN/KNN) natively to MySQL. It is written in C++ and exposes UDFs and stored procedures. No external vector database is required. It ships as two build modes (see `docs/BUILD_MODES.md`):
- **Plugin** (`INSTALL PLUGIN`, shared library `myvector.so`) — MySQL 8.0, 8.4, 9.7.
- **Component** (`INSTALL COMPONENT`, the forward path for new development) — MySQL 8.4, 9.7 (LTS), and 26.10 (Innovation).

## Build commands

**Quick build** (requires `mysql_config` in PATH — installed MySQL dev headers):
```bash
make          # produces myvector.so
make clean
```

**Full build against MySQL source tree** (used in CI):
```bash
cmake .. && make myvector -j$(nproc)
```

**Lint / static analysis:**
```bash
cppcheck --enable=warning,style,performance -I include src/
```

**CI lint (actionlint, mirrors CI exactly):**
```bash
# Install actionlint via official script, then:
./actionlint -color .github/workflows/*.yml
```

**Install plugin into a running MySQL instance:**
```bash
mysql -u root -p < sql/myvectorplugin.sql
```
(This does its own `INSTALL PLUGIN` plus UDF/procedure registration — don't run
`INSTALL PLUGIN` separately first, or its own `INSTALL PLUGIN` fails as a duplicate.)

## Testing

Integration tests run against a live MySQL server. Standalone C++ unit tests cover only option/column-comment and GTID-set parsing (`tests/test_myvector_options.cc`, `tests/test_myvector_gtid.cc`; CI job `unit-tests` in `ci.yml`) — everything else is validated through SQL smoke tests and the Docker-based `scripts/test-*.py` scripts.

See docs/DEV_TEST_ENVIRONMENT.md for a from-scratch host setup.

**Smoke test (Docker images from GHCR — do this after any release tag):**
```bash
# Final release tag (v1.26.12): the public tags
./scripts/smoke-published-images.sh
# Release-candidate tag (v1.26.12-rc1): its images are <image tag>-<git tag>, so pass the
# suffix. Without it this tests the previous final release.
TAG_SUFFIX=-v1.26.12-rc1 ./scripts/smoke-published-images.sh
# Heavier variant with Stanford dataset:
MYVECTOR_SMOKE_STANFORD=1 ./scripts/smoke-published-images.sh
```

**Per-image manual smoke:**
```bash
bash scripts/smoke-readme.sh ghcr.io/askdba/myvector:mysql8.4
```
It follows the quick start on a fresh container with no setup inside it (table, vectors,
index build, ANN search, restart, load, search), so it needs what the images set up at
first start (`scripts/docker/myvector-initdb.sh`: `myvector.cnf` and, on the plugin images,
the index directory). It fails on the images of v1.26.12.1 and earlier (#378).

**Online index updates test:**
```bash
./scripts/test-online-updates.sh ghcr.io/askdba/myvector:mysql8.4
```

**Pre-release gate (run before every tag):**

```bash
# Build version-specific artifacts first (output to dist/ to avoid cmake build/ collision):
./scripts/build-component-8.4-docker.sh mysql-8.4.13 dist/component-8.4
./scripts/build-component-9.7-docker.sh mysql-9.7.4 dist/component-9.7

# Cross-build for a different architecture (e.g. from an amd64 host):
DOCKER_PLATFORM=linux/arm64 ./scripts/build-component-8.4-docker.sh mysql-8.4.13 dist/component-8.4

# Run full pre-release suite (both versions):
./scripts/pre-release-test.sh

# Or single version:
./scripts/pre-release-test.sh 8.4
./scripts/pre-release-test.sh 9.7
```
Exit 0 = safe to tag. Exit 1 = do not tag.

The suite includes **Phase 3 lifecycle regression tests**: install timing,
index reload persistence after uninstall/reinstall, binlog cleanup on
component removal, concurrent reads during install, and DROP stability.

Docker images are only pushed to GHCR for `v*` release tags: `release.yml` (job `publish-images`) dispatches `docker-publish.yml` on the tag after the release is created. It can also be run by hand on a tag: `gh workflow run docker-publish.yml --ref <tag>`. PR builds build but do not push.

**ANN benchmark (QPS / recall / latency baseline):**

```bash
# Run benchmark against a pre-built component artifact:
python3 scripts/myvectorbench.py \
    --mysql-version 8.4 --build-path component \
    --artifact-dir dist/component-8.4

# Resolve the artifact by key: uses dist/component-8.4/ if it holds the library.
# (The fallback download of "component-8.4.tar.gz" from the latest GitHub Release
# matches no release asset: those are myvector-component-mysql<release>-linux-<arch>.tar.gz.)
python3 scripts/myvectorbench.py \
    --mysql-version 8.4 --build-path component \
    --artifact component-8.4

# Run every cell against a real host mysqld (official tarball, no Docker in the
# query path; #133). Needs `pip install mysql-connector-python`. Keep the
# tarball cache and run dirs on /data:
python3 scripts/myvectorbench.py --server host --all-cells \
    --artifact-root dist --cache-dir /data/mysql/tarballs \
    --workdir-root /data/mysql/bench --output-dir /data/build/bench-host

# Compare results against a saved baseline:
python3 scripts/myvectorbench-compare.py \
    --baseline results/baseline.json --current results/latest.json
```

Benchmark config lives in `myvectorbench.yml`. Results are written as JSON.

**RFC-004 concurrent stress test (KNN readers + online writers + ANN readers):**

```bash
python3 scripts/bench-concurrent-stress.py \
    --mysql-version 8.4 --build component \
    --artifact-dir dist/component-8.4 \
    --threads-knn 50 --threads-write 50 --threads-ann 20 \
    --duration 60 --output stress-result.json

# Full RFC-004 scenario (200+100+100 threads, 120s):
python3 scripts/bench-concurrent-stress.py \
    --mysql-version 9.7 --build component \
    --artifact component-9.7 \
    --threads-knn 200 --threads-write 100 --threads-ann 100 \
    --duration 120
```

Exit 0 = passed all consistency checks. Exit 1 = failure (see JSON for details).
Checks: index row-count stable, KNN top-1 stable, no InnoDB deadlocks, all threads clean exit.

## Architecture

```
MySQL Server
├── UDFs (myvector.cc)
│   myvector_construct / myvector_display / myvector_distance / myvector_is_valid
├── Stored Procedures (myvector.cc)
│   myvector_index_build / myvector_index_status / myvector_index_drop / myvector_index_load
├── Plugin lifecycle (myvector_plugin.cc)
└── Binlog listener (myvector_binlog.cc) — keeps indexes in sync on INSERT/UPDATE/DELETE
```

**Key source files:**

| File | Role |
|---|---|
| `src/myvector.cc` | UDFs, index management, search logic (~7700 lines) |
| `src/myvector_binlog.cc` | Binlog event listener for real-time index updates |
| `src/myvector_plugin.cc` | Plugin init/deinit, system variable registration |
| `include/hnswdisk.h` | HNSW algorithm with disk persistence |
| `include/hnswalg.h` | In-memory HNSW implementation |
| `include/bruteforce.h` | Exact brute-force KNN fallback |

**Index abstraction:** `AbstractVectorIndex` is the interface; `VectorIndexCollection` manages all open indexes with thread-safe access. Row keys are `KeyTypeInteger` (integer columns only, `TINYINT` to `BIGINT`). Vector dimensions use `FP32` (32-bit float). Supported distance metrics: L2 (Euclidean), Cosine, Inner Product.

**Multi-arch:** CI produces `linux/amd64` and `linux/arm64` artifacts. macOS (Apple Silicon) is supported — see `docs/BUILDING_MACOS.md`.

## CI / Release workflow

Workflows under `.github/workflows/`:
- **ci.yml** — builds against MySQL 8.0, 8.4, 9.7 and runs integration tests; also builds and tests the component against MySQL 26.10 (non-blocking, `continue-on-error`); job `build-scripts-worktree` runs `scripts/test-build-scripts-worktree.sh` (the Docker build scripts work from a `git worktree`, #398)
- **docker-publish.yml** — builds and pushes multi-arch Docker images; `workflow_dispatch` only, started by `release.yml` on `v*` tags (dispatching on a non-version ref is refused by its guard)
- **linter.yml** — actionlint only (no super-linter); see lessons below
- **release.yml** — release automation; its `check-version` job runs `scripts/check-version.sh <tag>` and no release is created unless `include/myvector_version.h`, `src/component_src/myvector.json` and the newest release in `CHANGELOG.md` name the tagged version (`ci.yml` job `unit-tests` runs the same check without a tag), so set all three in the release-preparation commit
- **pre-release-gate.yml** — runs `scripts/pre-release-test.sh` (Phase 1 smoke, Phase 2 RFC-004/edge cases, Phase 3 lifecycle regression) against a freshly built component per MySQL version, on push/PR to `main` touching `src/`, `include/`, `sql/`, or the build scripts; blocking for 8.4 and 9.7, non-blocking for 26.10; catches regressions before a release tag instead of only at manual pre-release-gate time
- **myvectorbench.yml** — runs the ANN benchmark (`scripts/myvectorbench.py`) on `v*` tags, or manually via `workflow_dispatch`: plugin 8.4 and components 8.4, 9.7 and 26.10 (26.10 non-blocking)
- **integration-scripts.yml** — runs the Docker-based test scripts (`scripts/test-*.py`: filtered search, `ef_search`, online updates, input validation, loader hardening, `storage=innodb` and replicated mode; the list is at the top of the workflow file) against the plugin (8.4) and components (8.4, 9.7, 26.10) built with the Docker build scripts, on push/PR to `main` touching `src/`, `include/`, `sql/`, the build scripts or `scripts/test-*.py`; blocking. Each job first builds the Docker image of its library (`Dockerfile.oraclelinux9`, `Dockerfile.component`) and runs `scripts/smoke-readme.sh` on it, also when only those Dockerfiles, `scripts/docker/` or the smoke script change
- **deploy-docs.yml** — builds the MkDocs Material site and deploys it to GitHub Pages on push to `main` touching `docs/**` or `mkdocs.yml`
- **benchmark-issue79.yml** — legacy, scoped to the old `fix/issue-79` branch only; not part of the general CI surface

After a release tag, follow `release/POST_RC_DOCKER_SMOKE_PLAN.md` and record results in the corresponding `release/RC*_STATUS_*.md` file.

## Agent workflow (tasks/)

- Use `tasks/todo.md` for checkable plans; `tasks/lessons.md` for patterns learned from corrections.
- Review `tasks/lessons.md` at session start — it contains hard-won CI and tooling lessons.
- Enter plan mode for any work with 3+ steps or architectural decisions.
- Never mark a task complete without proof (test output, logs, CI green).
- On any user correction, append the pattern to `tasks/lessons.md`.

## Known pitfalls (from lessons.md)

- **actionlint**: Use the official download script to install; `actionlint -shellcheck` (without a path) is invalid in v1.7+. Optionally run **zizmor** with `.github/linters/zizmor.yaml`. Always verify locally before pushing.
- **Thread safety**: Non-Windows paths must use `gmtime_r`/`asctime_r` (not `gmtime`) for thread-safe time formatting.
