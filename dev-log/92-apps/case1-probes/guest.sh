#!/bin/sh
# guest.sh VERB: task 6762's stand-in for the Lenovo in QEMU, from a worktree
# on the testing host: the installed system of task 6634's dry run
# (build/nix/memaccept.disk of the main checkout, its data partition and its
# swap partition) on an AHCI disk, as the Lenovo's disk is, with 16 GiB on
# four processors, at 10.77.0.2 on a tap of a network namespace of this
# user's, so that memaccept's probes reach it as they reach the Lenovo, and
# QEMU's gdb stub on the namespace's 127.0.0.1, port 1234.
#
#   hold      make the namespace and its tap, 10.77.0.1/24, and keep them
#             until `down`
#   up        a new overlay of the disk and a boot of KERNEL, the worktree's
#             x86-64 kernel unless given; the guest's console goes to
#             serial.log
#   in CMD    run CMD in the namespace, with RACH2_MACHINE_ADDRESS and
#             RACH2_MACHINE_KEY naming the guest and root's key there
#   g CMD     run CMD as root on the guest
#   snap      one snapshot of every thread by gdb (snap.py),
#             with THREADS_NAMES from the environment, to stdout
#   down      stop the guest, end the holder, and remove the overlay
#
# Everything is in build/tmp/6762/guest of the worktree.

set -u
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
main=$(cd "$(git -C "$tree" rev-parse --git-common-dir)/.." && pwd)
S=$tree/build/tmp/6762/guest
DISK=${DISK:-$main/build/nix/memaccept.disk}
KERNEL=${KERNEL:-$tree/build/x86_64/rach2/kernel}
KEY=$main/krffs/rach2_demo_ed25519
TAP_MAC=52:54:00:6d:61:01
GUEST=10.77.0.2
mkdir -p "$S"

fail()
{
    echo "guest: $*" >&2
    exit 1
}

# ns CMD: CMD in the holder's namespaces, of users, the network and mounts,
# as the namespace's root, with this user's groups, kvm among them.
ns()
{
    [ -s "$S/ns.pid" ] && kill -0 "$(cat "$S/ns.pid")" 2> /dev/null || fail "no holder: run hold first"
    nsenter --preserve-credentials -U -n -m --wd="$PWD" -t "$(cat "$S/ns.pid")" "$@"
}

g()
{
    ns ssh -i "$KEY" -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=5 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no "root@$GUEST" "$@"
}

case ${1:-} in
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
        echo "guest: hold: namespace of pid $$, tap0 10.77.0.1/24"
        while [ ! -e "$1/stop" ]; do sleep 2; done
        echo "guest: hold: ended"' sh "$S"
    ;;
up)
    [ -f "$DISK" ] || fail "no $DISK"
    [ -f "$KERNEL" ] || fail "no $KERNEL"
    ! { [ -s "$S/qemu.pid" ] && kill -0 "$(cat "$S/qemu.pid")" 2> /dev/null; } || fail "the guest runs"
    rm -f "$S/disk.qcow2"
    qemu-img create -q -f qcow2 -F raw -b "$DISK" "$S/disk.qcow2" || fail "no overlay"
    sha256sum "$KERNEL" > "$S/kernel.sha256"
    : > "$S/serial.log"
    # The disk is on AHCI, as on the Lenovo; its GUID names the root image.
    ns qemu-system-x86_64 -nodefaults -display none -accel kvm -cpu host,invtsc=on -m 16G -smp 4 \
        -kernel "$KERNEL" -no-reboot \
        -append "rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2 rach2.ifaddr=52:54:00:12:34:56,10.0.2.15/24,10.0.2.2 rach2.ifaddr=$TAP_MAC,$GUEST/24 ${WORDS:-}" \
        -drive "file=$S/disk.qcow2,format=qcow2,if=none,id=d0,cache=unsafe" -device ahci,id=ahci \
        -device ide-hd,drive=d0,bus=ahci.0 \
        -device virtio-vga,xres=1366,yres=768 -device virtio-rng-pci \
        -nic user,model=virtio-net-pci,mac=52:54:00:12:34:56 \
        -netdev tap,id=t0,ifname=tap0,script=no,downscript=no -device virtio-net-pci,netdev=t0,mac=$TAP_MAC \
        -qmp "unix:$S/qmp,server=on,wait=off" -gdb tcp:127.0.0.1:1234 \
        -serial "file:$S/serial.log" -pidfile "$S/qemu.pid" -daemonize || fail "QEMU did not start"
    i=0
    until g true < /dev/null 2> /dev/null; do
        i=$((i + 1))
        [ $i -lt 120 ] || fail "no SSH 240 s after the start; see $S/serial.log"
        sleep 2
    done
    g 'systemctl is-system-running --wait; cat /proc/version; cat /proc/swaps; df -h /data | tail -1'
    echo "guest: up at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
    ;;
in)
    shift
    ns env RACH2_MACHINE_ADDRESS=$GUEST RACH2_MACHINE_KEY="$KEY" "$@"
    ;;
g)
    shift
    g "$@"
    ;;
snap)
    ns gdb -batch -nx -ex 'set pagination off' -ex 'target remote 127.0.0.1:1234' \
        -x "$here/snap.py" "${KERNEL}.debug" 2>&1
    ;;
down)
    p=$(cat "$S/qemu.pid" 2> /dev/null || :)
    if [ -n "$p" ] && kill -0 "$p" 2> /dev/null; then
        g 'sync; poweroff -f' > /dev/null 2>&1 < /dev/null || :
        i=0
        while kill -0 "$p" 2> /dev/null && [ $i -lt 20 ]; do
            sleep 1
            i=$((i + 1))
        done
        ! kill -0 "$p" 2> /dev/null || kill "$p"
    fi
    : > "$S/stop"
    i=0
    while [ -s "$S/ns.pid" ] && kill -0 "$(cat "$S/ns.pid")" 2> /dev/null && [ $i -lt 10 ]; do
        sleep 1
        i=$((i + 1))
    done
    rm -rf "$S/disk.qcow2" "$S/ns.pid" "$S/stop" "$S/empty" "$S/qemu.pid" "$S/qmp"
    ;;
*)
    echo "usage: guest.sh hold|up|in CMD...|g CMD|snap|down" >&2
    exit 2
    ;;
esac
