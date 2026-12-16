#!/bin/sh
#
# closure.sh: write down what a release installs of a generation.
#
# Usage: closure.sh GENERATION IMAGE OUT
#
# GENERATION is the store path of a generation's top level and IMAGE the root
# image that starts it (mkroot.sh). OUT is the beginning of the names of the
# files, such as build/x86_64/images/nixos:
#
#   OUT.system        GENERATION
#   OUT.closure       a line `KIB INODES PATH` for each store path it needs
#   OUT.registration  what Nix's database has of these, as `nix-store --load-db`
#                     reads it
#   OUT.image         `KIB`, what IMAGE takes once all of it is written
#   OUT-root.ext2.gz  IMAGE, compressed
#
# The sizes are those of an ext2 volume with blocks of 4 KiB, its blocks of
# block numbers among them, whatever file system the store is on here; a file
# with several names counts for each. Needs Nix and GNU find.

set -eu

[ $# -eq 3 ] || {
    echo "usage: closure.sh GENERATION IMAGE OUT" >&2
    exit 2
}
generation=$1 image=$2 out=$3

# The awk function blocks(BYTES): the blocks that a file of BYTES takes, with
# its single and double indirect ones.
blocks='
function up(a, b) { return int((a + b - 1) / b) }
function blocks(bytes,    n) {
    n = up(bytes, 4096)
    if (n > 12 + 1024) return n + 2 + up(n - 12 - 1024, 1024)
    return n > 12 ? n + 1 : n
}'

echo "$generation" > "$out.system"
paths=$(nix-store -qR "$generation")
# shellcheck disable=SC2086 # the paths are words
nix-store --dump-db $paths > "$out.registration"
# find prints the path it started from, the type and the size of each file.
# shellcheck disable=SC2086
find $paths -printf '%H %y %s\n' | awk "$blocks"'
    { inodes[$1]++; kib[$1] += 4 * ($2 == "l" && $3 < 60 ? 0 : blocks($3)) }
    END { for (p in inodes) print kib[p], inodes[p], p }' | sort -k 3 > "$out.closure"
[ "$(wc -l < "$out.closure")" -eq "$(printf '%s\n' "$paths" | wc -l)" ] || {
    echo "closure: $out.closure does not have every path" >&2
    exit 1
}
awk -v bytes="$(wc -c < "$image")" "$blocks"'
    BEGIN { print 4 * blocks(bytes) }' > "$out.image"
gzip -1 -c "$image" > "$out-root.ext2.gz"
awk '{ k += $1; i += $2 }
    END { printf "closure: %d paths, %d MiB, %d inodes\n", NR, k / 1024, i }' "$out.closure"
