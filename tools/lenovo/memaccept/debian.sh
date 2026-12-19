#!/bin/sh
# debian.sh: a Debian 13 guest under QEMU that accept.sh can run every case
# against as on the Lenovo's Debian, the reference for Rach2's figures: an
# overlay of the graphics tests' prepared image and a disk that is its swap.
#
#   sh debian.sh up DIR [MEMORY [SWAP [PORT [CPUS]]]]
#   sh debian.sh down DIR
#
# up makes DIR, which must not exist, boots an overlay of the image that
# `sh tests/graphics/debian-ref/debian-ref.sh prepare` keeps in
# build/cache/debian-ref of the main clone, or in DEBIAN_REF_CACHE, with
# MEMORY MiB (4096 unless given) and CPUS processors (4), forwards
# 127.0.0.1:PORT (2223) to its SSH, lets root in with the image's own key,
# which DIR/key keeps, makes the second disk, of SWAP MiB (4096), a swap area
# labelled swap and turns it on with Debian's defaults, and returns with the
# guest running; its console goes to DIR/console.log. down powers it off and
# removes DIR. The guest has a VGA device, since GRUB's graphical terminal
# resets a machine that has none.
#
#   sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -u - -d /var/tmp \
#       -k DIR/key -p 2223 127.0.0.1

set -eu
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../../.." && pwd)
M=$(cd "$(git -C "$T" rev-parse --git-common-dir)/.." && pwd)
C=${DEBIAN_REF_CACHE:-$M/build/cache/debian-ref}

usage()
{
    echo 'usage: debian.sh up DIR [MEMORY [SWAP [PORT [CPUS]]]]' >&2
    echo '       debian.sh down DIR' >&2
    exit 2
}

[ $# -ge 2 ] || usage
cmd=$1 dir=$2
port=$(cat "$dir/port" 2> /dev/null || echo "${5:-2223}")
g() { ssh -i "$dir/key" -p "$port" -o BatchMode=yes -o ConnectTimeout=5 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null "$@"; }

case $cmd in
    down)
        [ $# -eq 2 ] || usage
        g root@127.0.0.1 'systemctl poweroff' < /dev/null > /dev/null 2>&1 || :
        pid=$(cat "$dir/qemu.pid" 2> /dev/null || :)
        i=0
        while [ -n "$pid" ] && kill -0 "$pid" 2> /dev/null && [ $i -lt 60 ]; do
            sleep 1
            i=$((i + 1))
        done
        [ -z "$pid" ] || kill "$pid" 2> /dev/null || :
        rm -rf "$dir"
        ;;
    up)
        [ $# -le 6 ] || usage
        memory=${3:-4096} swap=${4:-4096} cpus=${6:-4}
        case $memory$swap$port$cpus in *[!0-9]*) usage ;; esac
        [ -f "$C/prepared.qcow2" ] || { echo "debian: no $C/prepared.qcow2; run debian-ref.sh prepare" >&2; exit 1; }
        [ ! -e "$dir" ] || { echo "debian: $dir exists" >&2; exit 1; }
        mkdir -p "$dir"
        echo "$port" > "$dir/port"
        cp "$C/id_ed25519" "$dir/key"
        chmod 600 "$dir/key"
        qemu-img create -q -f qcow2 -F qcow2 -b "$C/prepared.qcow2" "$dir/root.qcow2"
        truncate -s "${swap}M" "$dir/swap.raw"
        accel='-accel tcg -cpu max'
        [ -w /dev/kvm ] && accel='-accel kvm -cpu host'
        # shellcheck disable=SC2086 # accel is words
        qemu-system-x86_64 $accel -smp "$cpus" -m "${memory}M" -machine q35 -nodefaults -no-reboot \
            -device VGA -display none -device virtio-rng-pci \
            -drive file="$dir/root.qcow2",if=virtio,format=qcow2 \
            -drive file="$dir/swap.raw",if=virtio,format=raw \
            -netdev user,id=n0,hostfwd=tcp:127.0.0.1:"$port"-:22 -device virtio-net-pci,netdev=n0 \
            -serial file:"$dir/console.log" -monitor none -daemonize -pidfile "$dir/qemu.pid"
        i=0
        until g gfx@127.0.0.1 true < /dev/null 2> /dev/null; do
            i=$((i + 1))
            [ $i -lt 120 ] || { echo "debian: no SSH in 240 s; see $dir/console.log" >&2; exit 1; }
            sleep 2
        done
        g gfx@127.0.0.1 'sudo install -d -m 700 /root/.ssh && sudo tee /root/.ssh/authorized_keys > /dev/null' \
            < "$C/id_ed25519.pub"
        g root@127.0.0.1 'mkswap -L swap /dev/vdb > /dev/null && swapon /dev/vdb && tail -n +2 /proc/swaps' < /dev/null
        echo "debian: up on port $port; root's key $dir/key"
        ;;
    *) usage ;;
esac
