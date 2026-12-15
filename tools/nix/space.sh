#!/usr/bin/env sh
#
# space.sh: refuse an installation of Nix packages that would not leave its
# volume a reserve, before anything is downloaded.
#
# It follows the references of PATHs through the caches' records to the store
# paths that are not installed yet, and adds up what they take unpacked, from
# the listing the cache has of each archive: every file in whole blocks, the
# blocks that map a large file, directories, inodes, and the paths' rows in
# Nix's database. Nix unpacks an archive as it arrives and keeps no packed
# copy, so the only other temporary space is that of a path which Nix begins
# again, for which the largest one is counted twice. Nothing is taken off for
# the system or the generation the new one replaces, since both stay until
# they are collected.
#
# With a COMMAND, it holds a lock while the command runs, so that two
# installations cannot both count the same free space.
#
# Usage: space.sh [-u URL]... [-r MIB] [-R ROOT] [-n NETRC] [-o DIR]...
#                 PATH... [-- COMMAND [ARG...]]
#   -u URL     a cache, asked in the order given; without one,
#              https://cache.nixos.org, which has no listing of some paths
#   -r MIB     the reserve; without it, 5% of the volume and at least 1 GiB
#   -R ROOT    install to the store under ROOT, not to the system's
#   -n NETRC   the file with the password of a private cache
#   -o DIR     another volume that must have the space too, such as the
#              Windows drive that holds the disk of WSL
#
# Exit status: 1 when the space does not suffice, 2 for a fault, and
# otherwise that of COMMAND.
#
set -u

fail() {
    echo "space: $*" >&2
    exit 2
}

usage() {
    sed -n 's/^# \{0,1\}//; /^Usage:/,/^Exit status/p' "$0" >&2
    exit 2
}

urls='' reserve='' root='' netrc='' outer=''
while getopts u:r:R:n:o: opt; do
    case $opt in
        u) urls="$urls ${OPTARG%/}" ;;
        r) reserve=$OPTARG ;;
        R) root=${OPTARG%/} ;;
        n) netrc=$OPTARG ;;
        o) outer="$outer $OPTARG" ;;
        *) usage ;;
    esac
done
shift $((OPTIND - 1))
: "${urls:=https://cache.nixos.org}"
case $reserve in *[!0-9]*) usage ;; esac

work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-nixspace.XXXXXX") || exit 2
mkdir "$work/info" "$work/list" || exit 2

# The store paths, up to `--`.
while [ $# -gt 0 ]; do
    [ "$1" != -- ] || break
    case $1 in
        /nix/store/*/*) fail "$1: not a store path" ;;
        /nix/store/*) echo "${1#/nix/store/}" ;;
        *) fail "$1: not a store path" ;;
    esac >> "$work/next"
    shift
done
[ -s "$work/next" ] || usage
[ $# -eq 0 ] || shift

if [ $# -gt 0 ]; then
    lock=${RACH2_NIX_LOCK:-/tmp/rach2-nix-space.lock}
    (set -C; umask 022; : > "$lock") 2> /dev/null
    exec 9< "$lock" || fail "cannot open $lock"
    flock 9 || fail "cannot lock $lock"
fi

# absent: pass on the names of the input that the store does not hold whole.
# Nix tells a path that an interrupted installation left from a valid one.
absent() {
    if command -v nix-store > /dev/null 2>&1; then
        sed 's|^|/nix/store/|' |
            xargs nix-store ${root:+--store "$root"} --check-validity --print-invalid |
            sed 's|^/nix/store/||'
    else
        while read -r name; do
            [ -e "$root/nix/store/$name" ] || echo "$name"
        done
    fi
}

# get SUFFIX DIR < NAMES: fetch the file HASH.SUFFIX of each name to DIR from
# the first cache that has it.
get() {
    cut -c1-32 > "$work/want"
    for url in $urls; do
        while read -r hash; do
            [ -s "$2/$hash" ] || printf 'url = "%s/%s.%s"\noutput = "%s/%s"\n' \
                "$url" "$hash" "$1" "$2" "$hash"
        done < "$work/want" > "$work/curl"
        [ -s "$work/curl" ] || break
        # A cache without the file answers 404, which is no fault here; the
        # caller looks at what came.
        curl -s -f --compressed --parallel --parallel-max 32 --connect-timeout 10 \
            --retry 4 ${netrc:+--netrc-file "$netrc"} --config "$work/curl" 2> /dev/null
    done
}

: > "$work/all"
while [ -s "$work/next" ]; do
    sort -u "$work/next" | absent > "$work/new" || fail 'cannot ask Nix what is installed'
    grep -v -x -F -f "$work/all" "$work/new" > "$work/next"
    [ -s "$work/next" ] || break
    cat "$work/next" >> "$work/all"
    get narinfo "$work/info" < "$work/next"
    while read -r name; do
        info=$work/info/$(echo "$name" | cut -c1-32)
        grep -q -x -F "StorePath: /nix/store/$name" "$info" 2> /dev/null ||
            fail "no cache has $name"
        sed -n 's/^References: *//p' "$info" | tr ' ' '\n' | sed '/^$/d'
    done < "$work/next" > "$work/refs" || exit 2
    mv "$work/refs" "$work/next"
done

get ls "$work/list" < "$work/all"

# A line for each path: its blocks' KiB, its inodes, and the KiB to download.
# Without a listing, a path's archive is taken to hold files of 8 KiB that
# each waste half a block.
while read -r name; do
    hash=$(echo "$name" | cut -c1-32)
    packed=$(sed -n 's/^FileSize: //p' "$work/info/$hash")
    size=$(sed -n 's/^NarSize: //p' "$work/info/$hash")
    if [ -s "$work/list/$hash" ]; then
        tr '{' ',' < "$work/list/$hash" | tr ',' '\n' | sed -n '/^"size":[0-9]/p; /^"type":/p' |
            awk -v packed="${packed:-0}" '
                /^"type":"(directory|regular|symlink)"/ { files++ }
                /^"type":"directory"/ { blocks++ }
                /^"size":/ {
                    sub(/^"size":/, ""); n = int(($0 + 4095) / 4096)
                    blocks += n + (n > 12 ? int((n + 1023) / 1024) : 0)
                }
                END { printf "%.0f %.0f %.0f\n", blocks * 4, files, packed / 1024 }'
    else
        echo "space: no listing of $name; its files are estimated" >&2
        awk -v size="$size" -v packed="${packed:-0}" 'BEGIN {
            files = int(size / 8192) + 1
            printf "%.0f %.0f %.0f\n", size / 1024 + files * 2, files, packed / 1024 }'
    fi
done < "$work/all" > "$work/sizes"

# 16 KiB for each path's rows in the database and its log.
awk '{ kib += $1 + 16; files += $2; packed += $3; if ($1 > most) most = $1 }
     END { printf "%.0f %.0f %.0f %d\n", kib + most, files, packed, NR }' \
    "$work/sizes" > "$work/total"
read -r need files packed count < "$work/total"

# holds DIR INODES: say what the volume of DIR has, and fail when it has not
# the space, or the inodes when INODES is not empty.
holds() {
    df -Pk "$1" > "$work/df" || fail "cannot read the volume of $1"
    df -Pi "$1" > "$work/dfi" 2> /dev/null || : > "$work/dfi"
    awk -v need="$need" -v files="$files" -v reserve="$reserve" -v inodes="$2" '
        FNR == 1 { counts = $2 == "Inodes"; next }
        FILENAME ~ /df$/ { size = $2; free = $4; mount = $6; next }
        counts && $2 > 0 { has = $2; spare = $4 }
        END {
            keep = reserve == "" ? size / 20 : reserve * 1024
            if (reserve == "" && keep < 1048576) keep = 1048576
            printf "space: %s: needs %.0f MiB and a reserve of %.0f, %.0f MiB free", \
                mount, need / 1024, keep / 1024, free / 1024
            if (inodes != "" && has > 0) printf "; %.0f files, %.0f free", files, spare
            bad = free - need < keep || (inodes != "" && has > 0 && spare < files)
            print bad ? ": refused" : ""
            exit bad
        }' "$work/df" "$work/dfi" >&2
}

store=$root/nix/store
while [ ! -d "$store" ]; do
    store=$(dirname "$store")
done
echo "space: $count paths to install, $((packed / 1024)) MiB to download" >&2
status=0
holds "$store" inodes || status=1
for dir in $outer; do
    holds "$dir" '' || status=1
done
[ "$status" -eq 0 ] || exit 1
[ $# -gt 0 ] || exit 0
rm -rf "$work"
work=
"$@"
