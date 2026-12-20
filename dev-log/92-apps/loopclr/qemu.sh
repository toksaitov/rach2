#!/bin/sh
# qemu.sh KERNEL DISK PROBE IMAGES OUT [ROWS]: task 6675's reproduction of
# loopdevprobe's native rows on the GNU root with udevd running. Boot KERNEL
# under KVM on a throwaway overlay of DISK, os-real-gnu.ext2 of KERNEL's
# architecture behind an MBR whose one partition starts at 1 MiB, as
# gnu-test.disk is made (tests/system/suites.mk), wait for SSH and for
# systemd-udevd, which rach2-desktop starts at boot, copy in PROBE and the
# three images of IMAGES (build/tests/system/loopdev), and run each row of
# ROWS ("ext2 vfat") COUNT times (50) as tests/native/probes.cases runs it
# under etude-guest: in a workspace of its own holding the images as
# loopdev-fat, loopdev-ext2 and loopdev-krffs, in a mount namespace of its
# own with a tmpfs of 20 MiB on `tmpfs`, as `loopdevprobe ROW images=tmpfs
# mount=l ro=r copy=copy`. Each run's line goes to OUT/rows.txt as
# `ROW I: LINE`; the guest powers off at the end. With TRACE=N, the last N
# lines of the kernel's log after each failed run go to OUT/fail-ROW-I.txt;
# with CLR=1 and a kernel of trace.patch, each LOOP_CLR_FD's line of the log,
# with the openers it found, goes to OUT/clr.txt.
# QEMU is qemu-system-x86_64 for an x86-64 kernel and qemu-system-i386 for
# an i686 one, as ARCH says (x86_64), with MEM of memory (6G).
set -eu

[ $# -ge 5 ] || { echo 'usage: qemu.sh KERNEL DISK PROBE IMAGES OUT [ROWS]' >&2; exit 2; }
abs() { (cd "$(dirname "$1")" && echo "$PWD/$(basename "$1")"); }
kernel=$(abs "$1") disk=$(abs "$2") probe=$(abs "$3") images=$(abs "$4")
rows=${6:-ext2 vfat} count=${COUNT:-50} port=${PORT:-26675}
mkdir -p "$5"
out=$(abs "$5")
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
key=$tree/krffs/rach2_demo_ed25519
case ${ARCH:-x86_64} in
x86_64) qemu_bin=qemu-system-x86_64 ;;
i686) qemu_bin=qemu-system-i386 ;;
*) echo "qemu.sh: ARCH=$ARCH: not x86_64 or i686" >&2; exit 2 ;;
esac
work='' qemu=''
trap '[ -z "$qemu" ] || { kill "$qemu" 2> /dev/null || true; wait "$qemu" 2> /dev/null || true; }
      [ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$tree/build/tmp"
work=$(mktemp -d "$tree/build/tmp/rach2-t6675.XXXXXX")
qemu-img create -q -f qcow2 -F raw -b "$disk" "$work/disk.qcow2"
sha256sum "$kernel" "$probe" > "$out/inputs.txt"
: > "$out/serial.log"
: > "$out/rows.txt"
"$qemu_bin" -accel kvm -cpu max -smp 4 -m "${MEM:-6G}" -machine q35 \
    -kernel "$kernel" -append "rach2.root=ext2${APPEND:+ $APPEND}" \
    -drive "file=$work/disk.qcow2,format=qcow2,if=virtio,cache=unsafe" \
    -nic "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:$port-:22" \
    -display none -vga std -serial "file:$out/serial.log" -monitor none &
qemu=$!
L() { ssh -i "$key" -p "$port" -o BatchMode=yes -o ConnectTimeout=5 -o LogLevel=ERROR \
          -o ServerAliveInterval=15 -o ServerAliveCountMax=8 \
          -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no root@127.0.0.1 "$@"; }
# Wait for SSH, and then udevd, while the serial log grows; stop when it has
# not grown for 5 min.
size=0 still=0
until L 'pidof systemd-udevd' > /dev/null 2>&1; do
    kill -0 "$qemu" 2> /dev/null || { echo 'qemu.sh: qemu ended before udevd ran' >&2; exit 1; }
    now=$(wc -c < "$out/serial.log")
    if [ "$now" -eq "$size" ]; then still=$((still + 5)); else still=0 size=$now; fi
    [ "$still" -lt 300 ] || { echo 'qemu.sh: the boot stopped' >&2; tail -n 20 "$out/serial.log" >&2; exit 1; }
    sleep 5
done
L 'ps -eo pid,args | grep -E "[u]devd|[r]ach2-desktop"' > "$out/udevd.txt" 2>&1 || true
L 'rm -rf /root/t6675 && mkdir -p /root/t6675' < /dev/null
L 'cat > /root/t6675/loopdevprobe' < "$probe"
for f in "$images/fat.img" "$images/ext2.img" "$images/krffs.img"; do
    L "cat > /root/t6675/${f##*/}" < "$f"
done
L 'cd /root/t6675 && chmod 755 loopdevprobe && mv fat.img loopdev-fat && mv ext2.img loopdev-ext2 &&
   mv krffs.img loopdev-krffs' < /dev/null
for row in $rows; do
    L "i=1
       while [ \$i -le $count ]; do
           w=/root/t6675/w\$i
           mkdir \$w && cp /root/t6675/loopdev-fat /root/t6675/loopdev-ext2 /root/t6675/loopdev-krffs \$w &&
           mkdir \$w/tmpfs
           line=\$(cd \$w && unshare -m sh -c 'mount -t tmpfs -o size=20M tmpfs tmpfs &&
               exec /root/t6675/loopdevprobe $row images=tmpfs mount=l ro=r copy=copy' 2>&1 | tr '\n' ' ')
           echo \"$row \$i: \$line\"
           case \$line in *FAIL*) dmesg | tail -n ${TRACE:-0} > /root/t6675/fail-$row-\$i.txt ;; esac
           [ ${CLR:-0} -eq 0 ] || dmesg -c | grep 'trace: loop.*clr_fd' >> /root/t6675/clr.txt
           rm -rf \$w
           i=\$((i + 1))
       done" < /dev/null >> "$out/rows.txt" 2>&1 || echo "$row: ssh: exit $?" >> "$out/rows.txt"
done
L 'cat /proc/loop; dmesg | grep -i loop | tail -n 40' > "$out/after.txt" 2>&1 < /dev/null || true
L 'cd /root/t6675 && tar -cf - $(ls fail-*.txt clr.txt 2> /dev/null)' < /dev/null | tar -xf - -C "$out" || true
L 'sync; poweroff' < /dev/null || true
left=120
while kill -0 "$qemu" 2> /dev/null && [ "$left" -gt 0 ]; do
    sleep 5
    left=$((left - 5))
done
[ "$left" -gt 0 ] || echo 'qemu.sh: the guest did not power off; stopping it' >&2
for row in $rows; do
    echo "qemu.sh: result: $row: $(grep -c "^$row [0-9]*: LOOPPROBE OK" "$out/rows.txt") of $count passed"
done
