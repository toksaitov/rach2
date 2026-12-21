#!/bin/sh
# Build libfuse 2's and libfuse 3's hello examples in the account's session,
# with pkg-config and without it, and mount, read and unmount each.
# Usage: sh prove.sh DIR [PLACE], where DIR holds hello2.c and hello3.c from
# examples.nix; the scratch directory and its mount points are made in PLACE,
# the home by default, and removed at the end.
set -eu
work=
trap 'cleanup' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# Unmount whatever is still mounted under the scratch directory, then remove it.
cleanup()
{
    [ -n "$work" ] || return 0
    for m in "$work"/mnt-*; do
        [ -d "$m" ] || continue
        if grep -q " $m " /proc/self/mounts; then
            fusermount3 -u -z "$m" 2>/dev/null || true
        fi
    done
    rm -rf "$work"
}

# Fail with MESSAGE.
fail()
{
    echo "fuse-proof: $*" >&2
    exit 1
}

# Mount the file system that PROGRAM serves on a directory of its own, read
# its file NAME, and unmount it with UNMOUNT.
mount_read()
{
    program=$1 name=$2 unmount=$3
    mnt=$work/mnt-$program
    mkdir "$mnt"
    "./$program" "$mnt" || fail "$program: mount failed"
    grep -q " $mnt fuse" /proc/self/mounts || fail "$program: no mount at $mnt"
    got=$(cat "$mnt/$name") || fail "$program: $name does not read"
    [ "$got" = "Hello World!" ] || fail "$program: $name reads '$got'"
    $unmount -u "$mnt" || fail "$program: $unmount -u failed"
    if grep -q " $mnt " /proc/self/mounts; then
        fail "$program: $mnt is still mounted"
    fi
    echo "fuse-proof: $program: mounted, read $name and unmounted with $unmount"
}

case $# in
    1 | 2) ;;
    *) echo "fuse-proof: usage: prove.sh DIR [PLACE]" >&2; exit 2 ;;
esac
examples=$(cd "$1" && pwd)
work=$(mktemp -d "${2:-$HOME}/fuse-proof.XXXXXX")
cd "$work"
# /proc/self/mounts names a mount point by its path with no links in it.
work=$(pwd -P)

v2=$(pkg-config --modversion fuse) || fail "pkg-config finds no fuse"
v3=$(pkg-config --modversion fuse3) || fail "pkg-config finds no fuse3"
case $v2 in 2.9.*) ;; *) fail "fuse is $v2, not FUSE 2" ;; esac
case $v3 in 3.*) ;; *) fail "fuse3 is $v3, not FUSE 3" ;; esac
echo "fuse-proof: pkg-config: fuse $v2, fuse3 $v3"

cp "$examples/hello2.c" "$examples/hello3.c" .
# The same program at <fuse3/fuse.h>, as a source that uses no pkg-config has.
sed 's|^#include <fuse.h>$|#include <fuse3/fuse.h>|' hello3.c > hello3-plain.c
grep -q '^#include <fuse3/fuse.h>$' hello3-plain.c || fail "hello3.c includes no <fuse.h>"

# shellcheck disable=SC2046
gcc -Wall -o hello2-pc hello2.c $(pkg-config --cflags --libs fuse)
gcc -Wall -D_FILE_OFFSET_BITS=64 -o hello2-plain hello2.c -lfuse
# shellcheck disable=SC2046
gcc -Wall -o hello3-pc hello3.c $(pkg-config --cflags --libs fuse3)
gcc -Wall -o hello3-plain hello3-plain.c -lfuse3

mount_read hello2-pc hello fusermount
mount_read hello2-plain hello fusermount
mount_read hello3-pc hello fusermount3
mount_read hello3-plain hello fusermount3
echo "fuse-proof: FUSE 2 and FUSE 3 programs build, mount, read and unmount"
