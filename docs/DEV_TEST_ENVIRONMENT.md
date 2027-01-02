# Dev/test environment: from-scratch host setup

This doc is for setting up a fresh Linux host to build and test MyVector
locally, without the published `ghcr.io/askdba/myvector` Docker images.
Every command and number below was actually run on a real host in the
session that wrote this doc — see `docs/RELIABLE_TEST_ENV_PLAN.md` for the
investigation that produced it. Nothing here is copied from CLAUDE.md
without independent verification.

## 1. Prerequisites

### Already on a typical dev host

| Tool | Version observed on the reference host this doc was verified against |
|---|---|
| Docker | 29.1.3 |
| cmake | 3.28.3 |
| gcc | 13.3.0 (Ubuntu 13.3.0-6ubuntu2~24.04.1) |
| `gh` CLI | authenticated (`gh auth status` → logged in) |
| Host resources | 8 cores, 46GiB RAM, ~22GiB free disk (`df -h /`: 48G total, 54% used) |

All of the build/test recipes in this doc are **Docker-based** — they run
inside `oraclelinux:9` or `mysql:<ver>` containers, so only Docker itself
(plus `bash`, `git`, `gh`) is strictly required on the host.

### NOT installed by default — install these

**`cppcheck`** (used by CLAUDE.md's lint step) is not present on a fresh
host. Fix:
```bash
sudo apt-get install -y cppcheck
```
This succeeded with no sudo password prompt on the reference host.

**`mysql_config`** is commonly absent on a fresh host, and installing
MySQL dev headers just to get it is unnecessary if you're going to use the
Docker-based scripts below anyway. Without it, CLAUDE.md's "Quick build"
path (`make`, which requires `mysql_config` in `PATH`) **does not work** —
only the Docker-based scripts (`scripts/build-component-*-docker.sh`,
`scripts/build-plugin-8.4-docker.sh`) produce a working `.so` on a host
without MySQL dev headers installed. Don't chase the `make` path on such a
host; use the Docker scripts below.

### `git push` fails with "could not read Username for 'https://github.com'"

This is a real, reproducible gotcha on a fresh host even when `gh auth
status` already shows you logged in: `gh`'s own authentication doesn't
automatically wire itself into `git`'s credential helper. Fix:
```bash
gh auth setup-git
```
This adds a `credential.https://github.com.helper` entry (`!/usr/bin/gh
auth git-credential`) to `~/.gitconfig`, confirmed present after running it
this session. Run it once per host before the first `git push`.

## 2. Two build variants, and when to use which

MyVector ships as two different distribution forms, built by two different
script families. They are **not interchangeable** — pick based on what
you're testing.

| | **component** | **plugin** |
|---|---|---|
| Build scripts | `scripts/build-component-8.4-docker.sh`, `scripts/build-component-9.7-docker.sh`, `scripts/build-component-26.10-docker.sh` | `scripts/build-plugin-8.4-docker.sh` |
| Install method | `INSTALL COMPONENT 'file://myvector'` | `INSTALL PLUGIN myvector SONAME 'myvector.so'` |
| Artifact | `libmyvector_component.so` + `myvector.json` | `myvector.so` + `sql/myvectorplugin.sql` |
| UDFs, KNN brute-force, HNSW index build/status/load/drop, online updates (binlog) | Yes | Yes |
| Inline `col MYVECTOR(...)` DDL annotation | Yes since v1.26.12 (#156; verified on MySQL 8.4.8, 8.4.11, 9.7.0 and 26.7.0); no in v1.26.9 and earlier | Yes (verified) |
| `WHERE MYVECTOR_IS_ANN(...)` query rewrite | Yes since v1.26.12 (#156; verified on MySQL 8.4.8, 8.4.11, 9.7.0 and 26.7.0); no in v1.26.9 and earlier | Yes (verified) |
| Distribution used by published `ghcr.io/askdba/myvector:mysql8.4` images | No — component images are published as separate `-component` tags (e.g. `mysql8.4-component`) | Yes — this is the classic/original distribution form and still the default published tags (`mysql8.0`, `mysql8.4`, `mysql9.7`, `latest`; see `docs/DOCKER_IMAGES.md`). See `docs/COMPONENT_MIGRATION_PLAN.md` for the migration direction |

There is currently only one local plugin-build script, `scripts/build-plugin-8.4-docker.sh`.
There is no `build-plugin-9.7-docker.sh` or `build-plugin-8.0-docker.sh` in
this repo. Despite its name the script takes the MySQL tag as its first argument, and
`.github/workflows/release.yml` builds the release's 8.0.46, 8.4.13 and 9.7.4 plugin
archives with it (`./scripts/build-plugin-8.4-docker.sh mysql-9.7.4 build/plugin`). To
test the plugin against 8.0 or 9.7 you can also use the published
`ghcr.io/askdba/myvector:mysql8.0` / `:mysql9.7` images.

**Why component query rewrite depends on the version.** Until #156, the
component's query-rewrite source was only compiled when a
`query_rewrite.h` services header existed in the MySQL source tree, and no
supported MySQL version has that header. So component builds had *no*
query rewrite (issue #144). #156 ported the rewrite to the Event Tracking
Parse service, which all three supported versions have. A component from
v1.26.12 on (#156) supports both the DDL annotation and
`MYVECTOR_IS_ANN`; this was verified on MySQL 8.4.8, 8.4.11, 9.7.0 and 26.7.0. Components from
v1.26.9 or earlier releases don't. The plugin build rewrites queries
through a different mechanism, the Audit Plugin pre-parse hook in
`src/myvector_plugin.cc`, and has always supported both.

Uninstalling a component that registers the rewrite fails with
ERROR 3540 while another session that has run a query since the install
is still connected (issue #155). An open `mysql` client counts, and so does the
binlog listener. `CALL mysql.MYVECTOR_UNINSTALL_CHECK()` lists those sessions;
see [Uninstalling the component](usage.md#uninstalling-the-component).

**Rule of thumb:**
- Testing UDFs, KNN, HNSW index lifecycle, online (binlog) updates, or
  running the pre-release/benchmark/stress scripts → **component** build is
  sufficient and is what those scripts already default to.
- Testing the inline `MYVECTOR(...)` DDL annotation or
  `WHERE MYVECTOR_IS_ANN(...)` → either build, as long as the component
  is v1.26.12 or later. For v1.26.9 or earlier, use the
  **plugin** build (or a published image, which also uses the plugin form).

## 3. Quickstart

### 3a. Build both variants

```bash
cd /path/to/myvector

# Component builds (existing scripts) — build-component-8.4-docker.sh
# measured 3m42.126s (real time bash scripts/build-component-8.4-docker.sh
# ...) on a cold run on this host (full clone + full MySQL header
# configure + component build; build-component-9.7-docker.sh was not
# separately timed this session but follows the same recipe, so expect a
# similar order of magnitude). The timings here were taken with mysql-8.4.8,
# the scripts' default before 8.4.13.
./scripts/build-component-8.4-docker.sh mysql-8.4.13 dist/component-8.4
./scripts/build-component-9.7-docker.sh mysql-9.7.4 dist/component-9.7

# Plugin build (new script from this plan's Task 1) — measured 4m17.638s
# (real time bash scripts/build-plugin-8.4-docker.sh ...) on a cold run on
# this host. The MySQL 8.4 source tree (8.4.8, 8.4.13) vendors its own boost
# (extra/boost/boost_1_84_0), so no boost network download happens even
# on a cold run.
./scripts/build-plugin-8.4-docker.sh mysql-8.4.13 dist/plugin-8.4
```

Each script assumes a matching `mysql-server-mysql-<ver>/` source checkout
already exists under the repo root (a real `git clone` of
`mysql/mysql-server` at that tag) — that's how they resolve
`MYSQL_SOURCE_DIR`; they don't re-clone if it's already present at the
right tag.

The scripts work from a `git worktree` checkout as well as from a normal
clone (#398). Each checkout has its own `mysql-server-mysql-<ver>/` and its
own build directories, so two checkouts can build at the same time; one
checkout builds one version at a time.
`scripts/test-build-scripts-worktree.sh` is the regression test: it runs
every `scripts/build-*-docker.sh` in a worktree up to its first `cmake`
call, in about a minute (CI job `build-scripts-worktree` in `ci.yml`).

Resulting artifacts, confirmed present on this host after building:
```
dist/component-8.4/libmyvector_component.so   dist/component-8.4/myvector.json
dist/component-9.7/libmyvector_component.so   dist/component-9.7/myvector.json
dist/plugin-8.4/myvector.so                    dist/plugin-8.4/myvectorplugin.sql
```

### 3b. Run the test suites against them

```bash
# Component smoke test — spins up a fresh mysql:<ver> container, installs
# the component, runs UDF/KNN/HNSW/online-update checks. COMPONENT_DIR
# defaults to build/component, so point it at the dist/ artifact you built:
COMPONENT_DIR=dist/component-8.4 ./scripts/smoke-component.sh 8.4
COMPONENT_DIR=dist/component-9.7 ./scripts/smoke-component.sh 9.7

# Full pre-release gate (both 8.4 and 9.7; expects dist/component-8.4 and
# dist/component-9.7 to already exist, same convention as CLAUDE.md):
./scripts/pre-release-test.sh
```

`scripts/smoke-component.sh` tolerates the `MYVECTOR_IS_ANN` query
failing as a non-fatal `WARNING: ANN query failed (query rewrite may not
be active)`. That was expected before #156 (issue #144). With a component
built from current `main` the query should succeed, so the warning now
points at a real problem.

There is currently no equivalent automated smoke script for the *plugin*
build; Task 1's verification (see below and `docs/RELIABLE_TEST_ENV_PLAN.md`)
was done by hand against a raw `mysql:8.4` container. If you need to
re-verify the plugin build, follow the manual recipe in 3c plus the two
checks in section 2's table (DDL annotation, `MYVECTOR_IS_ANN`).

### 3c. Minimal manual recipe (poke at a single query, no test-suite scripts)

Useful when you just want to run one query against a built artifact
without the full smoke/pre-release machinery. This mirrors what
`scripts/smoke-component.sh` and Task 1's verification do internally.

```bash
# 1. Start a fresh, unmodified MySQL image (swap :8.4 for :9.7 as needed)
docker run -d --name myv-manual -e MYSQL_ROOT_PASSWORD=myvector mysql:8.4
# wait for it to accept connections:
until docker exec myv-manual mysqladmin ping -uroot -pmyvector --silent 2>/dev/null; do sleep 2; done

# 2. If the image doesn't already have libmysqlclient (plain mysql:<ver>
#    server images are server-only and may omit it — the component .so may
#    link against libmysqlclient depending on how it was built; readelf -d
#    on this host's dist/component-8.4/libmyvector_component.so shows it
#    statically linking libmysqlclient.a instead, so this step is a
#    just-in-case, not a guaranteed requirement), install it from the MySQL CDN:
docker exec myv-manual bash -c '
  SRV_VER=$(mysqld --version | grep -oE "[0-9]+\.[0-9]+\.[0-9]+" | head -1)
  ARCH=$(uname -m)
  BASE="https://cdn.mysql.com/Downloads/MySQL-${SRV_VER%.*}"
  VER="${SRV_VER}-1.el9"
  rpm -ivh --nodeps "${BASE}/mysql-community-common-${VER}.${ARCH}.rpm" 2>/dev/null || true
  rpm -ivh --nodeps "${BASE}/mysql-community-client-plugins-${VER}.${ARCH}.rpm" 2>/dev/null || true
  rpm -ivh --nodeps "${BASE}/mysql-community-libs-${VER}.${ARCH}.rpm" 2>/dev/null
'

# 3a. Component: copy the .so + json into plugin_dir, then run the full
#     installer script -- INSTALL COMPONENT alone only auto-registers the
#     core UDFs (myvector_construct, myvector_display, myvector_distance,
#     ...); sql/myvector_install_component.sql also adds the supplemental
#     UDFs and MYVECTOR_INDEX_* procedures that index build/status/search
#     actually need.
PLUGIN_DIR=$(docker exec myv-manual mysql -uroot -pmyvector -N -s -e "SELECT @@plugin_dir;")
docker cp dist/component-8.4/libmyvector_component.so myv-manual:"$PLUGIN_DIR/myvector.so"
docker cp dist/component-8.4/myvector.json             myv-manual:"$PLUGIN_DIR/myvector.json"
docker exec -i myv-manual mysql -uroot -pmyvector < sql/myvector_install_component.sql

# 3b. OR plugin: copy myvector.so, then load the SQL script -- it does its
#     own INSTALL PLUGIN (sql/myvectorplugin.sql line 32) as well as
#     registering UDFs/procedures, so don't INSTALL PLUGIN separately first
#     (that would just make the script's own INSTALL PLUGIN fail as a dup).
docker cp dist/plugin-8.4/myvector.so myv-manual:"$PLUGIN_DIR/myvector.so"
docker exec myv-manual chmod 755 "$PLUGIN_DIR/myvector.so"
docker cp dist/plugin-8.4/myvectorplugin.sql myv-manual:/tmp/myvectorplugin.sql
docker exec myv-manual bash -c "mysql -uroot -pmyvector < /tmp/myvectorplugin.sql"

# 4. Index dir (PLUGIN only): myvector_index_dir defaults to /mysqldata,
#    which doesn't exist in a mysql:<ver> image (nor in the published
#    myvector plugin images). Point it at a writable, existing directory
#    instead. The component has no such variable (this SET GLOBAL fails
#    there with ERROR 1193) and writes index files to the data directory:
docker exec myv-manual mysql -uroot -pmyvector -e \
  "SET GLOBAL myvector_index_dir='/var/lib/mysql';"

# 5. myvector.cnf: required for the background index-build thread's
#    self-connection (myvector_host/myvector_user_id/myvector_user_password/
#    myvector_port). No image has it, raw or published: it has to be
#    written by hand. See docs/CONFIGURATION.md and docs/DOCKER_IMAGES.md
#    for the full variable reference — this is their documented recipe:
docker exec myv-manual bash -lc "cat >/var/lib/mysql/myvector.cnf <<'EOF'
myvector_host=127.0.0.1
myvector_port=3306
myvector_user_id=root
myvector_user_password=myvector
EOF
chown mysql:mysql /var/lib/mysql/myvector.cnf; chmod 600 /var/lib/mysql/myvector.cnf"
# (PLUGIN only, and already the default; the component always reads
#  myvector.cnf in the data directory and has no such variable.)
docker exec myv-manual mysql -uroot -pmyvector -e \
  "SET GLOBAL myvector_config_file='myvector.cnf';"

# 6. Now run whatever single query you wanted, e.g. (plugin, or a component of v1.26.12 or later):
docker exec myv-manual mysql -uroot -pmyvector -e "
CREATE DATABASE IF NOT EXISTS vtest; USE vtest;
CREATE TABLE t (id INT AUTO_INCREMENT PRIMARY KEY,
  v MYVECTOR(type=HNSW,dim=3,size=100,M=16,ef=50));
SHOW CREATE TABLE t\G"

# Clean up:
docker rm -fv myv-manual
```

This exact sequence (steps 4-6, against `dist/plugin-8.4`) was verified
end-to-end in this plan's Task 1 against a real `mysql:8.4` (8.4.11)
container: `SHOW CREATE TABLE` echoed the `MYVECTOR(...)` column annotation
back unchanged (proving the DDL rewrite ran), and a `WHERE
MYVECTOR_IS_ANN(...)` query against a populated, indexed table returned
correct, nearest-neighbor-ordered rows instead of a `FUNCTION ... does not
exist` error. See `docs/RELIABLE_TEST_ENV_PLAN.md`'s Task 1 section for the
scope of what was asked.

## Verification of this doc

The quickstart's `scripts/smoke-component.sh` invocation from section 3b
was actually run against this doc's own `dist/component-8.4` and
`dist/component-9.7` artifacts before this doc was committed:
```bash
COMPONENT_DIR=dist/component-8.4 ./scripts/smoke-component.sh 8.4
COMPONENT_DIR=dist/component-9.7 ./scripts/smoke-component.sh 9.7
```
Both completed with `=== Smoke test complete ===`, all `PASS:` lines for
UDFs/KNN/HNSW build/status/persist-reload/online-updates/multi-column
binlog/uninstall, and the expected, tolerated
`WARNING: ANN query failed (query rewrite may not be active)` for the
`MYVECTOR_IS_ANN` step (issue #144, since fixed by #156; not a failure of
this doc's instructions).
