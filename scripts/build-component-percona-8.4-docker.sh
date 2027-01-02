#!/usr/bin/env bash
# Build the MyVector component for Percona Server 8.4 inside an oraclelinux:9
# container (#359; the recipe is from the reporter of #319). Modelled on
# build-component-8.4-docker.sh; what differs:
#   - headers come from the Percona-Server source tag (github.com/percona/percona-server);
#   - its submodules are read from .gitmodules, as the set differs per tag, and
#     RocksDB (MyRocks, large) is left out with -DWITH_ROCKSDB=OFF;
#   - the LDAP and Kerberos authentication plugins are on by default in Percona
#     Server and need krb5 headers: both are configured OFF;
#   - the static libmysqlclient.a comes from Percona's EL9 percona-server-devel RPM
#     (Percona Server 8.4 ships libmysqlclient, not libperconaserverclient).
#
# Usage:
#   ./scripts/build-component-percona-8.4-docker.sh [source-tag] [output-dir]
#   ./scripts/build-component-percona-8.4-docker.sh Percona-Server-8.4.13-13 dist/component-percona-8.4
#
# Env overrides:
#   DOCKER_PLATFORM     e.g. linux/arm64 (as in the other build scripts)
#   PERCONA_RPM_RELEASE package release of the devel RPM (default 1, as in
#                       percona-server-devel-8.4.13-13.1.el9.x86_64.rpm)
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
PS_TAG="${1:-Percona-Server-8.4.13-13}"
OUTPUT_DIR="${2:-build/component-percona-8.4}"
PERCONA_RPM_RELEASE="${PERCONA_RPM_RELEASE:-1}"

case "$PS_TAG" in
  Percona-Server-8.4.*-*) ;;
  *)
    echo "ERROR: expected a tag like Percona-Server-8.4.13-13, got '$PS_TAG'" >&2
    exit 1
    ;;
esac

echo "==> Building MyVector component for $PS_TAG"

HOST_UID="$(id -u)"
HOST_GID="$(id -g)"

docker run --rm \
  ${DOCKER_PLATFORM:+--platform "$DOCKER_PLATFORM"} \
  -v "$REPO_ROOT:/workspace:rw" \
  -w /workspace \
  -e PS_TAG="$PS_TAG" \
  -e PERCONA_RPM_RELEASE="$PERCONA_RPM_RELEASE" \
  -e HOST_UID="$HOST_UID" \
  -e HOST_GID="$HOST_GID" \
  -e OUTPUT_DIR="$OUTPUT_DIR" \
  oraclelinux:9 \
  bash -c '
    set -e
    ARCH=$(uname -m)

    # Hand what this run wrote back to the calling user, also when a step
    # fails: the container runs as root, and a failed build would otherwise
    # leave trees on the host that only root can remove.
    restore_ownership() {
      chown -R "${HOST_UID}:${HOST_GID}" \
        "/workspace/percona-server-${PS_TAG}" \
        "/workspace/build-comp-percona-${ARCH}" \
        "/workspace/${OUTPUT_DIR}" 2>/dev/null || true
    }
    trap restore_ownership EXIT

    echo "==> Installing build dependencies..."
    dnf install -y oraclelinux-developer-release-el9 dnf-plugins-core >/dev/null 2>&1
    dnf config-manager --enable ol9_codeready_builder >/dev/null 2>&1

    # percona-server-devel (headers + static libmysqlclient.a) straight from
    # Percona'"'"'s EL9 repository: version-pinned, no repo setup. The version is the
    # source tag without its prefix (Percona-Server-8.4.13-13 -> 8.4.13-13); the
    # repository keeps every 8.4 release. --nodeps: the RPM requires the shared
    # client library (percona-server-shared), which the static archive does not need.
    PS_VER="${PS_TAG#Percona-Server-}"
    PS_RPM="percona-server-devel-${PS_VER}.${PERCONA_RPM_RELEASE}.el9.${ARCH}.rpm"
    PS_RPM_URL="https://repo.percona.com/ps-84-lts/yum/release/9/RPMS/${ARCH}/${PS_RPM}"
    echo "==> Installing ${PS_RPM}"
    rpm -ivh --nodeps "$PS_RPM_URL"

    dnf install -y --nodocs \
      gcc gcc-c++ cmake make git bison pkg-config rpcgen \
      libtirpc-devel openldap-devel cyrus-sasl-devel \
      libcurl-devel protobuf-devel protobuf-compiler \
      zlib-devel openssl-devel ncurses-devel \
      gcc-toolset-14-gcc gcc-toolset-14-gcc-c++ \
      gcc-toolset-14-binutils \
      gcc-toolset-14-annobin-annocheck gcc-toolset-14-annobin-plugin-gcc \
      >/dev/null 2>&1

    echo "==> Cloning Percona Server source ($PS_TAG)..."
    PS_WORKSPACE="/workspace/percona-server-${PS_TAG}"
    # The tree is owned by the host user, not root: without this, git refuses it
    # ("dubious ownership"), the tag check below fails, and every run re-clones.
    # "*" also covers the submodule directories.
    # "-C /": in a git worktree checkout, /workspace/.git is a file that points to a
    # host path this container does not have, and git started in /workspace (the
    # working directory here) stops on it, even for "config --global" (#398).
    git -C / config --global --add safe.directory "*"
    NEED_CLONE=true
    if [ -d "$PS_WORKSPACE/.git" ]; then
      CURRENT_TAG="$(git -C "$PS_WORKSPACE" describe --tags --exact-match 2>/dev/null \
        || git -C "$PS_WORKSPACE" rev-parse --abbrev-ref HEAD 2>/dev/null || true)"
      if [ "$CURRENT_TAG" = "$PS_TAG" ] && \
         [ -f "$PS_WORKSPACE/include/mysql/components/component_implementation.h" ] && \
         [ -f "$PS_WORKSPACE/.submodules-ok" ]; then
        NEED_CLONE=false
      fi
    fi
    if [ "$NEED_CLONE" = true ]; then
      rm -rf "$PS_WORKSPACE"
      git clone --depth 1 --branch "$PS_TAG" \
        https://github.com/percona/percona-server.git "$PS_WORKSPACE"
      # Every submodule the tag lists in .gitmodules, except RocksDB.
      SUBMODULES="$(git -C "$PS_WORKSPACE" config -f .gitmodules \
        --get-regexp "^submodule\..*\.path$" | cut -d" " -f2- | grep -v "^storage/rocksdb/" || true)"
      for SM in $SUBMODULES; do
        echo "==> Submodule: $SM"
        git -C "$PS_WORKSPACE" submodule update --init --depth 1 -- "$SM"
      done
      touch "$PS_WORKSPACE/.submodules-ok"
    fi
    MYSQL_SRC="$PS_WORKSPACE"
    # Per-architecture build dir, as in build-component-8.4-docker.sh.
    MYSQL_BLD="${MYSQL_SRC}/bld-${ARCH}"

    echo "==> Configuring Percona Server (generate headers)..."
    mkdir -p "$MYSQL_BLD"
    # .configure-ok is written only after cmake succeeds: CMakeCache.txt appears early,
    # so a failed configure would otherwise be skipped on the next run.
    if [ ! -f "$MYSQL_BLD/.configure-ok" ]; then
      cd "$MYSQL_BLD"
      cmake .. \
        -DCMAKE_C_COMPILER=/opt/rh/gcc-toolset-14/root/usr/bin/gcc \
        -DCMAKE_CXX_COMPILER=/opt/rh/gcc-toolset-14/root/usr/bin/g++ \
        -DDOWNLOAD_BOOST=1 \
        -DWITH_BOOST=/tmp/boost_ps84 \
        -DWITH_UNIT_TESTS=OFF \
        -DWITH_ROUTER=OFF \
        -DWITH_RAPID=OFF \
        -DWITH_NDB=OFF \
        -DWITH_NDBCLUSTER=OFF \
        -DWITH_GROUP_REPLICATION=OFF \
        -DWITH_EXAMPLE_STORAGE_ENGINE=OFF \
        -DWITH_ROCKSDB=OFF \
        -DWITH_AUTHENTICATION_LDAP=OFF \
        -DWITH_AUTHENTICATION_KERBEROS=OFF \
        -DCMAKE_BUILD_TYPE=Release
      touch "$MYSQL_BLD/.configure-ok"
    else
      echo "==> Reusing existing Percona Server bld/ (configured earlier)"
    fi

    echo "==> Building MyVector component..."
    cd /workspace
    # Not the build-comp-${ARCH} of the MySQL scripts: a Percona build must not
    # wipe (or reuse) a MySQL build in the same checkout. Keep the "build" prefix
    # so .dockerignore (build*/) excludes it.
    COMPONENT_BUILD="build-comp-percona-${ARCH}"
    rm -rf "$COMPONENT_BUILD"
    mkdir -p "$COMPONENT_BUILD"

    # Static archive only: the point of this build is a .so with no client
    # library dependency (libz, libm, libc and the loader only; checked below).
    MYSQLCLIENT_LIB=$(find /usr/lib64 /usr/lib -name "libmysqlclient.a" 2>/dev/null | head -1)
    if [ -z "$MYSQLCLIENT_LIB" ]; then
      echo "ERROR: libmysqlclient.a not found after installing ${PS_RPM}" >&2
      find /usr/lib64 /usr/lib \( -name "libmysql*" -o -name "libperconaserver*" \) 2>/dev/null >&2 || true
      exit 1
    fi
    MYSQL_LIBDIR=$(dirname "$MYSQLCLIENT_LIB")
    echo "==> libmysqlclient at: $MYSQLCLIENT_LIB"

    cmake -B "$COMPONENT_BUILD" -S . \
      -DCMAKE_C_COMPILER=/opt/rh/gcc-toolset-14/root/usr/bin/gcc \
      -DCMAKE_CXX_COMPILER=/opt/rh/gcc-toolset-14/root/usr/bin/g++ \
      -DCMAKE_BUILD_TYPE=Release \
      -DMYSQL_SOURCE_DIR="$MYSQL_SRC" \
      -DMYSQL_BUILD_DIR="$MYSQL_BLD" \
      -DMYSQL_DIR="$MYSQL_LIBDIR" \
      -DMYSQLCLIENT_LIBRARY="$MYSQLCLIENT_LIB"
    make -C "$COMPONENT_BUILD" -j$(nproc) VERBOSE=1

    echo "==> Runtime dependencies of the component:"
    NEEDED="$(objdump -p "$COMPONENT_BUILD/libmyvector_component.so" | awk "/NEEDED/ {print \$2}")"
    echo "$NEEDED"
    if echo "$NEEDED" | grep -qE "mysqlclient|perconaserverclient"; then
      echo "ERROR: the component depends on a shared client library" >&2
      exit 1
    fi

    echo "==> Packaging artifact..."
    mkdir -p "/workspace/$OUTPUT_DIR"
    cp "$COMPONENT_BUILD/libmyvector_component.so" "/workspace/$OUTPUT_DIR/"
    cp src/component_src/myvector.json "/workspace/$OUTPUT_DIR/"
    echo "==> Built: /workspace/$OUTPUT_DIR/libmyvector_component.so"
  '
