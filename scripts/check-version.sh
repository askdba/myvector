#!/usr/bin/env bash
# Check that MyVector's version strings agree with each other and with the
# release they belong to.
#
#   ./scripts/check-version.sh            # the files against each other
#   ./scripts/check-version.sh v1.27.0    # ... and against a release tag
#
# Compared:
#   - MYVECTOR_VERSION in include/myvector_version.h (the source of truth; the
#     component's metadata and the plugin descriptor are built from that header)
#   - MYVECTOR_VERSION_MAJOR / _MINOR in the same header
#   - "version" in src/component_src/myvector.json
#   - the newest release heading of CHANGELOG.md ("## [1.27.0] - ...")
#   - with a tag: the tag without its "v" and without a "-rcN" suffix
#
# Exit 0 = they agree. Exit 1 = they do not; every difference is printed.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
HEADER="$REPO_ROOT/include/myvector_version.h"
MANIFEST="$REPO_ROOT/src/component_src/myvector.json"
CHANGELOG="$REPO_ROOT/CHANGELOG.md"
TAG="${1:-}"

define() {  # define NAME -> the value of "#define NAME value", without quotes
    sed -n "s/^#define $1 \"\{0,1\}\([^\"]*\)\"\{0,1\}\$/\1/p" "$HEADER"
}

VERSION="$(define MYVECTOR_VERSION)"
MAJOR="$(define MYVECTOR_VERSION_MAJOR)"
MINOR="$(define MYVECTOR_VERSION_MINOR)"
JSON_VERSION="$(sed -n 's/^ *"version": *"\([^"]*\)".*$/\1/p' "$MANIFEST")"
# The first "## [x.y.z]" heading; "## [Unreleased]" does not start with a digit.
CHANGELOG_VERSION="$(sed -n 's/^## \[\([0-9][^]]*\)\].*$/\1/p' "$CHANGELOG" | head -n 1)"

FAILED=0
fail() { echo "check-version: $*" >&2; FAILED=1; }

if ! [[ "$VERSION" =~ ^[0-9]+\.[0-9]+\.[0-9]+(\.[0-9]+)?$ ]]; then
    fail "MYVECTOR_VERSION in include/myvector_version.h is '$VERSION', not a release version (x.y.z or x.y.z.w)"
fi
if [[ "$VERSION" != "$MAJOR.$MINOR."* ]]; then
    fail "MYVECTOR_VERSION_MAJOR.MYVECTOR_VERSION_MINOR is '$MAJOR.$MINOR', but MYVECTOR_VERSION is '$VERSION'"
fi
# The plugin descriptor has one byte for each.
if ! [[ "$MAJOR" =~ ^[0-9]+$ && "$MINOR" =~ ^[0-9]+$ ]] || (( MAJOR > 255 || MINOR > 255 )); then
    fail "MYVECTOR_VERSION_MAJOR ('$MAJOR') and MYVECTOR_VERSION_MINOR ('$MINOR') must be numbers up to 255"
fi
if [[ "$JSON_VERSION" != "$VERSION" ]]; then
    fail "src/component_src/myvector.json has version '$JSON_VERSION', include/myvector_version.h has '$VERSION'"
fi
if [[ "$CHANGELOG_VERSION" != "$VERSION" ]]; then
    fail "the newest release in CHANGELOG.md is '$CHANGELOG_VERSION', include/myvector_version.h has '$VERSION'"
fi
if [[ -n "$TAG" ]]; then
    TAG_VERSION="${TAG#v}"
    TAG_VERSION="${TAG_VERSION%%-*}"
    if [[ "$TAG_VERSION" != "$VERSION" ]]; then
        fail "the tag '$TAG' is release '$TAG_VERSION', include/myvector_version.h has '$VERSION'"
    fi
fi

if (( FAILED )); then
    echo "check-version: set MYVECTOR_VERSION (and _MAJOR/_MINOR) in include/myvector_version.h and \"version\" in src/component_src/myvector.json to the release named in CHANGELOG.md" >&2
    exit 1
fi
echo "check-version: $VERSION (header, myvector.json, CHANGELOG.md${TAG:+, tag $TAG})"
