# Known limitations

What MyVector does not do today, or does differently than you might expect. Each item links
to the issue tracking it. Items marked *(untested)* are not verified by this project's tests.

## Search

- **`MYVECTOR_IS_ANN(...)` on component builds needs v1.26.12 or later.** The
  annotation is a query rewrite. Component builds (`INSTALL COMPONENT`) from v1.26.9 and
  earlier releases don't have it ([#144](https://github.com/askdba/myvector/issues/144)); on
  those, call `myvector_ann_set()` directly. Components from v1.26.12 on
  ([#156](https://github.com/askdba/myvector/pull/156)) have the rewrite: it was verified
  on MySQL 8.4.8, 8.4.11, 9.7.0 and 26.7.0 with components built by the repo's build
  scripts on aarch64, and the v1.26.12 component images (MySQL 8.4.13, 9.7.4 and 26.10.0)
  have it. [#174](https://github.com/askdba/myvector/issues/174) reports the rewrite not
  firing on 8.4.11 in one setup, which we could not reproduce. If `MYVECTOR(...)` or
  `MYVECTOR_IS_ANN` fails on your server, use the `MYVECTOR COLUMN` comment and
  `myvector_ann_set()`, which work on every build. Plugin builds have always had the rewrite.
- **Uninstalling a component that has the query rewrite fails with ERROR 3540** while
  any other session that has run a query since the install is still connected
  ([#155](https://github.com/askdba/myvector/issues/155)). Each such session holds a
  reference to the component's `event_tracking_parse` service until it disconnects, and
  MySQL won't unload a component whose services are still referenced. This is MySQL
  behaviour, which the component can't change. The component's own binlog listener is
  one such session ([#189](https://github.com/askdba/myvector/issues/189)), and so is
  every application connection or open `mysql` client. Before uninstalling, run
  `CALL mysql.MYVECTOR_UNINSTALL_CHECK()` to list the other sessions.
  `CALL mysql.MYVECTOR_PREPARE_UNINSTALL(0)` checks for other client sessions first. If
  there are any, it raises an error naming them and leaves the listener running. If there
  are none, it stops the listener. `(1)` stops the listener and KILLs the other sessions.
  See [Uninstalling the component](usage.md#uninstalling-the-component).
- **Filtered search takes an explicit key list.** Pass the allowed keys as the fifth
  argument, e.g. `MYVECTOR_IS_ANN(..., 10, (SELECT JSON_ARRAYAGG(id) FROM t WHERE ...))`
  (see [Usage](usage.md#vector-search)). A predicate written *next to*
  `MYVECTOR_IS_ANN(...)` in the same `WHERE` clause is still applied to the k results
  afterwards, so it can return fewer than k rows. Building the key list costs one scan of
  the matching rows, which is slow when the filter matches most of a large table. For
  those filters, use `CALL mysql.MYVECTOR_ANN_FILTERED(...)` (see
  [Usage](usage.md#vector-search)).
- **`MYVECTOR_ANN_FILTERED` returns a result set.** You cannot join it or use it inside
  another query. When the predicate is so selective that 10,000 candidates hold fewer than
  k matches, it builds the key list after all: it then does the key list's work plus the
  rounds of candidates before it. It uses the session variables `@_myvector_sql`,
  `@_myvector_js` and `@_myvector_n`, and sets them to NULL when it is done. It also uses
  the prepared statement name `_myvector_stmt`, which replaces a statement of the same
  name in the session. A row written between its last round and its final query can make
  it return fewer than k rows.
- **Approximate results.** HNSW is approximate: recall depends on `ef` / `ef_search`. The
  release benchmark's recall@10 (0.978 on plugin 8.4 for v1.26.9) was measured on
  synthetic vectors at a single setting and is not comparable with published results;
  for recall against `ef_search` on a real dataset, see [Performance](PERFORMANCE.md)
  (#131).

## Building and running an index

- **The index procedures connect back to the server.** `MYVECTOR_INDEX_BUILD` needs
  `myvector.cnf` (host, user, password, port), and since v1.26.12 so do
  `MYVECTOR_INDEX_STATUS`, `MYVECTOR_INDEX_LOAD`, `MYVECTOR_INDEX_REFRESH` and
  `MYVECTOR_INDEX_DROP`, which check the column through that connection. Without the file
  the procedure returns an error row such as `ERROR: Error connecting to validate vector
  index request: Can't connect to local MySQL server through socket ''` (on the component:
  `ERROR: No connection settings for the index request: the config file myvector.cnf does
  not exist.`), and no index is built. Check the returned text: it is not an SQL error.
  The Docker images of v1.26.12.1 and earlier do not contain the file; later images write
  it when a container is first started on an empty data directory (see
  [Docker images](DOCKER_IMAGES.md#first-start-myvectorcnf-and-the-index-directory)).
- **Index files live in `myvector_index_dir`.** The plugin has this as a system variable
  (default `/mysqldata`, which must exist and be writable; it does not exist in the
  Docker images, where a build then returns `ERROR: index built but could not be saved to
  disk`: images after v1.26.12.1 set the variable to the data directory at first start,
  on earlier ones set it yourself). The component has no such variable: index files are written relative to the
  server's data directory.
- **A build that fails after it has read the table has already dropped the previous
  index.** A build that cannot read the table (no connection, `LOCK TABLES` or `SELECT`
  refused) leaves the index as it was, in memory and, for an HNSW or HNSW_BV index, saved
  (a KNN index is in memory only); up to v1.26.12.1 it left an empty index and saved it.
  But the new index is built in the place of the old one, not next to it: once the rows
  are read the old index is dropped, searches see the new one while it fills, and a build
  that then fails (the index is full, a row could not be added, the save failed) does not
  bring the old one back. A build after the column's options changed drops the old index
  before it reads the table. See [Usage](usage.md#what-a-failed-build-leaves).
- **A failed save is reported, not fatal.** Since v1.26.9-rc2 a build or `save` that cannot
  write the index returns `ERROR: ...` and leaves the server running. On v1.26.9-rc1 the
  same failure aborted `mysqld`.

## Index options and DDL

- **Option names are matched exactly** (#119). Integer keys are case-sensitive, so `m=64`
  is ignored and the default is used; write `M=64` (`MYVECTOR_INDEX_STATUS` shows the value
  in use, `M = 16`). Since v1.26.12 the value of `dist` is matched in any case
  (`dist=cosine` was L2 before), and `MYVECTOR_INDEX_STATUS` shows the metric in use, not
  the option as written.
- **Each index type has its own `dist` values, and the `MYVECTOR(...)` DDL refuses any
  other** ([#381](https://github.com/askdba/myvector/issues/381)). A KNN index takes `L2`,
  `Euclidean` (the same as `L2`), `Cosine` and `IP`; an HNSW index `L2`, `Euclidean`,
  `Cosine`, `CosineNorm` and `Angular`; an HNSW_BV index `Hamming`, which it uses whether
  or not `dist` is given. There is no inner-product HNSW index. `CREATE TABLE` or
  `ALTER TABLE` with, say, `MYVECTOR(type=HNSW,...,dist=IP)` fails with `MYVECTOR column
  dist option invalid: IP (type=HNSW accepts L2, Euclidean, Cosine, CosineNorm or
  Angular)`. Up to v1.26.12.1 the DDL checked `dist` against one list for all types: it
  accepted `dist=IP` on HNSW, `dist=CosineNorm` or `dist=Angular` on KNN, and any of
  those values on HNSW_BV, and it refused `dist=Hamming`.
- **A `dist` the index type does not know, in a column that already exists, falls back
  to L2.** The check above is made by the `MYVECTOR(...)` DDL only. A column created by
  an earlier version with `type=HNSW,dist=IP`, or a hand-written `MYVECTOR COLUMN` comment
  with such a value, keeps working as before: the index is built with L2, the error log
  gets `MyVector unknown dist option 'IP' for index ..., using L2` each time the index is
  opened, and `MYVECTOR_INDEX_STATUS` shows `Distance : L2`. An HNSW_BV index uses Hamming
  whatever its `dist` says. To get rid of the log line, change `dist=` in the column
  comment with `ALTER TABLE ... MODIFY` to a value the type takes (`dist=L2` gives the
  same index) and rebuild the index.
- **A `MYVECTOR(type=HNSW_BV,...)` column is `VARBINARY` on every MySQL version**
  ([#397](https://github.com/askdba/myvector/issues/397)). Up to v1.26.12.1 the DDL made it
  `VECTOR(dim)` on MySQL 9.0 and later, like a column of float vectors. A bit vector is
  `dim/8` bytes of bits, and a `VECTOR` column takes only the ones that happen to read as
  floats: the others fail with `ERROR 6136 ... cannot be converted to 'vector' type` (a
  length that is not a multiple of 4 bytes, or bytes that read as a NaN or infinite float).
  MySQL 8.0 and 8.4 were not affected. A column created that way is still `VECTOR(dim)`
  after the upgrade, and its index builds, loads and searches as before with the rows the
  column took. To make it take every bit vector, run `ALTER TABLE t MODIFY v
  MYVECTOR(type=HNSW_BV,dim=...,...)` with the column's options: the column becomes
  `VARBINARY` and keeps its rows. Then insert the rows that were refused and rebuild the
  index (an `online=Y` index gets them by itself). A table that holds no rows can as well
  be dropped and created again. Run the `ALTER TABLE` in strict SQL mode (the default):
  without it MySQL may cut a value that is too long instead of refusing the statement. If
  the `ALTER TABLE` fails with `Data too long for column`, nothing is changed, and the
  column holds values of more than `dim/8` bytes:
  `myvector_construct(..., 'i=float,o=bv')` returns whole 8-byte words, so 16 bytes for
  `dim=72`. Such a value does not fit a `MYVECTOR(type=HNSW_BV,...)` column on any MySQL
  version; use a `dim` that is a multiple of 64 with `i=float,o=bv`.
- **`myvector_display()` prints a bit vector as floats on MySQL 9.0 and later.** A stored
  value has no type marker there (on MySQL 8.0 and 8.4 it has one, and the bytes are
  printed as numbers from 0 to 255), so the function reads every value as floats. Use
  `HEX(v)` to look at a bit vector.
- **`type` is case-insensitive** since v1.26.9-rc2 (`hnsw` and `HNSW` both build HNSW).
  A column comment written without the `|` marker (`MYVECTOR COLUMN type=hnsw,...`) now
  builds HNSW; on earlier versions it silently built a brute-force KNN index.
- **A misspelled or missing `type` is an error.** `MYVECTOR_INDEX_BUILD` returns
  `ERROR: unknown index type 'hnws' ...` or `ERROR: missing index type ...` and builds nothing.
  Earlier versions built a brute-force KNN index and returned `SUCCESS`. A column comment
  with no `type=` must now say `type=KNN` explicitly. The plugin's `MYVECTOR(...)` DDL still
  defaults a missing type to KNN, and now rejects an unknown one at `CREATE TABLE`.
- **A line break or tab after `MYVECTOR COLUMN`** (a multi-line `COMMENT`) is read like a
  space (#158). Before this fix such a comment silently built a KNN index; if you built one
  on an earlier version, check `Type :` in `MYVECTOR_INDEX_STATUS`. Whitespace or a line
  break *before* `MYVECTOR COLUMN` is accepted too. Earlier, the `MYVECTOR_INDEX_*`
  procedures rejected it with "not a MYVECTOR column". `MYVECTOR` and `COLUMN` must
  still be separated by exactly one space.
- **The `MYVECTOR(...)` column type is matched literally.** The DDL rewrite looks for
  the upper-case text `MYVECTOR(` with no space. `myvector (type=...)` is a syntax error.
  A `COMMENT 'MYVECTOR(...)'` string does not declare a vector column: up to v1.26.9 the
  rewrite turned it into invalid SQL (#130); since v1.26.12 the table is created, and the
  `MYVECTOR_INDEX_*` procedures answer `The specified column is not a MYVECTOR column.`
  Write the comment as `MYVECTOR COLUMN type=...`. On MySQL 9.x you can use the native
  `VECTOR(n)` type with such a comment, as in [Docker images](DOCKER_IMAGES.md).

## Data model

- Row keys are integers (`TINYINT` to `BIGINT`, signed or unsigned; `KeyTypeInteger`).
  Online updates (`online=Y`) take the same key types; before #204 they applied only
  `INT` keys and silently skipped the others.
- Use non-negative keys. A key is stored as an unsigned 64-bit number, so a negative key
  becomes 2^64 minus its absolute value: `-7` is stored as `18446744073709551609`. The
  index build and online updates agree on that value (#204), but searches return it as
  that unsigned number, not as `-7`, and a filtered search's key list
  (`JSON_ARRAYAGG(id)` as the fifth argument of `MYVECTOR_IS_ANN` or
  `myvector_ann_set`) rejects negative keys.
- Vectors are 32-bit floats (`FP32`); the default maximum dimension is 4096
  (`myvector_max_vector_dim`, a plugin variable).
- Distance metrics: L2, Cosine and inner product.

## Platforms and versions

| | Plugin (`INSTALL PLUGIN`) | Component (`INSTALL COMPONENT`) |
|---|---|---|
| MySQL 8.0 | yes | no build planned |
| MySQL 8.4 | yes | yes |
| MySQL 9.x | 9.7 (9.0 is no longer built or tested) | 9.7 |
| MySQL 26.10 (Innovation) | no (ABI) | yes; new, short track record |

- **Windows is not supported** (#80).
- **Percona Server:** the component is built for Percona Server 8.4
  (`scripts/build-component-percona-8.4-docker.sh`) and tested in CI on the
  `percona/percona-server` 8.4 image: the smoke test and the pre-release gate, in a job
  that does not block merges yet (#359). No Percona binaries or images are published;
  build it yourself. The plugin and other Percona Server versions are not built or tested.
- **MariaDB is not built or tested.**
- **macOS:** no prebuilt binaries; use the Docker images, or see
  [Building on macOS](BUILDING_MACOS.md). There is no Homebrew formula.
- **Prebuilt archives are for Linux** (`linux-amd64` and `linux-arm64`), each built and
  tested for the one MySQL release in its name: in v1.26.12 the plugin for MySQL 8.0.46,
  8.4.13 and 9.7.4, the component for 8.4.13, 9.7.4 and 26.10.0. For another release,
  build for it.

## Benchmarks

- In Docker mode, the default and what CI runs, queries are timed through one `mysql`
  client session inside the container (before #124 was fixed, each query paid about 67 ms
  of `docker exec`). Treat that QPS and latency as relative; recall, index build time and
  batched insert throughput are meaningful. `myvectorbench.py --server host` (#133) times
  queries against a `mysqld` on the host instead; see [Performance](PERFORMANCE.md).
- The release benchmark uses synthetic data and one `ef_search` setting. The `ef_search`
  sweep on the Performance page uses a real dataset (#131).
