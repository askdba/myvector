# MyVector

![MyVector Banner](assets/Banner_Image.png)

## MyVector: The native vector search plugin for MySQL

[![Latest Tag](https://img.shields.io/github/v/tag/askdba/myvector?style=flat-square&include_prereleases)](https://github.com/askdba/myvector/tags)
[![License](https://img.shields.io/github/license/askdba/myvector?style=flat-square)](https://github.com/askdba/myvector/blob/main/LICENSE)
[![CI Status](https://github.com/askdba/myvector/actions/workflows/ci.yml/badge.svg)](https://github.com/askdba/myvector/actions/workflows/ci.yml)
[![Docker Build](https://github.com/askdba/myvector/actions/workflows/docker-publish.yml/badge.svg)](https://github.com/askdba/myvector/actions/workflows/docker-publish.yml)
[![GHCR Package](https://img.shields.io/badge/ghcr.io-myvector-2496ed?style=flat-square&logo=github)](https://github.com/askdba/myvector/pkgs/container/myvector)

[Why MyVector?](#-why-myvector) •
[Supported platforms](#-supported-platforms) •
[Quick Start](#-quick-start) •
[Features](#-features) •
[Usage](#-usage-examples) •
[Docker](#-docker) •
[Contributing](#-contributing) •
[Docs](#-documentation)

---

**MyVector** brings the power of vector similarity search directly to your MySQL
database. Built as a native plugin, it integrates seamlessly with your existing
infrastructure, allowing you to build powerful semantic search, recommendation
engines, and AI-powered applications without the need for external services.

It's fast, scalable, and designed for real-world use cases, from simple word
embeddings to complex image and audio analysis.

---

## 💻 Supported platforms

**Linux** (including the official Docker images on GHCR) and **macOS** are
supported for building and running MyVector. **Microsoft Windows is not a
supported build target at this time** — use Linux containers or a Unix-like
host for production builds and deployments. See `docs/BUILDING_MACOS.md` for
macOS notes. For what MyVector does not do today (option matching rules,
uninstalling a component, platforms and versions, and more), see
[`docs/LIMITATIONS.md`](docs/LIMITATIONS.md).

---

## 🤔 Why MyVector?

<!-- markdownlint-disable MD013 -->
| Feature | MyVector | Other Solutions |
| :--- | :--- | :--- |
| **Deployment** | **Native MySQL Plugin:** No extra services to manage. | Often requires a separate, dedicated vector database. |
| **Data Sync** | **Real-time:** Automatic index updates via MySQL binlogs. | Manual data synchronization or complex ETL pipelines. |
| **Performance** | **Highly Optimized:** Built on the high-performance [HNSWlib](https://github.com/nmslib/hnswlib). | Performance varies; may require significant tuning. |
| **Ease of Use** | **Simple SQL Interface:** Use familiar SQL UDFs and procedures. | Custom APIs and query languages. |
| **Cost** | **Open Source:** Free to use and modify. | Can be expensive, especially at scale. |
| **Ecosystem** | **Leverage MySQL:** Use your existing tools, connectors, and expertise. | Requires a new ecosystem of tools and connectors. |
<!-- markdownlint-enable MD013 -->

---

## 🧭 Architecture

```mermaid
flowchart LR
  App["Application / SQL Client"] --> MySQL["MySQL Server"];
  MySQL --> UDFs["MyVector UDFs"];
  MySQL --> Proc["MyVector Stored Procedures"];
  UDFs --> Index["Vector Index (HNSW/KNN)"];
  Proc --> Index;
  Binlog["MySQL Binlog"] --> Sync["Binlog Listener"];
  Sync --> Index;
  Index --> Data["MyVector Data Files"];
```

---

## 🚀 Quick Start

Get up and running with MyVector in minutes using our official Docker images.

### 1. Start the Docker Container

```bash
docker run -d \
  --name myvector-db \
  -p 3306:3306 \
  -e MYSQL_ROOT_PASSWORD=myvector \
  -e MYSQL_DATABASE=vectordb \
  ghcr.io/askdba/myvector:mysql8.4
```

The server is up after about 30 seconds on the first start. On that first start
the image also sets up what an index build needs (see
[Docker images](docs/DOCKER_IMAGES.md#first-start-myvectorcnf-and-the-index-directory)):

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

### 2. Connect to MySQL

```bash
mysql -h 127.0.0.1 -u root -pmyvector vectordb
```

### 3. Create a Table and Insert Data

Let's use a simple example with 50-dimensional word vectors.

```sql
-- Create a table for our word vectors
CREATE TABLE words50d (
  wordid INT AUTO_INCREMENT PRIMARY KEY,
  word VARCHAR(200),
  wordvec MYVECTOR(type=HNSW,dim=50,size=400000,dist=L2)
);

-- Download and insert the data (from the examples/stanford50d directory)
-- In a real-world scenario, you would generate your own vectors.
-- wget https://raw.githubusercontent.com/askdba/myvector/main/examples/stanford50d/insert50d.sql.gz
-- gunzip insert50d.sql.gz
-- mysql -h 127.0.0.1 -u root -pmyvector vectordb < insert50d.sql
```

### 4. Build the Vector Index

```sql
CALL mysql.myvector_index_build('vectordb.words50d.wordvec', 'wordid');
```

### 5. Run a Similarity Search

Find words similar to "school":

```sql
SET @school_vec = (SELECT wordvec FROM words50d WHERE word = 'school');

SELECT word, myvector_row_distance(wordid) as distance
FROM words50d
WHERE MYVECTOR_IS_ANN('vectordb.words50d.wordvec', 'wordid', @school_vec, 10);
```

You should see results like "university," "student," "teacher," etc. It's
that easy!

---

## ✨ Features

- **Approximate Nearest Neighbor (ANN) Search:** Blazing-fast similarity search
  using the HNSW algorithm.
- **Exact K-Nearest Neighbor (KNN) Search:** Brute-force search for 100% recall.
- **Multiple Distance Metrics:** L2 (Euclidean), Cosine, and Inner Product.
- **Real-time Index Updates:** Automatically keep your vector indexes in sync
  with your data using MySQL binlogs.
- **Persistent Indexes:** Save and load indexes to and from disk for fast
  restarts.
- **Native MySQL Integration:** Implemented as a standard MySQL plugin with
  User-Defined Functions (UDFs).

---

## 📖 Usage Examples

### Index Management

- **Build an Index:**

  ```sql
  CALL mysql.myvector_index_build('database.table.column', 'primary_key_column');
  ```

- **Check Index Status:**

  ```sql
  CALL mysql.myvector_index_status('database.table.column');
  ```

- **Drop an Index:**

  ```sql
  CALL mysql.myvector_index_drop('database.table.column');
  ```

- **Save and Load an Index:**

  ```sql
  -- Indexes are saved by MYVECTOR_INDEX_BUILD and, for online indexes, at
  -- binlog checkpoints. Load a saved index (for example after a restart):
  CALL mysql.myvector_index_load('database.table.column');
  ```

  If the index has no saved files, the load returns `ERROR: no saved index ...` and leaves the index in memory as it is. If the files exist but can't be read, it returns `ERROR: ... could not be loaded ...` and the index stays unloaded until a later load succeeds (once the files can be read) or it is rebuilt. Searching an index that isn't loaded fails with "Vector index is not loaded." A load or build waits for searches on that index to finish before it replaces the index's graph, and searches wait while the graph is replaced. A build then fills the new graph while searches run, so searches during a build can return partial or empty results until it finishes.

- **Store an index in InnoDB:** add `storage=innodb` to an HNSW column's options to keep it in InnoDB tables instead of files (component build; see [Storing an index in InnoDB](docs/usage.md#storing-an-index-in-innodb-storageinnodb)).

### Vector Functions

- **Create a Vector:**

  ```sql
  SET @my_vector = myvector_construct('[1.2, 3.4, 5.6]');
  ```

- **Calculate Distance:**

  ```sql
  SELECT myvector_distance(@vec1, @vec2, 'L2');
  ```

- **Display a Vector:**

  ```sql
  SELECT myvector_display(wordvec) FROM words50d LIMIT 1;
  ```

---

## 🐳 Docker

We provide official Docker images for various MySQL versions.

### Manual Plugin Installation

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
and a library built for one release can crash another.

> **Installation paths:**
> The **plugin** (`INSTALL PLUGIN`) is the current stable path and supports MySQL 8.0, 8.4, and 9.7.
> The **component** (`INSTALL COMPONENT`) is the forward path for MySQL 8.4, 9.7 (LTS), and 26.10 (Innovation).
> MySQL 8.0 plugin support will be maintained through MySQL 8.0 EOL; no component build is planned for 8.0.
> MySQL 26.10 is component-only — its newer ABI is not supported by the legacy plugin build.

| Tag | MySQL Version | Install mechanism |
| :--- | :--- | :--- |
| `ghcr.io/askdba/myvector:mysql8.0` | 8.0.x | Plugin (`INSTALL PLUGIN`) |
| `ghcr.io/askdba/myvector:mysql8.4` | 8.4.x (Recommended) | Plugin (`INSTALL PLUGIN`) |
| `ghcr.io/askdba/myvector:mysql8.4-component` | 8.4.x | Component (`INSTALL COMPONENT`) |
| `ghcr.io/askdba/myvector:mysql9.7` | 9.7.x (LTS) | Plugin (`INSTALL PLUGIN`) |
| `ghcr.io/askdba/myvector:mysql9.7-component` | 9.7.x (LTS) | Component (`INSTALL COMPONENT`) |
| `ghcr.io/askdba/myvector:mysql26.10` | 26.10.x (Innovation) | Component only (`INSTALL COMPONENT`) |
| `ghcr.io/askdba/myvector:latest` | 8.0.x | Plugin (`INSTALL PLUGIN`) |

### Docker Compose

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

---

## 🤝 Contributing

We welcome contributions! Please see our [Contributing Guide](CONTRIBUTING.md) for
details on how to get started.

## 📚 Documentation

For more detailed information, please see the `docs` directory:

- [**DEMO.md**](docs/DEMO.md): A full demo with the Amazon Product Catalog
  dataset.
- [**ONLINE_INDEX_UPDATES.md**](docs/ONLINE_INDEX_UPDATES.md): How to create and
  configure real-time index updates via MySQL binlogs.
- [**CONFIGURATION.md**](docs/CONFIGURATION.md): Configuration file reference
  (options, defaults, validation, security).
- [**ANN_BENCHMARKS.md**](docs/ANN_BENCHMARKS.md): Performance benchmarks.
- [**DOCKER_IMAGES.md**](docs/DOCKER_IMAGES.md): More on using our Docker images.
- [**BUILDING_MACOS.md**](docs/BUILDING_MACOS.md): Building MySQL on macOS (Apple Silicon).
- [**CONTRIBUTING.md**](CONTRIBUTING.md): Our contribution guidelines.

---

## 🙏 Acknowledgments

- [**hnswlib**](https://github.com/nmslib/hnswlib): For the high-performance
  HNSW implementation.
- The **MySQL Community**: For creating a powerful and extensible database.

## 📄 License & Attribution

MyVector is licensed under the [GNU General Public License v2.0](LICENSE).

For information about third-party dependencies and their licenses, see:

- [NOTICE](NOTICE) - Third-party attribution notices
- [licenses/](licenses/) - Full license texts for all dependencies
