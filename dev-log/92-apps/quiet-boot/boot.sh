#!/bin/sh
# boot.sh NAME SECONDS [ENTRY WORD]: boot the installed disk through its own
# GRUB in QEMU, picture its screen with sample.py for SECONDS beside it, and
# switch it off; run from the tree's root. With ENTRY, the countdown is
# stopped and menu entry ENTRY (0 the first) booted, after WORD is added to
# its multiboot2 line in GRUB's editor, one key at a time, since the editor
# drops keys typed at once; WORD `-` boots the entry as it is. ESC_AT=S
# presses Esc S seconds after QEMU starts, and CHECK=COMMAND runs COMMAND
# over SSH once the machine is up, into OUT/check.txt. The disk is
# build/tmp/quiet-boot/disk/installed.disk, the machine's directory
# build/tmp/quiet-boot/m and OUT build/tmp/quiet-boot/NAME, with the
# frames, the console's record and run.sh's output. A start that has not
# answered in START_LIMIT seconds, 240 by default, stops QEMU.
set -u
[ $# -eq 2 ] || [ $# -eq 4 ] || { echo "usage: boot.sh NAME SECONDS [ENTRY WORD]" >&2; exit 2; }
name=$1 seconds=$2 entry=${3:-} word=${4:-}
top=$PWD/build/tmp/quiet-boot
state=$top/m
out=$top/$name
rm -rf "$out"
mkdir -p "$out" "$state"
export RACH2_DESKTOP_INSTALLED=$top/disk/installed.disk RACH2_DESKTOP=$state
run=tests/system/installed-desktop/run.sh
k() { RACH2_REFERENCE=$state sh nix/reference/run.sh "$@"; }

timeout "${START_LIMIT:-240}" sh $run start > "$out/start.log" 2>&1 &
start=$!
python3 -I dev-log/92-apps/quiet-boot/sample.py "$state" "$out" "$seconds" &
sampler=$!
if [ -n "$entry" ]; then
    sleep 0.5
    for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14; do
        k keys down 2> /dev/null
        sleep 0.25
    done
    sleep 1
    k keys up up up
    i=0
    while [ $i -lt "$entry" ]; do
        k keys down
        i=$((i + 1))
    done
    sleep 0.5
    if [ "$word" = - ]; then
        k keys ret
    else
        # The entry's lines: setparams, a blank line, rach2_candidate,
        # search and multiboot2.
        k keys e
        sleep 0.5
        for c in down down down down end spc; do
            k keys $c
            sleep 0.3
        done
        rest=$word
        while [ -n "$rest" ]; do
            tail=${rest#?}
            k type "${rest%"$tail"}"
            rest=$tail
            sleep 0.3
        done
        sleep 1
        k keys ctrl+x
    fi
elif [ -n "${ESC_AT:-}" ]; then
    sleep "$ESC_AT"
    k keys esc
fi
wait $sampler
if wait $start; then
    echo "boot: $(tail -1 "$out/start.log")"
    [ -z "${CHECK:-}" ] || sh $run ssh "$CHECK" < /dev/null > "$out/check.txt" 2>&1
    sh $run stop
else
    echo "boot: no start: $(tail -1 "$out/start.log")"
    kill "$(cat "$state/pid")"
    : > "$state/pid"
fi
cp "$state/serial.log" "$out/serial.log"
