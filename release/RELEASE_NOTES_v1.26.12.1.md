# Release Notes - v1.26.12.1

Release date: 2026-12-29
Previous release: v1.26.12

## Summary

v1.26.12.1 is a patch release with one security fix and what was merged since v1.26.12.

- **Security: building, loading and dropping an index from SQL needs a privilege** (#387). In
  v1.26.12 and earlier, any account that could connect could build, reload or drop the index of
  a table it had no privileges on. Table data was not affected. Upgrade to get the fix.
- **The component's binlog listener no longer reconnects on an idle server** (#358).
- **The component is built and tested on Percona Server 8.4 in CI** (#359). No Percona binaries
  are published.

Read **Upgrade notes / behaviour changes** before upgrading: an installation whose index
procedures were not installed by `root` or another account with `SUPER` needs one `GRANT`.

## Security

- **Building, loading and dropping an index from SQL needs a privilege**
  ([#387](https://github.com/askdba/myvector/issues/387), PR #388). The `MYVECTOR_INDEX_*`
  procedures call the function `myvector_search_open_udf`, and MySQL has no `EXECUTE` privilege
  for loadable functions: any account that could connect could call it directly and build,
  reload or drop the index of a table it had no privileges on, because the work runs through
  the `myvector.cnf` connection. Table data was not affected. The function now requires
  `MYVECTOR_ADMIN`, a dynamic privilege the plugin and the component register, or `SUPER`, of
  the account the statement runs as. Inside the procedures that is their definer, so `EXECUTE`
  on a procedure is what lets an account use it. An account with neither privilege that calls
  the function directly, or through a routine of its own, gets:

  ```text
  ERROR 1123 (HY000): Can't initialize function 'myvector_search_open_udf'; myvector_search_open_udf() requires the MYVECTOR_ADMIN privilege. Use the MYVECTOR_INDEX_* procedures.
  ```

  - Both builds are fixed: the plugin and the component, on every MySQL release this release
    ships.
  - `myvector_search_save_udf` and `myvector_search_add_row_udf`, which the install scripts do
    not create, make the same check.
  - `scripts/test-index-admin-privilege.py` covers it, on the plugin and the component.
  - See [Who can manage an index](../docs/usage.md#who-can-manage-an-index) and the
    [security policy](../docs/SECURITY.md).

## Added

- **The component is built and tested on Percona Server 8.4 in CI** (#359, from the report in
  #319). New `scripts/build-component-percona-8.4-docker.sh` builds it in an Oracle Linux 9
  container against the headers of a `Percona-Server-8.4.x-y` source tag and the static
  `libmysqlclient.a` of Percona's EL9 `percona-server-devel` RPM of the same version. The
  `Pre-release gate` workflow has a new job, `gate (percona-8.4)`, which builds for
  `Percona-Server-8.4.13-13` and runs `scripts/pre-release-test.sh` on
  `percona/percona-server:8.4.13-13`. The job does not block merges yet. Component only: the
  plugin and other Percona Server versions are not built or tested, and no Percona binaries or
  images are published ([docs/LIMITATIONS.md](../docs/LIMITATIONS.md)).
  - `scripts/smoke-component.sh` and `scripts/pre-release-test.sh` take `MYSQL_IMAGE` (a server
    image other than `mysql:<version>`); `pre-release-test.sh` also takes `COMPONENT_DIR`.

## Fixed

- **The component's binlog listener no longer reconnects on an idle server**
  ([#358](https://github.com/askdba/myvector/issues/358)). Its connection has a 1 s read
  timeout, so that a stop is noticed quickly, and it asked the server for a heartbeat every 1 s.
  The two raced: on a server with no writes the timeout often fired first and the listener
  opened a new binlog dump session, about once a second as reported in #319, every 4 to 61 s in
  our own test. Each time the error log got `MY-001159 - Got timeout reading communication
  packets`. The listener now asks for a heartbeat every 0.5 s and also sets
  `@source_heartbeat_period`, as the plugin's listener does since #166: in our test an idle
  listener kept one session for more than six minutes with no such log line.
  `scripts/test-online-updates-idle.py` checks it.
- **Test scripts no longer assume the server image runs as root and has no other component**
  (#359). `scripts/smoke-component.sh`, `scripts/pre-release-test.sh` and
  `scripts/test-online-updates-idle.py` work on an image that runs `mysqld` as another user and
  preinstalls a component of its own (`percona/percona-server`). Tests only; no change to the
  component or the plugin.

## Documentation updates

- `docs/SECURITY.md` is a real security policy (PR #386): which releases get security fixes, how
  to report a vulnerability privately, what counts as one, and the security model of a
  deployment.
- `docs/usage.md`: new section "Who can manage an index".
- `docs/LIMITATIONS.md`: Percona Server under "Platforms and versions".
- A sweep of the user-facing documentation against v1.26.12 (PR #377). The quick starts in
  `README.md`, `docs/quickstart.md` and `docs/DOCKER_IMAGES.md` now have the step that writes
  `myvector.cnf` and sets `myvector_index_dir`, without which an index build on the published
  images fails; the install sections name the release archives.

## Upgrade notes / behaviour changes

### The index procedures and `MYVECTOR_ADMIN` (#387)

- **Nothing to do** when the procedures were installed by `root` or another account with
  `SUPER`, and are called as before. The published images install them as `root`.
- **If they were installed by an account without `SUPER`**, every index procedure fails with
  `requires the MYVECTOR_ADMIN privilege` until you run `GRANT MYVECTOR_ADMIN ON *.* TO` that
  account.
- **An account that calls `MYVECTOR_INDEX_MIGRATE`** (`SQL SECURITY INVOKER`) now needs
  `MYVECTOR_ADMIN` as well as `ALTER` on the table.
- **A script that calls `myvector_search_open_udf` directly** needs `MYVECTOR_ADMIN` or `SUPER`
  too. Use the `MYVECTOR_INDEX_*` procedures instead.
- `MYVECTOR_ADMIN` is an administrative privilege, not a narrower form of `EXECUTE`: an account
  that holds it (or `SUPER`) can call the function directly, for any action on any index of the
  server. To let an account build or drop indexes, grant it `EXECUTE` on the procedures it
  needs. `EXECUTE` on an index procedure covers every MyVector column of the server.
- Searching needs none of this.

### Installing and upgrading

- The fix is in the library. A server has it once it runs the v1.26.12.1 plugin or component;
  until then it is not fixed. The privilege is registered when the plugin or the component
  starts.
- The install scripts (`sql/myvectorplugin.sql`, `sql/myvector_install_component.sql`) differ
  from v1.26.12 in comments only: the SQL objects of a v1.26.12 installation need not be
  installed again.
- From a release before v1.26.12, read the upgrade notes of
  [v1.26.12](RELEASE_NOTES_v1.26.12.md) first.

### Artifacts and images

- The archives and image tags are those of v1.26.12, for the same MySQL releases: plugin for
  MySQL 8.0.46, 8.4.13 and 9.7.4, component for 8.4.13, 9.7.4 and 26.10.0, each for
  `linux-amd64` and `linux-arm64`.
- **The moving image tags** (`latest`, `mysql8.0`, `mysql8.4`, `mysql9.7`,
  `mysql8.4-component`, `mysql9.7-component`, `mysql26.10`) and the tags with the full MySQL
  release (`mysql8.4.13`, `mysql8.4.13-component`, ...) now point to the images of this
  release. A container started from one of them before this release still runs v1.26.12: pull
  the image again and recreate the container.
- They move with the final tag `v1.26.12.1`, not with a release candidate. The images of the
  candidate `v1.26.12.1-rc1` have the fix under their own tags, the same names with
  `-v1.26.12.1-rc1` at the end (`mysql8.4-v1.26.12.1-rc1`, `mysql9.7-component-v1.26.12.1-rc1`,
  ...).
- The archives and the `-v1.26.12-rc3` images of the `v1.26.12-rc3` prerelease do not have the
  security fix.

## Known limitations

The full list is in [`docs/LIMITATIONS.md`](../docs/LIMITATIONS.md). The known limitations of
[v1.26.12](RELEASE_NOTES_v1.26.12.md) still apply.

- **`EXECUTE` on an index procedure covers every index.** The procedures do not check the
  caller's privileges on the table: grant `EXECUTE` per procedure, and only to accounts you
  trust with every MyVector column of the server.
- **Percona Server 8.4** is tested in CI only, in a job that does not block merges; build the
  component yourself.
