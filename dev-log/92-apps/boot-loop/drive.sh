#!/bin/sh
#
# drive.sh: boot the configured system on Rach2 in QEMU again and again, each
# time up to its login window, run load.sh in it and switch it off, until the
# minutes are up or a boot goes wrong.
#
# Usage: drive.sh MINUTES
#
# Runs from the top of a clone in which `make ARCH=x86_64 nix-desktop` has
# written build/nix/desktop.disk, through tests/system/installed-desktop/run.sh,
# with four processors, 5 GiB and no sound. KERNELS, build/tmp/boot-loop/kernels
# by default, holds `kernel`, `commit`, what it was built from, and, when boots
# alternate with the lock-order checker's kernel, `kernel-lockdep`; a boot
# copies what is there at its start, so a new build goes in by rename while the
# loop runs. Odd boots take `kernel`, even ones `kernel-lockdep` when it is
# there. OUT, build/tmp/boot-loop by default, gets `boots`, a line for each
# boot, and the console's record of the first boot of each kernel, of a boot
# that went wrong and, with the load's output, of a boot in which a step of
# the load took over 5 s. LOAD is the seconds of load.sh in each boot, 60 by
# default, and WORDS more words for the kernel's line, such as
# `watchdog_thresh=2`, under which the lockup detectors report a processor
# stuck for 4 s.
#
# A boot goes wrong when its console shows a panic, a lockup, a hung task,
# systemd's own crash or a report of the lock-order checker, when the login
# window is not up in 10 minutes, when load.sh fails or does not end in LOAD
# and 180 s, or when the machine is not off in 5 minutes. The loop
# then prints the console's last 60 lines, stops QEMU and exits 1; it exits 0
# when the minutes are up. The first boot is on a new overlay, and the rest
# start from what the one before left.

set -u

usage() { echo "usage: drive.sh MINUTES" >&2; exit 2; }
[ $# -eq 1 ] || usage
case $1 in "" | *[!0-9]*) usage ;; esac
minutes=$1
here=$(cd "$(dirname "$0")" && pwd)
repo=$(pwd)
run=$repo/tests/system/installed-desktop/run.sh
[ -f "$run" ] || { echo "drive: $run: not found; run from the top of a clone" >&2; exit 2; }
out=${OUT:-$repo/build/tmp/boot-loop}
kernels=${KERNELS:-$out/kernels}
load=${LOAD:-60}
state=$out/state
export RACH2_DESKTOP="$state" RACH2_DESKTOP_MEMORY=5G RACH2_DESKTOP_SOUND=none

# What the console shows of a fault: the kernel's panic and its crash record,
# its lockup detectors, the lock-order checker, and systemd's crash handler.
words='panic: |crash record|BUG: |LOCKUP|soft lockup|hung_task: |lockdep: |Caught <|Freezing execution'

child=
alive()
{
    p=$(cat "$state/pid" 2> /dev/null) && [ -n "$p" ] && kill -0 "$p" 2> /dev/null
}

# halt: end QEMU at once and wait until it has gone.
halt()
{
    p=$(cat "$state/pid" 2> /dev/null) || return 0
    [ -z "$p" ] || kill "$p" 2> /dev/null
    while alive; do
        sleep 1
    done
    : > "$state/pid"
}

cleanup()
{
    [ -z "$child" ] || { kill "$child" 2> /dev/null; wait "$child"; }
    halt
    rm -f "$state"/kernel.*
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# watch SECONDS COMMAND...: run COMMAND, its output in $out/step, and read the
# console every 2 s meanwhile. Returns 0 when it succeeded, 1 when it failed,
# 2 when the console shows a fault and 3 when SECONDS passed first.
watch()
{
    limit=$1
    shift
    "$@" > "$out/step" 2>&1 &
    child=$!
    waited=0
    while kill -0 "$child" 2> /dev/null; do
        if grep -aEq "$words" "$state/serial.log" 2> /dev/null; then
            kill "$child" 2> /dev/null
            wait "$child"
            child=
            return 2
        fi
        if [ "$waited" -ge "$limit" ]; then
            kill "$child" 2> /dev/null
            wait "$child"
            child=
            return 3
        fi
        sleep 2
        waited=$((waited + 2))
    done
    wait "$child"
    status=$?
    child=
    ! grep -aEq "$words" "$state/serial.log" 2> /dev/null || return 2
    [ "$status" -eq 0 ] || return 1
    return 0
}

# wrong N WHAT: record boot N as gone wrong, with the console's last lines.
wrong()
{
    cp "$state/serial.log" "$out/boot-$1.serial.log" 2> /dev/null
    cp "$out/step" "$out/boot-$1.step" 2> /dev/null
    echo "$(TZ=Asia/Bishkek date +%H:%M:%S) boot $1 $commit $kind wrong: $2" | tee -a "$out/boots"
    echo "drive: the console's last lines:"
    tail -n 60 "$state/serial.log" 2> /dev/null
    echo "drive: the step's output:"
    cat "$out/step"
    exit 1
}

mkdir -p "$state"
halt
sh "$run" reset || exit 1
deadline=$(($(date +%s) + minutes * 60))
n=0
while [ "$(date +%s)" -lt "$deadline" ]; do
    n=$((n + 1))
    kind=plain
    [ $((n % 2)) -eq 1 ] || [ ! -f "$kernels/kernel-lockdep" ] || kind=lockdep
    file=$kernels/kernel
    [ "$kind" = plain ] || file=$kernels/kernel-lockdep
    commit=$(cat "$kernels/commit")
    cp "$file" "$state/kernel.$n" || exit 1
    export RACH2_DESKTOP_KERNEL="$state/kernel.$n"

    t0=$(date +%s)
    # shellcheck disable=SC2086
    watch 600 sh "$run" start ${WORDS:-}
    case $? in
        1) wrong "$n" "the start failed" ;;
        2) wrong "$n" "the console shows a fault while it starts" ;;
        3) wrong "$n" "no login window in 600 s" ;;
    esac
    up=$(($(date +%s) - t0))
    failed=$(grep -v -e '^desktop: started' -e '^running$' "$out/step" | tr '\n' ' ')

    t0=$(date +%s)
    watch $((load + 180)) sh -c 'sh "$1" ssh sh -s "$2" < "$3"' load "$run" "$load" "$here/load.sh"
    case $? in
        1) wrong "$n" "the load failed" ;;
        2) wrong "$n" "the console shows a fault under the load" ;;
        3) wrong "$n" "the load did not end in $((load + 180)) s" ;;
    esac
    loadline=$(grep '^load: done' "$out/step")
    slowlines=$(grep '^load: slow' "$out/step" | tr '\n' ' ')
    [ -z "$slowlines" ] || cp "$out/step" "$out/boot-$n.step"

    t0=$(date +%s)
    watch 300 sh "$run" stop
    case $? in
        1) wrong "$n" "the stop failed" ;;
        2) wrong "$n" "the console shows a fault while it stops" ;;
        3) wrong "$n" "not off in 300 s" ;;
    esac
    down=$(($(date +%s) - t0))

    [ -f "$out/first-$kind-$commit.serial.log" ] ||
        cp "$state/serial.log" "$out/first-$kind-$commit.serial.log"
    [ -z "$slowlines" ] || cp "$state/serial.log" "$out/boot-$n.serial.log"
    rm -f "$state/kernel.$n"
    echo "$(TZ=Asia/Bishkek date +%H:%M:%S) boot $n $commit $kind up ${up}s ${loadline#load: done: } down ${down}s${failed:+ failed units: $failed}${slowlines:+ $slowlines}" |
        tee -a "$out/boots"
done
echo "drive: done: $n boots"
