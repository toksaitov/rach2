#!/bin/sh
#
# build_runc.sh: stage the runc project's own static release of `runc`,
# unmodified, for the architecture.
#
# The program is downloaded into vendor/gnu/downloads/, where the clone keeps
# every large pinned download, and checked against the digest below each time.
# The release carries no license file, so LICENSE and NOTICE are beside this
# script, from the source of the same version.
#
# The program and the notices go under build/vendor/runc/ or
# build/x86_64/vendor/runc/.
#
# Usage: RACH2_ARCH=i686|x86_64 ./build_runc.sh
#

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../.." && pwd)"
. "$REPO/mk/arch.sh"

VERSION="1.6.0"
# The digests of runc.sha256sum, which the project signs and publishes beside
# the programs.
case "$RACH2_ARCH" in
    i686)
        GOARCH=386
        DIGEST="fc5c34d45cfd2a4c99a32df97fa92372daa8e1f27d92b00f8d701f782fe1ed08"
        ;;
    x86_64)
        GOARCH=amd64
        DIGEST="84da88622bbfa6dcccf52262ef52e81847ff5831190be71fdc7db1358bd199a4"
        ;;
esac
NAME="runc-$VERSION.$GOARCH"
DOWNLOADS="$REPO/vendor/gnu/downloads"
PROGRAM="$DOWNLOADS/$NAME"
STAGE="$ARCH_BUILD/vendor/runc"
SHA256="$REPO/build/tools/verify/sha256"
WORK=

trap '[ -z "$WORK" ] || rm -rf "$WORK"; rm -f "$PROGRAM.part.$$"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

if [ ! -f "$PROGRAM" ]; then
    echo "runc: download: $NAME"
    mkdir -p "$DOWNLOADS"
    # GitHub's release downloads stall now and then; a stalled one is retried.
    curl -sSfL --retry 5 --speed-limit 10000 --speed-time 20 -o "$PROGRAM.part.$$" \
        "https://github.com/opencontainers/runc/releases/download/v$VERSION/runc.$GOARCH"
    mv "$PROGRAM.part.$$" "$PROGRAM"
fi
# A digest program that fails proves nothing about the program, which is kept.
if ! got=$("$SHA256" "$PROGRAM"); then
    echo "runc: unchecked: $NAME: the digest program failed" >&2
    exit 1
fi
got=${got%% *}
if [ "$got" != "$DIGEST" ]; then
    rm -f "$PROGRAM"
    echo "runc: refused: $NAME has SHA-256 $got, pinned $DIGEST" >&2
    exit 1
fi

mkdir -p "$ARCH_BUILD/vendor"
WORK=$(mktemp -d "$ARCH_BUILD/vendor/runc.XXXXXX")
cp "$PROGRAM" "$WORK/runc"
cp "$SCRIPT_DIR/LICENSE" "$SCRIPT_DIR/NOTICE" "$WORK/"
chmod 0755 "$WORK" "$WORK/runc"
chmod 0644 "$WORK/LICENSE" "$WORK/NOTICE"
rm -rf "$STAGE"
mv "$WORK" "$STAGE"
WORK=
echo "runc: staged: $VERSION for $RACH2_ARCH in $STAGE"
