#!/bin/sh
# swappart.sh: shrink the Lenovo's installed root, GPT entry 3, from 64 GiB to
# 48 GiB and make the 16 GiB after it, up to the data partition, the swap
# partition, entry 7, a swap area labelled swap, which nix/memory names.
#
# Usage: sh swappart.sh
#
# Runs as root on Debian booted from entry 5, with entries 3, 6 and 7
# unmounted and no swap on. SWAPPART_DISK names another disk with the same
# table, a loop device for a rehearsal, and drops the check that / is entry 5.
# Each step is skipped when an earlier run did it, so a run that stopped may
# be run again. The table is written once, from a dump of the table as found,
# which keeps the disk's GUID and every entry's GUID, type and name; only
# entry 3's size changes and entry 7 is added, and only after e2fsck -fn has
# found entry 3's shrunk file system clean. The data partition, entry 6, and
# Debian's, entry 5, are read and never written. Exits 0 when every check at
# the end holds; stops with a message and changes nothing more when a figure
# differs from what is written here.
set -eu

DISK=${SWAPPART_DISK:-/dev/sda}
# The partitions' nodes and their names in /sys/class/block: sda3, or
# loop0p3 on a disk whose name ends in a digit.
case $DISK in
    *[0-9]) P=${DISK}p ;;
    *) P=$DISK ;;
esac
SYS=${P#/dev/}
DISK_SECTORS=488397168
DISK_GUID=1ACEF00D-0F1E-4D2C-8B3A-C0FFEE000001
P3_UUID=45444342-4746-4948-4849-4A4B4C4D4E4F
P5_UUID=F640712E-B236-4C5A-B7D8-1B149D598EC0
SWAP_TYPE=0657FD6D-A4AB-43C4-84E5-0933C84B4F4F
P3_START=266240
# 64 GiB as 76-15c made it, and 48 GiB; entry 7 takes the 16 GiB between,
# sectors 100929536 to 134483967, and entry 6 starts at the next sector.
P3_OLD=134217728
P3_NEW=100663296
P7_START=100929536
P7_SIZE=33554432
P6_START=134483968
P6_SIZE=286803968
P5_START=421287936
STATE=/root/swappart

say() { echo "swappart: $*"; }
die() {
    echo "swappart: $*" >&2
    exit 1
}

[ $# -eq 0 ] || die "usage: sh swappart.sh"
mkdir -p "$STATE"

# entry N FIELD: FIELD (start, size, uuid, type, name) of entry N in the table.
entry() {
    sfdisk -d "$DISK" | sed -n "s|^$P$1 : ||p" | tr ',' '\n' |
        sed -n "s/^ *$2= *//p" | tr -d '"'
}
# kernel N FIELD: the kernel's start or size of entry N, or nothing.
kernel() { cat "/sys/class/block/$SYS$1/$2" 2> /dev/null || true; }

# ---- the disk is the Lenovo's, laid out as this script expects ----
[ "$(cat "/sys/class/block/${DISK#/dev/}/size")" = "$DISK_SECTORS" ] ||
    die "$DISK does not have the Lenovo's $DISK_SECTORS sectors"
[ "$(sfdisk -d "$DISK" | sed -n 's/^label-id: //p')" = "$DISK_GUID" ] ||
    die "$DISK does not have the Lenovo's disk GUID $DISK_GUID"
[ "$(entry 3 start)" = "$P3_START" ] && [ "$(entry 3 uuid)" = "$P3_UUID" ] ||
    die "entry 3 is not the installed root at sector $P3_START"
[ "$(entry 5 start)" = "$P5_START" ] && [ "$(entry 5 uuid)" = "$P5_UUID" ] ||
    die "entry 5 is not Debian's partition at sector $P5_START"
[ "$(entry 6 start)" = "$P6_START" ] && [ "$(entry 6 size)" = "$P6_SIZE" ] &&
    [ "$(entry 6 name)" = "Rach2 data" ] || die "entry 6 is not the data partition at sector $P6_START"
[ -n "${SWAPPART_DISK:-}" ] || [ "$(findmnt -n -o SOURCE /)" = "${P}5" ] || die "/ is not ${P}5"
for n in 3 6 7; do
    ! findmnt -S "${P}$n" > /dev/null || die "${P}$n is mounted"
done
[ "$(swapon --noheadings --show=NAME | wc -l)" = 0 ] || die "a swap area is on: $(swapon --noheadings --show=NAME)"
p3=$(entry 3 size)
case "$p3" in
    "$P3_OLD" | "$P3_NEW") ;;
    *) die "entry 3 has $p3 sectors, neither $P3_OLD as found nor $P3_NEW as made" ;;
esac
[ -f "$STATE/before.sfdisk" ] || {
    [ "$p3" = "$P3_OLD" ] || die "no dump of the table as found in $STATE"
    [ -z "$(entry 7 start)" ] || die "entry 7 is used already: $(sfdisk -d "$DISK" | grep "^${P}7 ")"
    sfdisk -d "$DISK" > "$STATE/before.sfdisk"
    say "the table as found is in $STATE/before.sfdisk"
}

# ---- the root's file system, shrunk to 48 GiB ----
bsize=$(dumpe2fs -h "${P}3" 2> /dev/null | sed -n 's/^Block size: *//p')
blocks=$(dumpe2fs -h "${P}3" 2> /dev/null | sed -n 's/^Block count: *//p')
[ -n "$bsize" ] && [ -n "$blocks" ] || die "${P}3 has no ext2 file system"
want=$((P3_NEW * 512 / bsize))
if [ "$blocks" -gt "$want" ]; then
    say "checking ${P}3"
    rc=0
    e2fsck -f -p "${P}3" || rc=$?
    [ "$rc" -le 1 ] || die "e2fsck -f -p ${P}3 exited $rc; nothing was shrunk"
    least=$(resize2fs -P "${P}3" 2> /dev/null | sed -n 's/.*: //p')
    [ -n "$least" ] || die "resize2fs -P ${P}3 gave no size; nothing was shrunk"
    say "the least ${P}3 can shrink to: $least blocks of $bsize"
    [ "$least" -le "$want" ] ||
        die "${P}3 needs $least of the $want blocks 48 GiB gives; nothing was shrunk: tell the manager"
    say "shrinking ${P}3 from $blocks to $want blocks of $bsize"
    resize2fs "${P}3" "$want" || die "resize2fs ${P}3 $want failed"
    blocks=$(dumpe2fs -h "${P}3" 2> /dev/null | sed -n 's/^Block count: *//p')
fi
[ "$blocks" -le "$want" ] || die "${P}3 still has $blocks blocks"
say "result: ${P}3 has $blocks blocks of $bsize, $((blocks * bsize / 512)) sectors"

# ---- the table: entry 3 shortened and entry 7 added ----
if [ "$p3" = "$P3_OLD" ]; then
    [ -z "$(entry 7 start)" ] || die "entry 7 is used already"
    # The table is never written over a file system the shrink damaged,
    # since entry 3 holds the system both boot slots fall back to.
    say "checking ${P}3 after the shrink"
    e2fsck -fn "${P}3" > "$STATE/e2fsck-p3-shrunk.txt" 2>&1 ||
        die "e2fsck -fn ${P}3 found faults after the shrink: $STATE/e2fsck-p3-shrunk.txt; nothing in the table changed: tell the manager"
    say "result: ${P}3 checks clean at $blocks blocks"
    uuid=$(cat /proc/sys/kernel/random/uuid)
    sed "s|^\(${P}3 : .*size= *\)$P3_OLD,|\1$P3_NEW,|" "$STATE/before.sfdisk" > "$STATE/after.sfdisk"
    printf '%s7 : start=%s, size=%s, type=%s, uuid=%s, name="swap"\n' \
        "$P" "$P7_START" "$P7_SIZE" "$SWAP_TYPE" "$uuid" >> "$STATE/after.sfdisk"
    [ "$(diff "$STATE/before.sfdisk" "$STATE/after.sfdisk" | grep -c '^[<>]')" = 3 ] ||
        die "the new table differs from the old in more than entry 3's size and entry 7"
    say "writing the table: entry 3 to $P3_NEW sectors, entry 7 from $P7_START, $P7_SIZE sectors"
    sfdisk --no-reread --wipe never --wipe-partitions never "$DISK" < "$STATE/after.sfdisk" ||
        die "sfdisk did not write the table"
fi
[ "$(entry 3 size)" = "$P3_NEW" ] || die "entry 3 is not $P3_NEW sectors in the table"
[ "$(entry 7 start)" = "$P7_START" ] && [ "$(entry 7 size)" = "$P7_SIZE" ] &&
    [ "$(entry 7 name)" = swap ] || die "entry 7 is not the swap partition in the table"
[ "$(entry 6 start)" = "$P6_START" ] && [ "$(entry 6 size)" = "$P6_SIZE" ] ||
    die "entry 6 moved in the table"
# The kernel learns the new sizes from sfdisk; partx is the second way.
[ "$(kernel 3 size)" = "$P3_NEW" ] || partx -u --nr 3 "$DISK" || true
[ -n "$(kernel 7 start)" ] || partx -a --nr 7 "$DISK" || true
[ "$(kernel 3 size)" = "$P3_NEW" ] || die "the kernel has entry 3 at $(kernel 3 size) sectors"
[ "$(kernel 7 start)" = "$P7_START" ] && [ "$(kernel 7 size)" = "$P7_SIZE" ] ||
    die "the kernel does not have entry 7 as the table does"
say "result: entry 3 and entry 7 in the table and in the kernel"

# ---- the swap area ----
if [ "$(blkid -p -o value -s TYPE "${P}7" 2> /dev/null)" = swap ] &&
    [ "$(blkid -p -o value -s LABEL "${P}7" 2> /dev/null)" = swap ]; then
    say "${P}7 has its swap area already"
else
    say "making the swap area on ${P}7"
    mkswap -L swap "${P}7" || die "mkswap ${P}7 failed"
fi
sync

# ---- the checks ----
[ "$(blkid -p -o value -s TYPE "${P}7")" = swap ] &&
    [ "$(blkid -p -o value -s LABEL "${P}7")" = swap ] || die "${P}7 is not a swap area labelled swap"
e2fsck -fn "${P}3" > "$STATE/e2fsck-p3.txt" 2>&1 || die "e2fsck -fn ${P}3 found faults: $STATE/e2fsck-p3.txt"
e2fsck -fn "${P}6" > "$STATE/e2fsck-p6.txt" 2>&1 || die "e2fsck -fn ${P}6 found faults: $STATE/e2fsck-p6.txt"
sfdisk -d "$DISK" > "$STATE/now.sfdisk"
say "result: ${P}3 and ${P}6 check clean; ${P}7: $(blkid -p "${P}7")"
diff "$STATE/before.sfdisk" "$STATE/now.sfdisk" || true
say "done"
