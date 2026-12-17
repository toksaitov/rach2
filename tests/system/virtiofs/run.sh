#!/bin/sh
#
# run.sh: run a case of the virtiofs suite from the top of the tree.
#
# Usage: run.sh share_i686 | share_x86_64 | write_i686 | write_x86_64 | store
#
# A share case boots a guest whose process 1 is check.c, which mounts a
# read-only share of a small tree through virtiofsd and checks what the guest
# can and cannot do with it. When it prints VIRTIOFS SYNCED, after its sync(2)
# and with the share still mounted, this script answers on the guest's console
# with k when virtiofsd's log has a SYNCFS, and with n when it has none. When
# it prints VIRTIOFS STOP, this script stops virtiofsd and answers k, and the
# guest checks what is left. The guest powers off after its result, VIRTIOFS OK
# or VIRTIOFS FAIL. It needs `make ARCH=A rach2
# build/images/virtiofs-test.krffs build/utils/sbin/test/virtiofs-guest`, with
# build/x86_64 for x86-64, Nix and the emulator of the architecture. The write
# cases are write.sh, and the store case is store.sh. The last line is
# `virtiofs: CASE: pass`, or `virtiofs: CASE: fail: DETAIL`.

set -eu
case ${1:-} in
    share_i686) build=build; qemu="qemu-system-i386" ;;
    share_x86_64) build=build/x86_64; qemu="qemu-system-x86_64" ;;
    write_i686) exec sh "$(dirname "$0")/write.sh" i686 ;;
    write_x86_64) exec sh "$(dirname "$0")/write.sh" x86_64 ;;
    store) exec sh "$(dirname "$0")/store.sh" ;;
    *) echo "usage: run.sh share_i686 | share_x86_64 | write_i686 | write_x86_64 | store" >&2; exit 2 ;;
esac
name=$1
cd "$(dirname "$0")/../../.."
repo=$PWD

work=
qemu_pid=
trap 'if [ -n "$qemu_pid" ]; then
    kill "$qemu_pid" 2> /dev/null || :
    wait "$qemu_pid" 2> /dev/null || :
fi
if [ -n "$work" ]; then
    sh tools/etude/virtiofs/share.sh stop "$work/share" || fail "keeping share state in $work"
    rm -rf "$work"
fi' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# fail DETAIL: the verdict of a failed case.
fail()
{
    echo "virtiofs: $name: fail: $*"
    exit 1
}

for f in "$build/rach2/kernel" "$build/images/virtiofs-test.krffs" \
         "$build/utils/sbin/test/virtiofs-guest"; do
    [ -f "$f" ] || fail "$f is not built"
done
mkdir -p build/tmp
work=$(mktemp -d "${TMPDIR:-$PWD/build/tmp}/rach2-virtiofs.XXXXXX")

# The shared tree: a small file, a link to it, a file of many pages whose
# bytes check.c computes, a directory of many names, a file nothing reads
# before the daemon goes, and a program.
tree=$work/tree
mkdir -p "$tree/many"
printf 'virtiofs\n' > "$tree/small"
chmod 0644 "$tree/small"
ln -s small "$tree/link"
printf 'late\n' > "$tree/late"
python3 -I -c '
import sys
n = 3 * 1024 * 1024 + 1000
sys.stdout.buffer.write(bytes((i * 7 + i // 4096) & 0xff for i in range(n)))
' > "$tree/big"
i=0
while [ "$i" -lt 300 ]; do
    printf '%d\n' "$i" > "$tree/many/n$i"
    i=$((i + 1))
done
cp "$build/utils/sbin/test/virtiofs-guest" "$tree/hello"
chmod 0755 "$tree/hello"

RACH2_VIRTIOFSD_LOG=debug sh tools/etude/virtiofs/share.sh start "$work/share" "$tree" || fail "the share did not start"
mkfifo "$work/in" "$work/out"
# QEMU starts in the work directory, which keeps the socket's path short.
# shellcheck disable=SC2046
(cd "$work" && exec "$qemu" -cpu max -m 256 -smp 2 -display none -serial stdio -monitor none \
    -no-reboot -nic none -kernel "$repo/$build/rach2/kernel" \
    -initrd "$repo/$build/images/virtiofs-test.krffs" -append 'console=ttyS0 panic=-1' \
    -object memory-backend-memfd,id=mem,size=256M,share=on -machine memory-backend=mem \
    $(sh "$repo/tools/etude/virtiofs/share.sh" qemu share share)) \
    < "$work/in" > "$work/out" 2>&1 &
qemu_pid=$!
exec 3> "$work/in"
while IFS= read -r line; do
    printf '%s\n' "$line"
    printf '%s\n' "$line" >> "$work/console"
    case $line in
        *"VIRTIOFS SYNCED"*)
            if grep -q 'Received request: opcode=Syncfs' "$work/share/virtiofsd.log"; then
                printf 'k\n' >&3
            else
                printf 'n\n' >&3
            fi
            ;;
        *"VIRTIOFS STOP"*)
            python3 -I "$repo/tools/etude/virtiofs/daemon.py" terminate "$work/share" SIGTERM
            printf 'k\n' >&3
            ;;
    esac
done < "$work/out"
exec 3>&-
wait "$qemu_pid" || :
qemu_pid=
grep -q '^VIRTIOFS OK' "$work/console" ||
    fail "$(grep '^VIRTIOFS FAIL' "$work/console" | head -n 1)"
echo "virtiofs: $name: pass"
