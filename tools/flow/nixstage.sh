#!/bin/sh
# nixstage.sh: put the NixOS system that release.sh installs on the Lenovo's
# data partition in its place there; run on the machine as `sh -s VERB`, the
# script on stdin.
#
#   spec            print the data partition as bootctl image names it
#   slot SIZE       print the SHA-256 of the fallback slot's first SIZE bytes
#   stage TOPLEVEL  make the system TOPLEVEL ready for its trial boot; run
#                   on the GNU root
#   restore         give a root image of an earlier release the records it
#                   had before `stage`; run on the GNU root
#   journal TOPLEVEL
#                   print the journal of the last boot from the root image,
#                   of a boot since `stage`, read by TOPLEVEL's journalctl;
#                   run on the GNU root
#   accept SHA      record that the release of SHA proved the system, so that
#                   later releases keep its root image
#
# `stage` finds in STAGE what release.sh has copied there: `closure`, a line
# `KIB PATH` for each store path the system needs, `registration`, what the
# build's Nix database holds of them, and `root.ext2.gz`, a new root image
# that starts TOPLEVEL (nix/boot/mkroot.sh). The paths themselves are in the
# store of the data partition already. It registers them with the system's own
# Nix, which then hashes each against the database, makes TOPLEVEL the system
# profile, and pins it against Nix's collector. Then the root image: a machine
# gets one once, since it holds the machine's accounts and state. While no
# release has been accepted, the new image replaces whatever a failed one left
# and `stage` prints `nixstage: new`. Later the image stays, TOPLEVEL becomes
# its candidate record (rach2-generation(8)), and `stage` prints `nixstage:
# candidate`, or `nixstage: running` when that system is the image's own. Each
# write reaches the disk before the next, and nothing here touches the boot
# partition, so a machine that stops on the way starts what it started before.
#
# Exit 0 on success; otherwise exit 1, the reason on stderr.

home=/data/nixos
STAGE=$home/stage
image=$home/root.ext2
accepted=$home/accepted
before=$home/before
pins=/data/nix/var/nix/gcroots/rach2
mnt=/mnt/nixroot
store='' root='' loop=''

fail()
{
    echo "nixstage: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$root" ] || umount $mnt
    [ -z "$loop" ] || loopctl detach "$loop"
    [ -z "$store" ] || umount /nix
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# spec: print the data partition by its disk's identity, the one the boot
# line gives the installed root.
spec()
{
    id=$(tr ' ' '\n' < /proc/cmdline | sed -n 's/^rach2\.root=\([A-Z]*ID=[^,]*\),\([0-9]*\)$/\1 \2/p')
    data=$(awk '$2 == "/data" { print $1 }' /proc/mounts)
    of=$(awk '$2 == "/" { print $1 }' /proc/mounts)
    [ -n "$id" ] || fail "the boot line names the root by no disk's identity"
    case $data in
        /dev/disk[0-9]*p[0-9]*) ;;
        *) fail "/data is no partition of a disk: ${data:-not mounted}" ;;
    esac
    [ "${data%p*}" = "${of%p*}" ] && [ "${of##*p}" = "${id#* }" ] ||
        fail "/data is $data and not on the installed root's disk, $of"
    echo "${id% *},${data##*p}"
}

# slot SIZE: hash what the fallback slot holds, through the runs of sectors
# that bootctl gives, or the one its first line names.
slot()
{
    at=$(bootctl status) || fail "bootctl does not read the boot partition"
    runs=$(echo "$at" | awk '$2 == "fallback:" && $3 == "runs:" { for (i = 4; i <= NF; i++) print $i }')
    [ -n "$runs" ] || runs=$(echo "$at" |
        awk '$2 == "fallback:" && $3 == "first" { sub(",", "", $5); print $5 "+" $6 }')
    for r in $runs; do
        dd if=/dev/bootpart bs=512 skip="${r%+*}" count="${r#*+}" 2> /dev/null
    done | head -c "$1" | sha256sum | cut -d ' ' -f 1
}

# open_image: mount the root image on $mnt, through a loop device of loopctl's,
# since BusyBox's mount has no `-o loop`.
open_image()
{
    loopctl attach $image || fail "$image would not attach to a loop device"
    loop=$(awk -v f=$image '$NF == f { sub(/^loop/, "", $1); print $1 }' /proc/loop)
    { mkdir -p $mnt && mount -t ext2 "/dev/loop$loop" $mnt; } || fail "$image would not mount"
    root=1
}

close_image()
{
    { sync && umount $mnt; } || fail "$image would not unmount"
    root=
    loopctl detach "$loop" || fail "$image would not detach from its loop device"
    loop=
}

# put NAME PATH: make PATH the mounted image's record NAME, `generation` or
# `generation.NAME`, as rach2-generation(8) does, or with no PATH remove it.
put()
{
    r=$mnt/etc/rach2
    if [ -n "$2" ]; then
        { echo "$2" > $r/.new && sync && mv -f $r/.new "$r/$1" && sync; } ||
            fail "the record $1 could not be written"
    else
        { rm -f "$r/$1" && sync; } || fail "the record $1 could not be removed"
    fi
}

# pin NAME PATH: keep PATH from the collector as the generation NAME.
pin()
{
    { mkdir -p $pins && ln -sfn "$2" "$pins/$1" && sync; } || fail "$2 could not be pinned as $1"
}

# damaged TOPLEVEL: remove each path of STAGE/paths that does not hash as the
# build's, so that a release started again copies it again, and fail.
damaged()
{
    bad=
    while read -r p; do
        "$1/sw/bin/nix-store" --verify-path "$p" < /dev/null 2> /dev/null || bad="$bad $p"
    done < $STAGE/paths
    # shellcheck disable=SC2086 # the paths are words
    rm -rf $bad
    sync
    fail "removed, since they do not hash as the build's, and a release started again copies them:$bad"
}

new_image()
{
    rm -f $image.new
    # GNU dd leaves the runs of zeros as holes; BusyBox's has no conv=sparse
    # and takes nothing, and then they are written.
    gzip -dc $STAGE/root.ext2.gz | dd of=$image.new bs=1M iflag=fullblock conv=sparse 2> /dev/null
    if ! gzip -dc $STAGE/root.ext2.gz | cmp -s - $image.new; then
        rm -f $image.new
        gzip -dc $STAGE/root.ext2.gz > $image.new
    fi
    sync
    gzip -dc $STAGE/root.ext2.gz | cmp -s - $image.new || fail "the root image did not arrive whole"
    { mv -f $image.new $image && sync; } || fail "$image could not be put in place"
}

# set_zone: give a new root image the time zone of the installed root, as a
# link under /etc/zoneinfo, where NixOS has its zones. The build gave it the
# zone of the computer that made it.
set_zone()
{
    zone=$(readlink /etc/localtime)
    case $zone in
        */zoneinfo/?*) ;;
        *) return 0 ;;
    esac
    open_image
    { rm -f $mnt/etc/localtime && ln -s "/etc/zoneinfo/${zone##*/zoneinfo/}" $mnt/etc/localtime; } ||
        fail "the time zone could not be written"
    close_image
}

stage()
{
    top=$1
    for f in closure registration root.ext2.gz; do
        [ -s $STAGE/$f ] || fail "$STAGE/$f is not there"
    done
    { mkdir -p /nix && mount -o bind /data/nix /nix; } || fail "/data/nix would not mount on /nix"
    store=1
    [ -x "$top/init" ] || fail "$top has no init to start"
    "$top/sw/bin/nix-store" --load-db < $STAGE/registration ||
        fail "the store's paths could not be registered"
    sed 's/^[0-9]*[[:space:]]*//' $STAGE/closure > $STAGE/paths
    xargs "$top/sw/bin/nix-store" --verify-path < $STAGE/paths || damaged "$top"
    "$top/sw/bin/nix-env" -p /nix/var/nix/profiles/system --set "$top" ||
        fail "$top could not be made the system profile"
    sync
    # The mixer of this root, for the volume after a boot of the new one.
    cp "$(command -v mixer)" $home/mixer 2> /dev/null

    if [ ! -f $accepted ] || [ ! -f $image ]; then
        pin running "$top"
        new_image
        set_zone
        echo "nixstage: new"
        return
    fi
    open_image
    if [ ! -d $before ]; then
        { rm -rf $before.new && mkdir $before.new && cp $mnt/etc/rach2/generation $before.new/ &&
            { [ ! -f $mnt/etc/rach2/generation.fallback ] ||
                cp $mnt/etc/rach2/generation.fallback $before.new/; } &&
            sync && mv $before.new $before; } || fail "the image's records could not be kept"
        sync
    fi
    if [ "$(cat $mnt/etc/rach2/generation)" = "$top" ]; then
        close_image
        echo "nixstage: running"
        return
    fi
    pin candidate "$top"
    put generation.candidate "$top"
    close_image
    echo "nixstage: candidate"
}

restore()
{
    [ -d $before ] || return 0
    if [ -f $image ]; then
        open_image
        old=$(cat $before/generation)
        pin running "$old"
        put generation "$old"
        older=$(cat $before/generation.fallback 2> /dev/null)
        [ -z "$older" ] || pin fallback "$older"
        put generation.fallback "$older"
        put generation.candidate ''
        put generation.previous ''
        close_image
    fi
    rm -rf $before
    sync
}

# journal TOPLEVEL: print what the image's last boot since `stage` wrote to its
# journal, for a system that restarted the machine before anyone could ask it.
journal()
{
    { mkdir -p /nix && mount -o bind /data/nix /nix; } || fail "/data/nix would not mount on /nix"
    store=1
    since=$(stat -c %Y $STAGE/paths) || fail "nothing was staged"
    open_image
    "$1/sw/bin/journalctl" -D $mnt/var/log/journal -b --since "@$since" --no-pager ||
        fail "the image's journal could not be read"
    close_image
}

case "${1:-} $#" in
    "spec 1") spec ;;
    "slot 2") slot "$2" ;;
    "stage 2") stage "$2" ;;
    "restore 1") restore ;;
    "journal 2") journal "$2" ;;
    "accept 2")
        { echo "$2" > $accepted.new && sync && mv -f $accepted.new $accepted && sync; } ||
            fail "$accepted could not be written"
        rm -rf $before $STAGE ;;
    *) fail "usage: sh -s spec | slot SIZE | stage TOPLEVEL | restore | journal TOPLEVEL | accept SHA" ;;
esac
