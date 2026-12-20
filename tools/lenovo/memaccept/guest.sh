#!/bin/sh
# guest.sh: a QEMU guest that accept.sh can run cases 2 to 5 against, off the
# Lenovo: the tree's kernel with the os-real image as its root, a disk whose
# first partition is an ext2 volume mounted at /data and whose second is a
# swap area, and SSH on a port of the host.
#
#   sh guest.sh up DIR [MEMORY [SWAP [PORT [CPUS]]]]
#   sh guest.sh reboot DIR
#   sh guest.sh check DIR
#   sh guest.sh down DIR
#
# up makes DIR, which must not exist, writes DIR/disk.img, boots the guest
# with MEMORY MiB (1024 unless given) and a swap area of SWAP MiB (2048),
# forwards 127.0.0.1:PORT (2222) to its SSH, gives it CPUS processors (4),
# logs in as root on the serial console with the clone's demo password and
# starts dropbear, since os-real's init runs no SSH server, mounts /data,
# turns the swap area on, and returns with the guest running; its console
# goes to DIR/console.log. reboot powers it off and boots it again on the
# same disk, as case 4's last part needs. check powers it off and checks
# /data's volume with `e2fsck -fn`, changing nothing, and exits with
# e2fsck's status; DIR stays. down powers the guest off and removes DIR.
# Build the kernel and the image first with
# `make ARCH=x86_64 os-real-image`, or ARCH=i686 for that architecture;
# KERNEL names another kernel to boot with the tree's image.
# Under KVM the guest's processor is the host's with an invariant TSC, which
# the big lock's measurement needs, or CPU, QEMU's -cpu, when given, such as
# `host,invtsc=on,avx512f=off,pku=off` for the Lenovo's floating-point state;
# under TCG its holds read 0. Root logs in
# with the clone's key, krffs/rach2_demo_ed25519:
#
#   sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -c 2,3,4,5 \
#       -k krffs/rach2_demo_ed25519 -p 2222 127.0.0.1

set -eu
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../../.." && pwd)
ARCH=${ARCH:-x86_64}
KEY=$T/krffs/rach2_demo_ed25519

usage()
{
    echo 'usage: guest.sh up DIR [MEMORY [SWAP [PORT [CPUS]]]]' >&2
    echo '       guest.sh reboot DIR' >&2
    echo '       guest.sh check DIR' >&2
    echo '       guest.sh down DIR' >&2
    exit 2
}

[ $# -ge 2 ] || usage
cmd=$1 dir=$2
port=$(cat "$dir/port" 2> /dev/null || echo "${5:-2222}")
g() { ssh -i "$KEY" -p "$port" -o BatchMode=yes -o ConnectTimeout=5 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"; }

# stop: power the guest off, QEMU after 20 s if the guest does not, and end
# the console's helpers.
stop()
{
    g 'sync; poweroff -f' > /dev/null 2>&1 || :
    pid=$(cat "$dir/qemu.pid" 2> /dev/null || :)
    i=0
    while [ -n "$pid" ] && kill -0 "$pid" 2> /dev/null && [ $i -lt 20 ]; do
        sleep 1
        i=$((i + 1))
    done
    [ -z "$pid" ] || ! kill -0 "$pid" 2> /dev/null || kill "$pid"
    for f in reader.pid holder.pid; do
        p=$(cat "$dir/$f" 2> /dev/null || :)
        [ -z "$p" ] || kill "$p" 2> /dev/null || :
    done
    rm -f "$dir/serial.in" "$dir/serial.out" "$dir/qemu.pid" "$dir/reader.pid" "$dir/holder.pid"
}

# expect TEXT: wait up to 120 s for TEXT at the console's end.
expect()
{
    i=0
    until tail -c 200 "$dir/console.log" | tr -d '\r' | grep -q "$1"; do
        i=$((i + 1))
        [ $i -lt 240 ] || {
            echo "guest: no \"$1\" on the console in 120 s; see $dir/console.log" >&2
            exit 1
        }
        sleep 0.5
    done
}

# boot: start QEMU on DIR/disk.img with the memory, swap and processors in
# DIR/config, log in on the console, start dropbear, mount /data and turn
# swap on.
boot()
{
    read -r memory swap cpus < "$dir/config"
    case $ARCH in
        x86_64) qemu=qemu-system-x86_64 build=$T/build/x86_64 ;;
        i686) qemu=qemu-system-i386 build=$T/build ;;
        *) usage ;;
    esac
    kernel=${KERNEL:-$build/rach2/kernel} image=$build/images/os-real.krffs
    [ -f "$kernel" ] && [ -f "$image" ] || {
        echo "guest: no $kernel or $image; build them with make ARCH=$ARCH os-real-image" >&2
        exit 1
    }
    # The serial port is a pair of FIFOs: what the guest prints is added to
    # console.log, and a holder keeps the input open between the lines typed.
    mkfifo "$dir/serial.in" "$dir/serial.out"
    accel='-accel tcg -cpu max'
    [ -r /dev/kvm ] && [ -w /dev/kvm ] && accel="-accel kvm -cpu ${CPU:-host,invtsc=on}"
    # shellcheck disable=SC2086 # accel is two options
    $qemu $accel -m "$memory" -smp "$cpus" -kernel "$kernel" -initrd "$image" \
        -drive "file=$dir/disk.img,format=raw,if=ide,index=0,media=disk" \
        -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22" -device virtio-net-pci,netdev=n0 \
        -display none -chardev "pipe,id=s0,path=$dir/serial" -serial chardev:s0 \
        -pidfile "$dir/qemu.pid" -daemonize
    # Neither helper keeps the caller's output open, so that a pipe from up
    # ends.
    echo "guest: boot at $(date '+%Y-%m-%d %H:%M:%S %z')" >> "$dir/console.log"
    cat "$dir/serial.out" >> "$dir/console.log" 2> /dev/null < /dev/null &
    echo $! > "$dir/reader.pid"
    sleep 86400 > "$dir/serial.in" 2> /dev/null &
    echo $! > "$dir/holder.pid"
    expect 'login: *$'
    printf 'root\r' > "$dir/serial.in"
    expect 'assword: *$'
    printf '%s\r' "$(cat "$T/krffs/rach2_demo_password")" > "$dir/serial.in"
    expect '# *$'
    printf 'mkdir -p /etc/dropbear && /bin/dropbearmulti dropbear -R -p 22\r' > "$dir/serial.in"
    i=0
    until g true 2> /dev/null; do
        i=$((i + 1))
        [ $i -lt 120 ] || {
            echo "guest: no SSH in 120 s; see $dir/console.log" >&2
            exit 1
        }
        sleep 1
    done
    g 'mkdir -p /data && mount -t ext2 /dev/disk0p1 /data && mkdir -p /data/trial && swapon /dev/disk0p2 && cat /proc/swaps'
    echo "guest: up on port $port, $memory MiB, $cpus processors, swap $swap MiB, $(echo "$accel" | cut -d' ' -f2)"
}

case $cmd in
    down)
        [ $# -eq 2 ] || usage
        stop
        rm -rf "$dir"
        echo "guest: down"
        ;;
    reboot)
        [ $# -eq 2 ] && [ -f "$dir/config" ] || usage
        stop
        boot
        ;;
    check)
        [ $# -eq 2 ] && [ -f "$dir/disk.img" ] || usage
        stop
        # shellcheck source=SCRIPTDIR/../../setup/e2fsprogs_path.sh
        . "$T/tools/setup/e2fsprogs_path.sh"
        # e2fsck takes io options after a question mark: the partition's
        # offset in the disk.
        e2fsck -fn "$dir/disk.img?offset=1048576"
        ;;
    up)
        [ $# -le 6 ] || usage
        mkdir "$dir"
        dir=$(cd "$dir" && pwd)
        echo "$port" > "$dir/port"
        echo "${3:-1024} ${4:-2048} ${6:-4}" > "$dir/config"
        swap=${4:-2048}
        chmod 600 "$KEY"
        # The disk: an MBR whose first partition, 1 GiB from 1 MiB, holds
        # ext2 and whose second, after it, a swap area that mkswap writes on
        # the host, since the kernel takes no raw write of a partition.
        make -s -C "$T" build/tools/image/mkmbr
        # shellcheck source=SCRIPTDIR/../../setup/e2fsprogs_path.sh
        . "$T/tools/setup/e2fsprogs_path.sh"
        disk=$dir/disk.img
        dd if=/dev/zero of="$disk" bs=1048576 count=0 seek=$((1026 + swap)) 2> /dev/null
        "$T/build/tools/image/mkmbr" --lba "$disk" 2048:2097152:83 2099200:$((swap * 2048)):82
        mke2fs -q -F -t ext2 -b 4096 -E offset=1048576 "$disk" 262144
        mkswap -q -o $((2099200 * 512)) "$disk" $((swap * 1024)) > /dev/null
        : > "$dir/console.log"
        boot
        ;;
    *) usage ;;
esac
