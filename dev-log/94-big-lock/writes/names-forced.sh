#!/bin/sh
# names-forced.sh KERNEL PROGRAM: run names-unmount.c, names-view.c or
# names-walk.c, built by ../timers-graphics/build.sh, as process 1 of KERNEL
# with two empty ext2 volumes, and check both volumes at the end. TESTING names a
# host with KVM, reached by ssh, whose TMPDIR should be memory; all files go there
# and are removed.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/names-forced.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
printf 'dir 0755 /sbin\ndir 0755 /v\ndir 0755 /w\ndir 0755 /t\nfile 0755 /sbin/init %s\n' "$2" \
    >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
cp "$1" "$t/kernel"
cat >"$t/run" <<'RUN'
for d in v w; do
    truncate -s 16M "$t/$d"
    mke2fs -q -t ext2 -b 4096 -E root_owner=0:0 -F "$t/$d" || exit 1
done
timeout 20 qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 2G -kernel "$t/kernel" \
    -initrd "$t/initrd" -append "console=ttyS0" -drive "file=$t/v,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$t/w,format=raw,if=virtio,cache=unsafe" -serial "file:$t/console" -display none \
    -no-reboot </dev/null
echo "guest: qemu ended with $?"
tr -d '\r' <"$t/console" | grep -a 'names-\|race\|panic\|fault\|lockdep'
for d in v w; do e2fsck -fn "$t/$d" 2>&1 | tail -1 | sed "s|.*/$d:|/$d:|"; done
RUN
if [ -z "$TESTING" ]; then
    . "$t/run"
else
    {
        echo 't=$(mktemp -d "${TMPDIR:-/tmp}/names-forced.XXXXXX") || exit 1'
        echo "trap 'rm -rf \"\$t\"' EXIT"
        echo 'base64 -d <<END | tar -xzf - -C "$t"'
        COPYFILE_DISABLE=1 tar -czf - -C "$t" kernel initrd | base64 -b 76
        echo END
        cat "$t/run"
    } >"$t/all"
    ssh -o BatchMode=yes "$TESTING" "MSYS_NO_PATHCONV=1 wsl.exe -u testing -- bash -s" <"$t/all" |
        tr -d '\000\r'
fi
