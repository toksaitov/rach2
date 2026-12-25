#!/bin/sh
#
# closure.sh: write down what a release installs of a generation.
#
# Usage: closure.sh GENERATION IMAGE OUT [CHECKS]
#
# GENERATION is the store path of a generation's top level and IMAGE the root
# image that starts it (mkroot.sh). CHECKS is the store path of the programs
# that a release's checks bring beside the system, which selects none of them
# (tests/system/installed-desktop/release.nix). OUT is the beginning of the
# names of the files, such as build/x86_64/images/nixos:
#
#   OUT.system        GENERATION
#   OUT.checks        CHECKS; there is no such file without it
#   OUT.closure       a line `KIB INODES PATH` for each store path that
#                     GENERATION or CHECKS needs
#   OUT.registration  what Nix's database has of these, as `nix-store --load-db`
#                     reads it
#   OUT.image         `KIB`, what IMAGE takes once all of it is written
#   OUT-root.ext2.gz  IMAGE, compressed
#
# The sizes are those of an ext2 volume with blocks of 4 KiB, its blocks of
# block numbers among them, whatever file system the store is on here; a file
# with several names counts for each. A volume of ext4 takes less for a large
# file, whose extents need few blocks. Needs Nix and GNU find.

set -eu

[ $# -eq 3 ] || [ $# -eq 4 ] || {
    echo "usage: closure.sh GENERATION IMAGE OUT [CHECKS]" >&2
    exit 2
}
generation=$1 image=$2 out=$3 checks=${4:-}

# The awk functions of the ext2 volume, the same as tools/nix/space.sh's:
# mapping(N), the blocks that map a file of N blocks, which its inode names 12
# of, then through a single, a double and a triple indirect block; blocks(BYTES),
# all that a file of BYTES takes; and directory(BYTES, MOST), no fewer blocks
# than a directory takes whose entries have BYTES bytes in all and at most MOST
# each, since no entry crosses a block.
blocks='
function mapping(n) {
    n -= 12
    if (n <= 0) return 0
    n -= 1024
    if (n <= 0) return 1
    if (n <= 1048576) return 2 + int((n + 1023) / 1024)
    n -= 1048576
    return 1027 + int((n + 1048575) / 1048576) + int((n + 1023) / 1024)
}
function blocks(bytes,    n) {
    n = int((bytes + 4095) / 4096)
    return n + mapping(n)
}
function directory(bytes, most,    n) {
    n = bytes <= 4084 ? 1 : int(bytes / (2036 - 1.5 * most)) + 2
    return n + mapping(n)
}'

echo "$generation" > "$out.system"
rm -f "$out.checks"
[ -z "$checks" ] || echo "$checks" > "$out.checks"
# shellcheck disable=SC2086 # no CHECKS is no word
paths=$(nix-store -qR "$generation" $checks)
# shellcheck disable=SC2086 # the paths are words
nix-store --dump-db $paths > "$out.registration"
# find prints the type and the size of each file, the store path it started
# from and the file's own path, and the line `end` once it has walked all of
# them without fault; a walk that stops short, or a line of another form, such
# as a name with a newline makes, fails here. An entry of a directory takes 8
# bytes and its name, to a multiple of 4, and `.` and `..` take 12 each. An
# inode holds a link of up to 59 bytes itself.
# shellcheck disable=SC2086
{ LC_ALL=C find $paths -printf '%y %s %H %p\n' && echo end; } | LC_ALL=C awk "$blocks"'
    $0 == "end" { ended = 1; next }
    ended || NF < 4 || $1 !~ /^[a-z]$/ || $2 !~ /^[0-9]+$/ { bad = 1; exit }
    {
        root = $3
        path = substr($0, length($1) + length($2) + length(root) + 4)
        if (substr(path, 1, length(root)) != root) { bad = 1; exit }
        inodes[root]++
        if ($1 == "d") {
            top[path] = root
            names[path] += 24
            if (longest[path] < 12) longest[path] = 12
        } else if ($1 != "l" || $2 >= 60) {
            kib[root] += 4 * blocks($2)
        }
        if (path != root) {
            slash = match(path, /\/[^\/]*$/)
            n = int((length(path) - slash + 11) / 4) * 4
            names[substr(path, 1, slash - 1)] += n
            if (n > longest[substr(path, 1, slash - 1)]) longest[substr(path, 1, slash - 1)] = n
        }
    }
    END {
        if (bad || !ended) {
            print "closure: the walk of the store paths did not end whole" > "/dev/stderr"
            exit 1
        }
        for (d in top) kib[top[d]] += 4 * directory(names[d], longest[d])
        for (p in inodes) print kib[p] + 0, inodes[p], p
    }' > "$out.walk"
sort -k 3 "$out.walk" > "$out.closure"
rm -f "$out.walk"
[ "$(wc -l < "$out.closure")" -eq "$(printf '%s\n' "$paths" | wc -l)" ] || {
    echo "closure: $out.closure does not have every path" >&2
    exit 1
}
awk -v bytes="$(wc -c < "$image")" "$blocks"'
    BEGIN { print 4 * blocks(bytes) }' > "$out.image"
gzip -1 -c "$image" > "$out-root.ext2.gz"
awk '{ k += $1; i += $2 }
    END { printf "closure: %d paths, %d MiB, %d inodes\n", NR, k / 1024, i }' "$out.closure"
