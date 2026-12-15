#!/bin/sh
#
# build_tailnet.sh: build tailnet/, the control server, relay and peers of
# the Tailscale cases, for the host, as build/tests/system/tailscale/tailnet.
#
# It is the one Go program of the tree, since it is made of Tailscale's own
# packages, so the script brings the Go toolchain that Tailscale's go.mod
# names: the archive from go.dev, checked against the digest below, under
# build/cache/go/. go.sum pins every module, which Go fetches from its proxy
# into the same place; a second build fetches nothing. Nothing is written
# outside build/.
#
# Usage: sh tests/system/tailscale/userspace/build_tailnet.sh
#

set -eu

DIR="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$DIR/../../../.." && pwd)"
CACHE="$REPO/build/cache/go"
OUT="$REPO/build/tests/system/tailscale/tailnet"
SHA256="$REPO/build/tools/verify/sha256"

VERSION="1.27.4"
# The digests go.dev/dl lists.
case "$(uname -s)_$(uname -m)" in
    Darwin_arm64)
        HOST=darwin-arm64
        DIGEST="91a44a2b8a716600ad94a4f143e156116620db8828086a6e3602291be9bd0bb4"
        ;;
    Linux_x86_64)
        HOST=linux-amd64
        DIGEST="7226736c2339719cda28fbf3a54d71aa63bcefe376e98cef00034268dab24840"
        ;;
    *)
        echo "tailnet: no Go toolchain is pinned for $(uname -s) $(uname -m)" >&2
        exit 1
        ;;
esac

WORK=
trap '[ -z "$WORK" ] || rm -rf "$WORK"' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if [ ! -x "$CACHE/$VERSION/bin/go" ]; then
    make -s -C "$REPO" build/tools/verify/sha256
    mkdir -p "$CACHE"
    WORK=$(mktemp -d "$CACHE/new.XXXXXX")
    curl -sSfL --retry 3 -o "$WORK/go.tar.gz" "https://go.dev/dl/go$VERSION.$HOST.tar.gz"
    got=$("$SHA256" "$WORK/go.tar.gz" | awk '{ print $1 }')
    if [ "$got" != "$DIGEST" ]; then
        echo "tailnet: refused: go$VERSION.$HOST.tar.gz has SHA-256 $got, pinned $DIGEST" >&2
        exit 1
    fi
    tar -xzf "$WORK/go.tar.gz" -C "$WORK"
    mv "$WORK/go" "$CACHE/$VERSION"
fi

mkdir -p "$(dirname "$OUT")"
cd "$DIR/tailnet"
env GOROOT="$CACHE/$VERSION" GOPATH="$CACHE/path" GOCACHE="$CACHE/build" GOENV=off GOTOOLCHAIN=local \
    GOTELEMETRY=off GOFLAGS="-modcacherw -mod=readonly" CGO_ENABLED=0 \
    "$CACHE/$VERSION/bin/go" build -trimpath -o "$OUT.new" .
mv "$OUT.new" "$OUT"
echo "tailnet: built: $OUT"
