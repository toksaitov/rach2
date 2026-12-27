#!/bin/sh
# reclaimed.sh OUT TAG BITS NAME WORDS: one guest with reclaimed.c as its init on
# the kernel OUT/k/TAG.BITS; BITS is 64 or 32. NAME tells the guest from others
# that run beside it, and WORDS go on the kernel's line, as "d.type=ext2". It
# prints the program's lines, the first lines of the kernel about a failed write
# and what e2fsck says of the disk and the image, and leaves the console in
# OUT/r/reclaimed-TAG-BITS-NAME.log.
#
# A guest that lost nothing proves something only if a write of kswapd's found no
# memory in it, which depends on how busy the host is. A trial kernel counts such
# writes; another kernel shows them only where the device's write failed. Run a
# few guests at a time, and again until the count is not 0.
#
# With BITS `build` and a built tree as TAG it makes the roots and the disks.
#
# reclaimed.patch makes a trial kernel. It refuses memory to a thread that
# reclaims, under its write to a loop device, as when no frame is free: with
# rach2.trialone on the line the first request for a whole block, which is the
# copy in `tree_prepare`, and with rach2.trialall the first request of each place
# in the code in each write. Its lines begin with `trial:`.
set -eu
S=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$S" rev-parse --show-toplevel)
R=$1/r
if [ "$3" = build ]; then
    T=$(cd "$2" && pwd)
    mkdir -p "$R"
    for bits in 64 32; do
        case $bits in
        64) cc=x86_64-elf-gcc m=$T/build/x86_64/vendor-work/musl/install ;;
        *) cc=i686-elf-gcc m=$T/vendor/musl/install ;;
        esac
        o=$R/reclaimed-$bits
        "$cc" "-m$bits" -std=gnu11 -static -nostdlib -nostartfiles -O2 -w -isystem "$m/include" \
            -Wl,-z,max-page-size=0x1000 -o "$o" "$m/lib/crt1.o" "$m/lib/crti.o" \
            "$S/reclaimed.c" "$m/lib/libc.a" "$("$cc" "-m$bits" -print-libgcc-file-name)" \
            "$m/lib/crtn.o"
        printf 'dir 0755 /sbin\ndir 1777 /tmp\nfile 0755 /sbin/init %s\n' "$o" > "$o.list"
        rm -f "$o.root"
        truncate -s 4M "$o.root"
        "$T/build/krffs/mkfs.krffs" "$o.root" > /dev/null
        STAGEIMAGE_DEPS=/dev/null "$T/build/krffs/stageimage.krffs" "$o.list" "$o.root" > /dev/null
    done
    python3 - "$R" "${MKE2FS:-/usr/sbin/mke2fs}" << 'EOF'
import os, subprocess, sys

out, mke2fs = sys.argv[1:]
BLOCK = 4096
MARK = b"\xee" * BLOCK  # big's blocks on the host, which become holes of the image


def volume(kind, path, size, name, source):
    """Make the volume `path` with the file `source` in it as `name`."""
    files = path + ".files"
    os.mkdir(files)
    os.rename(source, files + "/" + name)
    if os.path.exists(path):
        os.remove(path)
    subprocess.check_call([mke2fs, "-q", "-t", kind, "-b", str(BLOCK), "-d", files, path, size])
    os.remove(files + "/" + name)
    os.rmdir(files)


def holes(path):
    """Make a hole of each block of `path` that has only zeros or MARK."""
    with open(path, "rb") as a, open(path + ".new", "wb") as b:
        while block := a.read(BLOCK):
            if block in (MARK, bytes(BLOCK)):
                b.seek(BLOCK, 1)
            else:
                b.write(block)
        b.truncate()
    os.rename(path + ".new", path)


for kind in "ext4", "ext2":
    image = f"{out}/reclaimed-{kind}.img"
    with open(image + ".big", "wb") as f:
        f.write(MARK * (64 << 8))
    volume(kind, image, "96M", "big", image + ".big")
    holes(image)
    volume(kind, f"{out}/reclaimed-{kind}.disk", "256M", "img", image)
EOF
    exit
fi
words=${5:-}
kind=ext4
case $words in *d.type=ext2*) kind=ext2 ;; esac
q=qemu-system-x86_64
[ "$3" = 64 ] || q=qemu-system-i386
o=$R/reclaimed-$2-$3-$4
trap 'rm -f "$o.disk" "$o.img"' EXIT
cp --sparse=always "$R/reclaimed-$kind.disk" "$o.disk"
python3 "$top/tests/system/guest_limit.py" "${LIMIT:-30}" "$o.stopped" "$q" -nodefaults -accel kvm \
    -cpu max -smp 2 -m "${MEM:-160}" -kernel "$1/k/$2.$3" -append "rach2.loglevel=4 $words" \
    -initrd "$R/reclaimed-$3.root" -device ahci,id=ahci \
    -drive "file=$o.disk,format=raw,if=none,id=disk,cache=unsafe" \
    -device ide-hd,drive=disk,bus=ahci.0 \
    -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 ||
    echo "reclaimed: $2, $3, $4: qemu ended $?"
{
    echo "== $2, $3, $4: $words"
    tr -d '\r' < "$o.log" | grep -aE '^RECLAIMED|panic|BUG' || echo "no line of the program"
    echo "$(grep -ac 'loop: write: ' "$o.log") writes of a loop device failed"
    echo "$(grep -ac 'trial: refused' "$o.log") requests refused by hand," \
        "$(grep -ac 'trial: pid.*: -12' "$o.log") writes of reclaim found no memory"
    tr -d '\r' < "$o.log" | grep -aE 'loop: write|bcache: write|ext2: [^m]' | head -n 3 || :
    e2fsck -fn "$o.disk" > "$o.fsck" 2>&1 && echo "e2fsck: the disk is clean" ||
        echo "e2fsck: the disk: $?"
    debugfs -R "dump /img $o.img" "$o.disk" 2> /dev/null
    e2fsck -fn "$o.img" >> "$o.fsck" 2>&1 && echo "e2fsck: the image is clean" ||
        echo "e2fsck: the image: $?"
} > "$o.out"
cat "$o.out"
