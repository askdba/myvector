# Release Notes - v1.26.12

Release date: 2026-12-26
Previous release: v1.26.9

## Summary

v1.26.12 is a large release: about 400 commits since v1.26.9.

- **HNSW indexes can be stored in InnoDB** (`storage=innodb`, component builds only; RFC-005).
  The index is then crash-safe through InnoDB and part of physical and logical backups. It can be
  an online index, it can be moved between files and InnoDB without a rebuild, and with
  `myvector_index_replication = ON` replicas can follow the primary's index instead of building
  their own. That last mode is **experimental** in this release. `storage=file` stays the default.
- **Filtered vector search**: the `k` nearest rows among those a filter allows, by a key list or
  by a `WHERE` predicate.
- **Component builds have the query rewrite**: the inline `MYVECTOR(...)` column type and
  `WHERE MYVECTOR_IS_ANN(...)` now work with `INSTALL COMPONENT`.
- **Online indexes (`online=Y`) are much more reliable.** Before this release they applied only
  INSERTs, stopped updating after a restart or an idle second, and skipped tables keyed by
  anything but `INT`. A file-backed online index could be corrupted by its first checkpoint after
  a restart.
- **Several `mysqld` crashes and memory-safety bugs are fixed**, some of them reachable by any
  SQL user.
- **MySQL 26.10** (Innovation, component only) replaces 26.7.

Read **Upgrade notes / behaviour changes** before upgrading: several statements that used to
succeed silently are now errors, and some indexes must be rebuilt.

## Added

### Indexes stored in InnoDB (RFC-005, component builds only)

- **`storage=innodb`** in an HNSW column's options keeps the index in tables of a new `myvector`
  schema (`index_meta`, `index_vectors`, `index_links`, `index_upper`) instead of files in
  `myvector_index_dir`. Build, load, status and drop work as for `storage=file`. A load checks
  CRCs, the header and every neighbor list before the graph is used. Requirements:
  `gtid_mode = ON`, a writable server (not `read_only` / `super_read_only`; see replicated mode
  below), and a `max_allowed_packet` large enough for one node. See
  [`docs/usage.md`](../docs/usage.md#storing-an-index-in-innodb-storageinnodb).
- **Online indexes (`online=Y`) with `storage=innodb`.** The binlog listener follows the binlog
  by GTID and saves the parts of the index that changed every `myvector_checkpoint_interval`
  seconds (`myvector.cnf`, default 300). After a restart or a crash the index is loaded from its
  last checkpoint and the transactions after it are applied from the binary log. A checkpoint
  pauses online updates only while it copies what changed (up to
  `myvector_checkpoint_buffer_bytes`, default 1 GB), then writes the copy while updates continue.
  When the changes do not fit in that buffer, online updates wait until the checkpoint is
  written, and the error log says so.
- **`CALL mysql.MYVECTOR_INDEX_MIGRATE('db.table.column', 'innodb' | 'file')`** moves an existing
  index between files and InnoDB without a rebuild. It can be repeated after an error or a crash
  and continues from the step it reached. `MYVECTOR_INDEX_STATUS` shows a `Migration :` line
  while a move is unfinished.
- **Replicated mode (experimental).** With `myvector_index_replication = ON` in `myvector.cnf`
  on every server of a topology, the rows of `storage=innodb` indexes are written to the binlog:
  the primary builds and checkpoints, and replicas load the primary's index and apply each of
  its checkpoints, also when they are read-only. Asynchronous replication only. An `online=Y`
  index on a replica also applies the row changes after the primary's last checkpoint, in
  memory, from the replica's own binary log (catch-up, RFC-005 Phase 2c): a search there sees
  a row about as soon as the replica has it. Nothing of that is stored, and a replica still
  writes no index rows. `MYVECTOR_INDEX_STATUS` shows `Catch-up : on`, or `off` with the
  reason. See "Replica freshness" under Known limitations for when it does not apply.
  - **`CALL mysql.MYVECTOR_INDEX_TAKEOVER()`** makes a server the writer of every
    `storage=innodb` index after a failover, or on a server restored or cloned from the primary.
    It reports for each index whether it resumed from its last checkpoint or needs
    `MYVECTOR_INDEX_BUILD`.
  - `MYVECTOR_INDEX_MIGRATE` works in this mode in both directions, run on the primary. After a
    move to `file` the copy in InnoDB is kept for `myvector_migration_retain_seconds` (default
    86400) while each replica writes the index to its own files. A replica writes an `online=Y`
    index too, once it has applied the changes since the primary's last checkpoint from its
    own binary log (PR #360); where catch-up is off (see "Replica freshness") it needs
    `MYVECTOR_INDEX_BUILD` on that replica before the retained copy is removed.
  - Without replicated mode, building or moving an index to `storage=innodb` while replicas are
    connected gives a warning.
- **Chunk sizes can be set**: `myvector_index_vec_chunk_bytes` (default 4194304) and
  `myvector_index_lnk_chunk_bytes` (default 262144) in `myvector.cnf`, 64 to 268435456, for
  indexes built afterwards. Every save and every checkpoint that writes rows is logged with its
  duration and what it wrote.
- **Measurements** of `storage=innodb` against `storage=file`:
  [`docs/RFC-005-PHASE3-MEASUREMENTS.md`](../docs/RFC-005-PHASE3-MEASUREMENTS.md) and
  [`docs/RFC-005-D2-LINK-LAYOUT.md`](../docs/RFC-005-D2-LINK-LAYOUT.md). In short, at
  1,000,000 × 768 on MySQL 8.4: searching is the same on both; `innodb` loads 18 times slower
  (36.8 s against 2.0 s) and comes back from a clean restart 38 times slower (211 s against
  5.6 s); its checkpoints write less than the file backend's after inserts and several times
  more after scattered vector updates.

### Search

- **Filtered search by key list** (PR #157). `MYVECTOR_IS_ANN` and `myvector_ann_set` take an
  optional fifth argument, the keys of the rows that may be returned, and return the `k` nearest
  rows among them:

  ```sql
  SELECT id FROM docs
  WHERE MYVECTOR_IS_ANN('db.docs.embedding', 'id', @q, 10,
        (SELECT JSON_ARRAYAGG(id) FROM docs WHERE category = 'books'));
  ```

- **Filtered search by predicate**, for filters that match much of a large table:

  ```sql
  CALL mysql.MYVECTOR_ANN_FILTERED('db.docs.embedding', 'id', @q, 10, 'archived = 0');
  ```

  Plugin and component. The procedure is `SQL SECURITY INVOKER`: the predicate runs with the
  caller's privileges.
- **Query rewrite on component builds** (PR #156, issue #144): the inline `MYVECTOR(...)` column
  type and `WHERE MYVECTOR_IS_ANN(...)` work with `INSTALL COMPONENT`, through MySQL's Event
  Tracking Parse service. The `MYVECTOR COLUMN` comment and `myvector_ann_set()` still work on
  every build.

### Operations

- **`MYVECTOR_UNINSTALL_CHECK()`, `MYVECTOR_PREPARE_UNINSTALL(kill_others)` and
  `MYVECTOR_BINLOG_STOP()`** (component; issues #155, #189) list the sessions that would make
  `UNINSTALL COMPONENT` fail, stop the binlog listener, and optionally KILL the other sessions.
  `sql/myvector_uninstall_component.sql` uses them.
- **Skipped online updates are visible** (issue #205). When the binlog listener has to skip a
  table's row events, it logs `Online updates for db.t: skipping row events (...)` once per table
  and reason, and `MYVECTOR_INDEX_STATUS` shows `Online events skipped : N (reason: n, ...)`.
- **MySQL 26.10 Innovation** (component only): `scripts/build-component-26.10-docker.sh`, CI
  jobs, and the image tags `mysql26.10` and `mysql26.10.0`.
- **Image tags that name the exact MySQL release**: `mysql8.0.46`, `mysql8.4.13`, `mysql9.7.4`
  (plugin) and `mysql8.4.13-component`, `mysql9.7.4-component`, `mysql26.10.0` (component), next
  to the existing moving tags.
- **`myvectorbench.py --server host`** (issue #133) benchmarks against a real `mysqld` started
  from Oracle's tarball instead of a container.
- **Movie Finder demo app** (`examples/movie-finder/`): semantic search over about a million
  TMDB movies with one `docker compose up`.
- **CI:** a blocking `integration-scripts.yml` workflow runs the Docker-based test scripts
  against the plugin (8.4) and the components (8.4, 9.7, 26.10); a `unit-tests` job; the
  pre-release gate now blocks for 8.4 and 9.7.

## Changed

- **A missing or unknown index `type` is an error** (PR #160). See the upgrade notes.
- **HNSW graphs are built with more links per node** (hnswlib's `keepPrunedConnections`), which
  gives better recall at the same `ef_search`: on fashion-mnist-784, recall@10 at `ef_search=10`
  went from 0.934 to 0.971. It applies to indexes built with this release; an existing index
  gains it when it is rebuilt.
- **Distance computations are vectorized** (L2, inner product and cosine; NEON on arm64, SSE on
  x86). As measured for the change on arm64, the fashion-mnist-784 index build took 48.3 s
  instead of 82.5 s.
- **Index build time against v1.26.9 depends on the architecture.** With both libraries
  measured on the same machine (component, MySQL 8.4, 10,000 synthetic rows of 128
  dimensions): on x86 the build is **about 20% to 28% slower** than v1.26.9 (three runs of
  each: 1.51–1.59 s → 1.87–1.91 s on an AMD EPYC 9V45, 2.27–2.42 s → 2.97–3.00 s on an EPYC
  9V74); on arm64 it is about 25% faster (two runs of v1.26.9, 6.4 and 6.8 s, against three
  of this release, 4.8–4.9 s). Insert throughput is the same on
  x86. In that benchmark the cause on x86 is the graphs with more links per node (above):
  this release built without that change builds as fast as v1.26.9 on the same machine (0%
  and +1% at 10,000 rows, against +26% and +30% with it). The vectorized distances make no
  measurable difference on x86, where a hand-written SSE path was already in use; on arm64
  they outweigh the cost of the denser graphs. At 50,000 rows the build was 12% slower than v1.26.9 on x86
  (one machine, three runs of each, wide spread). An x86 build uses SSE only; there is no
  run-time dispatch to AVX (#173).
- **Component: `myvector_construct()` with constant arguments is converted once per statement**,
  not per row (issue #214). Brute-force KNN over 10,000 rows went from about 157 ms to about
  10 ms, the plugin's speed.
- **Docker images are based on the exact MySQL release they were built for**: plugin images on
  8.0.46, 8.4.13 and 9.7.4, component images on 8.4.13, 9.7.4 and 26.10.0. A plugin or component
  library built for one MySQL release can crash another, and the images used to follow the
  floating `mysql:8.4` / `mysql:9.7` tags.
- **The MCP components moved to
  [askdba/mysql-mcp-components](https://github.com/askdba/mysql-mcp-components).** They were
  developed in this repository after v1.26.9 and were never part of a MyVector release.

## Fixed

Crashes and memory safety:

- **A search while an HNSW index is being rebuilt no longer crashes `mysqld`** (#322), and a
  reload or rebuild under concurrent searches no longer uses freed memory.
- **An insert past an HNSW index's `size=` crashed `mysqld`** (#285), from
  `MYVECTOR_INDEX_BUILD` and from an online INSERT. The build now reports
  `... is full: N rows were not added ...`, and `MYVECTOR_INDEX_STATUS` shows
  `Rows rejected (index full)`.
- **A search on an HNSW index with no graph crashed `mysqld`** (#265). It now fails with
  `Vector index is not loaded. Run MYVECTOR_INDEX_LOAD or MYVECTOR_INDEX_BUILD first.`
- **Building an `online=Y` index while the binlog listener has a backlog** no longer crashes
  `mysqld` (#187).
- **`myvector_ann_set()` with `nn=10000` over keys of 12 digits or more** wrote past its result
  buffer on the plugin (SIGSEGV) and cut the JSON short on the component.
- **The component no longer exports its service placeholders** (#301). Three of its
  `mysql_service_<name>` pointers had the names of globals `mysqld` exports, so loading the
  library made `INSTALL COMPONENT` and `UNINSTALL COMPONENT` write the server's own pointers.
  Linux builds now keep the placeholders local.
- **`myvector_is_valid(<vector>, NULL)` no longer stops the server** (#351). In v1.26.9 and
  earlier a NULL dimension was read through a null pointer and `mysqld` stopped, on the plugin
  and on the component; any account that can call the function could do it. It now returns 0.
  This alone is a reason to upgrade. The same fix makes the function work on MySQL 9.0 and
  later (9.7 and 26.10), where it returned 0 for every vector: it now returns 1 when the value
  has the given dimension and is a whole number of floats. On 8.0 and 8.4 it keeps checking the checksum. The dimension is
  read as an integer whatever type is passed (`'3'` is 3).
- **Findings of a security audit.** A NULL id or vector in a row read by `MYVECTOR_INDEX_BUILD`
  crashed the plugin; a malformed `MYVECTOR_IS_ANN(...)` threw inside the query rewrite;
  `myvector_construct()` on the plugin overflowed a buffer on an over-long number or an
  unterminated list; `myvector_ann_set()` and the index build read past a vector shorter than
  the index's dimension; a direct call of `myvector_search_open_udf` skipped the checks of the
  `MYVECTOR_INDEX_*` procedures; the key column name was put into SQL unquoted on the plugin; a
  column name with path separators could place index files outside `myvector_index_dir`; a
  damaged or crafted index file could corrupt memory at load; an `ef_search` of any size was
  accepted. All are fixed, each with a test in the `integration-scripts` workflow.

Online indexes:

- **A file-backed online index is no longer corrupted by the first checkpoint after a restart**
  (#325), and **keeps following the binlog after a crash during a checkpoint** (#327). Plugin
  and component.
- **Online DELETE and UPDATE reach `online=Y` indexes** (#188 component, #194 plugin). Before,
  only INSERTs were applied: a deleted row was still returned, and an updated one was ranked by
  its old vector.
- **Online updates survive a restart**: the component's listener now starts when the server
  does (#186) and replays the rows applied since the index was last saved (#190); the plugin
  finds its online columns again after a restart (it queried `test.myvector_columns`).
- **Plugin: online indexes stopped updating about a second after the server went idle** (#166).
- **Component: online updates continue after the listener's binlog connection is killed**
  (#179).
- **Integer keys of any width** (#204): for a table keyed by `BIGINT`, `SMALLINT`, `MEDIUMINT`
  or `TINYINT` every online change was skipped, with nothing logged.
- **KNN indexes took online updates without `online=Y`** (#287). See the upgrade notes.
- **An online index stored in InnoDB is no longer loaded with changes missing** on a server
  started from a clone or a restore (#329).

Search results and index contents:

- **A loaded HNSW index searched with ef = 10 instead of its own `ef`** (#291), so recall
  dropped after every `MYVECTOR_INDEX_LOAD` and every restart until the index was rebuilt.
- **`ef_search` in a search's options applies to that query only** (PR #167, issue #165). It
  used to be stored on the shared index and changed every later query of every session.
- **`dist=` is matched without regard to case** (PR #142, issue #119). `dist=cosine` used to
  become L2 silently. See the upgrade notes.
- **`MYVECTOR_INDEX_BUILD` reused a stale index** after the table or its COMMENT changed (#283).
- **A dropped table's index is removed** (component): the listener acts on `DROP TABLE` and
  `DROP DATABASE`, also for indexes that are not online and for those reloaded after a restart
  (#333). Before, a search could return the dropped table's rows under a recreated table's name.
- **A cosine index no longer holds zero vectors after a build** (#334).
- **`myvector_distance()`**: a NULL input gives NULL for that row only instead of for every
  later row of the statement (#170); vectors of different dimensions are an error instead of a
  distance over the shorter one (#171).
- **A multi-line column comment** (a line break or tab after `MYVECTOR COLUMN`) silently built
  a KNN index (PR #159, issue #158); a comment that starts with whitespace was rejected by the
  procedures.
- **A `COMMENT 'MYVECTOR(...)'` string** is no longer rewritten as if it were the inline
  `MYVECTOR(...)` column type (PR #143, issue #130).

Install, uninstall and loading:

- **A failed `MYVECTOR_INDEX_LOAD` reported `SUCCESS`** (#265). See the upgrade notes.
- **Component: `UNINSTALL COMPONENT` failed with ERROR 3540 while the binlog listener ran**
  (#189).
- Component build scripts: a failed configure is repeated on the next run, and the MySQL source
  is no longer cloned again on every run.

`CHANGELOG.md` has the full text of every entry.

## Documentation updates

- `docs/usage.md`: "Declaring a Vector Column", filtered search, "Storing an index in InnoDB"
  (online indexes, replicated mode and failover, moving an index, sizing), uninstalling the
  component.
- `docs/CONFIGURATION.md`: the new `myvector.cnf` settings.
- `docs/RFC-005-INNODB-INDEX-STORAGE.md` (design, and what was built),
  `docs/RFC-005-PHASE3-MEASUREMENTS.md`, `docs/RFC-005-D2-LINK-LAYOUT.md`.
- `docs/LIMITATIONS.md`, `docs/ONLINE_INDEX_UPDATES.md`, `docs/DOCKER_IMAGES.md`,
  `docs/BUILD_MODES.md`, `docs/DEV_TEST_ENVIRONMENT.md`, and a Performance page on the docs site.
- `docs/MCP_COMPONENTS.md` now points to the new repository.

## Upgrade notes / behaviour changes

### Check before upgrading

- **An unknown or missing index `type` is an error** (PR #160). Earlier versions built a
  brute-force KNN index for any type they did not recognise and returned `SUCCESS`.
  `MYVECTOR_INDEX_BUILD` and `MYVECTOR_INDEX_STATUS` now return
  `ERROR: unknown index type 'hnws' for db.t.v. Use type=KNN, HNSW or HNSW_BV` or
  `ERROR: missing index type for db.t.v. ...` and build nothing. The plugin's
  `MYVECTOR(type=<unknown>, ...)` DDL fails at `CREATE TABLE` with
  `MYVECTOR column type invalid`. An `online=Y` column with a bad type is not loaded at startup
  (`Online index <name> not loaded: ERROR: ...` in the server log) and searches on it fail.
  **Action:** a hand-written column comment with no `type=` must say `type=KNN`. Correct a bad
  type with `ALTER TABLE ... MODIFY ... COMMENT` and rebuild the index.
- **A KNN index takes online updates only with `online=Y`** (#287). Earlier versions updated
  every KNN index from the binlog whatever its column said. **Action:** add `online=Y` to the
  options of a KNN column that relied on this, then run `MYVECTOR_INDEX_BUILD`. `online=y`
  (lower case) now counts as online for HNSW too.
- **`dist=` in lower case now selects the metric it names** (PR #142). An index declared with
  `dist=cosine` (or another case variant of `Cosine`, `CosineNorm`, `Angular`, `IP`) was built
  as L2 by earlier versions. After an upgrade it is built with the named metric the next time it
  is built, and its results change. `MYVECTOR_INDEX_STATUS` now shows the metric in use
  (`Distance : Cosine`), not the option as written. An unknown `dist` value is logged as an
  error, and the plugin's inline `MYVECTOR(...)` DDL rejects it.
- **A file-backed online index damaged by #325 is refused at load** with
  `Index seems to be corrupted ...; Rebuild it with MYVECTOR_INDEX_BUILD`, instead of being
  used. Any file-backed `online=Y` index that went through a restart and a later checkpoint on
  an earlier version can be affected. **Action:** rebuild it with `MYVECTOR_INDEX_BUILD`.
- **Indexes built from a multi-line comment on an earlier version may be KNN** (issue #158).
  Check `Type :` in `MYVECTOR_INDEX_STATUS` and rebuild.

### Statements that now fail or answer differently

- **`MYVECTOR_INDEX_LOAD`** returns `ERROR: no saved index for ... Build it with
  MYVECTOR_INDEX_BUILD.` when the index has no saved files, and an error when the files exist
  but cannot be loaded. Both used to report `SUCCESS` and leave an empty index, so searches
  returned nothing. Searches on an index that is not loaded now fail with
  `Vector index is not loaded.` The loader also checks more of a file than before (header
  sizes, node ids, every neighbor list), so a damaged file that used to load is refused.
- **`MYVECTOR_INDEX_BUILD` on a table with more rows than `size=`** returns an error naming the
  index (`... is full: N rows were not added ... Rebuild it with a larger size`) instead of
  crashing the server.
- **`MYVECTOR_INDEX_BUILD` of a cosine index skips zero vectors** (#334), as online inserts
  already did, and says so: `... rows : N. Skipped K zero-magnitude vectors (cosine).` Such rows
  are no longer returned by searches.
- **`myvector_distance()`** fails the statement for vectors of different dimensions
  (`vectors have different dimensions (N and M)`) and for an unknown metric; both used to return
  a number or NULL.
- **`ef_search`** given in a search's options no longer changes later queries, and values above
  10,000 are treated as 10,000. A reloaded index searches with its own `ef` again, so its
  queries do more work than they did after a reload on v1.26.9 and return better results.
- **`myvector_ann_set()`** refuses a query vector shorter than the index's dimension.
- **Indexes created with this release are not node-for-node the same** as those v1.26.9 built
  from the same rows (more links per node), so a search can return a different, usually better,
  top `k` after a rebuild.
- **`Current Rows`** in `MYVECTOR_INDEX_STATUS` excludes deleted rows.
- **Component: `DROP TABLE` / `DROP DATABASE` now removes the dropped tables' indexes** from
  memory and from disk.
- **Component: every statement passes through the query rewrite**, as on the plugin. One
  consequence: `UNINSTALL COMPONENT` fails with ERROR 3540 while any other session that has run
  a statement since the install is connected (this is how MySQL treats the service the rewrite
  uses). Use `sql/myvector_uninstall_component.sql`, which stops with an error naming those
  sessions before it drops anything, or call `MYVECTOR_PREPARE_UNINSTALL(1)` to KILL them.
  A connected replica counts as such a session, and it is found only after the binlog listener
  has been stopped: when the script stops for that reason, online index updates stay off until
  the server is restarted. Stop replication on the replicas before running the script.
- **Component: upgrading a v1.26.9 installation.** The steps, as run once on the published
  v1.26.9 image (`mysql8.4-component`, MySQL 8.4.11, arm64) with an online index and its binlog
  listener running:
  1. Run the `sql/myvector_uninstall_component.sql` **of v1.26.9**. This release's script starts
     with `CALL MYVECTOR_PREPARE_UNINSTALL(0)`, a procedure v1.26.9 does not have, and stops at
     its first statement there. In the test the v1.26.9 script ended without an error. If its
     `UNINSTALL COMPONENT` fails with ERROR 3540 instead (issue #189), the component is still
     registered: do not go on. Restart the server with the v1.26.9 library still in place and
     run `UNINSTALL COMPONENT 'file://myvector';`. v1.26.9 does not start its binlog listener
     when the server starts, and in a test the statement succeeded after a restart. Check that
     `SELECT COUNT(*) FROM mysql.component WHERE component_urn = 'file://myvector'` returns 0
     before step 2.
  2. Replace the library (`myvector.so` and `myvector.json` in the plugin directory).
  3. **Restart the server.** Without a restart the server keeps running the v1.26.9 code:
     after the uninstall the old library was still loaded, a following `INSTALL COMPONENT` used
     it again, and this release's functions (`myvector_binlog_stop`, for one) did not exist.
  4. Run this release's `sql/myvector_install_component.sql`.
  5. **Rebuild every `online=Y` index** with `MYVECTOR_INDEX_BUILD`. The index written by
     v1.26.9 loaded in every test run, but in one run of three a row inserted after its last
     build was missing from it (the index files carried a newer binlog position than the rows
     saved in them; v1.26.9 does not replay the binary log after a restart either). In the
     other two runs, made with a build of `v1.26.12-rc1`, the row was there. Do not rely on it.
     After the rebuild every row was found in all three runs, and a row inserted afterwards
     was still in the index after another restart.
  6. Bring back the other indexes as after any restart: `MYVECTOR_INDEX_LOAD` for an HNSW
     index (one built by v1.26.9 without `online=Y` loaded and answered in the test), and
     `MYVECTOR_INDEX_BUILD` for a KNN index, which is kept in memory only and has no files to
     load.

  From this release on, uninstall with the script of the installed release. Not tested: MySQL
  9.7, x86_64, a replica, and a step 1 that does end in ERROR 3540 (the uninstall after a restart
  was tested on a server whose script had not failed).

### Installing and upgrading the SQL objects

- The procedures added in this release (`MYVECTOR_ANN_FILTERED` on both builds;
  `MYVECTOR_INDEX_MIGRATE`, `MYVECTOR_INDEX_TAKEOVER`, `MYVECTOR_BINLOG_STOP`,
  `MYVECTOR_UNINSTALL_CHECK`, `MYVECTOR_PREPARE_UNINSTALL` on the component), the `myvector`
  schema and the locked account `'mysql.myvector'@'localhost'` are created by
  `sql/myvectorplugin.sql` and `sql/myvector_install_component.sql`. A server that keeps the SQL
  objects of v1.26.9 has none of them. Uninstalling the component and installing it again keeps
  the indexes stored in InnoDB: the install script creates the schema with `IF NOT EXISTS`, and
  the uninstall script leaves it in place.
- `storage=innodb` needs the **component** and **`gtid_mode = ON`**. The plugin build refuses it
  (`storage=innodb needs the MyVector component ...`), and so does a server with GTID mode off
  (`storage=innodb needs gtid_mode=ON`).
- Replicated mode needs `binlog_format = ROW` and the same `myvector_index_replication` setting
  on every server. An index stored in InnoDB before the setting was turned on is not converted:
  drop it on each replica, then build it again on the primary.
- **Before downgrading** to a version without `storage=innodb`, move every such index back with
  `CALL mysql.MYVECTOR_INDEX_MIGRATE('db.table.column', 'file')`. In replicated mode each replica
  writes its own files after that. Once a replica has applied the primary's transactions up
  to the move, check with `MYVECTOR_INDEX_STATUS` there that the index shows `Storage : file`
  and no `Not loaded :` line; downgrade the replica only then. An `online=Y` index on a
  replica where catch-up is off is not written: run `MYVECTOR_INDEX_BUILD` for it there.
  On every server, primary or replica: the files of an `online=Y` index hold what its last
  checkpoint saved (at a binary log rotation), not the rows applied since, and v1.26.9 does
  not read the binary log again for them after a restart (seen in the upgrade test above). Run
  `MYVECTOR_INDEX_BUILD` for each `online=Y` index on the downgraded server before using it.

### Artifacts and images

- **MySQL 26.10 replaces 26.7.** This release publishes the image tags `mysql26.10` and
  `mysql26.10.0`; `mysql26.7` is no longer built and stays at v1.26.9. `scripts/pre-release-test.sh`, CI and
  `scripts/smoke-published-images.sh` use 26.10. MySQL 26.10 is component-only, as 26.7 was.
- **Release archives: twelve instead of two**, for `linux-amd64` and `linux-arm64`, built for
  the MySQL releases the images run:
  - component: `myvector-component-mysql8.4.13-…`, `…mysql9.7.4-…`, `…mysql26.10.0-…`;
  - plugin (new): `myvector-plugin-mysql8.0.46-…`, `…mysql8.4.13-…`, `…mysql9.7.4-…`, each with
    `myvector.so` and `myvectorplugin.sql`.

  Each archive is built in an Oracle Linux 9 container and, before it is attached, loaded into
  the stock `mysql:<release>` image and tested there; a release is not created if one is
  missing. `checksums.txt` can be checked with `sha256sum -c` next to the downloaded files.
  Each archive is built and tested for the one MySQL release in its name. One other pairing
  is exercised: the benchmark workflow builds the component against 8.4.8 and runs its
  workload in 8.4.13, and that works. No test gate covers a release other than the one built
  for, so on another release build for it (`scripts/build-component-*-docker.sh`,
  `scripts/build-plugin-8.4-docker.sh`).
- **The archives of v1.26.9 and of `v1.26.12-rc1` were for MySQL 8.4.8 and 9.7.0, amd64 only,
  and the 8.4.8 one did not load in the official MySQL image**: it was built on the Ubuntu
  runner, so it needed glibc 2.38 and a separate `libmysqlclient.so.24`, which Oracle Linux 9
  (the base of `mysql:8.4`), RHEL 9 and Ubuntu 22.04 do not have. Archives for those two
  releases are no longer attached.
- **The moving image tags** (`mysql8.0`, `mysql8.4`, `mysql9.7`, `latest`, `mysql8.4-component`,
  `mysql9.7-component`) now run MySQL 8.0.46, 8.4.13 and 9.7.4. `Dockerfile.component`,
  `Dockerfile.oraclelinux8` and `Dockerfile.oraclelinux9` require the `MYSQL_VERSION` build
  argument.
- **Release candidates are prereleases with their own image tags** (PR #352). A tag with a
  suffix, such as `v1.26.12-rc1`, creates a GitHub prerelease and publishes its images as
  `<tag>-v1.26.12-rc1` (`mysql8.4-v1.26.12-rc1`, `mysql8.4-component-v1.26.12-rc1`,
  `mysql26.10-v1.26.12-rc1`, ...). `latest` and the moving tags above stay on the last final
  release until the final tag. Release candidates of v1.26.9 and earlier moved them.
- **The MCP components are not in this repository, its artifacts or its images.**
  `component_mcp_guard`, `component_mcp`, the `mysql_mcp` SQL tool pack and the
  `ghcr.io/askdba/mysql-mcp` images are in
  [askdba/mysql-mcp-components](https://github.com/askdba/mysql-mcp-components). The
  `MYVECTOR_BUILD_MCP` and `MYVECTOR_BUILD_MCP_ENDPOINT` build options are gone.
- MySQL 8.0 stays supported by the plugin.

## Known limitations

The full list is in [`docs/LIMITATIONS.md`](../docs/LIMITATIONS.md). For this release:

**Indexes stored in InnoDB**

- **Component only.** `storage=innodb` is not ported to the plugin build in this release, and
  `storage=file` remains the default for new indexes.
- **Replicated mode is experimental.** It is tested with one primary and one or two replicas
  under asynchronous replication, in the `integration-scripts` workflow. Use it where an index
  can be rebuilt if something goes wrong.
- **Group Replication is not supported in replicated mode.** A server that is a member of a
  group refuses to build, load, checkpoint, migrate or drop a `storage=innodb` index while
  `myvector_index_replication = ON`, with
  `myvector_index_replication=ON does not support Group Replication yet`. Searches are not
  checked: an index that was loaded before the server joined a group can still answer from
  memory, without being saved or brought up to date, so do not take a search that answers as a
  sign that the setup works. On a group, use
  `storage=file`, or leave the setting `OFF`. An index already stored in replicated mode has to
  be moved to files with `MYVECTOR_INDEX_MIGRATE(..., 'file')` before Group Replication is
  started, and every replica must have applied the move and have the index in its own files by then
  (`Storage : file`, no `Replication :` line and no `Not loaded :` line in its
  `MYVECTOR_INDEX_STATUS`). For a group
  that was formed with such indexes there is no tested procedure in this release: on its
  members those indexes cannot be used. The guard is tested on a group of one member only. See
  `docs/usage.md`.
- **Replica freshness in replicated mode.** An `online=Y` index on a replica applies the rows
  written after the primary's last checkpoint from the replica's own binary log (catch-up).
  Its limits:
  - After each checkpoint the replica reads its binary log again from the start of the file
    that holds the checkpoint's last transactions. The rows written since the
    checkpoint are missing from searches there at first and come back as the read reaches
    them. Until the read is through, the server's other online indexes (file-backed ones,
    and ones it writes) receive nothing new.
    If the read takes longer than `myvector_checkpoint_interval`, the next checkpoint starts
    it again and the index stays behind; a smaller `max_binlog_size` shortens the read.
    `Catch-up : on` says that the listener applies the changes, not that it has reached the
    end of the log.
  - It needs `log_replica_updates = ON` (the default), the listener's connection settings on
    the replica, and a retained binary log file that starts inside the checkpoint's
    transactions. A transaction the replica committed itself that no checkpoint includes
    rules out every later file. Without these the status shows `Catch-up : off` with the
    reason (or stays at `starting` when no listener runs), and the index holds what the
    primary's last checkpoint held: rows written since are in the replica's table but not in
    its ANN results until the next checkpoint arrives. `myvector_checkpoint_interval`
    (default 300 s) is how often the primary starts one, not a bound.
  - An index that is not online has no catch-up: it is as new as the primary's last build or
    refresh.
  - Tested with one primary and one replica on 8.4, 9.7 and 26.10
    (`scripts/test-innodb-catchup.py`): changes after a checkpoint, a replica restart,
    checkpoints under a write load, parallel appliers, a replication filter on another table,
    `log_replica_updates = OFF`, a takeover. Not tested: large binary log files, binary logs
    purged under a running replica, multi-source replication.
- **Read-only servers in standalone mode** (RFC-005 D13). Without replicated mode every server
  writes its own index rows, so a server with `read_only` or `super_read_only` on refuses to
  build, load or checkpoint a `storage=innodb` index. The column comment replicates, so a
  read-only replica cannot choose another storage for itself: keep `storage=file` on such a
  topology, or use replicated mode.
- **After a failover**, no server writes the index rows until `MYVECTOR_INDEX_TAKEOVER` is
  called on the new primary. The old primary must be stopped or read-only first: nothing inside
  the database prevents two servers from both writing the rows. A replica can resume an online
  index only with `log_replica_updates = ON` and binary logs kept since the last checkpoint;
  otherwise the takeover reports that the index needs `MYVECTOR_INDEX_BUILD`.
- **Moving an `online=Y` index back to files in replicated mode**: a replica writes such an
  index to its own files only where catch-up is on (`log_replica_updates = ON`, and the binary
  logs since the primary's last checkpoint). Elsewhere it answers from the primary's copy until
  that is removed, `MYVECTOR_INDEX_STATUS` says to build it, and the index has to be built on
  that replica before then.
- **A replica that misses a move loses the index until it is built there.** A replica that was
  not running or not replicating while an index was moved to files, for longer than
  `myvector_migration_retain_seconds`, does not load it afterwards. One that still has an older
  copy in memory and in its files (the index went to InnoDB and back to files meanwhile) stops
  answering from it at run time: searches fail and `MYVECTOR_INDEX_STATUS` says to run
  `MYVECTOR_INDEX_BUILD`.
- **`MYVECTOR_INDEX_MIGRATE` is refused while a build of the index is running**
  (`a build of this index is running on this server; try again when it has ended`), in
  standalone mode too. Call it again when the build has ended.
- **`MYVECTOR_INDEX_TAKEOVER` does not apply edited start-only settings.**
  `myvector_index_replication`, `myvector_follower_wait_timeout`,
  `myvector_migration_retain_seconds` and the chunk sizes are read from `myvector.cnf` when the
  component starts; a value edited since then is not in force after a takeover, only after a
  server restart.
- **Loading is slow**: at 1,000,000 × 768 a load took 36.8 s (2.0 s from files) and a clean
  restart 211 s (5.6 s). Scattered vector updates make checkpoints large: 1,000 of them rewrote
  2.5 GB there. Size `innodb_redo_log_capacity` and the buffer pool for it (`docs/usage.md`,
  Sizing).
- **No checkpoint at shutdown**: a restart replays the binary log from the last timer
  checkpoint, so the binary logs since then must still be on the server. If they are not
  (purged, or index rows restored or cloned without them), the index is not loaded and must be
  rebuilt. After `gtid_purged` is extended by hand or by a dump import, an index can be refused
  at the next restart although it missed nothing.
- **`online=Y` together with `track=`** is refused for `storage=innodb`.

**Indexes of dropped tables (limits of the #333 fix, component)**

- A non-online index saved by an earlier version carries no build position, so after a reload
  it is still not removed when its table is dropped, until it has been rebuilt once with this
  release.
- The same holds for an index that was reloaded, moved with `MYVECTOR_INDEX_MIGRATE` and
  reloaded again with no build in between: a binlog position cannot be turned into a GTID set,
  or the other way round.

**Online updates**

- **Compressed binlog transactions are not read.** Keep `binlog_transaction_compression` off:
  with it on, the row changes of compressed transactions do not reach online indexes, on either
  storage, and the error log says so once. Rebuild the affected indexes after turning it off. An
  index stored in InnoDB never records such a transaction as included, so it is not loaded once
  the binary log that holds it has been purged.
- Online updates need `binlog_row_image = FULL` and an integer key; a table whose events are
  skipped is named in the error log and in `MYVECTOR_INDEX_STATUS`.

**MySQL 26.10 and artifacts**

- MySQL 26.10 is a new Innovation release with a short track record. Its
  `scripts/pre-release-test.sh 26.10` run is opt-in by default but is a **blocking** gate for
  this release.
- The release archives are for MySQL 8.0.46 (plugin only), 8.4.13, 9.7.4 and 26.10.0
  (component only); for another release, build for it (see "Artifacts and images").

**Search**

- `MYVECTOR_ANN_FILTERED` returns a result set; it cannot be joined or used inside another
  query. A filter written next to `MYVECTOR_IS_ANN(...)` in the same `WHERE` clause is still
  applied after the `k` results.
