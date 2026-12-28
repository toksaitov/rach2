#!/bin/sh
#
# build_tailscale.sh: stage Tailscale's own static build of `tailscaled` and
# `tailscale`, unmodified, for the architecture, from the vendor's archive.
#
# The archive is downloaded into vendor/gnu/downloads/, where the clone keeps
# every large pinned download, and checked against the digest below each time.
# It carries no license file, so LICENSE, PATENTS and third-party.txt, the
# list of the Go modules in the programs, are beside this script, from the
# source of the same version.
#
# The programs and the notices go under build/vendor/tailscale/ or
# build/x86_64/vendor/tailscale/, the programs a second time as
# tailscale.tar.xz for a RAM image: uncompressed they take 68 to 76 MiB, and
# the kernel maps at most 64 MiB of boot modules. The CRC-32 check and a
# dictionary of at most 64 MiB are what BusyBox's decompressor takes.
#
# Usage: RACH2_ARCH=i686|x86_64 ./build_tailscale.sh
#

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$SCRIPT_DIR/../.." && pwd)"
. "$REPO/mk/arch.sh"

VERSION="1.106.6"
# The day the vendor built the archives, which a start takes as the least the
# clock may read.
RELEASED="2026-12-15"
# The digests pkgs.tailscale.com publishes beside the archives.
case "$RACH2_ARCH" in
    i686)
        GOARCH=386
        DIGEST="5d720941e1c418a5514bb1a135171de4abb7816c56ef4b36daa6cc74853e3b54"
        ;;
    x86_64)
        GOARCH=amd64
        DIGEST="c5913f5e0ffe507759df6bdc318c6668b808dd798dd48ccdb085403c3b702eb7"
        ;;
esac
NAME="tailscale_${VERSION}_$GOARCH"
DOWNLOADS="$REPO/vendor/gnu/downloads"
ARCHIVE="$DOWNLOADS/$NAME.tgz"
STAGE="$ARCH_BUILD/vendor/tailscale"
SHA256="$REPO/build/tools/verify/sha256"
WORK=

trap '[ -z "$WORK" ] || rm -rf "$WORK"; rm -f "$ARCHIVE.part.$$"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

if [ ! -f "$ARCHIVE" ]; then
    echo "tailscale: download: $NAME.tgz"
    mkdir -p "$DOWNLOADS"
    curl -sSfL --retry 3 -o "$ARCHIVE.part.$$" "https://pkgs.tailscale.com/stable/$NAME.tgz"
    mv "$ARCHIVE.part.$$" "$ARCHIVE"
fi
# A digest program that fails proves nothing about the archive, which is kept.
if ! got=$("$SHA256" "$ARCHIVE"); then
    echo "tailscale: unchecked: $NAME.tgz: the digest program failed" >&2
    exit 1
fi
got=${got%% *}
if [ "$got" != "$DIGEST" ]; then
    rm -f "$ARCHIVE"
    echo "tailscale: refused: $NAME.tgz has SHA-256 $got, pinned $DIGEST" >&2
    exit 1
fi

mkdir -p "$ARCH_BUILD/vendor"
WORK=$(mktemp -d "$ARCH_BUILD/vendor/tailscale.XXXXXX")
tar -xzf "$ARCHIVE" -C "$WORK"
for program in tailscaled tailscale; do
    mv "$WORK/$NAME/$program" "$WORK/$program"
    chmod 0755 "$WORK/$program"
done
rm -rf "${WORK:?}/$NAME"
COPYFILE_DISABLE=1 tar --format=ustar -C "$WORK" -cf "$WORK/tailscale.tar" tailscaled tailscale
xz -9e -T1 --check=crc32 "$WORK/tailscale.tar"
cp "$SCRIPT_DIR/LICENSE" "$SCRIPT_DIR/PATENTS" "$SCRIPT_DIR/third-party.txt" "$WORK/"
cp "$(sh "$REPO/vendor/gnu/fetch.sh" --path cacert)" "$WORK/ca-certificates.crt"
echo "$RELEASED" > "$WORK/released"
chmod 0755 "$WORK"
chmod 0644 "$WORK"/*.xz "$WORK/LICENSE" "$WORK/PATENTS" "$WORK/third-party.txt" \
    "$WORK/ca-certificates.crt" "$WORK/released"
rm -rf "$STAGE"
mv "$WORK" "$STAGE"
WORK=
echo "tailscale: staged: $VERSION for $RACH2_ARCH in $STAGE"
