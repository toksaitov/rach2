#!/bin/sh
# bare.sh LIMIT WORDS [ARG...]: run bare-guest.c once on the host's QEMU with
# WORDS, its count of restarts, and print what it says; status 124 is a guest
# that LIMIT seconds ended. ARG goes to QEMU.
#
# TRACE=FILE preloads main-loop.c, which reads its own words from the
# environment too: RESCUE=1 to wake a main loop that sleeps for good and go on
# counting, FDS=N to hold the window open. It needs the headers of liburing,
# Debian's liburing-dev, which CPATH can name. QUEUES is the disk's, 1 unless it is
# set, and CPUS the guest's. QEMU names another QEMU, PCBIOS its BIOS directory,
# and RUNNER a program in front of it, such as nouring.c of
# ../../92-apps/two-guests, which refuses io_uring. TMPDIR gets the programs.
limit=$1 words=$2
shift 2
here=$(cd "$(dirname "$0")" && pwd)
t=$(mktemp -d "${TMPDIR:-/tmp}/bare.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
i686-elf-gcc -O2 -w -ffreestanding -fno-stack-protector -nostdlib -static \
    -Wl,--build-id=none,-T,"$here/bare-guest.ld" -o "$t/guest" "$here/bare-guest.c" &&
    truncate -s 1M "$t/disk" || exit 1
[ -z "$TRACE" ] || cc -shared -fPIC -O2 -w -o "$t/main-loop.so" "$here/main-loop.c" || exit 1
# shellcheck disable=SC2086 # RUNNER is a list of words
$RUNNER timeout -k 1 "$limit" env ${TRACE:+"LD_PRELOAD=$t/main-loop.so"} "${QEMU:-qemu-system-x86_64}" \
    ${PCBIOS:+-L "$PCBIOS"} -nodefaults -machine pc -accel kvm -cpu host -smp "${CPUS:-1}" -m 64 \
    -display none -no-reboot -kernel "$t/guest" -append "$words" -debugcon stdio \
    -drive "file=$t/disk,format=raw,if=none,file.locking=off,id=d" \
    -device "virtio-blk-pci,drive=d,disable-modern=on,num-queues=${QUEUES:-1}" \
    -drive "file=$t/disk,format=raw,if=ide,file.locking=off" "$@" </dev/null
