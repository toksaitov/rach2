#!/usr/bin/env sh
#
# space.sh: refuse an installation of Nix packages that would not leave its
# volume a reserve, before anything is downloaded.
#
# It follows the references of PATHs through the caches' records to the store
# paths that are not installed yet, and adds up what they take unpacked, from
# the listing the cache has of each archive: every file in whole blocks, the
# blocks that map a large file, directories by the names in them, long symbolic
# links, inodes, and the paths' rows in Nix's database. Nix unpacks an archive
# as it arrives and keeps no packed copy, so the only other temporary space is
# that of a path which Nix begins again, for which the largest one is counted
# twice. Nothing is taken off for the system or the generation the new one
# replaces, since both stay until they are collected.
#
# NixOS's cache keeps many listings compressed, and zstd reads them. A path
# whose listing is missing, cannot be read to its end or has a part that is not
# understood counts for the most files and blocks that an archive of its size
# can hold.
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
# It fails when Nix does, since no answer would read as nothing to install.
absent() {
    if command -v nix-store > /dev/null 2>&1; then
        sed 's|^|/nix/store/|' > "$work/asked" || return 1
        xargs nix-store ${root:+--store "$root"} --check-validity --print-invalid \
            < "$work/asked" > "$work/invalid" || return 1
        sed 's|^/nix/store/||' "$work/invalid"
    else
        while read -r name; do
            [ -e "$root/nix/store/$name" ] || echo "$name"
        done
    fi
}

# get SUFFIX DIR [END] < NAMES: fetch the file HASH.SUFFIX of each name from the
# first cache that has it, to DIR/HASH, with END after that. A file that a
# cache does not have is no fault here; the caller looks at what came.
#
# curl ends at the first transfer that fails, since it would go on giving
# requests to a connection that is dead, and what is left is asked for again
# on a new one. Its own --retry is no help: with --parallel, curl 8.18 waits
# for ever after it. A cache is given up after four tries in a row that bring
# no answer, and is not asked again if it never gave one.
get() {
    cut -c1-32 > "$work/want"
    for url in $urls; do
        cp "$work/want" "$work/left"
        answered='' try=0
        while [ -s "$work/left" ] && [ "$try" -lt 4 ]; do
            [ "$try" -eq 0 ] || sleep "$try"
            while read -r hash; do
                printf 'url = "%s/%s.%s"\noutput = "%s/%s"\n' \
                    "$url" "$hash" "$1" "$2" "$hash${3-}"
            done < "$work/left" > "$work/curl"
            curl -s --compressed --parallel --parallel-max 32 --fail-early \
                --connect-timeout 10 --speed-limit 1 --speed-time 20 \
                -w '%{exitcode} %{http_code} %{url_effective}\n' \
                ${netrc:+--netrc-file "$netrc"} --config "$work/curl" \
                > "$work/answers" 2> /dev/null
            # 408, 429 and a fault of the server's ask the client to come again.
            awk -v came="$work/came" -v none="$work/none" '
                BEGIN { printf "" > came; printf "" > none }
                $1 == 0 && $2 != 408 && $2 != 429 && $2 < 500 {
                    sub(/.*\//, "", $3); sub(/[.].*/, "", $3)
                    print $3 > ($2 == 200 ? came : none)
                }' "$work/answers"
            try=$((try + 1))
            if [ -s "$work/came" ] || [ -s "$work/none" ]; then
                answered=1 try=0
            fi
            without "$work/came" "$work/want"
            without "$work/came" "$work/left"
            without "$work/none" "$work/left"
        done
        if [ -s "$work/left" ] && [ -z "$answered" ]; then
            echo "space: no answer from $url" >&2
            kept=''
            for other in $urls; do
                [ "$other" = "$url" ] || kept="$kept $other"
            done
            urls=$kept
        fi
    done
    # What a failed transfer or an answer of another kind left is no file.
    while read -r hash; do
        rm -f "$2/$hash${3-}"
    done < "$work/want"
}

# without NAMES FILE: take the lines of NAMES out of FILE.
without() {
    grep -v -x -F -f "$1" "$2" > "$work/rest"
    mv "$work/rest" "$2"
}

: > "$work/all"
while [ -s "$work/next" ]; do
    sort -u "$work/next" | absent > "$work/new" || fail 'cannot ask Nix what is installed'
    grep -v -x -F -f "$work/all" "$work/new" > "$work/next"
    [ $? -le 1 ] || fail "cannot write in $work"
    [ -s "$work/next" ] || break
    cat "$work/next" >> "$work/all" || fail "cannot write in $work"
    get narinfo "$work/info" < "$work/next"
    while read -r name; do
        info=$work/info/$(echo "$name" | cut -c1-32)
        grep -q -x -F "StorePath: /nix/store/$name" "$info" 2> /dev/null ||
            fail "no cache has $name"
        grep -q '^NarSize: [0-9][0-9]*$' "$info" || fail "the record of $name has no size"
        sed -n 's/^References: *//p' "$info" | tr ' ' '\n' | sed '/^$/d'
    done < "$work/next" > "$work/refs" || exit 2
    mv "$work/refs" "$work/next"
done

count=$(awk 'END { print NR }' "$work/all")
printf 'space: %d paths to install: counting space\n' "$count" >&2

# A listing that is compressed with Zstandard comes without a word of it in the
# cache's answer, so curl leaves it as it is. Each listing is saved as HASH.zst,
# and zstd writes HASH beside those that begin with its magic number.
get ls "$work/list" .zst < "$work/all"
magic=$(printf '(\265/\375')
(cd "$work/list" && LC_ALL=C find . -type f -name '*.zst' \
    -exec grep -l "^$magic" /dev/null {} +) > "$work/packed"
if [ -s "$work/packed" ]; then
    if command -v zstd > /dev/null 2>&1; then
        (cd "$work/list" && xargs zstd -d -q -k) < "$work/packed" 2> /dev/null
    else
        echo 'space: no zstd to read the compressed listings with' >&2
    fi
fi

# A line for each path: its KiB in blocks, its inodes, and the KiB to download.
# A path takes no less than its archive's size, whatever its listing says.
# A listing counts only when it is one whole JSON text, read string by string,
# so that a comma or a brace in a name or a link's target is no delimiter; what
# it lacks is not known otherwise, since a cut can fall after any object inside
# it. It must also say of each file what it is, in keys without an escape, as
# Nix writes them. Without such a listing the path counts for the most that its
# archive's size allows: an empty file takes 160 bytes of an archive, and a
# directory, the least that has a block, 168.
LC_ALL=C awk -v info="$work/info/" -v list="$work/list/" '
    BEGIN { BACK = sprintf("%c", 1); QUOTE = sprintf("%c", 2) }

    # listed FILE: add up the listing in FILE, and return whether it is whole.
    # A line has whole strings, since JSON has no newline inside one; the
    # escapes of a backslash and a quote become BACK and QUOTE first, so that
    # every quote left ends or begins a string.
    function listed(file,   line, piece, n, i, tok, k, j) {
        blocks = files = depth = done = 0
        want = "value"
        good = 1
        while (good && (getline line < file) > 0) {
            if (index(line, BACK) || index(line, QUOTE)) good = 0
            gsub(/\\\\/, BACK, line)
            gsub(/\\"/, QUOTE, line)
            n = split(line, piece, "\"")
            if (n % 2 == 0) good = 0
            for (i = 1; good && i <= n; i++) {
                if (i % 2 == 0) {
                    text(piece[i])
                    continue
                }
                gsub(/[][{}:,]/, " & ", piece[i])
                gsub(/\r/, " ", piece[i])
                k = split(piece[i], tok, " ")
                for (j = 1; good && j <= k; j++) token(tok[j])
            }
        }
        close(file)
        return good && done && files > 0
    }

    # mapping N: the blocks that map a file of N blocks on ext2. Its inode names
    # 12 of them, then a block that names 1024, a block that names 1024 such
    # blocks, and one that names 1024 of those.
    function mapping(n) {
        n -= 12
        if (n <= 0) return 0
        n -= 1024
        if (n <= 0) return 1
        if (n <= 1048576) return 2 + int((n + 1023) / 1024)
        n -= 1048576
        return 1027 + int((n + 1048575) / 1048576) + int((n + 1023) / 1024)
    }

    # directory BYTES MOST: no fewer blocks than a directory takes whose
    # entries have BYTES bytes in all and at most MOST each. No entry crosses a
    # block, so ext2 leaves less than MOST at the end of one. ext4 takes more:
    # it keeps 12 bytes of each block, splits a full one in two, to within half
    # an entry, and has one more to find them by.
    function directory(bytes, most,   n) {
        n = bytes <= 4084 ? 1 : int(bytes / (2036 - 1.5 * most)) + 2
        return n + mapping(n)
    }

    # value: say whether a value may come next.
    function value() {
        return want == "value" || want == "value]"
    }

    # ended: a value has ended, the whole text when it is outside all else.
    function ended() {
        if (depth == 0) {
            done = 1
            want = "end"
        } else {
            want = "next"
        }
    }

    # text S: take the string S, without its quotes, as a key or a value. Its
    # length in bytes is at most its length with each escape counted as the
    # bytes of what it stands for, three for a \u of one UTF-16 unit. Of a
    # file, the members "type" and "target" are strings and "size" a whole
    # number. A key of "entries" is a name, whose entry in the directory is 8
    # bytes and the name, in whole words, and which no volume takes with more
    # than 255 characters. Any other key may have no escape left, since it
    # could spell one of these members.
    function text(s,   t, bytes) {
        bytes = length(s)
        if (index(s, "\\")) {
            t = s
            bytes -= 3 * gsub(/\\u[0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f][0-9A-Fa-f]/, "", t)
            bytes -= gsub(/\\[bfnrt]/, "", t)
            bytes -= gsub("\\\\/", "", t)
            if (index(t, "\\")) good = 0
        }
        if (want == "key" || want == "key}") {
            if (role[depth] == "entries") {
                bytes = int((bytes + 11) / 4) * 4
                names[depth] += bytes
                if (bytes > longest[depth]) longest[depth] = bytes
                if (bytes > 1024) good = 0
            } else if (index(s, "\\")) {
                good = 0
            }
            mkey[depth] = s
            want = "colon"
        } else if (!value() || role[depth] == "entries") {
            good = 0
        } else {
            if (kind[depth] == "{") {
                if (mkey[depth] == "size") good = 0
                if (mkey[depth] == "type") mtype[depth] = s
                if (mkey[depth] == "target") mtarget[depth] = bytes
            }
            ended()
        }
    }

    # part T: the role of the value that T begins: the "file" that is the root
    # or a value of "entries", the "entries" of a file, or neither.
    function part(t) {
        if (role[depth] == "entries" || (depth == 1 && mkey[1] == "root")) {
            if (t != "{") good = 0
            return "file"
        }
        if (role[depth] == "file" && mkey[depth] == "entries") {
            if (t != "{") good = 0
            return "entries"
        }
        return ""
    }

    # add: add up the file whose object ends. What it lacks would count for
    # nothing, so a file of no known type, or without the member that its type
    # has, spoils the listing. An inode holds a link of up to 59 bytes itself.
    function add(   n) {
        files++
        if (mtype[depth] == "directory" && names[depth] > 0) {
            blocks += directory(names[depth], longest[depth])
        } else if (mtype[depth] == "regular" && msize[depth] != "") {
            n = int((msize[depth] + 4095) / 4096)
            blocks += n + mapping(n)
        } else if (mtype[depth] == "symlink" && mtarget[depth] != "") {
            if (mtarget[depth] > 59) blocks++
        } else {
            good = 0
        }
    }

    # token T: take T, a token outside strings.
    function token(t,   as) {
        if (t == "{" || t == "[") {
            if (!value()) good = 0
            as = part(t)
            kind[++depth] = t
            role[depth] = as
            mkey[depth] = mtype[depth] = msize[depth] = mtarget[depth] = ""
            names[depth] = longest[depth] = 0
            want = t == "{" ? "key}" : "value]"
        } else if (t == "}" || t == "]") {
            if (depth == 0 || kind[depth] != (t == "}" ? "{" : "[") ||
                (want != "next" && want != (t == "}" ? "key}" : "value]"))) {
                good = 0
                return
            }
            if (role[depth] == "file") add()
            if (role[depth] == "entries") {
                # The entries `.` and `..` have 12 bytes each.
                names[depth - 1] = names[depth] + 24
                longest[depth - 1] = longest[depth]
            }
            depth--
            ended()
        } else if (t == ":") {
            if (want != "colon") good = 0
            want = "value"
        } else if (t == ",") {
            if (want != "next") good = 0
            want = kind[depth] == "{" ? "key" : "value"
        } else if (!value() || t !~ /^(-?(0|[1-9][0-9]*)([.][0-9]+)?([eE][-+]?[0-9]+)?|true|false|null)$/) {
            good = 0
        } else {
            if (role[depth] == "entries") good = 0
            if (kind[depth] == "{") {
                if (mkey[depth] == "type" || mkey[depth] == "target") good = 0
                if (mkey[depth] == "size") {
                    if (t !~ /^(0|[1-9][0-9]*)$/) good = 0
                    msize[depth] = t + 0
                }
            }
            ended()
        }
    }

    {
        name = $0; hash = substr(name, 1, 32); size = packed = 0
        while ((getline < (info hash)) > 0) {
            if ($1 == "NarSize:") size = $2
            if ($1 == "FileSize:") packed = $2
        }
        close(info hash)
        if (listed(list hash) || listed(list hash ".zst")) {
            kib = blocks * 4
        } else {
            if (!lacking++) first = name
            files = int(size / 160) + 1
            kib = size / 1024 + int(size / 168 + 1) * 4
        }
        if (kib < size / 1024) kib = size / 1024
        printf "%.0f %.0f %.0f\n", kib, files, packed / 1024
    }
    END {
        if (lacking) printf "space: no listing of %d paths, the first %s; they count for the most their size allows\n", \
            lacking, first | "cat >&2"
    }' "$work/all" > "$work/sizes" || fail 'cannot add up the listings'

# 16 KiB for each path's rows in the database and its log.
awk '{ kib += $1 + 16; files += $2; packed += $3; if ($1 > most) most = $1 }
     END { printf "%.0f %.0f %.0f\n", kib + most, files, packed }' \
    "$work/sizes" > "$work/total" || fail 'cannot add up the paths'
read -r need files packed < "$work/total" || fail 'cannot add up the paths'

# holds DIR INODES: say what the volume of DIR has, and fail when it has not
# the space, or the inodes when INODES is not empty. A volume whose figures
# cannot be read ends the script. One that says it has 0 inodes in all, or
# `-`, makes them as they are needed. df names its columns in the user's
# language, but for LC_ALL.
holds() {
    LC_ALL=C df -Pk "$1" > "$work/df" || fail "cannot read the volume of $1"
    : > "$work/dfi"
    if [ -n "$2" ]; then
        LC_ALL=C df -Pi "$1" > "$work/dfi" || fail "cannot read the inodes of the volume of $1"
    fi
    awk -v need="$need" -v files="$files" -v reserve="$reserve" -v inodes="$2" '
        FNR == 1 { counts = $2 == "Inodes"; next }
        FILENAME ~ /df$/ { size = $2; free = $4; mount = $6; next }
        counts { has = $2; spare = $4 }
        END {
            if (size !~ /^[0-9]+$/ || free !~ /^-?[0-9]+$/) exit 2
            if (inodes != "" && has !~ /^([0-9]+|-)$/) exit 2
            if (has > 0 && spare !~ /^-?[0-9]+$/) exit 2
            has += 0
            keep = reserve == "" ? size / 20 : reserve * 1024
            if (reserve == "" && keep < 1048576) keep = 1048576
            printf "space: %s: needs %.0f MiB and a reserve of %.0f, %.0f MiB free", \
                mount, need / 1024, keep / 1024, free / 1024
            if (inodes != "" && has > 0) printf "; %.0f files, %.0f free", files, spare
            bad = free - need < keep || (inodes != "" && has > 0 && spare < files)
            print bad ? ": refused" : ""
            exit bad
        }' "$work/df" "$work/dfi" >&2
    case $? in
        0) return 0 ;;
        1) return 1 ;;
        *) fail "cannot read the figures of the volume of $1" ;;
    esac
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
