#!/bin/sh
# guest.sh KERNEL PROGRAM: run PROGRAM, built by ../timers-graphics/build.sh, as
# process 1 of one of our kernels with four processors, and print its console.
# TESTING names a host with KVM to run it on, by ssh, where the guest
# leaves nothing: its files are in TMPDIR there and go at the end.
top=$(git rev-parse --show-toplevel)
krffs=${KRFFS:-$top/build/krffs}
t=$(mktemp -d "${TMPDIR:-/tmp}/tty-guest.XXXXXX") || exit 1
trap 'rm -rf "$t"' EXIT
printf 'dir 0755 /sbin\nfile 0755 /sbin/init %s\n' "$2" >"$t/list"
truncate -s 4M "$t/initrd" && "$krffs/mkfs.krffs" "$t/initrd" >/dev/null &&
    STAGEIMAGE_DEPS=/dev/null "$krffs/stageimage.krffs" "$t/list" "$t/initrd" >/dev/null || exit 1
cp "$1" "$t/kernel"
cat >"$t/run" <<'RUN'
timeout 120 qemu-system-x86_64 -nodefaults -accel kvm -cpu host -smp 4 -m 2G -kernel "$t/kernel" \
    -initrd "$t/initrd" -append "console=ttyS0" -serial "file:$t/console" -display none \
    -no-reboot </dev/null
echo "guest: qemu ended with $?"
tr -d '\r' <"$t/console"
RUN
if [ -z "$TESTING" ]; then
    . "$t/run"
else
    {
        echo 't=$(mktemp -d "${TMPDIR:-/tmp}/tty-guest.XXXXXX") || exit 1'
        echo "trap 'rm -rf \"\$t\"' EXIT"
        echo 'base64 -d <<END | tar -xzf - -C "$t"'
        COPYFILE_DISABLE=1 tar -czf - -C "$t" kernel initrd | base64 -b 76
        echo END
        cat "$t/run"
    } >"$t/all"
    ssh -o BatchMode=yes "$TESTING" "MSYS_NO_PATHCONV=1 wsl.exe -u testing -- bash -s" <"$t/all" |
        tr -d '\000\r'
fi
