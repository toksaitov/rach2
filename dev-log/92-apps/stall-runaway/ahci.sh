#!/bin/sh
# ahci.sh VERB: task 6658's guest, the dry run's (../memaccept-trial/dryrun.sh)
# with the LENOVO's disk: the system disk on AHCI, with the partition labelled
# swap on that disk, 16 GiB, as disk0p7 is on the LENOVO, where the dry run
# puts swap on a disk of its own on virtio. From a worktree on the testing
# host, after `make ARCH=x86_64 rach2 nix-init`:
#
#   disk      after `dryrun.sh build`: grow build/nix/memaccept.disk to 32 GiB
#             and add the swap partition, which mkswap labels swap
#   hold, up, in CMD, reboot, down
#             dryrun.sh's verbs on this guest: up boots it with MEMORY of
#             memory, 16G unless given, and no swap disk of its own, the
#             kernel RACH2_DESKTOP_KERNEL names or the worktree's, and makes
#             the directory /data/trial/6628 that trial.sh's run needs
#
# WRITE_BPS, when given, holds the disk's writes to that many bytes a second
# by QEMU's throttling, as 60000000 holds them near the LENOVO's 58 MB/s.
# WORDS, when given, go on the kernel's line, as `rach2.noncq`.
# The rest is dryrun.sh's: the namespace's tap, 10.77.0.2 for the guest, and
# the guest's state in build/tmp/6634. The exit status is dryrun.sh's, or 1
# when `disk` failed.

set -u
here=$(cd "$(dirname "$0")" && pwd)
S=build/tmp/6658
DISK=build/nix/memaccept.disk
SWAP_GIB=16
mkdir -p "$S"

fail()
{
    echo "ahci: $*" >&2
    exit 1
}

# The two copies run from $S, three levels under the worktree, where run.sh
# finds the tree it belongs to. Each is written aside and renamed, since two
# calls at once, as `in` beside a run, would otherwise read the other's half.
sed "s|-drive file=disk.qcow2,format=qcow2,if=virtio|-drive file=disk.qcow2,format=qcow2,if=none,id=d0${WRITE_BPS:+,throttling.bps-write=$WRITE_BPS} -device ahci,id=ahci0 -device ide-hd,drive=d0,bus=ahci0.0|" \
    tests/system/installed-desktop/run.sh > "$S/run.sh.$$"
grep -q 'bus=ahci0.0' "$S/run.sh.$$" || {
    rm -f "$S/run.sh.$$"
    fail "run.sh's drive line has changed"
}
mv -f "$S/run.sh.$$" "$S/run.sh"
sed "s|sh tests/system/installed-desktop/run.sh|sh $S/run.sh|; s|^here=.*|here=$here/../memaccept-trial|; s|\"rach2.ifaddr=\$TAP_MAC,\$GUEST/24\"|& ${WORDS:-}|" \
    "$here/../memaccept-trial/dryrun.sh" > "$S/dryrun.sh.$$" && mv -f "$S/dryrun.sh.$$" "$S/dryrun.sh"

case ${1:-} in
    disk)
        [ -f "$DISK" ] || fail "no $DISK: run dryrun.sh build first"
        [ "$(sfdisk -q -l "$DISK" | grep -c "^$DISK")" = 1 ] || fail "$DISK has more than its data partition"
        truncate -s $((2 * SWAP_GIB * 1024 + 2))M "$DISK"
        sfdisk -q --relocate gpt-bak-std "$DISK" || fail "the backup table did not move"
        echo "size=$((SWAP_GIB * 1024 * 2048)), type=swap" | sfdisk -q --append "$DISK" || fail "sfdisk failed"
        start=$(sfdisk -q -l -o Start "$DISK" | tail -n 1 | tr -d ' ')
        # mkswap's -f would write zeros over the disk's first sectors and its
        # table, so it is not given.
        mkswap -q -L swap -o $((start * 512)) "$DISK" $((SWAP_GIB * 1048576)) || fail "mkswap failed"
        sfdisk -q -l "$DISK"
        ;;
    up)
        MEMORY=${MEMORY:-16G} SWAP_GIB=0 sh "$S/dryrun.sh" up || exit 1
        # trial.sh's run drains bkl/long in the directory that stage makes
        # on the LENOVO.
        # shellcheck disable=SC2016 # the namespace's shell expands them
        sh "$S/dryrun.sh" in sh -c 'ssh -i "$RACH2_MACHINE_KEY" -o BatchMode=yes -o LogLevel=ERROR \
            -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" \
            "mkdir -p /data/trial/6628 && chmod a+x /data/trial /data/trial/6628"'
        ;;
    reboot)
        MEMORY=${MEMORY:-16G} exec sh "$S/dryrun.sh" reboot
        ;;
    hold | in | down)
        exec sh "$S/dryrun.sh" "$@"
        ;;
    *)
        echo "usage: ahci.sh disk|hold|up|in CMD...|reboot|down" >&2
        exit 2
        ;;
esac
