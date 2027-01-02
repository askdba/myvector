# MyVector Docker Images

## Location

<https://github.com/askdba/myvector/pkgs/container/myvector>

The MyVector Docker images are published to the GitHub Container Registry (see
the link above). They are built on top of the MySQL Docker Official Images
(`mysql:<release>`) from:

<https://hub.docker.com/_/mysql>

## What is in the docker image?

This depends on the image tag's install mechanism (see the
[Versions](#versions) table for which tag is which):

**Plugin images** (`mysql8.0`, `mysql8.4`, `mysql9.7`, `latest`) — pre-built
MyVector plugin (`myvector.so`) and the plugin installer (`myvectorplugin.sql`):

```bash
- /usr/lib/mysql/plugin/myvector.so
- /docker-entrypoint-initdb.d/myvectorplugin.sql             # auto-run on first start
- /docker-entrypoint-initdb.d/myvectorplugin.sql.setup.sh    # first-start setup, see below
```

**Component images** (`mysql8.4-component`, `mysql9.7-component`, `mysql26.10`) —
the component library (still installed as `myvector.so`) plus the component
install/uninstall scripts, which use `INSTALL COMPONENT` rather than
`INSTALL PLUGIN`:

```bash
- /usr/lib/mysql/plugin/myvector.so
- /usr/lib/mysql/plugin/myvector.json
- /docker-entrypoint-initdb.d/myvector_install_00_setup.sh     # first-start setup, see below
- /docker-entrypoint-initdb.d/myvector_install_component.sql   # auto-run on first start
- /usr/share/myvector/myvector_uninstall_component.sql          # manual teardown only
```

The uninstall script is deliberately kept out of `/docker-entrypoint-initdb.d/`
(everything there auto-runs on first startup, which would immediately undo the
install). Run it by hand only when tearing the component down.

NOTE: The MySQL image entrypoint runs the initdb SQL script automatically on
first startup. To run the installation manually where it has not run (with the
plugin already installed, `myvectorplugin.sql` stops at its `INSTALL PLUGIN`
with `ERROR 1125 ... Function 'myvector' already exists`), source the install
script for your image variant:
- Plugin image: `mysql -u root -p < /docker-entrypoint-initdb.d/myvectorplugin.sql`
- Component image: `mysql -u root -p < /docker-entrypoint-initdb.d/myvector_install_component.sql`
  (clean teardown: `mysql -u root -p < /usr/share/myvector/myvector_uninstall_component.sql`)

## First start: `myvector.cnf` and the index directory

An index build needs two things besides the library: a `myvector.cnf` (the
connection MyVector opens back to the server, see
[Configuration](CONFIGURATION.md)) and, on the plugin, an index directory that
exists. From the release after v1.26.12.1 the images set both up when a
container is started on an empty data directory, in the same step that installs
MyVector (`scripts/docker/myvector-initdb.sh` in the repository, installed as the
`*setup.sh` file listed above). Images of v1.26.12.1 and earlier do not: see
[Images of v1.26.12.1 and earlier](#images-of-v126121-and-earlier).

What the image does:

- **Index directory (plugin images).** `myvector_index_dir` defaults to
  `/mysqldata`, which does not exist in the image. If the directory the variable
  names is not a writable directory, the image runs
  `SET PERSIST myvector_index_dir = '/var/lib/mysql'` (the data directory), so
  the index files are kept on the data volume. A directory that you mounted at
  `/mysqldata`, writable by `mysql`, is kept. The component images need nothing:
  the component has no such variable and writes index files to the data
  directory.
- **`myvector.cnf`.** If there is none, the image creates the account
  `'myvector_local'@'localhost'` with a random password and the privileges the
  connection needs (`SELECT, LOCK TABLES, REPLICATION SLAVE, REPLICATION CLIENT
  ON *.*`), and writes the file for it: in the data directory
  (`/var/lib/mysql/myvector.cnf`; on the plugin, where `myvector_config_file`
  points), owned by the user the server runs as (`mysql`), mode `0600`:

    ```ini
    myvector_user_id=myvector_local
    myvector_user_password=<48 random hex digits>
    myvector_socket=/var/run/mysqld/mysqld.sock
    ```

    The root password is not written anywhere, so this is the same whichever of
    `MYSQL_ROOT_PASSWORD`, `MYSQL_ROOT_PASSWORD_FILE`,
    `MYSQL_ALLOW_EMPTY_PASSWORD` and `MYSQL_RANDOM_ROOT_PASSWORD` the container
    is started with, and it keeps working when the root password is changed.
    The account can log in only from inside the container, and its creation is
    not written to the binary log.

What it does not do:

- **It never touches an existing data directory.** The MySQL entrypoint runs
  the files in `/docker-entrypoint-initdb.d/` only when it initialises an empty
  data directory. A container started on a data directory that already exists
  (a restart, or an upgrade from an earlier image) is not changed: if that data
  directory was created by an image of v1.26.12.1 or earlier, it still needs
  the manual setup below, once.
- **It never overwrites a `myvector.cnf`.** If the file exists when the setup
  runs, it is left as it is and no account is created.
- **It does not stop the container when a step fails.** The container log then
  has a line `[Warn] [Entrypoint]: MyVector: ...` that says what was not done.

The account reads every table (`SELECT ON *.*`), because any table can have a
vector column. To narrow it, replace the grant with one per schema, as `root`,
and keep `SELECT` on the view `mysql.myvector_columns`: MyVector reads it when
the server starts to find the online indexes (without it the plugin logs
`Online indexes not opened: cannot read mysql.myvector_columns` and those
indexes stay closed):

```sql
REVOKE SELECT, LOCK TABLES ON *.* FROM 'myvector_local'@'localhost';
GRANT SELECT, LOCK TABLES ON vectordb.* TO 'myvector_local'@'localhost';
GRANT SELECT ON mysql.myvector_columns TO 'myvector_local'@'localhost';
```

### Using your own `myvector.cnf`

- **Replace the file later.** Write your own `/var/lib/mysql/myvector.cnf`
  (owner `mysql`, mode `0600`) and restart the container: index builds read the
  file each time, the binlog listener for online updates reads it when the
  server starts. If the new file uses another account, drop the image's:
  `DROP USER 'myvector_local'@'localhost';`.
- **Write it before the image's setup runs.** Mount an init script into
  `/docker-entrypoint-initdb.d/` whose name sorts before `myvector`, for example
  `00-myvector-cnf.sh` (`scripts/demo/00-myvector-cnf.sh` in the repository is
  one): it runs first, and the image then leaves your file alone. A file cannot
  be mounted into the data directory itself, because MySQL refuses to
  initialise a data directory that is not empty.
- **Plugin images: mount it elsewhere.** Mount the file outside the data
  directory and start the server with `myvector_config_file` set to it. The file
  must be owned by the container's `mysql` user (uid 999) with mode `0600`:

    ```bash
    docker run -d --name myvector-db \
      -e MYSQL_ROOT_PASSWORD=... \
      -v /path/to/myvector.cnf:/etc/myvector/myvector.cnf:ro \
      ghcr.io/askdba/myvector:mysql8.4 \
      --loose-myvector-config-file=/etc/myvector/myvector.cnf
    ```

### Images of v1.26.12.1 and earlier

These images have no `myvector.cnf`, and the plugin's default index directory,
`/mysqldata`, does not exist in them. The same holds for a data directory that
one of them created, whatever image runs on it now. Create the file, owned by
`mysql` with mode `0600` (MyVector refuses a file that another user owns or that
group or others can access), and set the index directory, once the server is up:

```bash
docker exec myvector-test bash -c "cat >/var/lib/mysql/myvector.cnf <<'EOF'
myvector_host=127.0.0.1
myvector_port=3306
myvector_user_id=root
myvector_user_password=myvector
EOF
chown mysql:mysql /var/lib/mysql/myvector.cnf && chmod 600 /var/lib/mysql/myvector.cnf"
docker exec myvector-test mysql -uroot -pmyvector \
  -e "SET PERSIST myvector_index_dir='/var/lib/mysql';"
```

Without the file every `MYVECTOR_INDEX_*` procedure returns
`ERROR: Error connecting to validate vector index request: Can't connect to local MySQL server through socket ''`;
without the directory a build returns
`ERROR: index built but could not be saved to disk (see the server log)`.
The component images have no `myvector_index_dir` variable (index files go to
the data directory) and need only the file. Restart the container afterwards if
you use online updates (`online=Y`): the binlog listener reads the file when
the server starts.

On a data directory that a later image set up (it has a `myvector.cnf`), do not run
these two commands: they replace the image's `myvector.cnf` with one that holds
the root password, which stops working when that password changes, and they point
`myvector_index_dir` at the data directory even when it was set elsewhere, where the
saved indexes are then not found. A later image does no setup on a data directory
that already existed, or when a step of its setup failed (the container log has a
`MyVector:` warning): there, run the command for what is missing, the file or the
index directory, and leave the other as it is. Use your own root password in place
of `myvector`, and on the plugin the path of `myvector_config_file` if you set one.
If the index directory is set but not there (a volume that is not mounted), bring
it back instead of changing `myvector_index_dir`: the saved indexes are in it.

## Quick Start (MySQL 8.4)

Start a container with a fresh data directory:

```bash
docker run -d \
  --name myvector-test \
  -e MYSQL_ROOT_PASSWORD=myvector \
  -e MYSQL_DATABASE=vectordb \
  -p 3306:3306 \
  ghcr.io/askdba/myvector:mysql8.4
```

Verify the plugin is loaded:

```bash
docker exec myvector-test mysql -uroot -pmyvector -e \
  "SELECT PLUGIN_NAME, PLUGIN_STATUS FROM INFORMATION_SCHEMA.PLUGINS WHERE PLUGIN_NAME='myvector';"
```

If the plugin/UDFs are missing (e.g., reused data directory), reinstall:

```bash
docker exec myvector-test mysql -uroot -pmyvector -e \
  "SOURCE /docker-entrypoint-initdb.d/myvectorplugin.sql;"
```

## Stanford50d Sample Dataset (Working Example)

Nothing to set up first: the image wrote a `myvector.cnf` and set the index
directory when the container was first started (see
[First start](#first-start-myvectorcnf-and-the-index-directory)). On an image of
v1.26.12.1 or earlier, which `ghcr.io/askdba/myvector:mysql8.4` is until the
next release is published, do the
[manual setup](#images-of-v126121-and-earlier) first.

Create a table with a MYVECTOR column (note: use the MYVECTOR column syntax,
not a COMMENT, so the plugin can rewrite the DDL properly):

```bash
docker exec -i myvector-test mysql -uroot -pmyvector vectordb <<'SQL'
DROP TABLE IF EXISTS words50d;
CREATE TABLE words50d (
  wordid INT AUTO_INCREMENT PRIMARY KEY,
  word VARCHAR(200),
  wordvec MYVECTOR(type=HNSW,dim=50,size=400000,dist=L2,M=64,ef=100)
);
SQL
```

Load the sample vectors (50d GloVe):

```bash
curl -L -o /tmp/insert50d.sql.gz \
  https://raw.githubusercontent.com/askdba/myvector/main/examples/stanford50d/insert50d.sql.gz
gunzip -c /tmp/insert50d.sql.gz | docker exec -i myvector-test mysql -uroot -pmyvector vectordb
```

Build the vector index:

```bash
docker exec myvector-test mysql -uroot -pmyvector -e \
  "CALL mysql.myvector_index_build('vectordb.words50d.wordvec','wordid');" vectordb
```

Run a similarity search (note: `myvector_row_distance` requires the id):

```bash
docker exec myvector-test mysql -uroot -pmyvector -e \
  "SET @school_vec = (SELECT wordvec FROM words50d WHERE word = 'school');
   SELECT word, myvector_row_distance(wordid) AS distance
   FROM words50d
   WHERE MYVECTOR_IS_ANN('vectordb.words50d.wordvec','wordid',@school_vec,10);" vectordb
```

## MySQL 9.x (Native VECTOR Type Example)

Start a MySQL 9.x container (the images are published for `linux/amd64` and
`linux/arm64`):

```bash
docker run -d \
  --name myvector-test-97 \
  -e MYSQL_ROOT_PASSWORD=myvector \
  -e MYSQL_DATABASE=vectordb \
  -p 3309:3306 \
  ghcr.io/askdba/myvector:mysql9.7
```

On an image of v1.26.12.1 or earlier, do the
[manual setup](#images-of-v126121-and-earlier) first, with `myvector-test-97` as
the container name. Later images need no setup.

Create the table and load the sample vectors (native `VECTOR` type):

```bash
docker exec -i myvector-test-97 mysql -uroot -pmyvector vectordb <<'SQL'
DROP TABLE IF EXISTS words50d;
CREATE TABLE words50d (
  wordid INT AUTO_INCREMENT PRIMARY KEY,
  word VARCHAR(200),
  wordvec VECTOR(50) COMMENT 'MYVECTOR Column |type=HNSW,dim=50,size=400000,dist=L2,M=64,ef=100'
);
SQL

curl -L -o /tmp/insert50d.sql.gz \
  https://raw.githubusercontent.com/askdba/myvector/main/examples/stanford50d/insert50d.sql.gz
gunzip -c /tmp/insert50d.sql.gz | docker exec -i myvector-test-97 mysql -uroot -pmyvector vectordb
```

Build the vector index and run a similarity search:

```bash
docker exec myvector-test-97 mysql -uroot -pmyvector -e \
  "CALL mysql.myvector_index_build('vectordb.words50d.wordvec','wordid');" vectordb

docker exec myvector-test-97 mysql -uroot -pmyvector -e \
  "SET @school_vec = (SELECT wordvec FROM words50d WHERE word = 'school');
   SELECT word, myvector_row_distance(wordid) AS distance
   FROM words50d
   WHERE MYVECTOR_IS_ANN('vectordb.words50d.wordvec','wordid',@school_vec,10);" vectordb
```

Show the table definition (a column declared as `MYVECTOR(...)` on MySQL 9.x
is rewritten to the native `VECTOR` type with this comment; a `type=HNSW_BV`
column to `VARBINARY`):

```bash
docker exec myvector-test-97 mysql -uroot -pmyvector -e \
  "SHOW CREATE TABLE words50d;" vectordb
```

## Index Build Connection Notes

If an index build fails with a socket connection error
(`Can't connect to local MySQL server through socket ''`) or with
`Error loading config file for index validation`, or on a component image
with `No connection settings for the index request: the config file
myvector.cnf ...`, `myvector.cnf` is missing,
or it is not owned by `mysql` with mode `0600`. That is the case on an image of
v1.26.12.1 or earlier, and on a data directory that one of them created: write
the file as shown under
[Images of v1.26.12.1 and earlier](#images-of-v126121-and-earlier). On a later
image, look in the container log for a `MyVector:` warning from the first start.
An index build reads the file each time. The binlog listener for online
updates (`online=Y`) reads it when the server starts, so restart the container
for those after you change the file:

```bash
docker restart myvector-test
```

The plugin, its functions and its procedures stay installed across a restart.

After the plugin is installed/registered above, please follow the usage
instructions in the main README:

<https://github.com/askdba/myvector#-usage-examples>

## MyVector Demos

<https://github.com/askdba/myvector/tree/main/examples/stanford50d>

## Versions

| Tag | MySQL Version | Install mechanism |
| :--- | :--- | :--- |
| `ghcr.io/askdba/myvector:mysql8.0` | 8.0.x | Plugin (`INSTALL PLUGIN`) |
| `ghcr.io/askdba/myvector:mysql8.4` | 8.4.x (Recommended) | Plugin (`INSTALL PLUGIN`) |
| `ghcr.io/askdba/myvector:mysql8.4-component` | 8.4.x | Component (`INSTALL COMPONENT`) |
| `ghcr.io/askdba/myvector:mysql9.7` | 9.7.x (LTS) | Plugin (`INSTALL PLUGIN`) |
| `ghcr.io/askdba/myvector:mysql9.7-component` | 9.7.x (LTS) | Component (`INSTALL COMPONENT`) |
| `ghcr.io/askdba/myvector:mysql26.10` | 26.10.x (Innovation) | Component only (`INSTALL COMPONENT`) |
| `ghcr.io/askdba/myvector:latest` | 8.0.x | Plugin (`INSTALL PLUGIN`) |

Each plugin image is based on the exact MySQL release its plugin was built against: a
plugin or component built for one release can crash another. The image is also
tagged with that release (`mysql8.0.46`, `mysql8.4.13`, `mysql9.7.4`); `mysql8.0`,
`mysql8.4`, `mysql9.7` and `latest` move to the new release when the build is updated.
All tags are published for `linux/amd64` and `linux/arm64`.

`ghcr.io/askdba/myvector:mysql26.7` (the component for the earlier Innovation
release) still exists but is no longer built: it stays at v1.26.9. Use `mysql26.10`.
`ghcr.io/askdba/myvector:mysql9.0` (MySQL 9.0.1, `linux/amd64` only, built in January
2026) still exists too and is not maintained: MySQL 9.0 is no longer built or tested.
Use `mysql9.7`.

Each component image is based on the exact MySQL release its component was built
against: a component built for one patch release can crash another (an 8.4.8 build
crashed 8.4.11). The image is also tagged with that release, e.g.
`mysql8.4.13-component`, `mysql9.7.4-component`, `mysql26.10.0`; the version tags
above move to the new release when the build is updated.

Component images (`INSTALL COMPONENT`) contain `/usr/lib/mysql/plugin/myvector.so` +
`myvector.json` and `/docker-entrypoint-initdb.d/myvector_install_component.sql`,
rather than the plugin's `myvectorplugin.sql`.
