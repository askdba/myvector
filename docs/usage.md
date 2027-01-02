# Usage & API Reference

## Declaring a Vector Column

A vector column carries its index options: the index **type**, the dimension, the
distance metric and the HNSW settings. There are two ways to declare it.

**`MYVECTOR(...)` column type.** The server-side query rewrite turns this DDL into a
binary column plus a comment. Plugin builds have the rewrite, and component builds have it
since v1.26.12 (#156; not in v1.26.9 or earlier releases):

```sql
CREATE TABLE docs (
  id           INT PRIMARY KEY,
  title        VARCHAR(200),
  category     VARCHAR(32),
  tenant_id    INT,
  published_at DATE,
  embedding    MYVECTOR(type=HNSW,dim=768,size=100000,dist=Cosine,M=16,ef=100)
);
```

**Any build: a `MYVECTOR COLUMN` comment.** Declare the options in the column comment
yourself. This works without the rewrite, so use it on component builds from v1.26.9 or
earlier:

```sql
CREATE TABLE docs (
  id           INT PRIMARY KEY,
  title        VARCHAR(200),
  category     VARCHAR(32),
  tenant_id    INT,
  published_at DATE,
  embedding    VARBINARY(3100)
    COMMENT 'MYVECTOR COLUMN type=HNSW,dim=768,size=100000,dist=Cosine,M=16,ef=100,idcol=id'
);
```

On MySQL 9.x you can use the native `VECTOR(n)` type with the same comment, for a column
of float vectors (`type=KNN` or `type=HNSW`). The `MYVECTOR(...)` rewrite does that itself:
it makes a `VECTOR(dim)` column on MySQL 9.0 and later and a `VARBINARY` column on MySQL 8.0
and 8.4.

A bit-vector column (`type=HNSW_BV`) is `VARBINARY` on every MySQL version: its value is
`dim/8` bytes of bits, not `dim` floats, and a `VECTOR` column refuses most such values.
The rewrite makes it `VARBINARY(dim/8)` on MySQL 9.0 and later and `VARBINARY(dim/8 + 8)`
on 8.0 and 8.4; with a hand-written comment, declare a `VARBINARY` column of at least that
size. Up to v1.26.12.1 the rewrite made a `VECTOR(dim)` column for `type=HNSW_BV` on
MySQL 9.x ([#397](https://github.com/askdba/myvector/issues/397)); for a table created
that way see [Known limitations](LIMITATIONS.md).

### Index types

| `type=` | Index | Use it for |
|---|---|---|
| `KNN` | Brute-force exact search | Small tables, or as a reference to check recall |
| `HNSW` | HNSW graph (approximate) | Most workloads |
| `HNSW_BV` | HNSW on binary vectors, Hamming distance | Vectors built with `myvector_construct(..., 'i=string,o=bv')` |

`type` is case-insensitive (`hnsw` and `HNSW` both work). Other option names are
case-sensitive: write `M=16`, not `m=16`. See [Known limitations](LIMITATIONS.md).

### Distance metrics

`dist=` sets the metric. Each index type has its own values, matched in any case:

| `type=` | `dist=` values | Default |
|---|---|---|
| `KNN` | `L2`, `Euclidean` (the same as `L2`), `Cosine`, `IP` (inner product) | `L2` |
| `HNSW` | `L2`, `Euclidean` (the same as `L2`), `Cosine`, `Angular` (the same as `Cosine`), `CosineNorm` (cosine for vectors that are already unit length) | `L2` |
| `HNSW_BV` | `Hamming` | `Hamming` |

The `MYVECTOR(...)` DDL refuses a value its index type does not take, for example
`dist=IP` with `type=HNSW`: there is no inner-product HNSW index. A `MYVECTOR COLUMN`
comment is not checked when the table is created; see
[Known limitations](LIMITATIONS.md#index-options-and-ddl) for what an index does with a
value it does not know.

### Build parallelism

`threads=N` sets how many threads build the index. On the plugin it defaults to the
`myvector_index_bg_threads` system variable (default `2`, range 1-100):

```sql
SET GLOBAL myvector_index_bg_threads = 8;
```

The component has no system variables: its default is 2 and cannot be changed
server-wide. Override it per column in the comment (`threads=48`) to build faster on a
bigger box without changing the server-wide default. See
[myvector_index_build](#index-management) for the build call this controls.

### The type must be spelled correctly

A misspelled or missing `type` is an error. MyVector does not build a brute-force KNN
index in its place:

```sql
-- MYVECTOR(...) DDL (plugin, and component since v1.26.12): rejected at CREATE TABLE
CREATE TABLE t (id INT PRIMARY KEY, v MYVECTOR(type=hnws,dim=3,size=100));
-- ERROR 1644 (HY000): MYVECTOR column type invalid: hnws (use KNN, HNSW or HNSW_BV)

-- Comment form: the table is created, but the index build fails
CREATE TABLE t (id INT PRIMARY KEY,
  v VARBINARY(64) COMMENT 'MYVECTOR COLUMN type=hnws,dim=3,size=100,idcol=id');
CALL mysql.myvector_index_build('db.t.v', 'id');
-- ERROR: unknown index type 'hnws' for db.t.v. Use type=KNN, HNSW or HNSW_BV

-- Comment form with no type at all
CREATE TABLE t2 (id INT PRIMARY KEY,
  v VARBINARY(64) COMMENT 'MYVECTOR COLUMN dim=3,size=100,idcol=id');
CALL mysql.myvector_index_build('db.t2.v', 'id');
-- ERROR: missing index type for db.t2.v. Use type=KNN, HNSW or HNSW_BV
```

`MYVECTOR(...)` without a type still defaults to `KNN`: the rewrite writes `type=KNN` into
the comment for you. A hand-written comment must name the type, including `type=KNN`.

!!! note "Upgrading"
    Before this check, a misspelled or missing type silently built a KNN index and the
    build returned `SUCCESS`. If an index built on an older version fails with one of the
    errors above, correct the comment (`ALTER TABLE ... MODIFY ... COMMENT '...'`) and
    rebuild it. For an `online=Y` column, see
    [Online index updates](ONLINE_INDEX_UPDATES.md#troubleshooting).

### Long comments can span lines

A comment may continue on the next line, or use a tab after `MYVECTOR COLUMN`:

```sql
CREATE TABLE docs (
  id        INT PRIMARY KEY,
  embedding VARBINARY(3100) COMMENT 'MYVECTOR COLUMN
    type=HNSW,dim=768,size=100000,
    dist=Cosine,M=16,ef=100,idcol=id'
);
```

The comment may also start with spaces or a line break before `MYVECTOR COLUMN`.
Write `MYVECTOR COLUMN` itself with a single space between the two words.

### Check which index was built

`myvector_index_status` reports the type actually in use. Check it after the first
build:

```sql
CALL mysql.myvector_index_status('db.docs.embedding');
-- Vector Index : db.docs.embedding
-- Type : HNSW
-- Dimension : 768
-- Distance : Cosine
-- ...
```

## Index Management

**Build an Index:**

```sql
CALL mysql.myvector_index_build('database.table.column', 'primary_key_column');
```

**Check Index Status:**

```sql
CALL mysql.myvector_index_status('database.table.column');
```

**Drop an Index:**

```sql
CALL mysql.myvector_index_drop('database.table.column');
```

**Save and Load an Index:**

```sql
-- Indexes are saved by MYVECTOR_INDEX_BUILD and, for online indexes, at
-- binlog checkpoints. Load a saved index (for example after a restart):
CALL mysql.myvector_index_load('database.table.column');
```

If the index has no saved files, the load returns `ERROR: no saved index ...` and leaves the index in memory as it is. If the files exist but can't be read, it returns `ERROR: ... could not be loaded ...` and the index stays unloaded until a later load succeeds (once the files can be read) or it is rebuilt. Searching an index that isn't loaded fails with "Vector index is not loaded." A load or build waits for searches on that index to finish before it replaces the index's graph, and searches wait while the graph is replaced. A build reads the table first, and the index that was there answers searches meanwhile. It then fills the new graph while searches run, so from that point searches can return partial or empty results until the build finishes.

### What a failed build leaves

`MYVECTOR_INDEX_BUILD` returns its result as a `Status` row, not as an SQL error: a build worked only if the row starts with `SUCCESS`.

A build connects with the account of `myvector.cnf`, locks the table and reads its rows first. Only then does it drop the index that was there and fill a new one. So there are two kinds of failed build:

- **The table could not be read** (the connection failed, `myvector.cnf` is missing or refused, `LOCK TABLES` or the `SELECT` was refused, for example after the account's privileges changed). The status says why and ends with `The index was not built; it is left as it was.` (The check that every index procedure makes first uses the same file and account; if it is the one that fails, its error is returned on its own, for example `ERROR: Error connecting to validate vector index request: ...`, and the index is not touched either.) Nothing was dropped: the index in memory still answers searches with the rows it had, and the saved index of an HNSW or HNSW_BV index (its files, or its rows with `storage=innodb`) is the one that was there, so a load after a restart gives it back (if nothing was saved before, for example because the last build could not save, there is nothing to load and the index has to be built). A KNN index is kept in memory only: it keeps its rows until the server stops, and has to be built after a restart as before. An `online=Y` index keeps following row changes. Correct the cause and build again.
- **The build failed after it had read the table**: the index is full (`ERROR: index ... is full: N rows were not added`, its `size=` is too small), a row could not be added (`... could not be built: adding a row failed`), or the index could not be saved (`ERROR: index built but could not be saved ...`). The previous index is gone by then, and the status says what is there instead: an index without the rows that did not fit, an index that is not usable, or a complete index in memory that is not saved. Build again once the cause is corrected.

Up to v1.26.12.1 a build dropped the index before it connected, and saved what it had afterwards in every case: a build that could not read the table left an empty index in memory and saved it over the previous one (with `storage=innodb,online=Y` the stored index stayed and only the one in memory was emptied). On the plugin a refused `LOCK TABLES` returned `SUCCESS` for that empty index, and a refused `SELECT` crashed the server.

One case still drops the index first: when the column's options were changed since the index was opened (another `dim`, `dist`, `storage`, ...), the build removes the old index, which no longer matches the column, before it reads the table. If that build cannot read the table, its status ends with `The index was not built; the one built from the column's earlier options was dropped before the build.`

### Who can manage an index

The index procedures (`MYVECTOR_INDEX_BUILD`, `_REFRESH`, `_LOAD`, `_STATUS`, `_DROP`) run as the account that installed MyVector (they are `SQL SECURITY DEFINER`), and do their work through the connection in `myvector.cnf`. They do not check the caller's privileges on the table. An account can use a procedure if it has `EXECUTE` on it, and then for every MyVector column of the server:

```sql
GRANT EXECUTE ON PROCEDURE mysql.MYVECTOR_INDEX_BUILD  TO 'app'@'%';
GRANT EXECUTE ON PROCEDURE mysql.MYVECTOR_INDEX_STATUS TO 'app'@'%';
```

An account that was granted `EXECUTE` on `*.*` or on the `mysql` schema can already call all of them.

The procedures call an internal function, `myvector_search_open_udf`. MySQL has no `EXECUTE` privilege for loadable functions, so the function checks the account it runs as: it needs the `MYVECTOR_ADMIN` privilege, or `SUPER`. Inside the procedures that account is their definer. An account that has neither privilege and calls the function directly, or through a routine of its own, is refused:

```text
ERROR 1123 (HY000): Can't initialize function 'myvector_search_open_udf'; myvector_search_open_udf() requires the MYVECTOR_ADMIN privilege. Use the MYVECTOR_INDEX_* procedures.
```

`MYVECTOR_ADMIN` is a dynamic privilege that MyVector registers when it is installed. Grant it with `GRANT MYVECTOR_ADMIN ON *.* TO ...` to:

- the account that installed MyVector, if the procedures return the error above for everyone. That happens when that account has neither `SUPER` nor `MYVECTOR_ADMIN`; `root` has `SUPER`.
- an account that calls `MYVECTOR_INDEX_MIGRATE`, which runs as its caller (below).

`MYVECTOR_ADMIN` is an administrative privilege, not a narrower form of `EXECUTE`: an account that holds it (or `SUPER`) can call the function directly, for any action on any index of the server, without `EXECUTE` on a procedure. Grant it only to accounts you would let build and drop every index.

Searching needs none of this.

## Storing an index in InnoDB (storage=innodb)

Add `storage=innodb` to an HNSW column's options to keep the index in InnoDB tables (schema `myvector`) instead of files in `myvector_index_dir`. The index is then saved with the server's data, crash-safe and included in physical and logical backups.

```sql
COMMENT 'MYVECTOR COLUMN type=hnsw,dim=768,size=1000000,idcol=id,storage=innodb'
```

Build, load, status and drop work as for `storage=file`. Requirements (component build only):

- `gtid_mode = ON`;
- a writable server: not `read_only` or `super_read_only`. In replicated mode (below) only the primary needs to be writable: a read-only replica loads and follows the primary's index;
- `max_allowed_packet` large enough for one node.

Each server keeps its own index rows; they are not written to the binlog. Uninstalling the component keeps them. See [RFC-005](https://github.com/askdba/myvector/blob/main/docs/RFC-005-INNODB-INDEX-STORAGE.md) for the design.

Without replicated mode, building or moving an index to `storage=innodb` while replicas are connected gives a warning: each replica would need its own writable copy, and a read-only replica refuses the index. Use replicated mode (below) on such a topology.

The warning is a hint, not a check of the topology. It counts the sessions that read this server's binary log at that moment, other than MyVector's own. A replica that is not connected is not noticed. A replica that was stopped, or another program that reads the binary log (`mysqlbinlog`, a change-data-capture tool), can still be counted until its session ends. With `performance_schema` off there is no warning at all. If the count fails, there is no warning and the error log says why.

### Online indexes (online=Y)

`online=Y` works with `storage=innodb`. The binlog listener applies row changes to the index in memory, as for a file-backed index, and saves what changed to InnoDB every `myvector_checkpoint_interval` seconds (default 300, set in `myvector.cnf`; see [Configuration](CONFIGURATION.md)). Only the parts of the index that changed are written, and an index with no changes is not rewritten. A checkpoint pauses online updates only while it copies what changed, then writes the copy while updates continue. If the copy would be larger than `myvector_checkpoint_buffer_bytes` (default 1 GB), the checkpoint is written with updates paused, and the error log says so.

With each checkpoint the index stores the set of transactions (GTIDs) it includes. After a restart or a crash, the index is loaded from its last checkpoint and the listener applies the transactions that came after it from the binary log. A build stores the index and its set the same way.

This needs the binary logs written since the last checkpoint. If they have been purged, the index is not loaded after the restart, the error log says so, and the index has to be rebuilt with `MYVECTOR_INDEX_BUILD`; a `MYVECTOR_INDEX_LOAD` is refused. Keep `binlog_expire_logs_seconds` well above the checkpoint interval plus the longest time the server may be down. The same applies to index rows restored from a backup: they are usable only if the binary logs since that backup's last checkpoint are still on the server.

The listener can't read compressed transactions. Keep `binlog_transaction_compression` off: with it on, their row changes don't reach online indexes (file-backed ones too), and the error log says so once. Rebuild the affected indexes with `MYVECTOR_INDEX_BUILD` after turning it off. An index stored in InnoDB never records such a transaction as included, so it is not loaded once the binary log that holds it has been purged; until then it stays loaded without those rows.

The listener's account needs `REPLICATION SLAVE` and `REPLICATION CLIENT` (it runs `SHOW BINLOG EVENTS` and `SHOW BINARY LOGS` to find where to resume).

To change `storage=` on an existing index, use `MYVECTOR_INDEX_MIGRATE` (see "Moving an index between files and InnoDB" below). If only the comment is changed, the index is moved the next time it is loaded.

Backups: the index rows are in the `myvector` schema, not in the application's database, so include it (for example `mysqldump --single-transaction --hex-blob myvector`). A backup without it still has the table data; the index then has to be rebuilt after a restore. The restoring server needs a `max_allowed_packet` large enough for one node, as the build does.

### Replicas: replicated mode

!!! warning "Experimental in v1.26.12"
    Replicated mode is tested with asynchronous replication, one primary and one or two replicas. Group Replication is refused (see the end of this section). Use it where an index can be rebuilt with `MYVECTOR_INDEX_BUILD` if something goes wrong, and keep `storage=file` otherwise.

By default every server keeps its own copy of a `storage=innodb` index and writes it, which a read-only replica cannot do. With `myvector_index_replication = ON` in `myvector.cnf` on **every** server of the topology, the index rows are replicated instead: the primary builds and checkpoints, and replicas load the primary's index and follow its checkpoints, also when they are read-only. Nothing a replica does to an index is stored: its copy in InnoDB is always the primary's last checkpoint.

**How current a replica's index is.** An `online=Y` index on a replica is kept up to date between checkpoints. The replica's binlog listener reads the replica's own binary log and applies the row changes that replication has brought since the checkpoint to the index in memory, as the primary's listener does. A search on the replica sees a row about as soon as the replica has it. At each new checkpoint the replica puts the primary's graph back, replacing the parts the primary changed and the parts it changed itself, and then applies the changes after that checkpoint from its binary log again. For a moment after a checkpoint arrives, a search may therefore miss rows written just before it. `MYVECTOR_INDEX_STATUS` shows `Catch-up : on` for such an index: the listener applies the changes, which does not say that it has reached the end of the binary log. If reading the binary log again takes longer than the checkpoint interval, the next checkpoint starts it again before it gets there, and the index stays behind by more than a moment.

This needs, on the replica: the listener's connection settings in `myvector.cnf` (as for any online index), `log_replica_updates = ON` (the default), and the binary logs written since the checkpoint. The replica reads again from the start of the binary log file that holds the checkpoint's last transactions, so a smaller `max_binlog_size` makes that shorter. Without `log_replica_updates` or those binary logs the status shows `Catch-up : off` with the reason; without the connection settings no listener runs and it stays at `Catch-up : starting`. In both cases the index is as new as the last checkpoint of the primary that replication has delivered (`myvector_checkpoint_interval`, plus the replica's delay). An index that is not online is as new as the primary's last build or refresh, on every server.

Requirements, on top of those above: `binlog_format = ROW`; on replicas `replica_preserve_commit_order = ON` if `replica_parallel_workers` is above 1, and no replication filter on the `myvector` schema. `MYVECTOR_INDEX_STATUS` shows `Replication : writer` or `follower of <server_uuid>`, and why a replica is not following if it is not.

Turning it on for existing indexes: an index stored in InnoDB before the setting was turned on is not converted. Drop it on each replica (with `read_only` off for the call), then build it again on the primary. A file-backed index needs no rebuild: on the primary, `CALL mysql.MYVECTOR_INDEX_MIGRATE('db.table.column', 'innodb')`. Replicas keep using their own files until the move is complete, then load the primary's index and delete their files, without a restart.

**After a failover**, or on a server restored or cloned from the primary, no server writes the index rows until one takes over:

```sql
-- on the new primary, after STOP REPLICA; RESET REPLICA ALL; and read_only off
CALL mysql.MYVECTOR_INDEX_TAKEOVER();
```

The caller needs `REPLICATION_SLAVE_ADMIN`.

**Stop the old primary or make it read-only first.** Two servers that both write the index rows cannot be told apart from inside the database. The call lists every index: online ones that resumed, those that are not online (`writer, not online`: this server builds and refreshes them from now on), and those that need `MYVECTOR_INDEX_BUILD` because the changes since their last checkpoint are no longer in this server's binary logs. To be able to resume, a replica that may be promoted needs `log_replica_updates = ON` and binary logs kept for longer than the checkpoint interval plus its replication delay. An old primary that rejoins as a replica follows the new one by itself. On a server copied from another one, online indexes stored in files (`storage=file`) have to be built again as well: their saved binlog position is the other server's.

A failover, step by step:

1. **Fence the old primary.** Stop it, or `SET GLOBAL super_read_only = ON` on it if it still runs.
2. **Promote a replica.** Once it has applied what it received from the old primary: `STOP REPLICA; RESET REPLICA ALL;`, then `SET GLOBAL super_read_only = OFF; SET GLOBAL read_only = OFF;`. The takeover is refused, and changes nothing, on a read-only server (`this server is read-only (...): it can't write index rows`) and while a replication channel is still configured (`a replication channel is configured here: run STOP REPLICA and RESET REPLICA ALL first`).
3. **`CALL mysql.MYVECTOR_INDEX_TAKEOVER();`** on it, and read the result, one line for each index:
    - `resumed from generation G, checkpoint N`: an online index. The row changes made on the old primary after that checkpoint are applied from this server's binary log.
    - `writer, not online (...)`: this server builds and refreshes the index from now on.
    - `needs MYVECTOR_INDEX_BUILD: ...`: the index has to be built on this server. In most cases it is not loaded, and searches on it fail with "not loaded" until it is built. One case is different: with `online index updates are off on this server` the index is loaded and answers searches, but nothing applies new row changes to it. The binlog listener is not running then, and the error log says why (for example `no connection settings in myvector.cnf; online index updates (online=Y) are off`): look there before sending searches to it. When the cause is one you can remove (a wrong password in `myvector.cnf`, for example), remove it and call the procedure again: it starts the listener again, and reports for each index whether it resumed or has to be built. (Up to v1.26.12.1 the line ended `(see the error log, and MYVECTOR_BINLOG_STATUS)`; no procedure or function of that name exists.)
    - `not resumed yet: the binlog listener is still starting ...`: the index is not lost. The listener loads it by itself (a large index takes longer to load than the call waits); look at `MYVECTOR_INDEX_STATUS` after a while. If the line ends with `Its last load failed: ...`, waiting may not help: the listener may already have passed this index. Read that error, and `MYVECTOR_INDEX_STATUS` and the error log; if the index stays not loaded, build it with `MYVECTOR_INDEX_BUILD`.

    The last line is `This server now writes the index rows (N taken over). ...`. Calling the procedure a second time is harmless: it reports `(0 taken over)` and the same indexes. The call restarts the binlog listener, which reads the connection settings in `myvector.cnf` again; it does not put in force an edited value of a setting that is read when the component starts (`myvector_index_replication`, `myvector_follower_wait_timeout`, `myvector_migration_retain_seconds`, the chunk sizes). Those wait for a server restart, after a takeover too.

4. **Send the application's writes to the new primary.**
5. **Point the other replicas at the new primary** (`CHANGE REPLICATION SOURCE TO ...`, `START REPLICA`). When the takeover reaches a replica through replication, it goes on following the same index under its new writer, without a restart; its error log says `Index <name>: <server_uuid> writes it now (it was <server_uuid>); this server follows on.` The old primary, when it comes back, stays read-only and becomes a replica of the new primary in the same way. It gives up the changes it applied after its last checkpoint and loads the new primary's index (`... writes it now; this server follows, and gives up what it applied since its last checkpoint.`).
6. **Check.** On the new primary, `CALL mysql.MYVECTOR_INDEX_STATUS('db.table.column')` shows `Replication : writer` for every `storage=innodb` index. On each replica it shows `Replication : follower of <the new primary's server_uuid>` and `Following : generation G, checkpoint N`; `N` rises as the new primary checkpoints its own writes. On every server this names the new primary for every index:

    ```sql
    SELECT CONVERT(index_name USING utf8mb4) AS index_name, writer_uuid, ckpt_seq, ckpt_time
      FROM myvector.index_meta WHERE state = 'active';
    ```

Moving an index back to files: on the primary, `CALL mysql.MYVECTOR_INDEX_MIGRATE('db.table.column', 'file')`. The primary writes the index to its own files and keeps the copy in InnoDB for `myvector_migration_retain_seconds` (default one day; see [Configuration](CONFIGURATION.md)). In that time each replica writes the index to its own files and switches to them, without a restart. Then the primary removes the copy. `MYVECTOR_INDEX_STATUS` on the primary shows until when it is kept.

An `online=Y` index is written to the replica's own files as well, once the replica has applied the changes since the primary's last checkpoint from its own binary log. While that is pending, `MYVECTOR_INDEX_STATUS` on the replica shows a `Move to files :` line with what it is waiting for: `waiting for the binlog listener (if it is not running, build the index here with MYVECTOR_INDEX_BUILD)`, `waiting for the binlog listener to start again for it`, `the binlog listener has not yet read every transaction the index includes`, `the binlog listener does not know which transactions precede its position (...)`, `a build of the index is running here`, or `failed (...), trying again`. The line is gone once the files are written; the index then shows `Storage : file`. That needs `log_replica_updates = ON` there and the binary logs since that checkpoint. Without them the replica keeps answering from the primary's copy until that is removed, and `MYVECTOR_INDEX_STATUS` says to build the index there (`MYVECTOR_INDEX_BUILD`). A replica that was not running or not replicating for the whole time does not load the index afterwards, whatever its kind, until it is built there. That also happens to a replica that is running with an older copy: if it was not replicating while the index went to InnoDB and back to files, the files and the graph it has are from before that, and once it replicates again and finds the stored copy already removed it stops answering from them. Searches on the index then fail there, and `MYVECTOR_INDEX_STATUS` says to run `MYVECTOR_INDEX_BUILD`.

Not available in this mode yet: Group Replication. A server that is a member of a group (any state but `OFFLINE` in `performance_schema.replication_group_members`) refuses to build, load, checkpoint or drop `storage=innodb` indexes while `myvector_index_replication = ON`, with `myvector_index_replication=ON does not support Group Replication yet`. Searches are not checked: an index that was loaded before the server joined a group still answers from memory, but it is no longer saved or brought up to date, so a search that answers does not mean the index is usable there. On a group:

- New indexes: use `storage=file`. Or leave `myvector_index_replication` at `OFF` on every member: each member then keeps its own index rows, and only a member that is not read-only (the primary) can hold `storage=innodb` indexes.
- An index already stored in replicated mode: move it to files on the primary (`CALL mysql.MYVECTOR_INDEX_MIGRATE('db.table.column', 'file')`) **before** Group Replication is started, and start it only when every replica has applied the primary's transactions up to the move and has the index in its own files. A replica has it when `MYVECTOR_INDEX_STATUS` there shows `Storage : file`, no `Replication :` line and no `Not loaded :` line for the index (a replica that missed a move shows `Storage : file` too, with `Not loaded :`, and needs `MYVECTOR_INDEX_BUILD`); for an `online=Y` index that takes a `MYVECTOR_INDEX_BUILD` on the replica (see "Moving an index back to files" above). Inside the group its stored rows can't be changed or removed, so neither a rebuild with `storage=file` nor `myvector_index_replication = OFF` gives the index back. Don't take one member out of a running group to do the move there: the move is written to that server's binary log only, and a member with transactions the group does not have can't join again by distributed recovery (it would have to be cloned from another member).
- A group that was formed with such indexes: there is no tested procedure for it in this release. On its members those indexes cannot be used.

### Moving an index between files and InnoDB

`CALL mysql.MYVECTOR_INDEX_MIGRATE('db.table.column', 'innodb')` moves an existing index into InnoDB without rebuilding it; `'file'` moves it back. The procedure saves the index to the new storage, changes `storage=` in the column comment with an `ALTER TABLE` run as the caller, and then removes the old copy. Searches continue while it runs. Online updates wait while the index is saved, about as long as a build's save takes.

The caller needs the `ALTER` privilege on the table and, because the procedure runs as its caller, the `MYVECTOR_ADMIN` privilege (see [Who can manage an index](#who-can-manage-an-index)). Moving to InnoDB has the requirements listed above. For an online index the binlog listener must be running. While a build of the index is running, a move is refused (`a build of this index is running on this server; try again when it has ended`), with or without replicated mode.

If the procedure or the server stops part-way, call the procedure again with the same arguments; it continues from the step it reached. After a restart the index is loaded from the copy that is complete.

The `ALTER TABLE` replicates. Each server keeps its own copy of an index, so another server moves its own copy the next time it loads the index (at a restart, or with `MYVECTOR_INDEX_LOAD`), and uses the index it has in memory until then.

Before downgrading to a MyVector version without `storage=innodb`, move every such index back to `file`.

### Sizing

- **Redo log.** Everything a build or a checkpoint stores goes through the InnoDB redo log. Set `innodb_redo_log_capacity` to several times the largest checkpoint you expect (the default is 100 MB). The error log reports the bytes each checkpoint wrote.
- **Disk space.** A checkpoint writes new versions of the chunks that changed and then deletes the old ones. InnoDB frees deleted rows only when no open transaction can still see them, so a long transaction (for example `mysqldump --single-transaction`) lets the `myvector` tables grow by about one checkpoint per interval until it ends. The space is reused afterwards, but the files do not shrink without `OPTIMIZE TABLE`. A build stores the new index before it deletes the previous one, so it needs room for both.
- **Memory.** A checkpoint copies what changed before writing it, up to `myvector_checkpoint_buffer_bytes` (default 1 GB) for each index.

## Vector Functions

**Create a Vector:**

```sql
SET @my_vector = myvector_construct('[1.2, 3.4, 5.6]');
```

**Calculate Distance:**

```sql
SET @vec1 = myvector_construct('[1.2, 3.4, 5.6]');
SET @vec2 = myvector_construct('[1.0, 3.0, 5.0]');
SELECT myvector_distance(@vec1, @vec2, 'L2');
```

The metric is `L2` (the default; `EUCLIDEAN` is the same), `Cosine` or `IP`, in any case.
If either vector is NULL, the result is NULL for that row. An unknown metric, or two
vectors of different dimensions, is an error that stops the statement.

**Display a Vector:**

```sql
SELECT myvector_display(wordvec) FROM words50d LIMIT 1;
```

## Vector Search

**Nearest neighbours (ANN):** `MYVECTOR_IS_ANN(index, key column, query vector, k)`
returns the `k` rows nearest to the query vector (plugin builds, and component builds
since v1.26.12; see [Known limitations](LIMITATIONS.md)).

```sql
SET @q = myvector_construct('[1.2, 3.4, 5.6]');
SELECT id FROM t WHERE MYVECTOR_IS_ANN('db.t.v', 'id', @q, 10);
```

**Search effort per query (HNSW):** the options string accepts `ef_search`, the size of
the candidate list the HNSW search keeps. Higher values raise recall and cost time. It
applies to that query only. Queries without it use the index's own setting (the
`ef_search` column option, which defaults to `ef`).

```sql
-- nearest 10, searching harder than the index default
SELECT id FROM t WHERE MYVECTOR_IS_ANN('db.t.v', 'id', @q, 'nn=10,ef_search=400');
SELECT myvector_ann_set('db.t.v', 'id', @q, 'nn=10,ef_search=400');
```

Before #165 a query's `ef_search` was stored on the index. It then applied to every later
query from any session, and it raced with concurrent searches.

**Filtered search:** pass the keys of the rows that may be returned as a fifth
argument, usually a `JSON_ARRAYAGG` subquery. The search returns the `k` nearest rows
among those keys, so it returns `k` rows whenever at least `k` rows match.

```sql
SELECT id FROM t
WHERE MYVECTOR_IS_ANN('db.t.v', 'id', @q, 10,
      (SELECT JSON_ARRAYAGG(id) FROM t WHERE category = 'books'));
```

If the filter matches no rows, the result is empty. For an HNSW index with 10,000 or
fewer matching keys, MyVector computes exact distances over just those rows. For more
matching keys, it walks the HNSW graph and skips rows that are not in the list.

Do **not** put the filter next to `MYVECTOR_IS_ANN` in the `WHERE` clause instead
(`WHERE category = 'books' AND MYVECTOR_IS_ANN(..., 10)`). That form finds the 10
nearest rows first and filters them afterwards, so it can return fewer than 10 rows.

**Example: nearest books only.** The `docs` table from
[Declaring a Vector Column](#declaring-a-vector-column) holds 100,000 rows in 20
categories, and 500 of them are `books`:

```sql
SET @q = myvector_construct('[...]');   -- the query embedding

-- Wrong: finds the 10 nearest rows of any category, then keeps the books among
-- them. Can return fewer than 10 rows, or none.
SELECT id FROM docs
WHERE category = 'books'
  AND MYVECTOR_IS_ANN('db.docs.embedding', 'id', @q, 10);

-- Right: searches only the 500 books. Returns the 10 nearest books.
SELECT id FROM docs
WHERE MYVECTOR_IS_ANN('db.docs.embedding', 'id', @q, 10,
      (SELECT JSON_ARRAYAGG(id) FROM docs WHERE category = 'books'));
```

The filter can be any query that returns keys, for example one tenant's rows, or rows
the current user may see:

```sql
SELECT d.id, d.title
FROM docs d
WHERE MYVECTOR_IS_ANN('db.docs.embedding', 'id', @q, 10,
      (SELECT JSON_ARRAYAGG(id) FROM docs
       WHERE tenant_id = 42 AND published_at >= '2026-01-01'));
```

Building the key list reads every matching row. When the filter matches most of a large
table, that step costs more than the search. For those filters, use
`MYVECTOR_ANN_FILTERED` (next section).

**Broad filters: `MYVECTOR_ANN_FILTERED`.** This stored procedure takes the filter as a
`WHERE` predicate instead of a key list. It works on plugin and component builds.
Signature (not runnable SQL):

```text
CALL mysql.MYVECTOR_ANN_FILTERED(index, key column, query vector, k, predicate)
```

For example, the 10 nearest documents that are not archived, where most documents are
not archived:

```sql
SET @q = myvector_construct('[...]');
CALL mysql.MYVECTOR_ANN_FILTERED('db.docs.embedding', 'id', @q, 10, 'archived = 0');
-- +-------+------------------------+
-- | id    | distance               |
-- +-------+------------------------+
-- | 91641 | 1.33261132240295400000 |
-- | 90597 | 1.40075933933258060000 |
-- | 82027 | 1.57868742942810060000 |
-- | ...   | ...                    |
-- +-------+------------------------+
```

It returns up to `k` rows, nearest first: the key and the distance that
`myvector_row_distance()` reports. It works like this:

1. It asks the index for the nearest candidates: `10 × k`, and at least 100.
2. It keeps the candidates that pass the predicate.
3. If fewer than `k` pass, it asks for more candidates and repeats. If 10,000
   candidates (the most one search returns) still hold fewer than `k` matches, or the
   index has no more rows to return, it runs the key-list search above with the same
   predicate.

So it returns `k` rows whenever at least `k` indexed rows match.

When to use which: the key list costs a read of every matching row (a scan of the whole
table if no index covers the filter). The procedure costs one or more rounds of candidates.

| The filter | Use |
|---|---|
| Matches most of the table (50%, 90%) | `MYVECTOR_ANN_FILTERED`. One round of candidates is usually enough. |
| Is selective and can use an index | The key list. It reads just the matching rows and computes exact distances over them. |
| Is selective but needs a table scan | Either. Measure on your data. |

For example, on a 300,000-row table with 16-dimensional vectors (k = 10, Docker on
aarch64, so approximate): at 90% the key list took 179 ms and the procedure 4.5 ms. At 1%
the key list took 57 ms with a table scan and 5.8 ms with an index on the filter column;
the procedure took about 25 ms either way.

The predicate is SQL text, like the `WHERE` clause of a view. It can use any column of the
table, qualified by the table name if you like (`docs.archived = 0`). Write a quote inside
it as two single quotes:

```sql
CALL mysql.MYVECTOR_ANN_FILTERED('db.docs.embedding', 'id', @q, 10,
                                 'category <> ''books'' AND tenant_id = 42');
```

The procedure is `SQL SECURITY INVOKER`, so the predicate runs with the privileges of the
user who calls it, like a query that user typed. The caller needs `EXECUTE` on the
procedure and `SELECT` on the table. Do not build the predicate from untrusted input.

The procedure returns a result set, so you cannot join it or use it inside another query.
For that, use the key list.

You can also call the function directly, on any build. Component builds from v1.26.9 or
earlier have no `MYVECTOR_IS_ANN` rewrite, so this is the only way there. It returns a JSON
array of keys:

```sql
SELECT myvector_ann_set('db.t.v', 'id', @q, 'nn=10',
       (SELECT JSON_ARRAYAGG(id) FROM t WHERE category = 'books'));
-- [412,87,1033,...]
```

The keys come back nearest first. To get the rows in that order, unpack the array with
`JSON_TABLE` in a derived table (JSON_TABLE does not accept the function call directly):

```sql
SELECT t.*
FROM (SELECT myvector_ann_set('db.t.v', 'id', @q, 'nn=10',
             (SELECT JSON_ARRAYAGG(id) FROM t WHERE category = 'books')) AS js) src,
     JSON_TABLE(src.js, '$[*]'
                COLUMNS (rank_no FOR ORDINALITY, id BIGINT PATH '$')) nn
JOIN t ON t.id = nn.id
ORDER BY nn.rank_no;
```

## Uninstalling the Component

Component builds remove MyVector with `sql/myvector_uninstall_component.sql`. It
drops the procedures, view and supplemental UDFs, then runs `UNINSTALL COMPONENT`.

`UNINSTALL COMPONENT` fails with `ERROR 3540` while **any other session** that has run
a query since the install is still connected
([#155](https://github.com/askdba/myvector/issues/155)). That includes application
connection pools, an open `mysql` client, replicas, and MyVector's own binlog listener.
This is MySQL behaviour that the component can't work around, so check first:

```sql
CALL mysql.MYVECTOR_UNINSTALL_CHECK();
-- ID   USER  HOST             DB    COMMAND  TIME  STATE       Note
-- 412  app   10.0.0.7:51234   shop  Sleep    35                client session: blocks UNINSTALL if it has run a query
```

The uninstall script starts with `CALL mysql.MYVECTOR_PREPARE_UNINSTALL(0)`. That
procedure checks for other client sessions first. If there are any, it raises an error
naming them, and the script stops before anything is dropped:

```text
ERROR 1644 (45000): Other sessions may block UNINSTALL COMPONENT (#155): 412. See MYVECTOR_UNINSTALL_CHECK()
```

If there are none, it stops the binlog listener (`MYVECTOR_BINLOG_STOP()`) and the script
goes on. That first check does not count a replica's `Binlog Dump` session; a second check,
after the listener is stopped, does, because such a session blocks `UNINSTALL COMPONENT` too.
So on a server with a replica connected the script stops with the same error after the
listener is stopped, and online index updates stay off until the server is restarted. Stop
replication on the replicas (`STOP REPLICA`) before running the script. End the listed sessions and run the script again. Or, if you are sure, let
MyVector end them:

```sql
-- KILLs every other client session, including application connections and
-- replicas, then waits up to 10 s for them to end. Run UNINSTALL in the same session.
CALL mysql.MYVECTOR_PREPARE_UNINSTALL(1);
UNINSTALL COMPONENT 'file://myvector';
```

Clients that reconnect between the two statements block the uninstall again, so pause
connection pools first.

## Docker Compose

!!! warning "Local trial only"
    As with the [Quick Start](quickstart.md), this uses a fixed password with
    the port bound to all interfaces. Fine for local trial use; use a real
    secret and bind to `127.0.0.1` for anything beyond that.

```yaml
version: '3.8'

services:
  myvector:
    image: ghcr.io/askdba/myvector:mysql8.4
    ports:
      - "3306:3306"
    environment:
      MYSQL_ROOT_PASSWORD: myvector
      MYSQL_DATABASE: vectordb
    volumes:
      - myvector-data:/var/lib/mysql

volumes:
  myvector-data:
```

See [Docker Images](DOCKER_IMAGES.md) for the full list of available tags and
[Configuration](CONFIGURATION.md) for the full configuration reference.
