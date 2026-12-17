#!/bin/sh
#
# run.sh: one boot of the receive-hold load (dev-log/92-apps/rxhold.md).
#
#   sh dev-log/92-apps/rxhold/run.sh [-k KERNEL] [-c CHUNK] [-p CPUS -s SPINNERS -n NICE]
#       OUT [canary] GROUP...
#
# Rach2 x86-64 boots under KVM with four processors, 4 GiB and a
# virtio-net-pci card on passt, whose gateway 10.0.2.2 is the host's
# loopback. Its process 1 is rxload, which makes the connections GROUP...
# (WORKERS:CONNECTIONS:BYTES) to server.py on the host and powers the
# machine off. The console goes to OUT/console.log, the server's, passt's
# and QEMU's messages beside it; OUT is kept. KERNEL is the kernel to boot,
# build/x86_64/rach2/kernel by default, with rxprof.patch applied for the
# pass records; CHUNK is the server's write size (65536). With -p, QEMU runs
# on the host CPUs CPUS (taskset's list) at nice NICE (5), beside SPINNERS
# (4) CPU-only competitors on the same CPUs, which makes the host stop the
# guest's processors in the middle of the receive handler.
#
# Needs `make ARCH=x86_64` built (the krffs tools and musl) in this clone,
# or in the clone RXHOLD_TREE names, passt on PATH or in RXHOLD_PASST, QEMU,
# python3 and cc.
set -eu
repo=$(cd "$(dirname "$0")/../../.." && pwd)
here="$repo/dev-log/92-apps/rxhold"
tree=${RXHOLD_TREE:-$repo}
kernel="$tree/build/x86_64/rach2/kernel" chunk=65536 cpus= spinners=4 nice=5
while getopts k:c:p:s:n: opt; do
    case $opt in
    k) kernel=$OPTARG ;;
    c) chunk=$OPTARG ;;
    p) cpus=$OPTARG ;;
    s) spinners=$OPTARG ;;
    n) nice=$OPTARG ;;
    *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -ge 2 ] || { echo "rxhold: usage: run.sh [options] OUT GROUP..." >&2; exit 2; }
out=$1
shift
passt=${RXHOLD_PASST:-$(command -v passt || true)}
[ -n "$passt" ] || { echo "rxhold: no passt; set RXHOLD_PASST" >&2; exit 1; }
port=${RXHOLD_PORT:-5555}

pids= work=
cleanup() {
    [ -z "$pids" ] || kill $pids 2>/dev/null || true
    wait 2>/dev/null || true
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$out" "$repo/build/tmp"
work=$(mktemp -d "$repo/build/tmp/rach2-rxhold.XXXXXX")

# The guest: rxload as /sbin/init in a RAM image of 4 MiB.
TMPDIR="$work" RACH2_ARCH=x86_64 "$tree/vendor/musl/muslgcc" -O2 -Wall -Wextra -static \
    -Wl,-z,noexecstack "$here/rxload.c" -o "$work/rxload"
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\ntext 0644 /rxload.args 10.0.2.2 %s %s\n' \
    "$work/rxload" "$port" "$*" > "$work/rxload.manifest"
dd if=/dev/zero of="$work/rxload.krffs" bs=1048576 count=4 2>/dev/null
"$tree/build/krffs/mkfs.krffs" "$work/rxload.krffs" >/dev/null
"$tree/build/krffs/stageimage.krffs" "$work/rxload.manifest" "$work/rxload.krffs" >/dev/null

python3 -I "$here/server.py" "$port" "$chunk" > "$out/server.log" 2>&1 &
pids="$pids $!"
"$passt" -f -1 -q -s "$work/sock" -a 10.0.2.15 -n 24 -g 10.0.2.2 > "$out/passt.log" 2>&1 &
pids="$pids $!"
i=0
while [ ! -S "$work/sock" ] && [ $i -lt 100 ]; do
    sleep 0.1
    i=$((i + 1))
done
wrap=
if [ -n "$cpus" ]; then
    cc -O0 -o "$work/spin" "$here/spin.c"
    i=0
    while [ $i -lt "$spinners" ]; do
        taskset -c "$cpus" "$work/spin" &
        pids="$pids $!"
        i=$((i + 1))
    done
    wrap="taskset -c $cpus nice -n $nice"
fi
status=0
# shellcheck disable=SC2086
$wrap qemu-system-x86_64 -accel kvm -cpu host -m 4G -smp 4 -display none -no-reboot \
    -kernel "$kernel" -initrd "$work/rxload.krffs" -append console=ttyS0 \
    -netdev stream,id=n,server=off,addr.type=unix,addr.path="$work/sock" \
    -device virtio-net-pci,netdev=n -serial file:"$out/console.log" -monitor none \
    > "$out/qemu.log" 2>&1 || status=$?
echo "rxhold: result: qemu exit $status, $(grep -a -c 'rxprof: pass' "$out/console.log" || true) long passes"
if grep -a -q 'RXLOAD DONE' "$out/console.log"; then
    python3 -I "$here/stats.py" "$out/console.log"
fi
exit "$status"
