# shellcheck shell=bash
# First-start setup of the MyVector Docker images (askdba/myvector#378).
#
# The Dockerfiles install this file in /docker-entrypoint-initdb.d/. The
# entrypoint of the MySQL image runs the files there in name order, once, when
# it initialises an empty data directory: on a data directory that already
# exists (a restart, an upgrade) this file does not run and nothing is changed.
#
# It is not executable, so the entrypoint sources it. That gives it DATADIR,
# SOCKET and docker_process_sql (a mysql client logged in as root through the
# socket, whatever the root-password option of the container is). It runs as
# the user mysqld runs as.
#
# What it does, so that MYVECTOR_INDEX_BUILD works on a fresh container:
#
# 1. Plugin images: if myvector_index_dir (default /mysqldata) is not a
#    writable directory, SET PERSIST it to the data directory. A directory that
#    was mounted there is kept.
# 2. If the server has no myvector.cnf yet, creates the account
#    'myvector_local'@'localhost' with a random password and the privileges
#    the MyVector connection needs (SELECT, LOCK TABLES, REPLICATION SLAVE,
#    REPLICATION CLIENT), and writes a myvector.cnf for it (mode 0600, owned
#    by the server's user, connecting through the local socket). An existing
#    file is never overwritten, and then no account is created.
#
# The root password is not written anywhere: the file works the same with
# MYSQL_ROOT_PASSWORD, MYSQL_ROOT_PASSWORD_FILE, MYSQL_ALLOW_EMPTY_PASSWORD,
# MYSQL_RANDOM_ROOT_PASSWORD and MYSQL_ONETIME_PASSWORD, and keeps working
# when the root password is changed later.
#
# Its name in the image decides when it runs:
#
# - Plugin images: myvectorplugin.sql.setup.sh, directly after
#   myvectorplugin.sql in any locale (a name sorts after its own prefix). The
#   plugin's variables, which say where the two locations are, exist only once
#   the plugin is installed.
# - Component images: myvector_install_00_setup.sh, directly before
#   myvector_install_component.sql. The component has no variables (it reads
#   myvector.cnf in the data directory and writes index files there), and its
#   binlog listener reads the file when the component is installed.
#
# A step that fails logs a warning and leaves the container as the images
# were before: it starts, and index builds need the manual setup of
# docs/DOCKER_IMAGES.md.

myvector_initdb_note() {
	if declare -F mysql_note >/dev/null; then
		mysql_note "MyVector: $*"
	else
		echo "MyVector: $*"
	fi
}

myvector_initdb_warn() {
	if declare -F mysql_warn >/dev/null; then
		mysql_warn "MyVector: $*"
	else
		echo "MyVector: $*" >&2
	fi
}

# One value from the server, or nothing.
myvector_initdb_query() {
	docker_process_sql --database=mysql --batch --skip-column-names <<<"$1" 2>/dev/null || true
}

myvector_initdb_index_dir() {
	local datadir="$1" index_dir="$2" path
	# An empty value means the data directory to the plugin.
	[ -n "$index_dir" ] || return 0
	path="$index_dir"
	# mysqld resolves a relative path from its working directory, the data directory.
	[ "${path#/}" != "$path" ] || path="$datadir/$path"
	if [ -d "$path" ] && [ -w "$path" ]; then
		myvector_initdb_note "index directory $path exists, keeping it"
		return 0
	fi
	if ! docker_process_sql --database=mysql <<<"SET PERSIST myvector_index_dir = '$datadir';"; then
		myvector_initdb_warn "could not set myvector_index_dir to $datadir; '$index_dir' is not a writable directory, so index builds cannot save"
		return 0
	fi
	myvector_initdb_note "myvector_index_dir '$index_dir' is not a writable directory: set to $datadir (SET PERSIST)"
}

myvector_initdb_config() {
	local datadir="$1" config_file="$2" socket="$3"
	local user='myvector_local' path password

	path="$config_file"
	[ "${path#/}" != "$path" ] || path="$datadir/$path"
	if [ -e "$path" ] || [ -L "$path" ]; then
		myvector_initdb_note "$path exists, leaving it as it is"
		return 0
	fi
	if [ ! -d "${path%/*}" ] || [ ! -w "${path%/*}" ]; then
		myvector_initdb_warn "cannot write $path (its directory is missing or not writable): create the file yourself, see docs/CONFIGURATION.md"
		return 0
	fi

	password="$(head -c 24 /dev/urandom | od -An -v -tx1 | tr -d ' \n')"
	if [ "${#password}" -ne 48 ]; then
		myvector_initdb_warn "could not generate a password; $path not written"
		return 0
	fi

	# Not written to the binary log, like the accounts the entrypoint creates:
	# the account belongs to this server's myvector.cnf.
	if ! docker_process_sql --database=mysql <<-EOSQL; then
		SET @@SESSION.SQL_LOG_BIN = 0;
		CREATE USER '$user'@'localhost' IDENTIFIED BY '$password';
		GRANT SELECT, LOCK TABLES, REPLICATION SLAVE, REPLICATION CLIENT ON *.* TO '$user'@'localhost';
	EOSQL
		myvector_initdb_warn "could not create the account '$user'@'localhost'; $path not written"
		return 0
	fi

	# The file is created with noclobber (O_EXCL), so a file that appeared
	# meanwhile is not replaced, and removed again only if it is ours.
	if ! (
		umask 077
		set -o noclobber
		{ : >"$path"; } 2>/dev/null || exit 1
		set +o noclobber
		cat >"$path" <<-EOF || { rm -f "$path"; exit 1; }
			# Written by the MyVector Docker image when the data directory was initialised.
			# MyVector connects with these settings to build indexes and to follow the binary log.
			# The image never overwrites this file. See docs/CONFIGURATION.md.
			myvector_user_id=$user
			myvector_user_password=$password
			myvector_socket=$socket
		EOF
	); then
		myvector_initdb_warn "could not write $path; dropping the account '$user'@'localhost' again"
		docker_process_sql --database=mysql <<<"SET @@SESSION.SQL_LOG_BIN = 0; DROP USER IF EXISTS '$user'@'localhost';" || true
		return 0
	fi
	myvector_initdb_note "wrote $path (account '$user'@'localhost', socket $socket)"
}

myvector_initdb_main() {
	local datadir="${DATADIR:-}" socket="${SOCKET:-}"
	local initdb_dir='/docker-entrypoint-initdb.d' index_dir config_file

	if ! declare -F docker_process_sql >/dev/null || [ -z "$datadir" ] || [ -z "$socket" ]; then
		myvector_initdb_warn "not sourced by the MySQL image's entrypoint (no docker_process_sql, DATADIR or SOCKET): nothing set up"
		return 0
	fi
	datadir="${datadir%/}"
	case "$datadir$socket" in
	*"'"* | *"\\"* | *','* | *'|'* | *$'\n'*)
		myvector_initdb_warn "the data directory or socket path has a character that cannot be written to SQL or myvector.cnf: nothing set up"
		return 0
		;;
	esac

	if [ -f "$initdb_dir/myvector_install_component.sql" ]; then
		# A component image: nothing to ask the server.
		config_file='myvector.cnf'
	elif [ "$(myvector_initdb_query "SELECT COUNT(*) FROM information_schema.plugins WHERE plugin_name = 'myvector' AND plugin_status = 'ACTIVE'")" = 1 ]; then
		# The plugin: both locations are system variables.
		index_dir="$(myvector_initdb_query "SELECT @@GLOBAL.myvector_index_dir")"
		config_file="$(myvector_initdb_query "SELECT @@GLOBAL.myvector_config_file")"
		myvector_initdb_index_dir "$datadir" "$index_dir"
		if [ -z "$config_file" ] || [ "$config_file" = NULL ]; then
			myvector_initdb_note "myvector_config_file is empty: no myvector.cnf written"
			return 0
		fi
	else
		myvector_initdb_warn "the plugin is not installed: nothing set up"
		return 0
	fi
	myvector_initdb_config "$datadir" "$config_file" "$socket"
}

myvector_initdb_main
unset -f myvector_initdb_main myvector_initdb_config myvector_initdb_index_dir \
	myvector_initdb_query myvector_initdb_note myvector_initdb_warn
