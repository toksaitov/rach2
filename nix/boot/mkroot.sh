#!/bin/sh
#
# mkroot.sh: build the small root image of a NixOS system on Rach2.
#
# Usage: mkroot.sh NIX-INIT GENERATION OUTPUT [SIZE]
#
# The image is an ext2 file system with what nix-init(8) needs: itself, the
# file NIX-INIT, as /sbin/init; the record /etc/rach2/generation, which names
# GENERATION, the store path of a generation's top level; and the directories
# the kernel and nix-init mount on. NixOS's activation writes the rest at the
# first boot. SIZE is mke2fs's, 4G by default, and the file is sparse, so it
# takes of the data partition only what the system writes into it: /etc, /var
# and /root, since the store and the homes are not in it.
#
# NIX_ROOT_ZONE is the time zone whose time the system shows, a name of the
# zone database such as Asia/Almaty, or empty for UTC. Unset, it is this
# computer's own, so that an image built on a machine's GNU root, or copied to
# a machine beside this computer, shows the time it is there. The image has it
# as NixOS does, /etc/localtime a link to /etc/zoneinfo/ZONE.
#
# The image is the state of a machine as well as its first program, so it is
# built once, for an installation; a switch of generations writes a record in
# it (rach2-generation(8)) and never replaces it. OUTPUT is written under a
# temporary name, flushed and renamed, so that the name never holds a part of
# an image. Runs with or without root: every file in the image is root's.
#
# Needs mke2fs of e2fsprogs 1.43 or later, for its -d, and debugfs when it
# runs without root.

set -eu

[ $# -eq 3 ] || [ $# -eq 4 ] || {
    echo "usage: mkroot.sh NIX-INIT GENERATION OUTPUT [SIZE]" >&2
    exit 2
}
init=$1 generation=$2 out=$3 size=${4:-4G}

hash=${generation#/nix/store/}
hash=${hash%%-*}
case $generation in
    /nix/store/*/*) hash= ;;
    /nix/store/*-?*) ;;
    *) hash= ;;
esac
[ "${#hash}" -eq 32 ] || {
    echo "mkroot: $generation is not a store path" >&2
    exit 1
}
[ -f "$init" ] || { echo "mkroot: $init is not there" >&2; exit 1; }

# The zone is the path below zoneinfo/ that /etc/localtime leads to, or what
# /etc/timezone says, as rach2-install reads it; one it cannot read is UTC.
if [ "${NIX_ROOT_ZONE+set}" = set ]; then
    zone=$NIX_ROOT_ZONE
else
    zone=$(readlink /etc/localtime 2> /dev/null) || zone=
    case $zone in
        */zoneinfo/?*) zone=${zone##*/zoneinfo/} ;;
        *) zone=$(head -n 1 /etc/timezone 2> /dev/null) || zone= ;;
    esac
fi
case $zone in
    *[!A-Za-z0-9_+/-]* | /* | */ | *//*)
        [ "${NIX_ROOT_ZONE+set}" != set ] || {
            echo "mkroot: $zone is no name of the zone database" >&2
            exit 1
        }
        zone=
        ;;
esac

# The features of the ext2 volumes Rach2's driver writes, as
# tools/image/mkext2.sh gives them.
PROFILE=sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal
PROFILE=$PROFILE,^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize

work=
trap 'rm -rf ${work:+"$work"} "$out.new"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
work=$(mktemp -d "${TMPDIR:-/tmp}/rach2-mkroot.XXXXXX")

umask 022
mkdir "$work/root"
cd "$work/root"
mkdir -p sbin etc/rach2 data nix home run proc sys dev var
mkdir -m 700 root
mkdir -m 1777 tmp
cd "$OLDPWD"
cp "$init" "$work/root/sbin/init"
chmod 755 "$work/root" "$work/root/sbin/init"
printf '%s\n' "$generation" > "$work/root/etc/rach2/generation"
[ -z "$zone" ] || ln -s "/etc/zoneinfo/$zone" "$work/root/etc/localtime"

rm -f "$out.new"
mke2fs -q -F -t ext2 -b 4096 -I 256 -L rach2-nixos -O "$PROFILE" -E root_owner=0:0 \
    -d "$work/root" "$out.new" "$size" 2> "$work/log" || {
    cat "$work/log" >&2
    exit 1
}
# mke2fs gives a file the owner it has here; the image's are root's, as they
# are already when root runs this, on a machine that may have no debugfs.
if [ "$(id -u)" -ne 0 ]; then
    debugfs=$(command -v debugfs) || { echo "mkroot: debugfs: not found" >&2; exit 1; }
    (cd "$work/root" && find . -mindepth 1 | while read -r f; do
        echo "sif ${f#.} uid 0"
        echo "sif ${f#.} gid 0"
    done) > "$work/owners"
    "$debugfs" -w -f "$work/owners" "$out.new" > /dev/null 2> "$work/log" || {
        cat "$work/log" >&2
        exit 1
    }
fi
sync
mv -f "$out.new" "$out"
sync
echo "mkroot: $out: $size, starts $generation and shows the time of ${zone:-UTC}"
