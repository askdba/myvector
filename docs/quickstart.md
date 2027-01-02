# Quick Start

Get up and running with MyVector in minutes using our official Docker images.

## 1. Start the Docker Container

```bash
docker run -d \
  --name myvector-db \
  -p 3306:3306 \
  -e MYSQL_ROOT_PASSWORD=myvector \
  -e MYSQL_DATABASE=vectordb \
  ghcr.io/askdba/myvector:mysql8.4
```

!!! warning "Local trial only"
    This uses a fixed, publicly-known password with the port bound to all
    interfaces — fine for trying MyVector out on your own machine, but don't
    run it this way on a shared or internet-facing host. Use a real secret
    and bind to `127.0.0.1:3306:3306` for anything beyond local testing.

The server is up after about 30 seconds on the first start. On that first start
the image also sets up what an index build needs (see
[Docker images](DOCKER_IMAGES.md#first-start-myvectorcnf-and-the-index-directory)):

- a `myvector.cnf` in the data directory: the connection MyVector uses to read
  the table when it builds an index. It is for `myvector_local`, a local account
  the image creates, and does not contain the root password;
- an index directory: the plugin's `myvector_index_dir` is set to the data
  directory.

**Images of v1.26.12.1 and earlier** do not do this: the images set it up from
the release after v1.26.12.1, and until that release is published
`ghcr.io/askdba/myvector:mysql8.4` is an earlier image. It has no `myvector.cnf`,
and the plugin's default index directory, `/mysqldata`, does not exist in it.
There, once the server is up, create the file and set the directory yourself:

```bash
docker exec myvector-db bash -c "cat >/var/lib/mysql/myvector.cnf <<'EOF'
myvector_host=127.0.0.1
myvector_port=3306
myvector_user_id=root
myvector_user_password=myvector
EOF
chown mysql:mysql /var/lib/mysql/myvector.cnf && chmod 600 /var/lib/mysql/myvector.cnf"
docker exec myvector-db mysql -uroot -pmyvector \
  -e "SET PERSIST myvector_index_dir='/var/lib/mysql';"
```

Without the file, step 4 returns
`ERROR: Error connecting to validate vector index request: Can't connect to local MySQL server through socket ''`.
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
See [Configuration](CONFIGURATION.md) for the file and its required permissions.

## 2. Connect to MySQL

```bash
mysql -h 127.0.0.1 -u root -pmyvector vectordb
```

## 3. Create a Table and Insert Data

Let's use a simple example with 50-dimensional word vectors.

Use the native `MYVECTOR` column type (not a `COMMENT`-based declaration) so
the plugin can rewrite the table's DDL correctly:

```sql
-- Create a table for our word vectors
CREATE TABLE words50d (
  wordid INT AUTO_INCREMENT PRIMARY KEY,
  word VARCHAR(200),
  wordvec MYVECTOR(type=HNSW,dim=50,size=400000,dist=L2,M=64,ef=100)
);
```

Download and load the sample vectors (50-dimensional GloVe word vectors, from
the [`examples/stanford50d`](https://github.com/askdba/myvector/tree/main/examples/stanford50d)
directory). In a real-world scenario, you would generate your own vectors.

```bash
curl -L -o /tmp/insert50d.sql.gz \
  https://raw.githubusercontent.com/askdba/myvector/main/examples/stanford50d/insert50d.sql.gz
gunzip -c /tmp/insert50d.sql.gz | mysql -h 127.0.0.1 -u root -pmyvector vectordb
```

## 4. Build the Vector Index

```sql
CALL mysql.myvector_index_build('vectordb.words50d.wordvec', 'wordid');
```

## 5. Run a Similarity Search

Find words similar to "school":

```sql
SET @school_vec = (SELECT wordvec FROM words50d WHERE word = 'school');

SELECT word, myvector_row_distance(wordid) AS distance
FROM words50d
WHERE MYVECTOR_IS_ANN('vectordb.words50d.wordvec', 'wordid', @school_vec, 10);
```

`myvector_row_distance()` requires the row's id column as its argument.

You should see results like "university," "student," "teacher," etc. It's
that easy!

## Manual Installation

If you are running your own MySQL instance (not using the Docker images), install the plugin manually. From a source checkout, with `myvector.so` already in the plugin directory:

```bash
mysql -u root -p < sql/myvectorplugin.sql
```

`sql/myvectorplugin.sql` does its own `INSTALL PLUGIN` (as well as registering the
UDFs and stored procedures) — don't run `INSTALL PLUGIN` separately first, or the
script's own `INSTALL PLUGIN` fails as a duplicate.

The script needs `myvector.so` in the server's plugin directory. Each
[release](https://github.com/askdba/myvector/releases) attaches prebuilt archives
for `linux-amd64` and `linux-arm64`, each built and tested for the one MySQL release
in its name (v1.26.12: plugin for MySQL 8.0.46, 8.4.13 and 9.7.4, component for
8.4.13, 9.7.4 and 26.10.0):

- `myvector-plugin-mysql<release>-linux-<arch>.tar.gz`: `myvector.so` and
  `myvectorplugin.sql`.
- `myvector-component-mysql<release>-linux-<arch>.tar.gz`: `myvector.so` and
  `myvector.json` (both go into the plugin directory),
  `myvector_install_component.sql` and `myvector_uninstall_component.sql`.
  `libmyvector_component.so` in it is the same library under its build name.
- `checksums.txt`: check the downloads with `sha256sum -c --ignore-missing checksums.txt`.

To install from an archive, copy the library into the server's plugin directory
(`SELECT @@plugin_dir;`) and run the installer that is next to it in the extracted
directory:

```bash
tar -xzf myvector-plugin-mysql8.4.13-linux-amd64.tar.gz
cd myvector-plugin-mysql8.4.13-linux-amd64
cp myvector.so /path/to/plugin_dir/
mysql -u root -p < myvectorplugin.sql
```

For the component, copy `myvector.so` and `myvector.json` and run
`mysql -u root -p < myvector_install_component.sql` instead.

For another MySQL release, build for it, and give the script your server's exact
release as the tag: `./scripts/build-plugin-8.4-docker.sh mysql-<x.y.z> build/plugin`
(or `scripts/build-component-<8.4|9.7|26.10>-docker.sh mysql-<x.y.z> build/component`).
Without the tag a script builds for its default release (8.4.13 for the plugin script),
and a library built for one release can crash another. Index builds need a `myvector.cnf`, and the
plugin needs an existing index directory (`myvector_index_dir`, default
`/mysqldata`): see [Configuration](CONFIGURATION.md) and
[Known limitations](LIMITATIONS.md#building-and-running-an-index).

!!! note "Plugin vs. Component"
    The **plugin** (`INSTALL PLUGIN`) is the current stable path and supports MySQL 8.0, 8.4, and 9.7.
    The **component** (`INSTALL COMPONENT`) is the forward path for MySQL 8.4, 9.7 (LTS), and 26.10 (Innovation).
    MySQL 8.0 plugin support will be maintained through MySQL 8.0 EOL; no component build is planned for 8.0.
    MySQL 26.10 is component-only — newer MySQL releases break the legacy plugin ABI.

See [Docker Images](DOCKER_IMAGES.md) for the full list of available image tags.

## Next Steps

- [Usage & API Reference](usage.md) — full SQL function and stored procedure reference
- [Demo](DEMO.md) — a complete walkthrough with the Amazon Product Catalog dataset
- [Configuration](CONFIGURATION.md) — configuration file reference
