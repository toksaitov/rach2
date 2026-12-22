#!/bin/sh
# count.sh: count the FIFO underruns of the panel fitter's turn-on on pipes B
# and C, by IGT's kms_scaling_modes (task 6816).
#
# Usage: count.sh bundle DIR
#        count.sh run [COUNT]
#
# `bundle`, on the testing host from the repository's root, makes DIR of the
# test, its libraries and this script, from the IGT and the Debian packages
# that `make ARCH=x86_64 gnu-igt gnu-root` leaves under build/x86_64/vendor/gnu,
# since the installed system has no IGT. `run`, as root on the machine from
# DIR's copy, runs the subtest scaling-mode-full COUNT times, 40 by default,
# some 3 s each. The subtest sets a mode on each pipe with the fitter off and
# then turns the fitter on, so each run gives each pipe one chance, and the
# mode set turns the pipe's report on again.
#
# A run prints one line: the underruns the kernel logged for pipe B and pipe C
# since the run's own mark in the log, and `not run` for a pipe whose part did
# not end in SUCCESS. The last line has the runs with an underrun, over those
# that ran. The panel shows the test's pictures at brightness 1, which is set
# again after each run, and gets its old brightness at the end. Nothing plays.
#
# It starts only when no program is the card's master, so without a desktop on
# the panel, and with nobody signed in but root. When somebody signs in or uses
# the machine's own keyboard or pointer it ends before the next run. Status 0
# when all runs ran on both pipes, whatever they counted, 1 when not, and 2 for
# a wrong usage.
set -u
usage() { sed -n 's/^# Usage: /usage: /p; s/^#        count/       count/p' "$0" >&2; exit 2; }
die() { echo "underruns: $*" >&2; exit 1; }

# needed FILE...: the libraries the ELF FILEs name.
needed() { readelf -d "$@" 2> /dev/null | sed -n 's/.*(NEEDED).*\[\(.*\)\]$/\1/p' | sort -u; }

bundle()
{
    gnu=build/x86_64/vendor/gnu
    igt=$gnu/igt/usr/libexec/igt-gpu-tools
    [ -x "$igt/kms_scaling_modes" ] || die "no IGT in $igt"
    mkdir -p "$1/lib" && cp "$0" "$1/count.sh" && cp "$igt/kms_scaling_modes" "$1/" || exit 1
    todo=$(needed "$1/kms_scaling_modes")
    while [ -n "$todo" ]; do
        for name in $todo; do
            [ ! -e "$1/lib/$name" ] || continue
            for from in "$igt/lib" $gnu/debian/desktop/usr/lib/x86_64-linux-gnu $gnu/root/lib $gnu/root/lib64; do
                [ ! -e "$from/$name" ] || { cp -L "$from/$name" "$1/lib/" && break; }
            done
            [ -e "$1/lib/$name" ] || die "no $name"
        done
        todo=$(needed "$1"/lib/* | while read -r name; do [ -e "$1/lib/$name" ] || echo "$name"; done)
    done
    chmod -R u+w,go-w "$1"
}

# busy: whether somebody but root is signed in or touched the machine's keys.
busy()
{
    [ -z "$(find "$work" -name 'event.*' -size +0)" ] || return 0
    loginctl list-sessions --no-legend --no-pager |
        awk '$2 >= 1000 && $2 < 60000 { n++ } END { exit !n }'
}

# shellcheck disable=SC2329 # the exit trap runs it
leave()
{
    # shellcheck disable=SC2086 # one word for each reader of the keys
    [ -z "$kids" ] || kill $kids 2> /dev/null
    [ -z "$level" ] || echo "$level" > "$light"
    rm -rf "$work"
}

# pipe LETTER: the underruns logged for the pipe in this run, or `not run`.
pipe()
{
    if grep -qi "pipe-$1-eDP-1: SUCCESS" "$work/out"; then
        grep "FIFO underrun" "$work/log" | grep -c "pipe $1"
    else
        echo "not run"
    fi
}

run()
{
    here=$(cd "$(dirname "$0")" && pwd) work=$(mktemp -d) kids='' level=''
    light=/sys/class/backlight/intel_backlight/brightness
    card=/sys/kernel/debug/dri/0
    trap leave EXIT
    trap 'exit 130' HUP INT TERM
    [ "$(id -u)" = 0 ] || die "not root"
    grep -q '^i915 ' "$card/name" || die "card 0 is not the i915"
    awk 'NR > 1 && $4 == "y" { bad = 1 } END { exit bad }' "$card/clients" ||
        die "a program is the card's master: end the desktop on the panel first"
    n=0
    for d in /dev/input/by-path/*-event-kbd /dev/input/by-path/*-event-mouse; do
        [ -c "$d" ] || continue
        n=$((n + 1))
        dd if="$d" of="$work/event.$n" bs=4096 count=1 2> /dev/null &
        kids="$kids $!"
    done
    [ ! -e "$light" ] || { level=$(cat "$light") && echo 1 > "$light"; }
    i=0 b=0 c=0 bs=0 cs=0
    while [ "$i" -lt "$1" ]; do
        ! busy || { echo "underruns: somebody came to the machine: ended"; break; }
        i=$((i + 1)) mark="underruns: mark $$.$i"
        echo "$mark" > /dev/kmsg
        "$here/lib/ld-linux-x86-64.so.2" --library-path "$here/lib" "$here/kms_scaling_modes" \
            --run-subtest scaling-mode-full > "$work/out" 2>&1
        rc=$?
        [ -z "$level" ] || echo 1 > "$light"
        dmesg | awk -v m="$mark" 'on; index($0, m) { on = 1; seen = 1 } END { exit !seen }' > "$work/log" ||
            die "run $i: the kernel's log has lost the run's mark"
        nb=$(pipe B) nc=$(pipe C)
        echo "underruns: run $i: exit $rc: pipe B $nb, pipe C $nc"
        [ "$nb" = "not run" ] || { bs=$((bs + 1)); [ "$nb" = 0 ] || b=$((b + 1)); }
        [ "$nc" = "not run" ] || { cs=$((cs + 1)); [ "$nc" = 0 ] || c=$((c + 1)); }
        [ "$i" != 1 ] || [ "$bs" = 1 ] || { cat "$work/out"; break; }
    done
    echo "underruns: result: pipe B in $b of $bs runs, pipe C in $c of $cs"
    [ "$bs" = "$1" ] && [ "$cs" = "$1" ]
}

case ${1-} in
bundle) [ $# = 2 ] || usage; bundle "$2" ;;
run) [ $# -le 2 ] || usage; run "${2:-40}" ;;
*) usage ;;
esac
