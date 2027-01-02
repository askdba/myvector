#!/usr/bin/env bash
# Regression test for #398: the Docker build scripts (scripts/build-*-docker.sh)
# work when the checkout is a git worktree.
#
# In a worktree, .git is a file that points into the main checkout, a path the
# build container does not have. git started in /workspace (the mounted checkout)
# then stops with "fatal: not a git repository: <main checkout>/.git/worktrees/<name>",
# even for "git config --global".
#
# The test makes a real worktree of this repository, puts a small stand-in for the
# MySQL source tree in it (a git repository with the tag and the header the scripts
# look for) and runs every build script there, as it is, up to its first cmake call:
# everything the script does with git before it configures MySQL runs for real, in
# the container, on the mount the script itself asks for. Package installation and
# cmake are replaced by stubs, so a run takes seconds and builds nothing. A script
# passes when it gets to cmake without wanting to clone: it got past git, and it
# recognised the source tree that was there.
#
# Not covered: git calls made after that point (by cmake or make). A full build
# from a worktree is the test for those.
#
# Usage: ./scripts/test-build-scripts-worktree.sh [build-script ...]
#   (default: every scripts/build-*-docker.sh)
# Needs docker and git. Temporary files go to $TMPDIR (default /tmp), which docker
# must be able to mount.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

if [ "$#" -gt 0 ]; then
	BUILD_SCRIPTS=("$@")
else
	BUILD_SCRIPTS=("$REPO_ROOT"/scripts/build-*-docker.sh)
fi

REAL_DOCKER="$(command -v docker)"
WORK="$(mktemp -d "${TMPDIR:-/tmp}/myvector-worktree-test.XXXXXX")"
WT="$WORK/wt"
TEST_IMAGE="myvector-worktree-test:$$"
WORKTREE_ADDED=0

# The container runs as root, and a script stopped at cmake does not get to the
# chown at its end: hand back what it wrote, so that it can be removed.
restore_ownership() {
	if [ -d "$WT" ]; then
		"$REAL_DOCKER" run --rm -v "$WT:/workspace:rw" "$TEST_IMAGE" \
			chown -R "$(id -u):$(id -g)" /workspace >/dev/null 2>&1 || true
	fi
}

cleanup() {
	restore_ownership
	if [ "$WORKTREE_ADDED" = 1 ]; then
		git -C "$REPO_ROOT" worktree remove --force "$WT" >/dev/null 2>&1 ||
			echo "WARNING: could not remove the worktree $WT (git worktree prune removes its record)" >&2
	fi
	rm -rf "$WORK"
	"$REAL_DOCKER" rmi "$TEST_IMAGE" >/dev/null 2>&1 || true
}
trap cleanup EXIT

echo "==> Image with git (the scripts install it with dnf, which is stubbed here)"
"$REAL_DOCKER" build -q -t "$TEST_IMAGE" - >/dev/null <<'EOF'
FROM oraclelinux:9
RUN dnf install -y git && dnf clean all
EOF

echo "==> Worktree of this repository, with the build scripts as they are now"
if ! ADD_OUT="$(git -C "$REPO_ROOT" worktree add --detach "$WT" HEAD 2>&1)"; then
	echo "ERROR: git worktree add failed:" >&2
	echo "$ADD_OUT" >&2
	exit 1
fi
WORKTREE_ADDED=1
if [ ! -f "$WT/.git" ]; then
	echo "ERROR: $WT/.git is not a file: not a worktree checkout" >&2
	exit 1
fi
for SCRIPT in "${BUILD_SCRIPTS[@]}"; do
	cp "$SCRIPT" "$WT/scripts/"
done

# A stand-in for "docker": runs the container the script asks for (same mount,
# working directory and environment), on the image with git, with the stubs
# defined ahead of the script's own commands.
mkdir -p "$WORK/bin"
cat >"$WORK/bin/docker" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
ARGS=("$@")
N=${#ARGS[@]}
if [ "$N" -lt 5 ] || [ "${ARGS[0]}" != run ] ||
	[ "${ARGS[$((N - 3))]}" != bash ] || [ "${ARGS[$((N - 2))]}" != -c ]; then
	echo "test-build-scripts-worktree.sh: expected 'docker run ... <image> bash -c <commands>'," \
		"got: docker ${ARGS[*]:0:3} ... (update the test)" >&2
	exit 98
fi
BODY="${ARGS[$((N - 1))]}"
# shellcheck disable=SC2016  # these are commands for the container's shell
STUBS='
dnf() { :; }
rpm() { :; }
cmake() { echo "@@reached-cmake@@"; exit 0; }
git() {
  local a
  for a in "$@"; do
    if [ "$a" = clone ]; then echo "@@wanted-clone@@"; exit 97; fi
  done
  command git "$@"
}
'
exec "$REAL_DOCKER" "${ARGS[@]:0:$((N - 4))}" "$TEST_IMAGE" bash -c "$STUBS$BODY"
EOF
chmod +x "$WORK/bin/docker"

# The source tree a script reuses: a git repository at the tag, with the header
# the scripts check (and the marker the Percona script writes after its submodules).
seed_tree() {
	local dir="$1" tag="$2"
	rm -rf "$dir"
	git init -q "$dir"
	mkdir -p "$dir/include/mysql/components"
	: >"$dir/include/mysql/components/component_implementation.h"
	git -C "$dir" add -A
	git -C "$dir" -c user.name=test -c user.email=test@example.invalid \
		-c commit.gpgsign=false commit -q -m "stand-in source tree"
	git -C "$dir" -c tag.gpgSign=false tag "$tag"
	: >"$dir/.submodules-ok"
}

FAILED=0
for SCRIPT in "${BUILD_SCRIPTS[@]}"; do
	NAME="$(basename "$SCRIPT")"
	case "$NAME" in
	*percona*)
		TAG="Percona-Server-8.4.0-0"
		TREE="percona-server-$TAG"
		;;
	*)
		TAG="mysql-0.0.0"
		TREE="mysql-server-$TAG"
		;;
	esac
	seed_tree "$WT/$TREE" "$TAG"

	RC=0
	OUT="$(env -u DOCKER_PLATFORM PATH="$WORK/bin:$PATH" \
		REAL_DOCKER="$REAL_DOCKER" TEST_IMAGE="$TEST_IMAGE" \
		"$WT/scripts/$NAME" "$TAG" build/worktree-test 2>&1)" || RC=$?
	restore_ownership

	if [ "$RC" -eq 0 ] && printf '%s\n' "$OUT" | grep -q '^@@reached-cmake@@$'; then
		echo "PASS $NAME"
	else
		FAILED=1
		echo "FAIL $NAME (exit $RC)"
		case "$OUT" in
		*@@wanted-clone@@*) echo "     it did not recognise the source tree in the worktree and went on to clone" ;;
		esac
		printf '%s\n' "$OUT" | sed 's/^/     | /'
	fi
done

if [ "$FAILED" -ne 0 ]; then
	echo "FAILED: a build script does not work from a git worktree (#398)" >&2
	exit 1
fi
echo "OK: ${#BUILD_SCRIPTS[@]} build script(s) get past git and reuse the source tree in a worktree"
