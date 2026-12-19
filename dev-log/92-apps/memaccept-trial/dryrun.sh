#!/bin/sh
# dryrun.sh VERB: task 6634's dry run of task 6628's trial in QEMU, from a
# worktree on the testing host: the milestone head's kernel on the installed
# system with nix/memory, nix/python and dryrun.nix, a swap partition labelled
# swap and zswap, which stands in for the Lenovo at 10.77.0.2 on a tap of a
# network namespace of this user's, so that trial.sh's steps and memaccept's
# probes reach it as they reach the Lenovo: ping, SSH on port 22 and the
# remote desktop through its tunnel.
#
#   build     the generation and its disk, build/nix/memaccept.disk, 16 GiB
#   hold      make the namespace and its tap, 10.77.0.1/24, and keep them
#             until `down`; run it under etude-launch, which books the guest
#   up        a swap disk of SWAP_GIB GiB, 8 unless given, whose one GPT
#             partition mkswap labels swap, or none for 0, and a boot of the
#             guest with MEMORY of memory, 8G unless given, on an overlay of
#             the disk; with no swap disk, systemd waits 90 s for one
#   in CMD    run CMD in the namespace, with RACH2_MACHINE_ADDRESS and
#             RACH2_MACHINE_KEY naming the guest and root's key there
#   reboot    reboot the guest as trial.sh does the Lenovo, then boot it again
#             on the same disks, with MEMORY as up takes it
#   down      stop the guest, end the holder, and remove the overlay and the
#             swap disk
#
# The guest's first card is QEMU's user network, by which run.sh starts it;
# the second, on the tap, is the Lenovo's stand-in. Everything is in
# build/tmp/6634 of the worktree. The exit status is 0 when the verb did its
# work and 1 when it did not; `in` gives CMD's.

set -u
S=$(pwd)/build/tmp/6634
GEN=build/nix/memaccept
DISK=$GEN.disk
SWAP_GIB=${SWAP_GIB:-8}
TAP_MAC=52:54:00:6d:61:01
GUEST=10.77.0.2
here=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$S"

fail()
{
    echo "dryrun: $*" >&2
    exit 1
}

# ns CMD: CMD in the holder's namespaces, of users, the network and mounts,
# as the namespace's root, with this user's groups, kvm among them.
ns()
{
    [ -s "$S/ns.pid" ] && kill -0 "$(cat "$S/ns.pid")" 2> /dev/null || fail "no holder: run hold first"
    nsenter --preserve-credentials -U -n -m --wd="$PWD" -t "$(cat "$S/ns.pid")" "$@"
}

# desktop VERB [WORD...]: the installed system's driver on this guest.
desktop()
{
    devices="-netdev tap,id=t0,ifname=tap0,script=no,downscript=no -device virtio-net-pci,netdev=t0,mac=$TAP_MAC"
    [ ! -f "$S/swap.img" ] || devices="$devices -drive file=$S/swap.img,format=raw,if=virtio"
    ns env RACH2_DESKTOP="$S/guest" RACH2_DESKTOP_DISK="$PWD/$DISK" \
        RACH2_DESKTOP_MEMORY="${MEMORY:-8G}" RACH2_DESKTOP_SOUND=none RACH2_DESKTOP_DEVICES="$devices" \
        sh tests/system/installed-desktop/run.sh "$@"
}

boot()
{
    mkdir -p "$S/guest"
    desktop start "rach2.ifaddr=52:54:00:12:34:56,10.0.2.15/24,10.0.2.2" "rach2.ifaddr=$TAP_MAC,$GUEST/24" ||
        fail "the guest did not start"
    ns ping -c 3 -i 0.2 "$GUEST" | tail -n 2
}

case ${1:-} in
    build)
        nix-build nix/system -A toplevel -o "$GEN" \
            --arg modules "[ $PWD/nix/memory $PWD/nix/python $here/dryrun.nix ]" || fail "the generation did not build"
        sh tests/system/systemd/mkdisk.sh build/x86_64/nix-init/nix-init "$(readlink -f "$GEN")" "$DISK" 16
        ;;
    hold)
        rm -f "$S/stop" "$S/ns.pid"
        mkdir -p "$S/empty"
        # ssh refuses a file of its system's configuration whose owner, root,
        # has no number in the namespace, so an empty directory covers them.
        # shellcheck disable=SC2016 # the namespace's shell expands them
        exec unshare -rnm sh -c '
            mount --bind "$1/empty" /etc/ssh/ssh_config.d &&
                ip link set lo up && ip tuntap add dev tap0 mode tap &&
                ip addr add 10.77.0.1/24 dev tap0 && ip link set tap0 up || exit 1
            echo $$ > "$1/ns.pid"
            echo "dryrun: hold: namespace of pid $$, tap0 10.77.0.1/24"
            while [ ! -e "$1/stop" ]; do sleep 2; done
            echo "dryrun: hold: ended"' sh "$S"
        ;;
    up)
        [ -f "$DISK" ] || fail "no $DISK: build first"
        rm -f "$S/swap.img"
        if [ "$SWAP_GIB" -gt 0 ]; then
            truncate -s $((SWAP_GIB * 1024 + 2))M "$S/swap.img"
            printf 'label: gpt\nstart=2048, size=%d, type=swap\n' $((SWAP_GIB * 1024 * 2048)) |
                sfdisk -q "$S/swap.img" || fail "sfdisk failed"
            mkswap -q -L swap -o 1048576 "$S/swap.img" $((SWAP_GIB * 1048576)) || fail "mkswap failed"
        fi
        boot
        ;;
    in)
        shift
        ns env RACH2_MACHINE_ADDRESS=$GUEST RACH2_MACHINE_KEY="$PWD/krffs/rach2_demo_ed25519" "$@"
        ;;
    reboot)
        p=$(cat "$S/guest/pid")
        ns ssh -i krffs/rach2_demo_ed25519 -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
            -o StrictHostKeyChecking=no "root@$GUEST" 'sync; setsid sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &'
        echo "dryrun: reboot asked at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
        i=0
        while kill -0 "$p" 2> /dev/null; do
            i=$((i + 1))
            [ $i -lt 300 ] || fail "QEMU still runs 300 s after the reboot"
            sleep 1
        done
        boot
        echo "dryrun: answered at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
        ;;
    down)
        [ ! -s "$S/guest/pid" ] || ! kill -0 "$(cat "$S/guest/pid")" 2> /dev/null || desktop stop
        : > "$S/stop"
        i=0
        while [ -s "$S/ns.pid" ] && kill -0 "$(cat "$S/ns.pid")" 2> /dev/null && [ $i -lt 10 ]; do
            sleep 1
            i=$((i + 1))
        done
        rm -rf "$S/guest" "$S/swap.img" "$S/ns.pid" "$S/stop" "$S/empty"
        ;;
    *)
        echo "usage: dryrun.sh build|hold|up|in CMD...|reboot|down" >&2
        exit 2
        ;;
esac
