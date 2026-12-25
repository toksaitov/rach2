#!/bin/sh
#
# mkdisk.sh: build a disk that Rach2 boots a NixOS generation from, as an
# installed machine's data partition holds one.
#
# Usage: mkdisk.sh NIX-INIT GENERATION DISK [GIB]
#
# DISK is a sparse raw image of GIB GiB, 16 by default, with one GPT partition,
# the data partition: the generation's closure in /nix/store, registered in
# the database under /nix/var/nix, the homes' directory, and the root image
# /nixos/root.ext2 that starts GENERATION by the file NIX-INIT. The partition's
# disk has the GUID below, by which check.py names the image on the kernel's
# line. A boot writes to the disk, so check.py boots a qcow2 overlay of it.
#
# NIX_ROOT_TYPE is the type of the partition's file system and the image's,
# ext2 unless it is ext3 or ext4.
#
# Runs without root: the files belong to the caller on the host and to root in
# the image, through a user namespace. Needs Nix, and the mke2fs, debugfs and
# sfdisk that mkroot.sh and the partition take. Works beside DISK, which takes
# some three times the closure's size while it is built.

set -eu

usage() { echo "usage: mkdisk.sh NIX-INIT GENERATION DISK [GIB]" >&2; exit 2; }
[ $# -eq 3 ] || [ $# -eq 4 ] || usage
repo=$(cd "$(dirname "$0")/../../.." && pwd)
init=$1 generation=$2 disk=$3 gib=${4:-16}
case $gib in ""|*[!0-9]*) usage ;; esac
guid=6e697873-7973-4d31-8000-000000000001
# The partition begins at 1 MiB, and the last MiB is the backup table's.
data_mib=$((gib * 1024 - 2))

. "$repo/tools/image/extprofile.sh"
profile=$(ext_profile "${NIX_ROOT_TYPE:-ext2}") || exit 2

work=
trap '[ -z "$work" ] || { chmod -R u+w "$work"; rm -rf "$work"; }' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$(dirname "$disk")"
# Nix takes no store below a symbolic link.
beside=$(cd "$(dirname "$disk")" && pwd -P)
work=$(mktemp -d "$beside/rach2-mkdisk.XXXXXX")

mkdir -p "$work/data/nixos" "$work/data/home"
nix --extra-experimental-features nix-command copy --no-check-sigs \
    --to "local?root=$work/data" "$generation"
TMPDIR=$work sh "$repo/nix/boot/mkroot.sh" "$init" "$generation" "$work/data/nixos/root.ext2"
# An installed system's accounts of Nix read the store's directories.
chmod 1775 "$work/data/nix/store"
rm -f "$disk"
truncate -s $(((data_mib + 2) * 1048576)) "$disk"
printf 'label: gpt\nlabel-id: %s\nstart=2048, size=%d, type=linux\n' \
    "$guid" $((data_mib * 2048)) | sfdisk -q "$disk"
# shellcheck disable=SC2086 # the profile is several words
unshare -r mke2fs -q -F $profile -L "Rach2 data" \
    -E root_owner=0:0,offset=1048576 -d "$work/data" "$disk" "${data_mib}M"
echo "mkdisk: $disk: starts $generation"
