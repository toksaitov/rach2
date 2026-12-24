#!/bin/sh
#
# mkpeer.sh: build volpeer, the machine's half of volmove, for Rach2.
#
# Usage: mkpeer.sh OUT
#
# OUT is a static x86-64 program against the tree's musl, which `make
# ARCH=x86_64 rach2-recovery-image` has built. volmove sends it to the machine.

set -eu

[ $# -eq 1 ] || { echo "usage: mkpeer.sh OUT" >&2; exit 2; }
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
RACH2_ARCH=x86_64
export RACH2_ARCH
sh "$repo/vendor/musl/muslgcc" -std=c99 -O2 -Wall -Wextra -I "$repo/utils" -o "$1" \
    "$here/volpeer.c" "$repo/utils/sha256.c"
echo "mkpeer: $1: $(wc -c < "$1") bytes"
