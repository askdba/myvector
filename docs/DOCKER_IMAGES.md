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
- /docker-entrypoint-initdb.d/myvectorplugin.sql
```

**Component images** (`mysql8.4-component`, `mysql9.7-component`, `mysql26.10`) —
the component library (still installed as `myvector.so`) plus the component
install/uninstall scripts, which use `INSTALL COMPONENT` rather than
`INSTALL PLUGIN`:

```bash
- /usr/lib/mysql/plugin/myvector.so
- /usr/lib/mysql/plugin/myvector.json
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

The images have no `myvector.cnf` (the connection MyVector uses for index builds
and online updates), and the plugin's default index directory, `/mysqldata`,
does not exist in them. Create the file, owned by `mysql` with mode `0600`
(MyVector refuses a file that another user owns or that group or others can
access, see [Configuration](CONFIGURATION.md)), and set the index directory:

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
the data directory) and need only the file.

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

Configure MyVector to use TCP and set the index directory:

```bash
docker exec myvector-test-97 bash -c "cat >/var/lib/mysql/myvector.cnf <<'EOF'
myvector_host=127.0.0.1
myvector_port=3306
myvector_user_id=root
myvector_user_password=myvector
EOF
chown mysql:mysql /var/lib/mysql/myvector.cnf && chmod 600 /var/lib/mysql/myvector.cnf"
docker exec myvector-test-97 mysql -uroot -pmyvector -e \
  "SET PERSIST myvector_index_dir='/var/lib/mysql';"
```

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
is rewritten to the native `VECTOR` type with this comment):

```bash
docker exec myvector-test-97 mysql -uroot -pmyvector -e \
  "SHOW CREATE TABLE words50d;" vectordb
```

## Index Build Connection Notes

If an index build fails with a socket connection error
(`Can't connect to local MySQL server through socket ''`) or with
`Error loading config file for index validation`, `myvector.cnf` is missing,
or it is not owned by `mysql` with mode `0600`: write it as shown under
[Stanford50d Sample Dataset](#stanford50d-sample-dataset-working-example).
An index build reads the file each time. The binlog listener for online
updates (`online=Y`) reads it when the server starts, so restart the container
for those:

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
