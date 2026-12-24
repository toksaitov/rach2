#!/bin/sh
# nixstage.sh: put the NixOS system that release.sh installs on the Lenovo's
# data partition in its place there; run on the machine as `sh -s VERB`, the
# script on stdin.
#
# On the GNU root, or on the recovery system with the data partition mounted on
# /data, which touches no other partition:
#
#   spec            print the data partition as bootctl image names it
#   slot SIZE       print the SHA-256 of the fallback slot's first SIZE bytes
#   have            make the directories that release.sh copies to, and print
#                   `room KIB INODES`, what the partition can take beyond a
#                   twentieth of it, `image kept` or `image new`, as `stage`
#                   will treat the root image, and a line `path NAME` for each
#                   store path that needs no copy
#   stage TOPLEVEL  make the system TOPLEVEL ready for its trial boot
#   restore         undo what a `stage` that no `accept` followed has selected
#   journal TOPLEVEL
#                   print the journal of the last boot from the root image,
#                   of a boot since `stage`, read by TOPLEVEL's journalctl
#
# On the recovery system, which mounts nothing of the disk by itself:
#
#   mount           check and mount on /data the partition labelled `Rach2
#                   data` of the boot partition's disk, unless one is there
#
# On any of the three:
#
#   fallback        print the size and the SHA-256 of the kernel in the
#                   fallback slot, its size read from its ELF header
#
# On the new system:
#
#   keep            record that the root image is the machine's from now on
#   accept          end the release's hold on the system before it
#   collect         remove the generations that nothing selects, and the store
#                   paths and the files that nothing needs after a release
#
# Every verb but `slot`, `fallback` and `mount` first checks that /data is a
# partition of a disk and not a directory of the root, on the GNU root that it
# is one of the installed root's disk, on recovery that it is one of the boot
# partition's, and, when `data_spec` in its environment names the partition
# that release.sh chose, as `spec` printed it then, that /data is that
# partition; it ends before it writes anything when it is not.
#
# `stage` finds in STAGE what release.sh has copied there: `closure`, a line
# `KIB INODES PATH` for each store path the system needs, `registration`, what
# the build's Nix database holds of them, and `root.ext2.gz`, a new root image
# that starts TOPLEVEL (nix/boot/mkroot.sh). The paths themselves are in the
# store of the data partition already, but for a copy that takes the place of
# a damaged path: that one is in REPLACE, and goes into the store once it
# hashes as the build's. `stage` registers the paths with the system's own Nix,
# which then hashes each against the database: every path of `closure`, which
# must name TOPLEVEL and nothing but store paths. One whose contents differ from
# the build's is noted in DAMAGED, so that the release started again copies it
# anew, and stays where it is until that copy is there, since the machine's
# other generations may need it. One that cannot be read, or a Nix that does
# not run, changes nothing.
#
# The root that the script runs on gets no file and no directory, not even when
# the script is cut off, since it may be a system that a release leaves alone:
# the root image is mounted, and the system's programs run, in a directory of
# /dev/shm (make_tree).
#
# Then TOPLEVEL becomes the system profile and is pinned against Nix's
# collector, and the root image follows. A machine gets one once, since it
# holds the machine's accounts and state. Its time zone is the GNU root's, or
# the one that `root_zone` in the environment names, which a stage on recovery
# needs, since recovery has none and the image would keep its builder's. The
# image that a release makes is disposable until the release commits it, and
# UNFINISHED names it for that long by its file system's UUID, from before the
# image has its name: when the directory lists no image, or UNFINISHED names
# the one there, a new image is made and `stage` prints `nixstage: new`. Any
# other image stays, whoever made it, and so does one whose UUID does not
# read. TOPLEVEL becomes its candidate record (rach2-generation(8)), and
# `stage` prints `nixstage: candidate`, or `nixstage: running` when that
# system is the image's own.
#
# What was selected is kept first, in BEFORE: the records, the health and the
# release's name of an image that stays, the pins and the system profile,
# whose generations HELD keeps from Nix's collector for as long.
# `restore` puts all of it back, and can be cut off and run again. It leaves
# alone what somebody has selected since: the records of an image that has
# started another generation, a candidate published since the commit with its
# pin, and a system profile that selects another; and an image that a release
# has committed and no earlier release had made. Each write reaches the disk
# before the next, by a sync that fails when the write-back did, and nothing
# here touches the boot partition, so a machine that stops on the way starts
# what it started before.
#
# Exit 0 on success; otherwise exit 1, the reason on stderr.

home=/data/nixos
STAGE=$home/stage
BEFORE=$home/before
UNFINISHED=$home/unfinished
DAMAGED=$home/damaged
REPLACE=/data/nix/replace
image=$home/root.ext2
pins=/data/nix/var/nix/gcroots/rach2
held=/data/nix/var/nix/gcroots/rach2-before
profiles=/data/nix/var/nix/profiles
tree='' mnt='' records=''
store='' root='' loop='' top='' later=''
NL='
'

fail()
{
    echo "nixstage: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    if [ -n "$root" ]; then
        umount "$mnt" 2> /dev/null
        loop=$(image_loop)
        [ -z "$loop" ] || loopctl detach "$loop"
    fi
    [ -z "$store" ] || { umount "$tree/proc"; umount "$tree/nix"; } 2> /dev/null
    [ -z "$tree" ] || { rm -rf "${tree:?}/home" && rmdir "$tree"/* "$tree"; }
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# flush DIR: put on the disk what was written to the file system of DIR, and
# fail when a write-back of it failed. syncfs(2), which `sync -f` calls, says
# so; sync(2), a bare `sync`, answers 0 whatever became of the writes.
flush()
{
    sync -f "$1"
}

# there PATH: succeed when PATH is there, a dangling link too.
there()
{
    [ -e "$1" ] || [ -L "$1" ]
}

# listed DIR NAME: succeed when DIR lists NAME, also when the inode of NAME
# does not read, for which [ -e ] is false; end when DIR does not list.
listed()
{
    l=$(ls -A "$1") || fail "$1 does not list"
    case $NL$l$NL in
        *"$NL$2$NL"*) return 0 ;;
    esac
    return 1
}

# on_data: end unless /data is a partition of a disk, and not the root's, and,
# when `data_spec` is set, unless it is that partition: on the GNU root the one
# `spec` prints, and on the new system the one its boot line's
# rach2.rootimage= names, which the kernel mounted there.
on_data()
{
    data=$(awk '$2 == "/data" { d = $1 } END { print d }' /proc/mounts)
    of=$(awk '$2 == "/" { d = $1 } END { print d }' /proc/mounts)
    case $data in
        /dev/disk[0-9]*p[0-9]*) ;;
        *) fail "/data is no partition of a disk: ${data:-not mounted}" ;;
    esac
    [ "$data" != "$of" ] || fail "/data is on the root's partition, $of"
    [ -n "${data_spec:-}" ] || return 0
    img=$(tr ' ' '\n' < /proc/cmdline | sed -n 's/^rach2\.rootimage=\([^:]*\):.*$/\1/p')
    chosen=$data_spec data_spec=
    if [ -n "$img" ]; then
        is=$img
        [ "${data##*p}" = "${chosen##*,}" ] || is=
    else
        is=$(spec)
    fi
    data_spec=$chosen
    [ "$is" = "$data_spec" ] || fail "/data is $data, and not the data partition $data_spec that the release chose"
}

# recovery: succeed on the recovery system, whose root is in memory.
recovery()
{
    tr ' ' '\n' < /proc/cmdline | grep -qx 'rach2\.slot=recovery'
}

# spec: print the data partition by its disk's identity, the one the boot line
# gives the installed root or, on the recovery system, the boot partition: the
# first of its disk, which must be the one that /dev/bootpart reads.
spec()
{
    on_data
    key=root
    if recovery; then
        key=boot of=${data%p*}p1
        cmp -s -n 65536 "$of" /dev/bootpart || fail "/data is $data and not on the disk of the boot partition"
    fi
    id=$(tr ' ' '\n' < /proc/cmdline | sed -n "s/^rach2\\.$key=\\([A-Z]*ID=[^,]*\\),\\([0-9]*\\)\$/\\1 \\2/p")
    [ -n "$id" ] || fail "the boot line names the $key partition by no disk's identity"
    [ "${data%p*}" = "${of%p*}" ] && [ "${of##*p}" = "${id#* }" ] ||
        fail "/data is $data and not on the installed root's disk, $of"
    echo "${id% *},${data##*p}"
}

# runs: set `runs` to the runs of sectors of the fallback slot that bootctl
# gives, or to the one its first line names. The new system's bootctl is
# systemd's, and Rach2's is rach2-bootctl there.
runs()
{
    at=$($(command -v rach2-bootctl || echo bootctl) status) || fail "bootctl does not read the boot partition"
    runs=$(echo "$at" | awk '$2 == "fallback:" && $3 == "runs:" { for (i = 4; i <= NF; i++) print $i }')
    [ -n "$runs" ] || runs=$(echo "$at" |
        awk '$2 == "fallback:" && $3 == "first" { sub(",", "", $5); print $5 "+" $6 }')
    [ -n "$runs" ] || fail "bootctl names no sectors of the fallback slot"
}

# slot_bytes: print what the fallback slot holds, through `runs`.
slot_bytes()
{
    for r in $runs; do
        dd if=/dev/bootpart bs=512 skip="${r%+*}" count="${r#*+}" 2> /dev/null
    done
}

# slot SIZE: hash the first SIZE bytes of the fallback slot.
slot()
{
    runs
    slot_bytes | head -c "$1" | sha256sum | cut -d ' ' -f 1
}

# fallback: print the size and the SHA-256 of the kernel in the fallback slot.
# A kernel's section headers come last in its file, so their end, which its
# ELF header gives, is its size; a slot that holds no ELF file of either class
# fails.
fallback()
{
    runs
    size=$(slot_bytes | head -c 64 | od -An -tu1 -v | awk '
        { for (i = 1; i <= NF; i++) b[n++] = $i }
        function le(at, len,   v, i) { v = 0; for (i = len - 1; i >= 0; i--) v = v * 256 + b[at + i]; return v }
        END {
            if (n < 64 || b[0] != 127 || b[1] != 69 || b[2] != 76 || b[3] != 70 || b[5] != 1) exit 1
            if (b[4] == 2) print le(40, 8) + le(58, 2) * le(60, 2)
            else if (b[4] == 1) print le(32, 4) + le(46, 2) * le(48, 2)
            else exit 1
        }') || fail "the fallback slot holds no ELF kernel"
    echo "$size $(slot_bytes | head -c "$size" | sha256sum | cut -d ' ' -f 1)"
}

# mount_data: mount on /data the partition labelled `Rach2 data` of the disk
# whose first partition /dev/bootpart reads, unless a partition is mounted
# there already, once e2fsck -p has checked it, since a power cut leaves it
# unclean and recovery mounts nothing by itself; e2fsck's status 1, faults
# mended, goes on.
mount_data()
{
    recovery || fail "mount is for the recovery system"
    if awk '$2 == "/data" { found = 1 } END { exit !found }' /proc/mounts; then
        spec > /dev/null
        return
    fi
    p=''
    for f in /dev/disk[0-9]*p[0-9]*; do
        cmp -s -n 65536 "${f%p*}p1" /dev/bootpart || continue
        [ "$(dd if="$f" bs=1 skip=1144 count=16 2> /dev/null | tr -d '\000')" = "Rach2 data" ] || continue
        [ -z "$p" ] || fail "$p and $f are both labelled Rach2 data"
        p=$f
    done
    [ -n "$p" ] || fail "no partition of the boot partition's disk is labelled Rach2 data"
    fsck=/sbin/e2fsck
    [ -x $fsck ] || fsck=e2fsck
    $fsck -p "$p" > /dev/null 2>&1
    case $? in
        0 | 1) ;;
        *) fail "e2fsck -p did not mend $p" ;;
    esac
    { mkdir -p /data && mount -t ext4,ext3,ext2 "$p" /data; } || fail "$p would not mount on /data"
    spec > /dev/null
}

# settle: end the replacement of damaged paths that a power cut left halfway,
# between the two renames that put a copy in a path's place.
settle()
{
    for o in /data/nix/replaced/*; do
        there "$o" || continue
        p=${o##*/}
        if there "/data/nix/store/$p"; then
            rm -rf "/data/nix/replaced/${p:?}"
        else
            mv "$o" /data/nix/store/ || fail "$p could not go back into the store"
        fi
    done
    flush /data || fail "the replaced paths could not be settled"
}

# uuid: print the UUID of the ext2, ext3 or ext4 file system on standard input,
# the 16 bytes at 1128; fail when they do not read.
uuid()
{
    u=$(od -An -tx1 -j1128 -N16 | tr -d ' \n') && [ "${#u}" -eq 32 ] && echo "$u"
}

# replaces: succeed when `stage` will make a new root image, as the header
# says.
replaces()
{
    listed $home root.ext2 || return 0
    listed $home unfinished || return 1
    u=$(uuid < $image) || return 1
    grep -qxF "$u" $UNFINISHED
}

have()
{
    spec > /dev/null
    settle
    { mkdir -p /data/nix/store $REPLACE /data/nix/var/nix /data/home $STAGE &&
        rm -rf /data/nix/incoming; } || fail "the directories of the copy could not be made"
    kib=$(df -Pk /data | awk 'NR == 2 { printf "%d", $4 - $2 / 20 }')
    inodes=$(df -Pi /data | awk 'NR == 2 { printf "%d", $4 - $2 / 20 }')
    { [ -n "$kib" ] && [ -n "$inodes" ]; } || fail "df does not say what /data can take"
    echo "room $kib $inodes"
    if replaces; then echo "image new"; else echo "image kept"; fi
    ls /data/nix/store > $STAGE/names || fail "the store could not be listed"
    [ -f $DAMAGED ] || : > $DAMAGED
    awk 'FILENAME == ARGV[1] { bad[$0] = 1; next } !(("/nix/store/" $0) in bad) { print "path " $0 }' \
        $DAMAGED $STAGE/names
}

# make_tree: make the directory `tree`, where the root image is mounted at root
# and the system's programs have their root directory, with the store at nix
# and an empty home. It is in /dev/shm, which the kernel keeps in memory under
# every root; /run is a directory of the disk on the GNU root.
make_tree()
{
    [ -z "$tree" ] || return 0
    tree=$(mktemp -d /dev/shm/nixstage.XXXXXX) || fail "no directory could be made in memory"
    mkdir "$tree/root" "$tree/nix" "$tree/proc" "$tree/home" || fail "the directories in memory could not be made"
    mnt=$tree/root records=$tree/root/etc/rach2
}

# open_store: mount the data partition's store for `inside`, and /proc, where
# Nix reads the name of its own program.
open_store()
{
    make_tree
    # Before the mounts, for a signal that comes during one.
    store=1
    mount -o bind /data/nix "$tree/nix" || fail "/data/nix would not mount on $tree/nix"
    mount -o bind /proc "$tree/proc" || fail "/proc would not mount on $tree/proc"
}

# inside PROGRAM [ARG ...]: run a program of the store with `tree` as its root
# directory, so that what it makes outside /nix, as nix-env makes .nix-defexpr
# in its home, is in memory. The paths it is given are those it sees there.
inside()
{
    HOME=/home TMPDIR=/home chroot "$tree" "$@"
}

# image_loop: print the number of the loop device that has the root image.
image_loop()
{
    awk -v f=$image '$NF == f { sub(/^loop/, "", $1); print $1 }' /proc/loop
}

# open_image: mount the root image on $mnt, through a loop device of loopctl's,
# since BusyBox's mount has no `-o loop`.
open_image()
{
    make_tree
    # Before the image is attached, for a signal that comes meanwhile.
    root=1
    loopctl attach $image || { root=; fail "$image would not attach to a loop device"; }
    loop=$(image_loop)
    mount -t ext4,ext3,ext2 "/dev/loop$loop" "$mnt" || fail "$image would not mount"
}

close_image()
{
    { flush "$mnt" && umount "$mnt"; } || fail "$image would not unmount"
    loopctl detach "$loop" || fail "$image would not detach from its loop device"
    root='' loop=''
}

# put NAME: make standard input the file NAME of the mounted image's records.
put()
{
    { cat > "$records/.new" && flush "$records" && mv -f "$records/.new" "$records/$1" && flush "$records"; } ||
        fail "the record $1 could not be written"
}

# link DIR NAME TARGET: make DIR/NAME a link to TARGET, by a rename, so that
# the name always leads somewhere.
link()
{
    { mkdir -p "$1" && ln -sfn "$3" "$1/.new" && mv -fT "$1/.new" "$1/$2" && flush "$1"; } ||
        fail "$1/$2 could not be made a link to $3"
}

# links DIR PATTERN: print `NAME TARGET` for each link of DIR whose name
# matches PATTERN, but a name that begins with a dot, as `link` makes one on
# the way. Fail, having printed the rest, when DIR does not list or a name
# that matches does not read.
links()
{
    l=$(ls -A "$1") || { echo "nixstage: $1 does not list" >&2; return 1; }
    unread=0
    while IFS= read -r n; do
        # shellcheck disable=SC2254 # it is a pattern
        case $n in
            '' | .*) ;;
            $2)
                if [ -L "$1/$n" ]; then
                    { t=$(readlink "$1/$n") && [ -n "$t" ] && echo "$n $t"; } ||
                        { echo "nixstage: the link $1/$n does not read" >&2; unread=1; }
                elif [ ! -e "$1/$n" ]; then
                    echo "nixstage: $1/$n does not read" >&2
                    unread=1
                fi
                ;;
        esac
    done << EOF
$l
EOF
    return $unread
}

# save: keep what is selected in BEFORE, with the records of an image that
# stays: each record that the image's directory lists, which must read. An
# exchange in that image is ended first.
save()
{
    { rm -rf $BEFORE.new && mkdir $BEFORE.new && echo "$top" > $BEFORE.new/staged; } ||
        fail "what is selected could not be kept"
    if ! replaces; then
        open_image
        exchange
        mkdir $BEFORE.new/records || fail "the image's records could not be kept"
        l=$(ls -A "$records") || fail "the image's records do not list"
        while IFS= read -r n; do
            case $n in
                generation | generation.* | health | release)
                    cp "$records/$n" $BEFORE.new/records/ || fail "the record $n could not be kept"
                    ;;
            esac
        done << EOF
$l
EOF
        close_image
        [ -s $BEFORE.new/records/generation ] || fail "$image names no generation"
    fi
    { links $pins '*' > $BEFORE.new/pins && links $profiles 'system*' > $BEFORE.new/profile; } ||
        fail "what is selected could not be kept"
    hold
    { flush /data && mv $BEFORE.new $BEFORE && flush /data; } || fail "what is selected could not be kept"
}

# exchange: end an exchange of the running generation in the mounted image
# that a cut left halfway, as rach2-generation's settle and forget_previous
# end it: a previous record that names another generation than the running
# one becomes the fallback, its pin first, and then the previous record goes,
# and its pin. The trial's judgement would end it in place of adopting the
# release's candidate.
exchange()
{
    listed "$records" generation.previous || return 0
    prev=$(record "$records/generation.previous") || exit 1
    now=$(record "$records/generation") || exit 1
    if [ -n "$prev" ] && [ "$prev" != "$now" ]; then
        link $pins fallback "$prev"
        echo "$prev" | put generation.fallback || exit 1
    fi
    { rm -f "$records/generation.previous" && flush "$records"; } ||
        fail "the record generation.previous could not be removed"
    rm -f $pins/previous || fail "the pin previous could not be removed"
}

# hold: keep each generation that BEFORE.new names, by a pin, a link of the
# profile or a record, from Nix's collector by a link of its own under HELD,
# since the release replaces the pins that kept it while it may need it
# again; `restore` and `accept` remove them with BEFORE.
hold()
{
    { rm -rf $held && mkdir -p $held &&
        { cut -d ' ' -f 2 $BEFORE.new/pins $BEFORE.new/profile &&
            { ! listed $BEFORE.new records || cat $BEFORE.new/records/generation*; }; } > $BEFORE.new/held; } ||
        fail "the generations before the release could not be held"
    while read -r p; do
        case $p in
            /nix/store/*/*) ;;
            /nix/store/?*) ln -sfn "$p" "$held/${p#/nix/store/}" || fail "$p could not be held" ;;
        esac
    done < $BEFORE.new/held || fail "the generations before the release could not be held"
    flush /data || fail "the generations before the release could not be held"
}

# saved FILE NAME: print the target that FILE of BEFORE gives the link NAME;
# fail when FILE does not read.
saved()
{
    awk -v n="$2" '$1 == n { print $2 }' "$BEFORE/$1" || fail "$BEFORE/$1 does not read"
}

# record FILE: print the store path that the record FILE names, or nothing
# when its directory does not list it; end when it is listed and does not
# read, or is not one store path and its newline as nix-init(8) reads it, byte
# for byte, since `exchange` would write it as the fallback. A NUL byte, which
# the shell drops from what a command prints, is read as a space, which no
# store path has.
record()
{
    if listed "${1%/*}" "${1##*/}"; then
        r=$(tr '\0' ' ' < "$1" && echo .) || fail "the record $1 does not read"
        r=${r%.}
        case $r in
            *"$NL") r=${r%"$NL"} ;;
            *) r= ;;
        esac
        store_path "$r" || fail "the record $1 is not one store path and its newline"
        echo "$r"
    fi
}

# store_path PATH: succeed when PATH is a store path as nix-init(8) takes one:
# /nix/store/, a hash of 32 characters of Nix's base-32 alphabet, a dash and a
# name of 1 to 211 letters, digits and `+-._?=` that does not begin with a dot.
store_path()
{
    base=${1#/nix/store/}
    hash=${base%%-*}
    rest=${base#*-}
    [ "/nix/store/$hash-$rest" = "$1" ] && [ ${#hash} -eq 32 ] && [ ${#rest} -le 211 ] || return 1
    case $hash in
        *[!0123456789abcdfghijklmnpqrsvwxyz]*) return 1 ;;
    esac
    case $rest in
        "" | .* | *[!0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ+._?=-]*)
            return 1
            ;;
    esac
}

# restore_records: put back the records of an image that was there before the
# release, and its pins before them, so that no record names a path that may
# go. Fail when the image has started something since that the release did not
# stage. A candidate that names neither what the release staged nor the one
# before it was published since, from the commit on, and stays with its pin:
# `later` names it for restore_links. A record or a listing that does not
# read ends the script with BEFORE kept, since the release may not have been
# undone.
restore_records()
{
    listed $home root.ext2 || fail "$image is gone, which was there before the release"
    open_image
    now=$(record "$records/generation") || exit 1
    was=$(record $BEFORE/records/generation) || exit 1
    if [ -n "$now" ] && [ "$now" != "$staged" ] && [ "$now" != "$was" ]; then
        close_image
        echo "nixstage: the image has started $now since, and keeps its records"
        return 1
    fi
    now=$(record "$records/generation.candidate") || exit 1
    was=$(record $BEFORE/records/generation.candidate) || exit 1
    [ -z "$now" ] || [ "$now" = "$staged" ] || [ "$now" = "$was" ] || later=candidate
    while read -r name target; do
        [ "$name" = "$later" ] || link $pins "$name" "$target"
    done < $BEFORE/pins || fail "$BEFORE/pins does not read"
    kept=$(ls -A $BEFORE/records) || fail "$BEFORE/records does not list"
    while IFS= read -r n; do
        [ -z "$n" ] || [ "$n" = "${later:+generation.$later}" ] || put "$n" < "$BEFORE/records/$n" ||
            fail "the record $n does not read in $BEFORE"
    done << EOF
$kept
EOF
    l=$(ls -A "$records") || fail "the image's records do not list"
    while IFS= read -r n; do
        case $n in
            generation.* | health | release)
                case $NL$kept$NL in
                    *"$NL$n$NL"*) ;;
                    *)
                        [ "$n" = "${later:+generation.$later}" ] || rm -f "$records/${n:?}" ||
                            fail "the record $n could not be removed"
                        ;;
                esac
                ;;
        esac
    done << EOF
$l
EOF
    close_image
}

# restore_links: put back the system profile, unless it selects something that
# the release did not stage, and the pins but the one that `later` names, and
# remove the links that the release added.
restore_links()
{
    links $pins '*' > $BEFORE/now || fail "the pins do not read"
    while read -r name target; do
        s=$(saved pins "$name") || exit 1
        [ -n "$s" ] || [ "$name" = "$later" ] || rm -f "$pins/${name:?}" ||
            fail "the pin $name could not be removed"
    done < $BEFORE/now || fail "$BEFORE/now does not read"
    while read -r name target; do
        [ "$name" = "$later" ] || link $pins "$name" "$target"
    done < $BEFORE/pins || fail "$BEFORE/pins does not read"
    links $profiles 'system*' > $BEFORE/now || fail "the system profile does not read"
    selected=$(saved now system) || exit 1
    s=$(saved now "$selected") || exit 1
    if [ -n "$selected" ] && [ "$s" = "$staged" ]; then
        old=$(saved profile system) || exit 1
        if [ -n "$old" ]; then
            # A collection since may have removed its link; HELD kept its path.
            s=$(saved profile "$old") || exit 1
            [ -z "$s" ] || listed $profiles "$old" || link $profiles "$old" "$s"
            link $profiles system "$old"
        else
            rm -f $profiles/system || fail "the system profile could not be removed"
        fi
    fi
    links $profiles 'system*' > $BEFORE/now || fail "the system profile does not read"
    selected=$(saved now system) || exit 1
    generations > $BEFORE/now || fail "the generations of the system profile could not be read"
    while read -r name target; do
        s=$(saved profile "$name") || exit 1
        [ "$target" != "$staged" ] || [ "$name" = "$selected" ] || [ -n "$s" ] ||
            rm -f "$profiles/${name:?}" || fail "the profile's link $name could not be removed"
    done < $BEFORE/now || fail "$BEFORE/now does not read"
}

restore()
{
    spec > /dev/null
    settle
    rm -rf $BEFORE.new $BEFORE.old
    if ! listed /data nixos || ! listed $home before; then
        rm -rf $held || fail "$held could not be removed"
        return 0
    fi
    staged=$(cat $BEFORE/staged)
    [ -n "$staged" ] || fail "$BEFORE does not say what was staged"
    if listed $BEFORE records; then
        ! restore_records || restore_links
    elif replaces; then
        restore_links
    else
        # A new image that the release had committed is the machine's, and its
        # generation and pin stay. The release did not end, so its name goes.
        open_image
        if listed "$records" release; then
            grep -qxF "system $staged" "$records/release"
            case $? in
                0) rm -f "$records/release" || fail "the record release could not be removed" ;;
                1) ;;
                *) fail "the record release does not read" ;;
            esac
        fi
        close_image
    fi
    { flush /data && mv $BEFORE $BEFORE.old && flush /data && rm -rf $BEFORE.old $held; } ||
        fail "the selection before the release could not be let go"
}

# registered PATH: print the SHA-256 that the build's registration has for
# PATH, whose entry is a line each for the path, its digest, its size and its
# deriver, then the number of its references and these.
registered()
{
    awk -v want="$1" '
        skip > 0 { skip--; next }
        { n++ }
        n == 1 { path = $0 }
        n == 2 && path == want { print; exit }
        n == 5 { skip = $1; n = 0 }' $STAGE/registration
}

# contents PATH: print the SHA-256 of PATH, as `inside` sees it, as Nix writes
# it out, and fail when it could not be read whole.
contents()
{
    c=$({ { inside "$top/sw/bin/nix-store" --dump "$1" < /dev/null 2> $STAGE/error ||
        echo unread >&3; } | sha256sum | cut -d ' ' -f 1 >&3; } 3>&1)
    [ "${#c}" -eq 64 ] && echo "$c"
}

# replace: put each copy in REPLACE in the place of the store's path of its
# name, once its contents are the build's.
replace()
{
    for new in "$REPLACE"/*; do
        there "$new" || continue
        p=${new##*/}
        want=$(registered "/nix/store/$p")
        is=$(contents "/nix/replace/$p") || fail "the new copy of $p does not read: $(cat $STAGE/error)"
        [ "$is" = "$want" ] || {
            rm -rf "$REPLACE/${p:?}"
            # An earlier release's, whose path this system does not need.
            [ -n "$want" ] || continue
            fail "the new copy of $p does not hash as the build's; a release started again copies it"
        }
        { mkdir -p /data/nix/replaced && flush /data &&
            { ! there "/data/nix/store/$p" || mv "/data/nix/store/$p" /data/nix/replaced/; } &&
            mv "$new" /data/nix/store/ && flush /data; } || fail "$p could not be replaced"
        rm -rf "/data/nix/replaced/${p:?}"
        flush /data || fail "the old copy of $p could not be removed"
        echo "nixstage: replaced $p"
    done
}

# list_paths: write STAGE/paths, the store path that each line of the closure
# names, and set `count` to their number; fail unless every line names one and
# TOPLEVEL is among them, so that what Nix verifies is the whole system.
list_paths()
{
    { awk 'NF != 3 || $3 !~ "^/nix/store/[^/]+$" { bad = 1; exit } { print $3 } END { exit bad }' \
        $STAGE/closure > $STAGE/paths && count=$(wc -l < $STAGE/paths) &&
        [ "$count" -eq "$(wc -l < $STAGE/closure)" ] && grep -qxF "$top" $STAGE/paths; } ||
        fail "$STAGE/closure is not a whole list of the system's store paths"
}

# judge: look at each path of the list by itself after Nix refused some, note
# those whose contents are proved to be others than the build's, and fail if
# there is any, one could not be judged, or the list did not read whole.
# Nothing is removed.
judge()
{
    bad='' unread='' why='' n=0
    while read -r p; do
        n=$((n + 1))
        ! inside "$top/sw/bin/nix-store" --verify-path "$p" < /dev/null 2> $STAGE/refused || continue
        want=$(registered "$p")
        : > $STAGE/error
        if is=$(contents "$p") && [ -n "$want" ] && [ "$is" != "$want" ]; then
            bad="$bad $p"
            echo "$p" >> $DAMAGED
        else
            unread="$unread $p"
            why=$(cat $STAGE/refused $STAGE/error | tail -n 1)
        fi
    done < $STAGE/paths
    flush /data || fail "$DAMAGED could not be written"
    [ "$n" -eq "$count" ] || fail "$n of the $count store paths of $STAGE/paths could be read to verify"
    [ -z "$bad" ] || bad="kept until a release started again replaces them, since they do not hash as the build's:$bad"
    [ -z "$unread" ] ||
        fail "not touched, since they could not be verified (${why:-no reason given}):$unread${bad:+; $bad}"
    [ -z "$bad" ] || fail "$bad"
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
    flush /data || fail "the root image could not be written"
    gzip -dc $STAGE/root.ext2.gz | cmp -s - $image.new || fail "the root image did not arrive whole"
    { mv -f $image.new $image && flush /data; } || fail "$image could not be put in place"
}

# set_zone: give a new root image the time zone of the installed root, or the
# one that `root_zone` in the environment names, since the recovery system has
# none, as a link under /etc/zoneinfo, where NixOS has its zones. The build gave
# it the zone of the computer that made it.
set_zone()
{
    zone=${root_zone:+/zoneinfo/$root_zone}
    [ -n "$zone" ] || zone=$(readlink /etc/localtime)
    case $zone in
        */zoneinfo/?*) ;;
        *) return 0 ;;
    esac
    open_image
    { rm -f "$mnt/etc/localtime" && ln -s "/etc/zoneinfo/${zone##*/zoneinfo/}" "$mnt/etc/localtime"; } ||
        fail "the time zone could not be written"
    close_image
}

stage()
{
    top=$1
    restore
    for f in closure registration root.ext2.gz; do
        [ -s $STAGE/$f ] || fail "$STAGE/$f is not there"
    done
    open_store
    list_paths
    mkdir -p $pins $profiles || fail "the directories of the pins and the profile could not be made"
    save
    replace
    : > $DAMAGED
    inside "$top/sw/bin/nix-store" --load-db < $STAGE/registration ||
        fail "the store's paths could not be registered"
    # As `inside` runs one, which xargs cannot call.
    HOME=/home TMPDIR=/home xargs chroot "$tree" "$top/sw/bin/nix-store" --verify-path < $STAGE/paths || judge
    rm -f $DAMAGED
    # After the check, which notes a generation that has lost its init as
    # damaged, so that the release started again copies it anew.
    [ -x "/data/nix/store/${top##*/}/init" ] || fail "$top has no init to start"
    inside "$top/sw/bin/nix-env" -p /nix/var/nix/profiles/system --set "$top" ||
        fail "$top could not be made the system profile"
    flush /data || fail "the system profile could not be written"
    # The mixer of this root, for the volume after a boot of the new one.
    cp "$(command -v mixer)" $home/mixer 2> /dev/null

    if replaces; then
        # Until the new image has its name, the one it replaces is named too.
        u=$(gzip -dc $STAGE/root.ext2.gz | uuid) || fail "$STAGE/root.ext2.gz holds no file system"
        was=
        ! listed $home unfinished || was=$(cat $UNFINISHED) || fail "$UNFINISHED does not read"
        { printf '%s\n' ${was:+"$was"} "$u" > $UNFINISHED.new && flush /data && mv -f $UNFINISHED.new $UNFINISHED &&
            flush /data; } || fail "$UNFINISHED could not be written"
        link $pins running "$top"
        new_image
        set_zone
        echo "nixstage: new"
        return
    fi
    open_image
    now=$(record "$records/generation") || exit 1
    if [ "$now" = "$top" ]; then
        close_image
        echo "nixstage: running"
        return
    fi
    link $pins candidate "$top"
    echo "$top" | put generation.candidate || exit 1
    close_image
    echo "nixstage: candidate"
}

# journal TOPLEVEL: print what the image's last boot since `stage` wrote to its
# journal, for a system that restarted the machine before anyone could ask it.
# Its times are UTC, since `tree` has no time zone.
journal()
{
    spec > /dev/null
    open_store
    since=$(stat -c %Y $STAGE/paths) || fail "nothing was staged"
    open_image
    inside "$1/sw/bin/journalctl" -D /root/var/log/journal -b --since "@$since" --no-pager ||
        fail "the image's journal could not be read"
    close_image
}

keep()
{
    on_data
    { rm -f $UNFINISHED && flush /data; } || fail "$UNFINISHED could not be removed"
}

accept()
{
    on_data
    if [ -d $BEFORE ]; then
        { rm -rf $BEFORE.old && mv $BEFORE $BEFORE.old && flush /data; } || fail "$BEFORE could not be let go"
    fi
    rm -rf $BEFORE.old $STAGE $held
    flush /data || fail "what the release kept could not be removed"
}

# generations: print `NAME TARGET` for each generation of the system profile,
# a link system-N-link, and fail when one does not read; nothing before Nix
# made the profiles. The links of another profile, such as system-backup-N-link
# of system-backup, are not among them.
generations()
{
    [ -d $profiles ] || return 0
    names=$(ls -A $profiles) || return 1
    while read -r n; do
        g=${n#system-}
        g=${g%-link}
        [ "system-$g-link" = "$n" ] || continue
        case $g in
            '' | *[!0-9]*) continue ;;
        esac
        t=$(readlink "$profiles/$n") || return 1
        echo "$n $t"
    done << EOF
$names
EOF
}

# selection: print the store path of each generation that something selects:
# a pin, the system profile, the running or the booted system, or a record.
# Fail when any of it does not read, since what it selects would be expired.
# A name that its directory lists is there, also when its inode does not read
# and [ -e ] and [ -L ] are false.
selection()
{
    [ -s /etc/rach2/generation ] || return 1
    names=$(ls -A $pins) || return 1
    while read -r n; do
        [ -z "$n" ] || readlink "$pins/$n" || return 1
    done << EOF
$names
EOF
    readlink -f $profiles/system && readlink -f /run/current-system || return 1
    names=$(ls -A /etc/rach2) || return 1
    while read -r n; do
        case $n in
            generation | generation.*) { cat "/etc/rach2/$n" && echo; } || return 1 ;;
        esac
    done << EOF
$names
EOF
    ! listed /run booted-system || readlink -f /run/booted-system
}

# collect: expire each generation of the system profile that is neither the
# profile's own nor the running or the booted system nor pinned or recorded as
# running, candidate, fallback or previous, have Nix remove the store paths
# that no root reaches, and remove what a release or an interrupted one left.
# Nothing is expired when what selects a generation does not read whole. The
# other profiles and the accounts' profiles stay, and so do the paths that a
# program has open. It holds the lock of rach2-generation, whose records it
# reads.
collect()
{
    on_data
    was=$(df -Pk /data | awk 'NR == 2 { print $4 }')
    wasi=$(df -Pi /data | awk 'NR == 2 { print $4 }')
    { exec 9> /run/rach2-generation.lock && flock 9; } || fail "the generations could not be locked"
    mkdir -p $STAGE || fail "$STAGE could not be made"
    selection > $STAGE/selected || fail "what is selected could not be read"
    generations > $STAGE/now || fail "the generations of the system profile could not be read"
    while read -r name target; do
        grep -qxF "$target" $STAGE/selected
        case $? in
            0) continue ;;
            1) ;;
            *) fail "what is selected could not be read again" ;;
        esac
        rm -f "$profiles/${name:?}" || fail "the profile's link $name could not be removed"
        echo "nixstage: expired $name, $target"
    done < $STAGE/now
    rm -rf $STAGE $image.new $BEFORE.new $BEFORE.old /data/nix/incoming $REPLACE /data/nix/replaced
    flush /data || fail "what a release left could not be removed"
    said=$(nix-store --gc 2>&1) || fail "nix-store --gc: $(echo "$said" | tail -n 1)"
    echo "nixstage: $(echo "$said" | tail -n 1)"
    flush /data || fail "what Nix collected could not be written"
    now=$(df -Pk /data | awk 'NR == 2 { print $4 }')
    nowi=$(df -Pi /data | awk 'NR == 2 { print $4 }')
    echo "nixstage: recovered $((now - was)) KiB and $((nowi - wasi)) inodes on /data, which has $now KiB and $nowi inodes free"
}

case "${1:-} $#" in
    "spec 1") spec ;;
    "slot 2") slot "$2" ;;
    "fallback 1") fallback ;;
    "mount 1") mount_data ;;
    "have 1") have ;;
    "stage 2") stage "$2" ;;
    "restore 1") restore ;;
    "journal 2") journal "$2" ;;
    "keep 1") keep ;;
    "accept 1") accept ;;
    "collect 1") collect ;;
    *) fail "usage: sh -s spec | slot SIZE | fallback | mount | have | stage TOPLEVEL | restore | journal TOPLEVEL | keep | accept | collect" ;;
esac
