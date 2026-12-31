#!/bin/sh
# oldroot.sh: have a machine with no GNU root start one once, from an image on
# its data partition, for the native cases of a release (release.sh, the step
# `lenovo`); run on the machine as `sh -s VERB`, the script on stdin, or for
# `put`, whose stdin is the image, from a file of its own.
#
#   put DIGEST NEED KEY [ZONE]
#                   write the image that stdin has compressed, once NEED KiB
#                   are free for it and the test bed's disks, with room to
#                   grow, check that it hashes as DIGEST, and make it fit to
#                   start here; on the machine's own system
#   ready DIGEST    succeed when `put DIGEST` ended well and `arm` has not run
#   arm SPEC WORDS  on the recovery system: write /dev/shm/kernel to the
#                   candidate slot and arm one start of the image with it, the
#                   data partition being SPEC and WORDS the rest of the line
#   unmenu          take that start out of the menu
#   remove          that, and then the image, the cases' directory and the test
#                   bed's disks off the partition; not on the image's own
#                   system, whose root it is
#
# The image stands in HOME_DIR with what the script notes. The cases work in
# CASES beside it, `lenovo target` in tools/flow/machines, and not in the image:
# they put loop devices on their files, and the kernel puts none on a volume
# that is on a loop device itself (BLOCK_MAX_DEPTH). The release makes
# the fallback the saved default before `arm`, so any other start than the one
# armed takes the machine's own system with the kernel before the release.
#
# The menu slot also has entries of the machine's own, on the Lenovo Debian's.
# Only the block of the trial root is added and taken out. Its text is that of
# `bootctl rootimage`, by which bootctl knows it; that verb would give it the
# words of the boot it runs on, and recovery's are not a root's.

HOME_DIR=/data/trial/release
IMAGE=$HOME_DIR/root.ext2
CASES=/data/trial/run
# KiB that the image may grow by, which are also those kept for the payload and
# what the cases write in CASES, and KiB that stay free on the partition.
GROW=8388608
RESERVE=2097152
BEGIN='# bootctl rootimage: one boot of a root image'
END='# bootctl rootimage: end'
# A command over SSH has no NixOS programs on its path.
PATH=$PATH:/run/current-system/sw/bin
BOOTCTL=$(command -v rach2-bootctl || echo bootctl)
mnt='' loop='' menu=''

fail()
{
    echo "oldroot: $*" >&2
    exit 1
}

cleanup()
{
    [ -z "$mnt" ] || { umount "$mnt"; rmdir "$mnt"; } 2> /dev/null
    [ -z "$loop" ] || losetup -d "$loop" 2> /dev/null
    [ -z "$menu" ] || rm -f "$menu"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# word NAME: print the value of the boot line's word NAME.
word()
{
    tr ' ' '\n' < /proc/cmdline | sed -n "s/^$1=//p" | head -n 1
}

# on_data: set `part` to the partition mounted on /data; fail without one.
on_data()
{
    part=$(awk '$2 == "/data" { d = $1 } END { print d }' /proc/mounts)
    case $part in
        /dev/disk[0-9]*p[0-9]*) ;;
        *) fail "/data is no partition of a disk: ${part:-not mounted}" ;;
    esac
}

# read_menu: put the text of the menu slot in the file `menu`, less the block
# of a trial root and the slot's padding, `#` to its last byte, and set `had`
# when there was such a block. A block with no last line is refused, since what
# follows it may be another entry.
read_menu()
{
    p1=${part%p*}p1
    cmp -s -n 65536 "$p1" /dev/bootpart || fail "$p1 is not the boot partition"
    menu=$(mktemp /dev/shm/oldroot.XXXXXX) || fail "no temporary file"
    at=$(awk -v d="$p1" '$1 == d { print $2; exit }' /proc/mounts)
    if [ -n "$at" ]; then
        cat "$at/boot/boot.cfg" > "$menu.raw"
    else
        mnt=$(mktemp -d /dev/shm/oldroot.XXXXXX) || fail "no temporary directory"
        mount -t vfat -o ro "$p1" "$mnt" || fail "$p1 would not mount"
        cat "$mnt/boot/boot.cfg" > "$menu.raw"
        r=$?
        { umount "$mnt" && rmdir "$mnt"; } || fail "$p1 would not unmount"
        mnt=''
        [ "$r" -eq 0 ]
    fi || { rm -f "$menu.raw"; fail "the menu slot does not read"; }
    sed '${/^##*$/d;}' "$menu.raw" | awk -v b="$BEGIN" -v e="$END" '
        $0 == b { if (skip) exit 1; skip = 1 }
        !skip { print }
        $0 == e { skip = 0 }
        END { exit skip }' > "$menu"
    r=$?
    had=$(grep -cxF "$BEGIN" "$menu.raw")
    rm -f "$menu.raw"
    [ "$r" -eq 0 ] || fail "the trial root's block in the menu slot has no last line"
    [ -s "$menu" ] || echo '# no menu staged; bootctl config replaces this file' > "$menu"
}

# clear_files: remove the image, and the test bed's disks unless they were
# there before it.
clear_files()
{
    rm -rf $CASES || return 1
    [ -d $HOME_DIR ] || return 0
    [ -e $HOME_DIR/bed ] || rm -rf /data/native/bed || return 1
    rm -rf $HOME_DIR || return 1
    rmdir /data/trial 2> /dev/null
    sync -f /data
}

# adopt KEY ZONE: give the image what the installer gives a root here: no
# account takes a key that the sources publish, root signs in with KEY, and the
# clock's zone is ZONE.
adopt()
{
    find "$mnt/root" "$mnt/home" -name 'authorized_keys*' -type f | while IFS= read -r f; do
        : > "$f" || exit 1
    done || return 1
    { mkdir -p "$mnt/root/.ssh" && chmod 700 "$mnt/root/.ssh" &&
        printf '%s\n' "$1" > "$mnt/root/.ssh/authorized_keys" &&
        chmod 600 "$mnt/root/.ssh/authorized_keys"; } || return 1
    [ -n "$2" ] && [ -f "$mnt/usr/share/zoneinfo/$2" ] || return 0
    rm -f "$mnt/etc/localtime" && ln -s "../usr/share/zoneinfo/$2" "$mnt/etc/localtime" &&
        printf '%s\n' "$2" > "$mnt/etc/timezone"
}

put()
{
    case $(word 'rach2\.slot') in
        candidate|fallback) ;;
        *) fail "put is for the machine's own system" ;;
    esac
    clear_files || fail "an earlier image could not be removed"
    free=$(df -Pk /data | awk 'NR == 2 { print $4 }')
    need=$(($2 + GROW + RESERVE))
    [ "${free:-0}" -gt "$need" ] ||
        fail "the data partition has ${free:-0} KiB free, and the GNU root's image and the test bed's disks need $need"
    { mkdir -p $HOME_DIR && chmod 700 $HOME_DIR; } || fail "$HOME_DIR could not be made"
    [ ! -e /data/native/bed ] || : > $HOME_DIR/bed || fail "$HOME_DIR does not take a file"
    # GNU dd leaves a MiB of zeros a hole.
    { gzip -dc | dd of=$IMAGE bs=1M iflag=fullblock conv=sparse status=none && sync -f /data; } ||
        fail "the image could not be written"
    [ "$(sha256sum $IMAGE | cut -d ' ' -f 1)" = "$1" ] || fail "the image did not arrive whole"
    size=$(($(stat -c %s $IMAGE) / 1024 + GROW))
    truncate -s "${size}K" $IMAGE || fail "the image could not grow"
    e2fsck -f -p $IMAGE > /dev/null 2>&1
    [ $? -le 1 ] || fail "e2fsck finds a fault in the image"
    resize2fs $IMAGE > /dev/null 2>&1 || fail "the image's file system could not grow"
    mnt=$(mktemp -d /dev/shm/oldroot.XXXXXX) || fail "no temporary directory"
    { loop=$(losetup -f --show $IMAGE) && mount -t ext4,ext3,ext2 "$loop" "$mnt"; } ||
        fail "the image would not mount"
    adopt "$3" "$4" || fail "the image could not be made this machine's"
    { sync -f "$mnt" && umount "$mnt" && rmdir "$mnt"; } || fail "the image would not unmount"
    mnt=''
    losetup -d "$loop" || fail "the image would not detach"
    loop=''
    { echo "$1" > $HOME_DIR/ready && sync -f /data; } || fail "$HOME_DIR does not take a file"
    echo "oldroot: put: $size KiB, of which $(du -k $IMAGE | cut -f 1) are written"
}

# arm SPEC WORDS: as the header says.
arm()
{
    [ "$(word 'rach2\.slot')" = recovery ] || fail "arm is for the recovery system"
    [ -f $HOME_DIR/ready ] || fail "$IMAGE is not ready"
    boot=$(word 'rach2\.boot')
    [ -n "$boot" ] || fail "the boot line names no boot partition"
    # The device takes no read shorter than a sector, and od's are.
    serial=$(dd if=/dev/bootpart bs=512 count=1 2> /dev/null | od -An -tx1 -v | awk '
        { for (i = 1; i <= NF; i++) b[n++] = toupper($i) }
        END { at = b[82] b[83] b[84] b[85] b[86] == "4641543332" ? 67 : 39
              print b[at + 3] b[at + 2] "-" b[at + 1] b[at] }')
    case $serial in
        [0-9A-F][0-9A-F][0-9A-F][0-9A-F]-[0-9A-F][0-9A-F][0-9A-F][0-9A-F]) ;;
        *) fail "the boot partition's serial does not read: $serial" ;;
    esac
    root=rach2.rootimage=$1:${IMAGE#/data}
    line="$root rach2.slot=trialroot rach2.boot=$boot $2"
    [ "${#line}" -le 1022 ] || fail "the trial's line is ${#line} bytes, and the kernel takes 1022"
    read_menu
    # GRUB expands these when it reads the menu.
    # shellcheck disable=SC2016
    gfx='    if [ "$grub_platform" = pc ]; then set gfxpayload=auto; fi' \
        next='if [ "${next_entry}" = "trialroot" ]; then'
    start="    search --no-floppy --fs-uuid --set=root $serial
    multiboot2 /boot/kernel $line
$gfx
    boot"
    printf '%s\n' "$BEGIN" \
        "menuentry \"Rach2 once from the root image ${root#rach2.rootimage=}\" --id trialroot {" \
        "$start" '}' "$next" '    set next_entry=' '    save_env next_entry' \
        "$start" 'fi' "$END" >> "$menu" || fail "the menu could not be written"
    # From here on the image may have been started, so it is not used again.
    { rm -f $HOME_DIR/ready && sync -f /data; } || fail "$HOME_DIR could not be changed"
    # `kernel` arms a trial of the machine's own system, and the last command
    # puts the image's in its place.
    said=$($BOOTCTL config "$menu" 2>&1 && $BOOTCTL kernel /dev/shm/kernel 2>&1 &&
        $BOOTCTL trial trialroot 2>&1) || fail "the start could not be armed: $(echo "$said" | tail -n 1)"
    echo "oldroot: armed: $line"
}

unmenu()
{
    read_menu
    [ "$had" -gt 0 ] || return 0
    said=$($BOOTCTL config "$menu" 2>&1) ||
        fail "the trial root could not leave the menu: $(echo "$said" | tail -n 1)"
}

remove()
{
    [ "$(word 'rach2\.slot')" != trialroot ] || fail "the image is the root of this system"
    unmenu
    clear_files || fail "$HOME_DIR, $CASES or /data/native/bed could not be removed"
    echo "oldroot: removed"
}

on_data
case "${1:-} $#" in
    "put 4") put "$2" "$3" "$4" '' ;;
    "put 5") put "$2" "$3" "$4" "$5" ;;
    "ready 2") [ -f $IMAGE ] && [ "$(cat $HOME_DIR/ready 2> /dev/null)" = "$2" ] ;;
    "arm 3") arm "$2" "$3" ;;
    "unmenu 1") unmenu ;;
    "remove 1") remove ;;
    *) fail "usage: put DIGEST NEED KEY [ZONE] | ready DIGEST | arm SPEC WORDS | unmenu | remove" ;;
esac
