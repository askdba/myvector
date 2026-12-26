# MyVector Build Modes: Plugin vs Component

This document describes the two build modes (plugin and component) and their behavioral differences for the going-forward plan.

## Identical Behavior

- **UDF names and signatures:** Same UDFs (`myvector_construct`, `myvector_display`, `myvector_distance`, etc.) with identical SQL surface.
- **Default config:** Same configuration file (`myvector.cnf`). The system variables (`myvector_index_dir`, `myvector_config_file`, `myvector_feature_level`, `myvector_index_bg_threads`, `myvector_max_vector_dim`) exist on the plugin only; see Differences.
- **Persistence:** Binlog state and index directory layout are the same.

## Differences

| Aspect | Plugin | Component |
|--------|--------|-----------|
| **Activation** | `mysql < sql/myvectorplugin.sql` (`INSTALL PLUGIN` + UDFs + procedures) | `mysql < sql/myvector_install_component.sql` (`INSTALL COMPONENT` + supplemental UDFs + procedures + view) |
| **UDF registration** | Manual `CREATE FUNCTION ... SONAME 'myvector.so'` per UDF | Core UDFs automatic on component init; supplemental UDFs (`myvector_row_distance`, `myvector_is_valid`, `myvector_search_open_udf`) + `MYVECTOR_INDEX_*` procedures + view created by the install script |
| **Deactivation** | `UNINSTALL PLUGIN myvector` (drops UDFs) | `mysql < sql/myvector_uninstall_component.sql` (drops procedures/view/supplemental UDFs, then `UNINSTALL COMPONENT`) |
| **Init timing** | Plugin load hooks | Component service init |
| **Binlog Events** | Simple queue; no `request_shutdown()`/`clear_shutdown()` | Full shutdown/restart support via `request_shutdown()` and `clear_shutdown()` |
| **Query rewrite** (inline `MYVECTOR(...)` DDL, `WHERE MYVECTOR_IS_ANN(...)`) | Yes | Yes since v1.26.12 ([#156](https://github.com/askdba/myvector/pull/156)), verified on MySQL 8.4.8, 8.4.11, 9.7.0 and 26.7.0; the v1.26.12 images (8.4.13, 9.7.4, 26.10.0) have it. Not in v1.26.9 or earlier releases ([#144](https://github.com/askdba/myvector/issues/144)) |
| **System variables** | `myvector_index_dir` (default `/mysqldata`), `myvector_config_file` (default `myvector.cnf`), `myvector_feature_level` (2), `myvector_index_bg_threads` (2), `myvector_max_vector_dim` (4096) | None. Fixed values: index files and `myvector.cnf` in the data directory, feature level 2, 2 build threads by default (`threads=N` in a column's options overrides it, see [Build parallelism](usage.md#build-parallelism)), maximum dimension 4096 |
| **Index storage** | Files (`storage=file`) only | Files (the default), or InnoDB tables with `storage=innodb` (RFC-005) |

## Reinstall Behavior (Going-Forward Plan)

**Component:** Supports in-process reinstall (`UNINSTALL COMPONENT` then `INSTALL COMPONENT`). The binlog service uses `EventsQ::clear_shutdown()` in `start_binlog_monitoring()` to reset the queue; without it, worker threads would exit immediately after reinstall. CI tests this path in `test-component` and `test-component-9-7`.

**Plugin:** Uses a different `EventsQ` in `src/myvector_binlog.cc` (no `request_shutdown`/`shutting_down_`). Load/unload semantics differ; reinstall requires `UNINSTALL PLUGIN` then `INSTALL PLUGIN` plus re-registering UDFs. CI tests plugin reinstall in the `test` job.

**Going forward:** When adding features that affect lifecycle (e.g., shutdown, restart, reinstall), consider both build modes and document divergence here. Component is the preferred path for new development.
