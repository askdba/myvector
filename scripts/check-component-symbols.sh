#!/usr/bin/env bash
# Check the dynamic symbol table of the MyVector component library (#301).
#
# Fails if:
#   * a service placeholder (a symbol named mysql_service_<name>) is exported:
#     mysqld exports globals with some of the same names, and an exported
#     placeholder would resolve to mysqld's pointer when the library is loaded;
#   * list_components (the symbol INSTALL COMPONENT looks up) is missing;
#   * a UDF that the install script creates with CREATE FUNCTION ... SONAME is
#     missing: mysqld looks up <name> and <name>_init by name.
#
# Usage:
#   ./scripts/check-component-symbols.sh <libmyvector_component.so> [install.sql]
#
# install.sql defaults to sql/myvector_install_component.sql.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

LIB="${1:-}"
SQL="${2:-$REPO_ROOT/sql/myvector_install_component.sql}"
if [ -z "$LIB" ] || [ ! -f "$LIB" ]; then
	echo "Usage: $0 <libmyvector_component.so> [install.sql]" >&2
	exit 2
fi
if [ ! -f "$SQL" ]; then
	echo "ERROR: install script not found: $SQL" >&2
	exit 2
fi

# Names of the symbols the library defines and exports, one per line.
EXPORTED="$(nm -D --defined-only "$LIB" | awk '{print $NF}' | sort -u)"
if [ -z "$EXPORTED" ]; then
	echo "ERROR: no exported symbols read from $LIB" >&2
	exit 2
fi
is_exported() { grep -qxF -- "$1" <<<"$EXPORTED"; }

FAILED=0

PLACEHOLDERS="$(grep '^mysql_service_' <<<"$EXPORTED" || true)"
if [ -n "$PLACEHOLDERS" ]; then
	echo "FAIL: $LIB exports service placeholders:" >&2
	sed 's/^/  /' <<<"$PLACEHOLDERS" >&2
	FAILED=1
fi

if ! is_exported list_components; then
	echo "FAIL: $LIB does not export list_components" >&2
	FAILED=1
fi

# CREATE FUNCTION <name> RETURNS ... SONAME '...'; at the start of a line.
UDFS="$(sed -n -E 's/^[[:space:]]*CREATE[[:space:]]+(AGGREGATE[[:space:]]+)?FUNCTION[[:space:]]+(IF[[:space:]]+NOT[[:space:]]+EXISTS[[:space:]]+)?([A-Za-z0-9_]+)[[:space:]].*[[:space:]]SONAME[[:space:]].*/\3/Ip' "$SQL" | sort -u)"
if [ -z "$UDFS" ]; then
	echo "ERROR: no CREATE FUNCTION ... SONAME statement found in $SQL" >&2
	exit 2
fi

UDF_COUNT=0
for udf in $UDFS; do
	UDF_COUNT=$((UDF_COUNT + 1))
	if ! is_exported "$udf"; then
		echo "FAIL: UDF $udf ($SQL) is not exported by $LIB" >&2
		FAILED=1
	fi
	# Each of these UDFs has an init function, and its main function relies
	# on it (argument checks, the result buffer). mysqld would load the UDF
	# without it as long as <name>_deinit is there.
	if ! is_exported "${udf}_init"; then
		echo "FAIL: ${udf}_init ($SQL) is not exported by $LIB" >&2
		FAILED=1
	fi
done

if [ "$FAILED" -ne 0 ]; then
	exit 1
fi
echo "OK: $LIB exports no mysql_service_ placeholder, list_components and $UDF_COUNT SONAME UDFs ($(tr "\n" " " <<<"$UDFS" | sed "s/ $//"))"
