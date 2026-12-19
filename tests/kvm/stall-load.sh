#!/bin/sh
# stall-load.sh: run the stall load of stall-load.c on one kernel in QEMU and
# keep its readings: the host's view of SSH, the guest's counts and the
# kernel's log.
#
# Usage: [ARCH=x86_64] tests/kvm/stall-load.sh [KERNEL]
#
# ARCH is i686, the default, or x86_64. KERNEL is the kernel to boot, this
# tree's own by default, which make then builds; the RAM root, the data disk
# and the probe always come from this tree. The environment may set:
#
#   STALL_MEMORY    MiB of guest memory, 512
#   STALL_CPUS      processors, 4
#   STALL_BASELINE  seconds of SSH alone before the load, 30
#   STALL_HOLD      seconds the load is held at its floor, 120
#   STALL_FLOOR     the memory left free or in file pages, in 64ths, 3
#   STALL_ACCEL     kvm or tcg; kvm when /dev/kvm can be opened
#   STALL_BUILD     0 to boot what is built without running make
#
# The guest's log goes where the Lenovo's goes: to no serial port, and to
# netconsole, here the probe's UDP port; the console is a virtio port, which
# takes the log too. The evidence goes to build/runs/stall-load-ARCH-STAMP/:
# console.log, the console with the load's records and the kernel's log;
# netconsole.log; probe.log, the host's record; ssh.log, the SSH clients'
# errors; qemu.log; and summary.txt, which is also printed.

set -eu
cd "$(dirname "$0")/../.."
arch=${ARCH:-i686}
case "$arch" in
    i686) build=build qemu=qemu-system-i386 ;;
    x86_64) build=build/x86_64 qemu=qemu-system-x86_64 ;;
    *)
        echo "stall-load: unknown ARCH $arch" >&2
        exit 2
        ;;
esac
memory=${STALL_MEMORY:-512}
cpus=${STALL_CPUS:-4}
baseline=${STALL_BASELINE:-30}
hold=${STALL_HOLD:-120}
floor=${STALL_FLOOR:-3}
image=$build/images/stall-load.krffs
disk=$build/images/stall-load.disk
probe=build/tests/kvm/stall-probe
kernel=${1:-$build/rach2/kernel}
accel=${STALL_ACCEL:-}
if [ -z "$accel" ]; then
    accel=tcg
    if [ -r /dev/kvm ] && [ -w /dev/kvm ]; then
        accel=kvm
    fi
fi
cpu=max
if [ "$accel" = kvm ]; then
    cpu=host
fi

work=
qemu_pid=
watch_pid=
finish()
{
    rc=$?
    trap - EXIT INT TERM
    [ -z "$watch_pid" ] || kill "$watch_pid" 2> /dev/null || :
    if [ -n "$qemu_pid" ]; then
        kill "$qemu_pid" 2> /dev/null || :
        wait "$qemu_pid" 2> /dev/null || :
    fi
    [ -z "$work" ] || rm -rf "$work"
    exit "$rc"
}
trap finish EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if [ "${STALL_BUILD:-1}" != 0 ]; then
    if [ $# -eq 0 ]; then
        make ARCH="$arch" "$kernel" "$image" "$disk" "$probe"
    else
        make ARCH="$arch" "$image" "$disk" "$probe"
    fi
fi
for file in "$kernel" "$image" "$disk" "$probe"; do
    if [ ! -f "$file" ]; then
        echo "stall-load: missing $file" >&2
        exit 1
    fi
done
mkdir -p build/tmp build/runs
work=$(mktemp -d "${TMPDIR:-$PWD/build/tmp}/rach2-stall-load.XXXXXX")
evidence=build/runs/stall-load-$arch-$(date +%Y%m%d-%H%M%S)
mkdir -p "$evidence"
qemu-img create -q -f qcow2 -b "$PWD/$disk" -F raw "$work/data.qcow2"
ssh-keygen -q -t ed25519 -N '' -C stall-load -f "$work/key"
key=$(cut -d ' ' -f 2 "$work/key.pub")
ports=$("$probe" -f)
port=${ports% *}
udp=${ports#* }
echo "stall-load: $arch, $kernel, $memory MiB, $cpus processors, $accel, port $port"
echo "stall-load: evidence in $evidence"

# The guest writes its data disk through an overlay that the run removes;
# with cache=unsafe the host keeps the load's rewrites of the same regions
# in its own cache. `rach2.i915fake` binds the driver of the Lenovo's HD 4400
# to QEMU's edu device, so that the load's i915 objects are the Lenovo's.
"$qemu" -accel "$accel" -cpu "$cpu" -smp "$cpus" -m "${memory}M" -nodefaults -no-reboot \
    -display none -monitor none -kernel "$kernel" -initrd "$image" \
    -append "console=vport0p1 netconsole=6665@10.0.2.15/,$udp@10.0.2.2/52:55:0a:00:02:02 \
rach2.i915fake stall.key=$key stall.baseline=$baseline stall.hold=$hold stall.floor=$floor" \
    -chardev "file,id=console,path=$evidence/console.log" \
    -device virtio-serial-pci -device virtserialport,chardev=console \
    -drive "file=$work/data.qcow2,format=qcow2,if=none,id=data,cache=unsafe" \
    -device virtio-blk-pci,drive=data \
    -netdev "user,id=net,hostfwd=tcp:127.0.0.1:$port-:22" -device virtio-net-pci,netdev=net \
    -device virtio-gpu-pci -device edu > "$evidence/qemu.log" 2>&1 &
qemu_pid=$!

# The probe ends at the guest's status, at QEMU's exit, or when the load has
# run far past its length, as a machine that never answers again would.
"$probe" -p "$port" -i "$work/key" -c "$evidence/console.log" -e "$evidence/ssh.log" \
    -n "$udp" -N "$evidence/netconsole.log" -q "$qemu_pid" -t $((baseline + hold + 900)) \
    > "$evidence/probe.log"

# The guest restarts after its status, which ends QEMU; one that has not
# ended a minute later is stuck and is stopped.
(
    sleeper=
    trap '[ -z "$sleeper" ] || kill "$sleeper" 2> /dev/null; exit 0' TERM
    sleep 60 &
    sleeper=$!
    wait "$sleeper" && kill "$qemu_pid" 2> /dev/null
) &
watch_pid=$!
ended=stopped
if wait "$qemu_pid"; then
    ended=exited
fi
qemu_pid=
kill "$watch_pid" 2> /dev/null || :
watch_pid=

{
    echo "stall-load: $arch, $kernel, $memory MiB, $cpus processors, $accel; qemu $ended"
    grep '^stall-probe: result: ' "$evidence/probe.log" || :
    tr -d '\r' < "$evidence/console.log" |
        grep -E '^stall-load: (memory|files|grown|grow longest|hold longest|died|count|status) ' || :
} > "$evidence/summary.txt"
cat "$evidence/summary.txt"
echo "stall-load: evidence in $evidence"
tr -d '\r' < "$evidence/console.log" | grep -q '^stall-load: status 0$'
