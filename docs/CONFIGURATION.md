# MyVector Configuration Reference

This document describes the MyVector configuration file. It holds the connection MyVector opens back to the server: for the binlog listener (online index updates), and for every `MYVECTOR_INDEX_*` procedure (build, refresh, load, status, drop), which checks the column through it and reads the table's rows for a build. For an overview of online updates, see [ONLINE_INDEX_UPDATES.md](ONLINE_INDEX_UPDATES.md).

## Configuration File Location

On the plugin, the config file path is set via the `myvector_config_file` system variable (the component has no system variables: it always reads `myvector.cnf` in the server's data directory):

```sql
SET GLOBAL myvector_config_file = '/path/to/myvector.cnf';
```

Or in `my.cnf`:

```ini
[mysqld]
myvector_config_file=/path/to/myvector.cnf
```

**Default:** `myvector.cnf` (relative to the server's working directory, typically the data directory)

**Docker images:** from the release after v1.26.12.1, the MyVector images write this file themselves when a container is first started on an empty data directory, for an account they create (`myvector_local`). See [Docker images](DOCKER_IMAGES.md#first-start-myvectorcnf-and-the-index-directory), which also says how to use your own file. Images of v1.26.12.1 and earlier have no file: create it as described here.

## Security: File Permissions

**The config file contains database credentials.** MyVector enforces the following at load time on **Unix-like systems** (Linux and macOS). **Microsoft Windows is not a supported build target** for this plugin.

| Requirement | Description |
|-------------|-------------|
| **Permissions** | File must be mode `0600` or `0400` (owner read/write or owner read-only). Group and world must have no access. |
| **Ownership** | File must be owned by the MySQL process user (e.g. `mysql`). When MySQL runs as root (e.g. in Docker), ownership is not enforced. |

If the file has insecure permissions or wrong ownership, the plugin **refuses to load** it and logs an error. The binlog thread will not start with credentials from that file.

**Missing file:** If the config file does not exist, MyVector proceeds with empty credentials. The connection then fails: the `MYVECTOR_INDEX_*` procedures return `ERROR: Error connecting to validate vector index request: Can't connect to local MySQL server through socket '' ...`, and the binlog listener does not connect. Deployments that do not use online updates need the file too, for index builds. With a file that is refused (permissions or ownership, above), the plugin's procedures return `ERROR: Error loading config file for index validation.` The component has no such error: it logs the refusal and connects with the settings it has in memory. Those are empty if it never read the file (the connection error above), and otherwise what it read earlier: a file that goes missing or becomes unreadable later does not reliably turn the connection off, so do not use that to revoke access.

**Example:**

```bash
# Create config file
sudo touch /etc/myvector.cnf
sudo chown mysql:mysql /etc/myvector.cnf
sudo chmod 600 /etc/myvector.cnf
# Edit as mysql user
sudo -u mysql nano /etc/myvector.cnf
```

## Configuration Options

All options use `key=value` format, one per line. Lines starting with `#` are comments. The component parses the file differently from the plugin, with three consequences there:

- A value (a password, for one) cannot contain a comma: the line is split at it.
- A value cannot contain `|`: everything before the first `|` in the file is discarded, the user name included.
- Do not write an option with an empty value (`myvector_socket=`): parsing stops at that line, and every option after it is ignored. Leave an unused option out instead. The plugin accepts empty values.

| Option | Required | Default | Description |
|--------|----------|---------|-------------|
| `myvector_user_id` | Yes* | (empty) | MySQL user for the binlog connection. |
| `myvector_user_password` | Yes* | (empty) | Password for the binlog user. |
| `myvector_host` | No | (empty) | Host for TCP connection. Leave it out for socket-only. |
| `myvector_port` | No | 0 | Port for TCP connection. Ignored if using socket. |
| `myvector_socket` | No | (empty) | Unix socket path for local connection. |
| `myvector_binlog_server_id` | No | derived from the host name and the server's process id | Component build: the server id the binlog listener's connection reports to the server, a positive integer. |
| `myvector_checkpoint_interval` | No | 300 | Seconds between checkpoints of online indexes stored in InnoDB (`online=Y` with `storage=innodb`; component build). 1 or more. See [Online indexes](usage.md#online-indexes-onliney). |
| `myvector_checkpoint_buffer_bytes` | No | 1073741824 | Memory a checkpoint of an online index stored in InnoDB may use to copy what changed, so that it can be written while online updates continue. A checkpoint that needs more is written with online updates paused. 0 to 68719476736; 0 always pauses. One buffer per index being checkpointed. |
| `myvector_index_replication` | No | OFF | `ON`: index rows of `storage=innodb` indexes are written to the binlog, one server writes them and replicas follow its checkpoints (RFC-005 4.10). Must be the same on every server of a topology, and needs `binlog_format = ROW`. Read when the component starts. An index stored before the setting was turned on is not converted: drop it on each replica, then build it again on the primary. Asynchronous replication only for now. After a failover, or on a copy of the primary, run `MYVECTOR_INDEX_TAKEOVER` (see usage.md). |
| `myvector_follower_wait_timeout` | No | 60 | Seconds a server that follows another server's index waits for a checkpoint's rows to arrive by replication before it logs an error. It keeps serving the previous checkpoint meanwhile. |
| `myvector_migration_retain_seconds` | No | 86400 | With `myvector_index_replication = ON`: seconds the primary keeps an index's copy in InnoDB after `MYVECTOR_INDEX_MIGRATE(…, 'file')`, so that replicas can write the index to their own files. 0 removes it at once; replicas then build the index themselves. Read when the component starts. |
| `myvector_index_vec_chunk_bytes` | No | 4194304 | Target size of a stored vector chunk for indexes built with `storage=innodb`. 64 to 268435456. A value smaller than one record stores one node per row. Limited by `max_allowed_packet`. Applies to builds after a restart of the component. |
| `myvector_index_lnk_chunk_bytes` | No | 262144 | Same, for level-0 link chunks. |

\*Required for index builds and for online updates. If empty, the connection fails.

### Validation Rules

- **myvector_user_id**: Non-empty string. User must have `REPLICATION SLAVE`, `REPLICATION CLIENT`, and `SELECT` and `LOCK TABLES` on relevant tables (the component locks the table while it reads it for a build; without `LOCK TABLES` its build returns `LOCK TABLES failed: Access denied ...`), and `SELECT` on the view `mysql.myvector_columns` (read at server start to find the online indexes). See [Online index updates](ONLINE_INDEX_UPDATES.md#3-user-privileges-for-binlog-connection).
- **myvector_user_password**: Any string. Stored in plain text in the config file—protect with file permissions.
- **myvector_host**: Hostname or IP. Use `127.0.0.1` for local TCP; leave the option out for socket.
- **myvector_port**: Integer 1–65535. Default 0 when using socket.
- **myvector_socket**: Path to MySQL socket. Use for local connections without TCP.

### Connection Mode

- **Socket:** Set `myvector_socket` (e.g. `/tmp/mysql.sock`). `myvector_host` and `myvector_port` are ignored.
- **TCP:** Set `myvector_host` and optionally `myvector_port` (default 3306). Leave `myvector_socket` out (on the component a line `myvector_socket=` with no value stops the parsing, see above).

## Examples

### Local socket connection

```ini
myvector_user_id=myvector_binlog
myvector_user_password=your_password
myvector_socket=/tmp/mysql.sock
```

### Local TCP connection

```ini
myvector_user_id=myvector_binlog
myvector_user_password=your_password
myvector_host=127.0.0.1
myvector_port=3306
```

### Docker

What the MyVector images write at first start, from the release after v1.26.12.1 (see [Docker images](DOCKER_IMAGES.md#first-start-myvectorcnf-and-the-index-directory)):

```ini
myvector_user_id=myvector_local
myvector_user_password=<48 random hex digits>
myvector_socket=/var/run/mysqld/mysqld.sock
```

By hand, on an image of v1.26.12.1 or earlier, with the root password of the quick start:

```ini
myvector_user_id=root
myvector_user_password=myvector
myvector_host=127.0.0.1
myvector_port=3306
```

## TLS/SSL

TLS/SSL options for the binlog connection are not currently configurable via the config file. The connection uses MySQL's default behavior. For encrypted connections, use a socket or ensure MySQL is configured for TLS on the server-side.

## Related

- [ONLINE_INDEX_UPDATES.md](ONLINE_INDEX_UPDATES.md) — How to enable and use online index updates
- [DOCKER_IMAGES.md](DOCKER_IMAGES.md) — Docker-specific configuration
