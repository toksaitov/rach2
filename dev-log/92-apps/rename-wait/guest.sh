#!/bin/sh
#
# guest.sh: run one installed system in QEMU on Rach2 or on NixOS's Linux.
#
# Usage: guest.sh start DIR rach2|linux KERNEL [WORD...]
#        guest.sh restart DIR
#        guest.sh ssh DIR [COMMAND...]
#        guest.sh flush DIR MICROSECONDS
#        guest.sh stop DIR
#
# DIR holds the machine: `disk.qcow2`, which the caller makes as an overlay of
# a disk of tests/system/systemd/mkdisk.sh, `swap.disk`, whose first partition
# is swap labelled `swap`, and what this script puts beside them. KERNEL is a
# Rach2 kernel, or for `linux` a directory that nix-build made of
# nix/reference/installed.nix. Each WORD goes on the kernel's line. `start`
# returns once every unit has started, and `restart` stops the guest and starts
# it again in the same way, with nothing in its caches. `flush` sets what each flush of the disk
# costs from then on, 0 at the start, by flushcost.so, which FLUSHCOST_SO
# names. KEY names root's private key. The guest has 4 processors, 8 GiB and
# no screen, and its network is QEMU's own.
set -eu
command=${1:?usage: guest.sh start|restart|ssh|flush|stop DIR ...} dir=$(cd "$2" && pwd)
shift 2

guest()
{
    ssh -F /dev/null -i "$KEY" -p "$(cat "$dir/port")" -o StrictHostKeyChecking=no \
        -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=5 root@127.0.0.1 "$@"
}

case $command in
restart)
    sh "$0" stop "$dir"
    # shellcheck disable=SC2046
    exec sh "$0" start "$dir" $(cat "$dir/start")
    ;;
start)
    echo "$*" > "$dir/start"
    kind=$1 kernel=$2
    shift 2
    line="rach2.rootimage=GPTID=6e697873-7973-4d31-8000-000000000001,1:/nixos/root.ext2 rach2.desktop=console $*"
    if [ "$kind" = linux ]; then
        boot="-kernel $kernel/bzImage -initrd $kernel/initrd"
        line="console=ttyS0,115200n8 $line"
    else
        boot="-kernel $kernel"
    fi
    python3 -I -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])' > "$dir/port"
    echo 0 > "$dir/flush"
    # shellcheck disable=SC2086
    LD_PRELOAD=$FLUSHCOST_SO FLUSHCOST=$dir/flush setsid qemu-system-x86_64 -nodefaults -display none \
        -accel kvm -cpu host -m 8G -smp 4 -no-reboot $boot -append "$line" \
        -drive "file=$dir/disk.qcow2,format=qcow2,if=virtio,cache=writeback,aio=threads" \
        -drive "file=$dir/swap.disk,format=raw,if=virtio" \
        -device virtio-vga,xres=1366,yres=768 -device virtio-rng-pci \
        -nic "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:$(cat "$dir/port")-:22" \
        -serial "file:$dir/serial.log" -monitor none > "$dir/qemu.log" 2>&1 < /dev/null &
    echo $! > "$dir/pid"
    n=0
    until guest true < /dev/null 2> /dev/null; do
        kill -0 "$(cat "$dir/pid")" || { cat "$dir/qemu.log"; exit 1; }
        n=$((n + 1))
        [ $n -lt 90 ] || { echo "guest: no answer; see $dir/serial.log" >&2; exit 1; }
        sleep 1
    done
    guest 'systemctl is-system-running --wait; systemctl --failed --no-legend; uname -srv' < /dev/null || true
    ;;
ssh) guest "$@" ;;
flush) echo "$1" > "$dir/flush" ;;
stop)
    pid=$(cat "$dir/pid")
    guest 'cd /data/bench && sh desk.sh down; poweroff' < /dev/null > /dev/null 2>&1 || true
    n=0
    while kill -0 "$pid" 2> /dev/null; do
        n=$((n + 1))
        [ $n -lt 60 ] || { echo "guest: ended by force" >&2; kill "$pid"; exit 1; }
        sleep 1
    done
    ;;
*) exit 2 ;;
esac
