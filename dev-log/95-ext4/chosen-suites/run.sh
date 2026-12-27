#!/bin/bash
# run.sh [-n] [-p] [-s STEP] -g COMMIT OUT: run the suites that `entries`
# names, each once, in the steps of that file, one step after another, and
# keep in OUT what each word did. A word is ARCH:SUITE, and ia32:SUITE for
# the i386 programs on the x86-64 kernel; a line of `entries` is a step, a
# word and, to limit the suite, cases of it.
#
# Run it at the top of a worktree at COMMIT whose images and cases under
# build/ are in memory, with
# OUT an absolute path on the disk, where only logs go. The manager alone
# starts it, and -g, the commit the manager gives the go for, must be the
# tree's. The same start goes on with what a stopped run left: a word that
# has its result in OUT/ended does not run again, whatever the result and
# whatever the commit, which its line names, and a word that a stop cancelled
# does. A later step may so run at a later head, in the same OUT. -n prints the plan and what is missing and
# runs nothing. -p runs the step `prepared` too, the suites that `release.sh
# -p` runs itself. -s runs one step. AGAIN=OUT0 runs only the words that did
# not pass in OUT0, whole.
#
# Each step is one `tools/ci/run.sh full`, which gives every suite the
# accelerator of tools/ci/kvm-suites whatever the account's .bashrc names, and
# builds only what changed. A failure is printed the moment its line is in the
# step's log, and kept in OUT/failures. What the guests of a failed case wrote
# stays in memory, under /tmp/chosen-kept.
set -u
here=$(dirname "$(readlink -f "$0")")
list=${ENTRIES:-$here/entries}
spare=15       # GiB that /dev/shm keeps free beside a step's files

plan='' prepared='' only='' go=''
while getopts nps:g: o; do
    case $o in
        n) plan=1 ;;
        p) prepared=1 ;;
        s) only=$OPTARG ;;
        g) go=$OPTARG ;;
        *) set -- ; break ;;
    esac
done
[ $# -gt 0 ] && shift $((OPTIND - 1))
[ $# = 1 ] || { echo 'usage: run.sh [-n] [-p] [-s STEP] -g COMMIT /ABSOLUTE/OUT' >&2; exit 2; }
out=$1
say() { echo "chosen: $*"; }
# The time of day in UTC+6, the zone of the cards.
now() { TZ=Etc/GMT-6 date +%H:%M:%S; }
die() { echo "chosen: refused: $*" >&2; exit 2; }
# Something the run needs is not there: refuse, or with -n go on and say so.
need() { [ -n "$plan" ] || die "$*"; say "missing: $*"; }

# A step's GiB of guests, the GiB of all files in build/ while it runs, the
# GiB of volumes there beside them while its disks are made, and the large
# file that stays for the steps after it. The figures of the steps with the
# GNU root's disk are those of the full run's group with the same disks.
step() {
    vol=0 keep=gnu-test.disk
    case $1 in
        kernel | kernel-ia32) guests=40 files=15 ;;
        nix) guests=30 files=38 ;;
        network | network-ia32) guests=35 files=40 vol=6 ;;
        *) guests=35 files=36 vol=6 ;;
    esac
    # ROOM=GUESTS:FILES:VOL gives the figures of a run of a few words.
    [ -z "${ROOM:-}" ] || { guests=${ROOM%%:*} vol=${ROOM##*:} files=${ROOM#*:}; files=${files%:*}; }
}
gib() { echo $(($(awk -v k="$1:" '$1 == k { print $2 }' /proc/meminfo) / 1048576)); }
# GiB that the disks of the images and of the cases hold now; 0 in a tree
# that has built nothing.
used() {
    du -smc build/images build/x86_64/images build/tests build/x86_64/tests build/nix 2> /dev/null |
        awk 'END { print int($1 / 1024) }'
}

[ -f tests/registry ] && [ -f tools/ci/run.sh ] || die 'run it at the top of the worktree'
[ -f "$list" ] || die "no $list"
case $out in /*) ;; *) die 'OUT is not an absolute path' ;; esac
case $(readlink -m "$out") in /dev/shm/* | /tmp/*) die 'OUT would not outlive a restart' ;; esac

# The lines of `entries` that run: STEP WORD [CASE...], in the file's order.
lines=$(sed -e 's/#.*//' -e '/^ *$/d' "$list")
[ -n "$prepared" ] || lines=$(echo "$lines" | awk '$1 != "prepared"')
[ -z "$only" ] || lines=$(echo "$lines" | awk -v s="$only" '$1 == s')
[ -n "$lines" ] || die 'no entry to run'
dup=$(echo "$lines" | awk '{ print $2 }' | sort | uniq -d | tr '\n' ' ')
[ -z "$dup" ] || die "entries names a word twice: $dup"
want=$({ for a in i686 x86_64; do
    awk -F'|' -v a="$a" '/^[a-z]/ && ($6 == "" || index("," $6 ",", "," a ",")) && !($1 == "bigmem" && a == "i686") { print a ":" $1 }' tests/registry
done; sed -e 's/#.*//' -e '/^ *$/d' -e 's/^/ia32:/' tools/ci/ia32-suites; } | sort)
for w in $(echo "$lines" | awk '{ print $2 }'); do
    echo "$want" | grep -qxF "$w" || die "entries names $w, which no full run has"
done
# A step holds the two architectures' words or the profile's, never both,
# so that a plain suite name in its log is of one kind.
mixed=$(echo "$lines" | awk '{ k = ($2 ~ /^ia32:/) ? "ia32" : "main"; if (($1 in kind) && kind[$1] != k) print $1; kind[$1] = k }' | sort -u | tr '\n' ' ')
[ -z "$mixed" ] || die "a step mixes ia32 words with others: $mixed"
steps=$(echo "$lines" | awk '!seen[$1]++ { print $1 }')
if [ -n "${AGAIN:-}" ]; then
    [ -f "$AGAIN/ended" ] || die "$AGAIN has no record"
    lines=$(echo "$lines" | awk -v e="$AGAIN/ended" '
        BEGIN { while ((getline l < e) > 0) { split(l, f, " "); if (f[2] == "PASS") ok[f[1]] = 1 } }
        !($2 in ok)')
    [ -n "$lines" ] || die "every word passed in $AGAIN"
fi

head=$(git rev-parse HEAD)
[ -n "$go" ] || need 'no -g COMMIT: the manager names the commit it gives the go for'
case $head in "$go"*) ;; *) [ -z "$go" ] || need "the tree is at ${head:0:10}, and the go is for $go" ;; esac
[ -z "$(git status --porcelain | grep -vx '?? build')" ] || need 'the tree has changes'
# Where the disks of the images and of the cases go: each in memory, as a
# tmpfs or under an overlay whose upper layer is one.
for t in build/images build/x86_64/images build/tests build/x86_64/tests build/nix; do
    at=$t
    until [ -e "$at" ]; do at=$(dirname "$at"); done
    case $(stat -f -c %T "$at") in tmpfs | overlayfs) ;; *) need "$t is not in memory" ;; esac
done
case $(stat -f -c %T /tmp) in tmpfs) ;; *) need '/tmp is not in memory' ;; esac
{ [ -r /dev/kvm ] && [ -w /dev/kvm ]; } || need 'no /dev/kvm'
[ -f ports/doom/doom1.wad ] || need 'no ports/doom/doom1.wad; copy /etc/rach2/doom1.wad'

ended() { [ -f "$out/ended" ] && awk -v w="$1" '$1 == w { f = 1 } END { exit !f }' "$out/ended"; }
# The words of a step that have no result yet, and their cases.
left() {
    echo "$lines" | awk -v s="$1" '$1 == s' | while read -r _ w c; do
        ended "$w" || echo "$w $c"
    done
}

if [ -n "$plan" ]; then
    say "plan at ${head:0:10}: $(echo "$lines" | wc -l) words in $(echo "$steps" | wc -l) steps, each once"
    for s in $steps; do
        step "$s"
        n=$(echo "$lines" | awk -v s="$s" '$1 == s' | wc -l)
        l=$(left "$s" | grep -c .)
        printf '  %-12s %3d words, %3d to run  guests %2d  files %2d  making %2d GiB\n' "$s" "$n" "$l" "$guests" "$files" "$((files + vol))"
    done
    say "now: $(gib MemAvailable) GiB of memory left, $(($(df --output=avail -k /dev/shm | tail -n 1) / 1048576)) GiB in /dev/shm, of which $spare stay free"
    exit 0
fi

mkdir -p "$out" || exit 2
! kill -0 "$(cat "$out/pid" 2> /dev/null)" 2> /dev/null || die "$out runs"
echo $$ > "$out/pid"
touch "$out/ended" "$out/failures"
rm -f "$out/stopping" "$out/running" "$out/done"

# Wait up to an hour until a step's files and guests have room, and give
# the guests less when others hold memory.
room() {
    for i in $(seq 60); do
        more=$((files - $(used)))
        [ "$more" -gt 0 ] || more=0
        mem=$(($(gib MemAvailable) - more - 3))
        shm=$(($(df --output=avail -k /dev/shm | tail -n 1) / 1048576 - more - vol - spare))
        fit=$guests
        [ "$mem" -ge "$fit" ] || fit=$mem
        if [ "$fit" -ge 16 ] && [ "$shm" -ge 0 ]; then guests=$fit; return 0; fi
        [ "$i" != 1 ] || say "$1: waits for room: $mem GiB for guests, $shm GiB over in /dev/shm beside the $spare to spare"
        [ ! -e "$out/stopping" ] || return 1
        sleep 60 & wait $!
    done
    say "$1: stopped: no room within an hour"
    return 1
}
# Remove a step's disks from build/, with the store's links to them, all but
# the one named.
clear_disks() {
    for t in build/images build/x86_64/images build/nix build/tests build/x86_64/tests; do
        [ ! -d "$t" ] || find "$t" -path build/tests/objects -prune -o -type f -size +65536k ! -name "$1" -exec rm -f {} +
    done
    [ ! -d build/tests/objects ] || find build/tests/objects -type f -size +65536k -links 1 -exec rm -f {} +
}
# Add to OUT/ended a line `WORD RESULT SECONDS DIR COMMIT` for each suite that the
# run in DIR gave a result but CANCELLED, which a stop gives and which runs
# again. A run of one architecture or of the profile prints plain names.
record() { # record KIND DIR WORD...
    kind=$1 dir=$2; shift 2
    arches=$(printf '%s\n' "$@" | sed 's/:.*//' | sort -u)
    sed -nE 's/^run: ([a-z0-9_:-]+): (PASS|FAIL|INCOMPLETE)( in ([0-9]+)s)?.*/\1 \2 \4/p' "$dir/log" |
        while read -r n r t; do
            case $n in
                *:*) w=$n ;;
                *) if [ "$kind" = ia32 ]; then w=ia32:$n; else w=$arches:$n; fi ;;
            esac
            printf '%s\n' "$@" | grep -qxF "$w" || continue
            ended "$w" || echo "$w $r ${t:-0} ${dir##*/} ${head:0:10}" >> "$out/ended"
        done
}

stop() {
    : > "$out/stopping"
    [ ! -e "$out/running" ] || kill -TERM -- "-$(cat "$out/running")" 2> /dev/null
}
trap stop TERM INT
say "started at $(now) (UTC+6) at ${head:0:10}, the go for $go, steps: $(echo $steps)"
unset CASES SUITES RACH2_KERNEL RACH2_CASES RACH2_RERUN_CASES RACH2_FAILED RACH2_STOP_ON_FAIL
for s in $steps; do
    [ ! -e "$out/stopping" ] || break
    todo=$(left "$s")
    [ -n "$todo" ] || continue
    words=$(echo "$todo" | awk '{ print $1 }')
    cases=$(echo "$todo" | awk '{ for (i = 2; i <= NF; i++) print $i }' | sort -u)
    case $words in ia32:*) kind=ia32 ;; *) kind=main ;; esac
    step "$s"
    room "$s" || break
    d=$out/$s n=2
    while [ -e "$d" ]; do d=$out/$s.$n; n=$((n + 1)); done
    mkdir "$d"
    echo "$head" > "$d/commit"
    # The guests of a case write their disks under kept, and run.sh copies
    # them to full-ARCH at its end: all in memory, not on OUT's disk.
    for k in kept kept-ia32 full-i686 full-x86_64 full-ia32; do
        m=/tmp/chosen-kept/${out##*/}/${d##*/}/$k
        mkdir -p "$m" && ln -s "$m" "$d/$k"
    done
    say "$s: started at $(now), $(echo "$words" | wc -l) words, guests $guests GiB"
    # run.out has all that the step prints, the build's lines among them.
    : > "$d/run.out"
    setsid bash -c 'echo $$ > "$1/watch.pid"; exec tail -n +1 -F "$1/run.out" 2> /dev/null' sh "$d" |
        grep --line-buffered -aE ': (failure|incomplete|cancelled): |^run: [a-z0-9_:-]+: (FAIL|INCOMPLETE)|: evidence: |^ci: full: (refused|result: failed)|^run: result: (failed|refused)|^run: starting: |^make(\[[0-9]+\])?: \*\*\* ' |
        while read -r l; do
            grep -qxF "$s $l" "$out/failures" && continue
            case $l in 'run: starting: '*) ;; *) echo "$s $l" >> "$out/failures" ;; esac
            echo "chosen: $s: at $(now): $(echo "$l" | cut -c1-300)"
        done &
    watcher=$!
    setsid ${CPUS:+taskset -c "$CPUS"} env ARCH='i686 x86_64' RACH2_WORKERS="${WORKERS:-20}" \
        RACH2_MEMORY_MIB=$((guests * 1024)) RACH2_QEMU_ACCEL=tcg RACH2_MIN_FREE_GIB=2 \
        ETUDE_NATIVE_ENTRY=false SUITES="$(echo $words)" RACH2_RERUN_CASES="$(echo $cases)" \
        sh tools/ci/run.sh full "$d" >> "$d/run.out" 2>&1 &
    job=$!
    echo "$job" > "$out/running"
    [ ! -e "$out/stopping" ] || kill -TERM -- "-$job" 2> /dev/null
    wait "$job"; rc=$?
    while kill -0 "$job" 2> /dev/null; do wait "$job"; rc=$?; done
    rm -f "$out/running"
    echo "rc=$rc" >> "$d/run.out"
    sleep 2
    kill "$(cat "$d/watch.pid" 2> /dev/null)" 2> /dev/null
    wait "$watcher" 2> /dev/null
    # shellcheck disable=SC2086 # the words are words
    record "$kind" "$d" $words
    nleft=$(left "$s" | grep -c .)
    say "$s: ended at $(now), rc=$rc, without a result: $nleft, not passed: $(awk -v d="${d##*/}" '$4 == d && $2 != "PASS" { printf "%s ", $1 }' "$out/ended")"
    [ ! -e "$out/stopping" ] || break
    if [ "$nleft" != 0 ]; then
        say "$s: stopped: words without a result, see $d/run.out: $(left "$s" | awk '{ printf "%s ", $1 }' | cut -c1-300)"
        break
    fi
    clear_disks "$keep"
done
rm -f "$out/stopping" "$out/pid"
nleft=0
for s in $steps; do nleft=$((nleft + $(left "$s" | grep -c .))); done
bad=$(awk '$2 != "PASS" { printf "%s ", $1 }' "$out/ended")
kept=$(du -sm "/tmp/chosen-kept/${out##*/}" 2> /dev/null | awk '{ print $1 }')
if [ "$nleft" != 0 ]; then
    say "stopped at $(now), $nleft words left; not passed: $bad; look that the claims have left /var/lib/rach2-etude/ledger/claims"
    exit 1
fi
: > "$out/done"
say "done at $(now): $(grep -c ' PASS ' "$out/ended") words passed; not passed: $bad; ${kept:-0} MiB of the runs' files in /tmp/chosen-kept/${out##*/}, which a restart does not keep"
[ -z "$bad" ]
