#!/bin/bash
# Smoke test of a MyVector Docker image: follows the quick start (README.md,
# docs/quickstart.md) on a fresh container, with no setup inside the container:
# start it, wait for MyVector, create a table, insert vectors, build the index,
# search it, and load and search it again after a restart.
#
# Usage: bash scripts/smoke-readme.sh [image]
#
# The index build needs what the image sets up at first start (a myvector.cnf,
# and on the plugin images a usable index directory): on images of v1.26.12.1
# and earlier it fails here (askdba/myvector#378).
#
# MYVECTOR_SMOKE_STANFORD=1 also loads a part of the Stanford 50d demo.
set -euo pipefail

IMAGE="${1:-myvector-smoke:local}"
MYSQL_ROOT_PASSWORD="${MYSQL_ROOT_PASSWORD:-myvector}"
MYSQL_DATABASE="${MYSQL_DATABASE:-vectordb}"
CONTAINER_NAME="myvector-smoke-$$"
SMOKE_STANFORD="${MYVECTOR_SMOKE_STANFORD:-0}"
STANFORD_LINES="${MYVECTOR_SMOKE_STANFORD_LINES:-2000}"
STANFORD_DIR="examples/stanford50d"

cleanup() {
	docker rm -fv "$CONTAINER_NAME" >/dev/null 2>&1 || true
}
trap cleanup EXIT

docker run -d \
	--name "$CONTAINER_NAME" \
	-e MYSQL_ROOT_PASSWORD="$MYSQL_ROOT_PASSWORD" \
	-e MYSQL_DATABASE="$MYSQL_DATABASE" \
	"$IMAGE" >/dev/null

ensure_container_running() {
	local running
	running="$(docker inspect -f '{{.State.Running}}' "$CONTAINER_NAME" 2>/dev/null || true)"
	if [ "$running" != "true" ]; then
		echo "Container stopped before MySQL was ready."
		docker logs "$CONTAINER_NAME" || true
		exit 1
	fi
}

MAX_ATTEMPTS=120

# Wait until the server answers and the MyVector functions are there, twice in a row
# (the entrypoint's temporary server answers too, and is then shut down).
wait_for_myvector() {
	local ready_streak=0 udf_streak=0 udf_ready=0
	echo "Waiting for MySQL and MyVector UDFs to be ready..."
	for _ in $(seq 1 "$MAX_ATTEMPTS"); do
		ensure_container_running
		# Over TCP: the entrypoint's temporary init server, on which the init
		# scripts run (the plugin is installed there before the image writes
		# myvector.cnf), has networking off, so only the final server answers.
		if docker exec "$CONTAINER_NAME" \
			mysqladmin ping -h127.0.0.1 --protocol=TCP -uroot -p"$MYSQL_ROOT_PASSWORD" --silent >/dev/null 2>&1; then
			ready_streak=$((ready_streak + 1))
		else
			ready_streak=0
			udf_streak=0
		fi
		if [ "$ready_streak" -ge 2 ]; then
			if docker exec "$CONTAINER_NAME" \
				mysql -uroot -p"$MYSQL_ROOT_PASSWORD" "$MYSQL_DATABASE" \
				-e "SELECT myvector_construct('[1.0, 2.0, 3.0]');" >/dev/null 2>&1; then
				udf_streak=$((udf_streak + 1))
			else
				udf_streak=0
			fi
		else
			udf_streak=0
		fi
		if [ "$udf_streak" -ge 2 ]; then
			udf_ready=1
			break
		fi
		sleep 2
	done

	ensure_container_running
	if [ "$udf_ready" -ne 1 ]; then
		echo "MyVector UDFs did not become available in time."
		docker logs "$CONTAINER_NAME" || true
		exit 1
	fi
}

wait_for_myvector

docker exec -i "$CONTAINER_NAME" \
	mysql -uroot -p"$MYSQL_ROOT_PASSWORD" "$MYSQL_DATABASE" <<'SQL'
SELECT myvector_display(myvector_construct('[1.0, 2.0, 3.0]')) AS vec;
SELECT myvector_distance(
  myvector_construct('[1.0, 0.0]'),
  myvector_construct('[0.0, 1.0]'),
  'L2'
) AS dist_l2;
SQL

# One statement, one value (or rows) back, no header.
sql() {
	docker exec -i "$CONTAINER_NAME" \
		mysql -uroot -p"$MYSQL_ROOT_PASSWORD" --batch --skip-column-names "$MYSQL_DATABASE" \
		-e "$1" 2>/dev/null
}

fail() {
	echo "FAIL: $*" >&2
	echo "--- myvector.cnf and index files in the data directory:" >&2
	docker exec "$CONTAINER_NAME" sh -c 'ls -la /var/lib/mysql/myvector.cnf /var/lib/mysql/*.hnsw.index* 2>&1' >&2 || true
	echo "--- container log (last 40 lines):" >&2
	docker logs --tail 40 "$CONTAINER_NAME" >&2 || true
	exit 1
}

# ---- The quick start: table, vectors, index build, search -------------------
#
# The plugin images take the quick start's statements as they are: the
# MYVECTOR(...) column type is rewritten by the plugin. The component has no such
# rewrite, so there the column is declared the way the plugin rewrites it:
# VARBINARY before MySQL 9, the native VECTOR type from MySQL 9 on.
IS_PLUGIN="$(sql "SELECT COUNT(*) FROM information_schema.plugins WHERE plugin_name = 'myvector'" || true)"
MYSQL_MAJOR="$(sql "SELECT SUBSTRING_INDEX(@@version, '.', 1)" || true)"
[ -n "$MYSQL_MAJOR" ] || fail "could not read the server version"
MYVECTOR_OPTIONS='type=HNSW,dim=4,size=1000,dist=L2'
if [ "$IS_PLUGIN" = 1 ]; then
	VECTOR_COLUMN="wordvec MYVECTOR($MYVECTOR_OPTIONS)"
elif [ "$MYSQL_MAJOR" -ge 9 ]; then
	VECTOR_COLUMN="wordvec VECTOR(4) COMMENT 'MYVECTOR Column |$MYVECTOR_OPTIONS'"
else
	VECTOR_COLUMN="wordvec VARBINARY(40) COMMENT 'MYVECTOR Column |$MYVECTOR_OPTIONS'"
fi
INDEX="$MYSQL_DATABASE.smoke_words.wordvec"
echo "Quick start on a $([ "$IS_PLUGIN" = 1 ] && echo plugin || echo component) image, MySQL $MYSQL_MAJOR: $VECTOR_COLUMN"

docker exec -i "$CONTAINER_NAME" \
	mysql -uroot -p"$MYSQL_ROOT_PASSWORD" "$MYSQL_DATABASE" <<SQL
CREATE TABLE smoke_words (
  wordid INT AUTO_INCREMENT PRIMARY KEY,
  word VARCHAR(200),
  $VECTOR_COLUMN
);
INSERT INTO smoke_words (word, wordvec) VALUES
  ('school',     myvector_construct('[1.00, 0.00, 0.00, 0.00]')),
  ('university', myvector_construct('[0.95, 0.05, 0.00, 0.00]')),
  ('student',    myvector_construct('[0.90, 0.10, 0.05, 0.00]')),
  ('teacher',    myvector_construct('[0.85, 0.15, 0.00, 0.05]')),
  ('river',      myvector_construct('[0.00, 1.00, 0.00, 0.00]')),
  ('mountain',   myvector_construct('[0.00, 0.90, 0.10, 0.00]')),
  ('guitar',     myvector_construct('[0.00, 0.00, 1.00, 0.00]')),
  ('piano',      myvector_construct('[0.00, 0.00, 0.90, 0.10]')),
  ('bread',      myvector_construct('[0.00, 0.00, 0.00, 1.00]')),
  ('cheese',     myvector_construct('[0.00, 0.10, 0.00, 0.90]'));
SQL

# The procedure reports a failure in the text it returns, not as an SQL error.
BUILD_STATUS="$(sql "CALL mysql.myvector_index_build('$INDEX', 'wordid');" || true)"
echo "myvector_index_build: $BUILD_STATUS"
case "$BUILD_STATUS" in
SUCCESS*) ;;
*) fail "the index build did not succeed on a fresh container: '$BUILD_STATUS'" ;;
esac

EXPECTED_WORDS="school student teacher university"
ann_search() {
	sql "SET @school_vec = (SELECT wordvec FROM smoke_words WHERE word = 'school');
	     SELECT word FROM smoke_words
	     WHERE MYVECTOR_IS_ANN('$INDEX', 'wordid', @school_vec, 4);" | sort | tr '\n' ' ' | sed 's/ $//'
}
FOUND_WORDS="$(ann_search || true)"
echo "Nearest to 'school': $FOUND_WORDS"
[ "$FOUND_WORDS" = "$EXPECTED_WORDS" ] ||
	fail "the search returned '$FOUND_WORDS', expected '$EXPECTED_WORDS'"

# What the image wrote at first start holds credentials: the server's user only.
CNF_STAT="$(docker exec "$CONTAINER_NAME" stat -c '%U %a' /var/lib/mysql/myvector.cnf 2>/dev/null || true)"
echo "myvector.cnf: $CNF_STAT"
[ "$CNF_STAT" = "mysql 600" ] ||
	fail "/var/lib/mysql/myvector.cnf should be owned by mysql with mode 600, found '$CNF_STAT'"

# After a restart the saved index is loaded again with MYVECTOR_INDEX_LOAD, as
# the README says (the plugin does not load an index by itself unless it is
# online=Y). That needs the index files where the server looks for them, and
# the connection of myvector.cnf.
docker restart "$CONTAINER_NAME" >/dev/null
wait_for_myvector
LOAD_STATUS="$(sql "CALL mysql.myvector_index_load('$INDEX');" || true)"
echo "myvector_index_load after a restart: $LOAD_STATUS"
case "$LOAD_STATUS" in
SUCCESS*) ;;
*) fail "the index could not be loaded after a restart: '$LOAD_STATUS'" ;;
esac
FOUND_WORDS="$(ann_search || true)"
echo "Nearest to 'school' after a restart: $FOUND_WORDS"
[ "$FOUND_WORDS" = "$EXPECTED_WORDS" ] ||
	fail "after a restart the search returned '$FOUND_WORDS', expected '$EXPECTED_WORDS'"
echo "Quick start OK: index built and searched on a fresh container, and after a restart."

if [ "$SMOKE_STANFORD" = "1" ] && [ -d "$STANFORD_DIR" ]; then
	if [ ! -f "$STANFORD_DIR/create.sql" ] || [ ! -f "$STANFORD_DIR/insert50d.sql.gz" ]; then
		echo "Stanford 50d demo files missing, skipping sample load."
		exit 0
	fi

	tmpdir="$(mktemp -d)"
	# head closes the pipe early, so gzip gets SIGPIPE (141) and pipefail would abort the
	# script: tolerate that, but fail clearly if nothing was extracted.
	{ gzip -cd "$STANFORD_DIR/insert50d.sql.gz" || true; } | head -n "$STANFORD_LINES" >"$tmpdir/insert50d_subset.sql"
	[ -s "$tmpdir/insert50d_subset.sql" ] || { echo "Stanford subset is empty (gzip -cd failed?)" >&2; exit 1; }
	cp "$STANFORD_DIR/create.sql" "$tmpdir/create.sql"

	docker cp "$tmpdir/create.sql" "$CONTAINER_NAME":/tmp/create.sql
	docker cp "$tmpdir/insert50d_subset.sql" "$CONTAINER_NAME":/tmp/insert50d_subset.sql

	docker exec -i "$CONTAINER_NAME" \
		mysql -uroot -p"$MYSQL_ROOT_PASSWORD" "$MYSQL_DATABASE" <<'SQL'
SOURCE /tmp/create.sql;
SOURCE /tmp/insert50d_subset.sql;
SELECT myvector_display(wordvec) AS vec FROM words50d WHERE word='the';
SELECT word, myvector_distance(wordvec, (SELECT wordvec FROM words50d WHERE word='the')) AS dist
FROM words50d
ORDER BY dist
LIMIT 5;
SQL
fi
