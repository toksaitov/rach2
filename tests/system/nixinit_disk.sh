#!/bin/sh
#
# nixinit_disk.sh: build the disk that one case of `tests/run nix-init` boots.
#
# Usage: nixinit_disk.sh CASE NIXINIT BUSYBOX MKMBR DISK
#
# The disk has one partition, an ext2 data partition as the Lenovo's /data
# is, with the root image /nixos/root.ext2, whose /sbin/init is NIXINIT, a
# store under /nix and the homes under /home. Its MBR has the disk identifier
# 6e697869, which the case's boot line names. The store has a made-up
# generation, whose /init is a script of BUSYBOX's shell that prints its
# process ID, its arguments, the mounts and the homes, and powers the machine
# off. CASE says what is wrong with the disk, or how the generation ends:
#
#   good          nothing; the record names the generation
#   leftrestart   nothing; the generation leaves the root image for a root in
#                 memory, unmounts the image, has the loop device let go of its
#                 file, unmounts the data partition, as systemd's last stage
#                 does, and restarts the machine
#   leftoff       the same, and it powers the machine off
#   leftbusy      the same but that a file of the image stays open, so that the
#                 image and the partition stay mounted, and it restarts
#   norecord      there is no record
#   badrecord     the record is cut short of its newline, as a torn write
#                 leaves it
#   nostore       the data partition has no /nix/store
#   nogeneration  the record names a store path that is not there
#   nomount       the data partition has no /home, so its bind fails
#   initrd        the generation was built for an initrd: it has prepare-root
#   nostart       the generation's /init names an interpreter that is not
#                 there
#
set -eu

REPO="$(cd "$(dirname "$0")/../.." && pwd)"
# shellcheck source=tools/setup/e2fsprogs_path.sh
. "$REPO/tools/setup/e2fsprogs_path.sh"

[ $# = 5 ] || { echo "usage: nixinit_disk.sh CASE NIXINIT BUSYBOX MKMBR DISK" >&2; exit 2; }
kind=$1 nixinit=$2 busybox=$3 mkmbr=$4 disk=$5

# Two hashes of Nix's alphabet, the generation and BusyBox's own store path,
# and a third that names nothing.
GEN=/nix/store/0123456789abcdfghijklmnpqrsvwxyz-nixos-system-check-1
SHELLDIR=/nix/store/zyxwvsrqpnmlkjihgfdcba9876543210-busybox
MISSING=/nix/store/abcdfghijklmnpqrsvwxyz0123456789-nixos-system-check-2

# The features of the ext2 volumes this kernel's driver writes, as
# tools/image/mkext2.sh gives them.
PROFILE=sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal
PROFILE=$PROFILE,^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize

work=
trap '[ -z "$work" ] || rm -rf "$work"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-nixinit.XXXXXX")

# volume DIR FILE SIZE: make FILE, an ext2 volume of SIZE with DIR's files.
volume() {
    mke2fs -q -F -t ext2 -b 4096 -I 256 -O "$PROFILE" -E root_owner=0:0 -d "$1" "$2" "$3"
}

root=$work/root data=$work/data
mkdir -p "$root/sbin" "$root/etc/rach2" "$root/data" "$data/nixos" "$data/home/alice" \
    "$data$GEN" "$data$SHELLDIR/bin"
cp "$nixinit" "$root/sbin/init"
record=$root/etc/rach2/generation
case $kind in
    good | leftrestart | leftoff | leftbusy | nostore | nomount | initrd | nostart)
        printf '%s\n' "$GEN" > "$record"
        ;;
    norecord) ;;
    badrecord) printf '%s' "$GEN" > "$record" ;;
    nogeneration) printf '%s\n' "$MISSING" > "$record" ;;
    *) echo "nixinit_disk: $kind: no such case" >&2; exit 2 ;;
esac

cat > "$data$GEN/init" << EOF
#!$SHELLDIR/bin/sh
b=$SHELLDIR/bin/busybox
echo "gen-init: pid \$\$"
echo "gen-init: args" "\$0" "\$@"
\$b cat /proc/mounts | while read -r line; do echo "gen-init: mount \$line"; done
\$b ls /home | while read -r line; do echo "gen-init: home \$line"; done
echo "gen-init: done"
\$b poweroff -f
EOF
chmod 755 "$data$GEN/init"

# leave END LAST: have the generation leave its root before it ends the machine
# by the applet END. What runs from the store or has a file of the image open
# keeps them mounted, so a shell and a script in memory do the last part, whose
# lines LAST deal with the image at /old and the partition at /data.
leave() {
    sed -i '$d' "$data$GEN/init"
    cat >> "$data$GEN/init" << 'EOF'
set -e
new=/run/left
$b mkdir $new
$b mount -t tmpfs none $new
$b mkdir $new/bin $new/dev $new/proc $new/data $new/old
$b cp "$b" $new/bin/busybox
$b ln -s busybox $new/bin/sh
$b mount -o bind /dev $new/dev
$b mount -o bind /proc $new/proc
$b mount -o move /data $new/data
$b cp "${0%/*}/leave" $new/leave
$b pivot_root $new $new/old
exec /bin/sh /leave < /dev/console > /dev/console 2>&1
EOF
    cat > "$data$GEN/leave" << EOF
set -e
cd /
b=/bin/busybox
old=
while read -r _ at _; do
    case \$at in /old/*) old="\$at \$old" ;; esac
done < /proc/mounts
for at in \$old; do \$b umount "\$at"; done
$2
while read -r line; do echo "gen-left: mount \$line"; done < /proc/mounts
echo "gen-left: done"
\$b $1 -f
EOF
}

# What LAST is when nothing keeps either of them.
# shellcheck disable=SC2016 # for the generation's shell to expand
gone='$b umount /old
echo "detach 0" > /dev/loop-control
$b umount /data'
cp "$busybox" "$data$SHELLDIR/bin/busybox"
ln -s busybox "$data$SHELLDIR/bin/sh"
case $kind in
    leftrestart) leave reboot "$gone" ;;
    leftoff) leave poweroff "$gone" ;;
    leftbusy)
        # shellcheck disable=SC2016 # for the generation's shell to expand
        leave reboot 'exec 3< /old/etc/rach2/generation
! $b umount /old'
        ;;
    nostore) rm -rf "${data:?}/nix" ;;
    nomount) rm -rf "${data:?}/home" ;;
    initrd) cp "$data$GEN/init" "$data$GEN/prepare-root" ;;
    nostart) rm "$data$SHELLDIR/bin/busybox" "$data$SHELLDIR/bin/sh" ;;
esac

volume "$root" "$data/nixos/root.ext2" 8M
volume "$data" "$work/data.ext2" 32M
dd if=/dev/zero of="$work/disk" bs=1048576 count=0 seek=34 2> /dev/null
"$mkmbr" --id 6e697869 "$work/disk" 1:32:83 > /dev/null
dd if="$work/data.ext2" of="$work/disk" bs=1048576 seek=1 conv=notrunc 2> /dev/null
mkdir -p "$(dirname "$disk")"
mv "$work/disk" "$disk"
