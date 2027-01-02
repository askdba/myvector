# Security policy

## Supported versions

Security fixes are developed on `main` and shipped in the next release. Only the [latest final release](https://github.com/askdba/myvector/releases/latest) receives security fixes: earlier releases and release candidates do not, so upgrade to get a fix.

A fix covers the builds that release ships, which are listed under [Platforms and versions](LIMITATIONS.md#platforms-and-versions). Each prebuilt plugin or component is built for the one MySQL release in its name. Loading it into another MySQL release is unsupported and may be unsafe: build MyVector for the release you run.

## Report a vulnerability privately

Use GitHub's private vulnerability reporting: [open a report](https://github.com/askdba/myvector/security/advisories/new), or choose **Report a vulnerability** on the repository's **Security** tab. Only you and the maintainers can read the report, and the fix can be discussed and prepared there.

If you cannot use GitHub for this, email the maintainer, [Alkin Tezuysal](mailto:alkin.tezuysal@gmail.com).

Do not open a public issue, pull request or discussion that contains the details of a vulnerability or a working reproduction.

Include:

- the MyVector release, whether it is the plugin or the component, and where the binary came from (a Docker image tag, a release archive, or your own build);
- the exact MySQL version and the platform;
- the privileges of the account that triggers the problem;
- what an attacker gains, and the steps to reproduce it;
- the relevant configuration, without secrets.

Remove passwords, the contents of `myvector.cnf`, and any data that is not yours to share. If you get no answer within a week, write again, by the other channel if you can: the report may not have arrived.

We may ask for a private reproduction, or ask you to test a patched build. Please keep the details private until a release with the fix is out. The release notes credit the reporter, unless you prefer otherwise.

## What counts as a vulnerability

MyVector runs inside `mysqld`, so a memory-safety bug in it is a bug in the database server. We treat these as vulnerabilities when an SQL user without administrative privileges can cause them:

- a crash or hang of `mysqld`, or memory corruption, through MyVector's functions, procedures, query rewrite or index options;
- reading or changing data, files or index contents beyond what this page and the documentation describe;
- getting the credentials in `myvector.cnf`;
- running SQL with privileges other than the caller's.

Also in scope: the binlog listener's handling of the events it reads, the install and uninstall scripts in `sql/`, and the published Docker images and release archives.

These are generally not vulnerabilities in MyVector:

- anything that needs an account that is already a database administrator, or the operating-system account that runs `mysqld`;
- the fixed, publicly known passwords of the quick start and example setups, which are for local trials only;
- vulnerabilities in MySQL Server or Percona Server themselves: report those to their vendors;
- the MCP components, which have their own repository and policy: [askdba/mysql-mcp-components](https://github.com/askdba/mysql-mcp-components/blob/main/SECURITY.md).

A bug in a bundled dependency (see [NOTICE](https://github.com/askdba/myvector/blob/main/NOTICE)) is in scope when it can be reached through MyVector. Please report it to the dependency's maintainers as well.

The demo and benchmark sites (`demo.myvector.online`, `bench.myvector.online`) are shared, public instances. Report a problem you notice there the same way, but do not run load tests or destructive tests against them.

## Security model

MySQL's grants are the access control. MyVector adds SQL functions, stored procedures and a background connection to the server, and a deployment has to account for each:

- **MySQL has no `EXECUTE` privilege for loadable functions.** Any account that can connect can call MyVector's SQL functions, so the ones that change something check the caller themselves. The function behind the index procedures needs `MYVECTOR_ADMIN` or `SUPER`; an account with either can call it directly, for any index. On the component, stopping the binlog listener needs `CONNECTION_ADMIN`, and `MYVECTOR_INDEX_TAKEOVER` needs `REPLICATION_SLAVE_ADMIN`. The functions that construct, display, compare and search vectors are open to every account.
- **Search reads the index, not the table.** `myvector_ann_set()` returns the keys of the rows nearest to a vector, from the index, without checking the caller's privileges on the indexed table. An account with no `SELECT` on the table can learn which keys are near a vector it supplies. Do not index a column whose neighbours must stay secret from other accounts of the same server.
- **`EXECUTE` on an index procedure covers every index.** `MYVECTOR_INDEX_BUILD`, `_REFRESH`, `_LOAD`, `_STATUS` and `_DROP` run as the account that installed MyVector and reach the table through the connection configured in `myvector.cnf`, not with the caller's privileges. An account with `EXECUTE` on one of them can use it on any MyVector column of the server, whatever its privileges on the table: grant `EXECUTE` per procedure, and only to accounts you trust with that. An account with `EXECUTE` on `*.*` or on the `mysql` schema has it on these procedures too. Without it, and without `MYVECTOR_ADMIN`, an account cannot build, reload or drop an index (see [Who can manage an index](usage.md#who-can-manage-an-index)). Give the configured user no more than it needs: `REPLICATION SLAVE`, `REPLICATION CLIENT`, `SELECT` and `LOCK TABLES` on the tables that have vector indexes, and `SELECT` on the view `mysql.myvector_columns` (see [Online index updates](ONLINE_INDEX_UPDATES.md)). It does not need to be `root`. The Docker images released after v1.26.12.1 create such an account at first start, `'myvector_local'@'localhost'`, with these privileges on `*.*` and a random password that is only in `myvector.cnf`; narrow its `SELECT` and `LOCK TABLES` to your schemas if other accounts must not reach other tables through an index build (see [Docker images](DOCKER_IMAGES.md#first-start-myvectorcnf-and-the-index-directory)).
- **`myvector.cnf` holds a password in plain text.** MyVector refuses a file that is not mode `0600` or `0400`, or that the MySQL process user does not own (see [Configuration](CONFIGURATION.md#security-file-permissions)). Ownership is not checked when `mysqld` runs as root. On the component, once the file is removed or refused the index procedures make no connection and return an error (up to v1.26.12.1 they went on with the settings read earlier). A binlog listener that is already running keeps the settings it started with until the server is restarted, so to revoke access change the account's password or grants as well.
- **`MYVECTOR_ANN_FILTERED` runs its predicate as the caller.** The predicate is SQL text and the procedure is `SQL SECURITY INVOKER`, so it can do what the caller could do in a query. Do not build it from untrusted input (see [Usage](usage.md)).
- **Index files are not encrypted.** A `storage=file` index contains the vectors and their keys. The component writes it under the server's data directory. The plugin writes it to `myvector_index_dir`, which defaults to `/mysqldata` and can be outside the data directory. Protect that location and back it up like the table data. A `storage=innodb` index is stored in InnoDB tables and is covered by whatever protects those.
- **The quick start is not a production setup.** It uses a fixed, public password and publishes the MySQL port. Set your own passwords and restrict network access before you put real data in it.

For what MyVector does not do, and the behaviours that differ between the plugin and the component, see [Known limitations](LIMITATIONS.md).
