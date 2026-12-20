#!/bin/sh
# qemu.sh VERB: task 6703's stand-in for the Lenovo, on which step.sh runs as
# on the machine: the user test's installed machine (tests/fixtures/user-test/
# disk.py), with GRUB, both kernel slots, recovery, the metal root as entry 3
# and the NixOS system with nix/python as the committed candidate on its data
# partition, entry 5, here on QEMU's AHCI disk, which takes NCQ. From a
# worktree on the testing host, after `make ARCH=x86_64 rach2 nix-init
# build/x86_64/images/installer-test.disk build/x86_64/vendor/e2fsprogs/e2fsck`
# and `make ARCH=x86_64 nix-system NIX_MODULES="[ $PWD/nix/python ]"`:
#
#   disk      make the installed disk, build/tmp/6703/q/installed.disk
#   hold      book the guest's memory with etude-launch until `down`
#   up        boot the disk, its writes to an overlay, on AHCI through its
#             own GRUB, with no seat; a restart goes back to GRUB
#   noncq     give the menu's lines rach2.noncq from recovery, as the
#             release's bootwords.sh gives them its words, and boot back
#   env       print the settings that make step.sh reach the guest
#   reset     reset the guest, as a power cycle would
#   down      stop the guest and the holder, and remove the overlay
#
# The guest's console is in build/tmp/6703/q/m/serial.log. The exit status is
# 0 when the verb did its work and 1 when it did not.

set -u
Q=build/tmp/6703/q
M=$Q/m
mkdir -p "$Q"

fail()
{
    echo "qemu: $*" >&2
    exit 1
}

# desktop VERB: the installed system's driver on the guest. Its copy, three
# levels under the worktree as run.sh needs, puts the disk on AHCI.
desktop()
{
    sed "s|-drive file=disk.qcow2,format=qcow2,if=virtio|-drive file=disk.qcow2,format=qcow2,if=none,id=d0 -device ahci,id=ahci0 -device ide-hd,drive=d0,bus=ahci0.0|" \
        tests/system/installed-desktop/run.sh > build/tmp/6703/run.sh.$$
    grep -q 'bus=ahci0.0' build/tmp/6703/run.sh.$$ || fail "run.sh's drive line has changed"
    mv -f build/tmp/6703/run.sh.$$ build/tmp/6703/run.sh
    RACH2_DESKTOP_INSTALLED=$PWD/$Q/installed.disk RACH2_DESKTOP=$PWD/$M RACH2_DESKTOP_SEAT=none \
        RACH2_DESKTOP_MEMORY=8G sh build/tmp/6703/run.sh "$@"
}

# G CMD: run CMD as root on the guest.
G()
{
    ssh -i "$M/key" -p "$(cat "$M/port")" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no root@127.0.0.1 "$@"
}

# wait_for WORD: wait up to 10 minutes for a boot whose line has WORD.
wait_for()
{
    sleep 20
    i=0
    until G "tr ' ' '\n' < /proc/cmdline | grep -Fqx '$1'" 2> /dev/null; do
        i=$((i + 5))
        [ $i -lt 600 ] || fail "no boot with $1 in 10 minutes"
        sleep 5
    done
}

case ${1:-} in
disk)
    [ -x build/nix/system/sw/bin/python3 ] || fail "build/nix/system has no python3; build it with nix/python"
    python3 -I tests/fixtures/user-test/disk.py "$PWD/$Q" || fail "the disk was not made"
    sfdisk -l "$Q/installed.disk"
    ;;
hold)
    rm -f "$Q/stop"
    # shellcheck disable=SC2016 # the holder's own shell expands them
    exec env RACH2_WORKERS=1 RACH2_MEMORY_MIB=10240 /usr/local/libexec/rach2/etude-launch legacy \
        sh -c 'echo "qemu: hold: $$"; while [ ! -e "$1/stop" ]; do sleep 2; done; echo "qemu: hold: ended"' sh "$Q"
    ;;
up)
    [ -f "$Q/installed.disk" ] || fail "no $Q/installed.disk: run disk first"
    mkdir -p "$M"
    desktop start || fail "the guest did not start"
    G 'cat /proc/cmdline; grep -E "^disk-queued|^driver" /proc/disk'
    ;;
noncq)
    G 'rach2-bootctl trial recovery && sync && { (sleep 1; reboot) > /dev/null 2>&1 & }' || fail "recovery was not armed"
    wait_for rach2.slot=recovery
    G "sh -s /dev/disk0p1 rach2.noncq" < tools/flow/bootwords.sh || fail "bootwords.sh failed"
    G 'sync; { (sleep 1; reboot) > /dev/null 2>&1 & }'
    wait_for rach2.noncq
    G 'cat /proc/cmdline'
    ;;
env)
    echo "RACH2_MACHINE_ADDRESS=127.0.0.1 RACH2_MACHINE_PORT=$(cat "$M/port") RACH2_MACHINE_KEY=$PWD/$M/key DATA=5 ROOT=3"
    ;;
reset)
    python3 -I -c 'import json, socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f = s.makefile("rw")
f.readline(); f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush(); f.readline()
f.write(json.dumps({"execute": "system_reset"}) + "\n"); f.flush(); print(f.readline().strip())' "$M/qmp"
    ;;
down)
    [ ! -d "$M" ] || desktop stop
    rm -rf "$M"
    : > "$Q/stop"
    ;;
*)
    echo "usage: qemu.sh disk|hold|up|noncq|env|reset|down" >&2
    exit 2
    ;;
esac
