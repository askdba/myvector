# Release Notes - v1.26.12.1

Release date: 2026-12-27
Previous release: v1.26.12

## Summary

v1.26.12.1 is a patch release on v1.26.12 with one change in the product: the component's
binlog listener no longer reconnects on an idle server (#358). Everything else is build and
test coverage (Percona Server 8.4) and documentation.

The plugin is unchanged apart from being rebuilt. Indexes, files and tables are compatible
with v1.26.12 in both directions; nothing has to be rebuilt.

## Fixed

- **The component's binlog listener no longer reconnects on an idle server**
  ([#358](https://github.com/askdba/myvector/issues/358), reported in #319). Its connection
  has a 1 s read timeout and it asked the server for a heartbeat every 1 s, so on a server
  with no writes the timeout often fired first and the listener opened a new binlog dump
  session: about once a second as reported, every 4 to 61 s in our own test. Each time the
  error log got `MY-001159 - Got timeout reading communication packets`. The listener now asks
  for a heartbeat every 0.5 s, as the plugin's listener already did. The row checks of
  the idle test passed with the reconnecting listener as well, so we saw no lost row change;
  the fix removes the reconnects and the log lines. The plugin was not affected.

## Added

- **The component is built and tested on Percona Server 8.4 in CI** (#359). A new script,
  `scripts/build-component-percona-8.4-docker.sh`, builds the component against a Percona
  Server 8.4 source tag, and the pre-release gate has a job that runs the component gate on
  `percona/percona-server:8.4.13-13`. The job is not blocking. No Percona Server archive or
  image is published: build the component with the script. See `docs/LIMITATIONS.md`.

## Documentation

- The quick starts in `README.md`, `docs/quickstart.md` and `docs/DOCKER_IMAGES.md` did not
  work on the published images as written: the images contain no `myvector.cnf`, and the
  plugin images have no `/mysqldata`, the default index directory, so an index build failed.
  The quick starts now include the setup step. The images themselves are unchanged in this
  release ([#378](https://github.com/askdba/myvector/issues/378)).
- The release archives, their contents and `checksums.txt` are described in the install
  sections.
- Many statements were corrected against the code: supported MySQL releases, the
  `Move to files :` status line, how the component reads `myvector.cnf`, column declarations
  in the online-updates guide, and more.

## Known limitations

Those of v1.26.12 apply unchanged; see `release/RELEASE_NOTES_v1.26.12.md` and
`docs/LIMITATIONS.md`. Found since v1.26.12 and not fixed in this release:

- An index build fails on a fresh container of a published image until `myvector.cnf` is
  written and, on plugin images, the index directory is set (#378).
- The component's `myvector.cnf` parser drops options after a line with an empty value, and a
  value cannot contain `|` or `,` (#379).
- The component keeps settings from a `myvector.cnf` that was removed or made unreadable until
  a restart, and its listener does not start when the file is created after the component
  (#380).
- `dist=IP` on an HNSW column is accepted and built as L2 (#381).

## Artifacts and images

As in v1.26.12: twelve archives (plugin for MySQL 8.0.46, 8.4.13 and 9.7.4, component for
8.4.13, 9.7.4 and 26.10.0, each for `linux-amd64` and `linux-arm64`) with `checksums.txt`,
and the same image tags. Each archive is built and tested for the one MySQL release in its
name.

## Verification

The release candidate `v1.26.12-rc3` was built from the same product source. Its gate, smoke
test and benchmark results are in `release/RC1_STATUS_v1.26.12.md`.
