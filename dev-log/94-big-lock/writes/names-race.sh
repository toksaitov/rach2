#!/bin/sh
# names-race.sh KERNEL PROGRAM [MODULES]: run names-race.c, built as PROGRAM by
# ../timers-graphics/build.sh, on one of our kernels, the lock checker's among
# them, or, with MODULES as names-scale.sh takes them, on Linux; then check the
# volume. It fails when a name was lost, doubled or wrong, or the volume is
# damaged. Linux's own ext2 lists some names twice in this load. The guest has
# four processors and 6 GiB; its disk is a file in TMPDIR, best on a tmpfs, and
# goes at the end. WORDS goes on the kernel's line: with on.tmpfs=1 the names are
# on a tmpfs. It takes some 10 s.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/names-race.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
truncate -s 256M "$t/ext2"
mke2fs -q -t ext2 -b 4096 -N 120000 -E root_owner=0:0 -F "$t/ext2" || exit 1
if [ -n "$3" ]; then
    mkdir "$t/root" && cp "$2" "$t/root/init" && cp -r "$3" "$t/root/m" || exit 1
    (cd "$t/root" && find . | cpio -o -H newc --quiet) >"$t/initrd"
    append="console=ttyS0 mitigations=off ${WORDS:-}"
else
    printf 'dir 0755 /sbin\ndir 0755 /mnt\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
    truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
        STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null ||
        exit 1
    append="console=ttyS0 ${WORDS:-}"
fi
timeout 60 qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 6G -kernel "$1" \
    -initrd "$t/initrd" -append "$append" -drive "file=$t/ext2,format=raw,if=virtio,cache=unsafe" \
    -serial "file:$t/console" -display none -no-reboot </dev/null || exit 1
tr -d '\r' <"$t/console" | grep -a 'names-race: \|lockdep\|panic\|ext2: '
e2fsck -fn "$t/ext2" >"$t/check" 2>&1 || { cat "$t/check"; exit 1; }
tail -n 1 "$t/check"
grep -aq '^names-race: done: failed 0' "$t/console"
