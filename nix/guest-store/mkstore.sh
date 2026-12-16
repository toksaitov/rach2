#!/bin/sh
#
# mkstore.sh: write an ext2 volume that holds a local Nix store of its own,
# the closure of some store paths with their database, for a test guest that
# changes its store or whose host has no virtiofs.
#
# Usage: mkstore.sh VOLUME PATH...
#
# VOLUME is a new ext2 image whose root is a /nix: `store` with the closure of
# the store paths PATH, and `var/nix/db` with their registration, as Nix's
# local store keeps them. A guest mounts it on /nix, read-only to share it
# between guests' disks, or writable to add and remove paths. Its files are
# root's, through a user namespace, so the script runs without root. The
# image is as large as the closure and a quarter more, and at least 32 MiB.
# Needs Nix, unshare(1) and the mke2fs of e2fsprogs; works beside VOLUME,
# which takes twice the closure's size while it is built.

set -eu

[ $# -ge 2 ] || { echo "usage: mkstore.sh VOLUME PATH..." >&2; exit 2; }
repo=$(cd "$(dirname "$0")/../.." && pwd)
# shellcheck source=tools/setup/e2fsprogs_path.sh
. "$repo/tools/setup/e2fsprogs_path.sh"
volume=$1
shift
for path in "$@"; do
    case $path in
        /nix/store/?*) ;;
        *) echo "mkstore: $path is not in /nix/store" >&2; exit 2 ;;
    esac
done

# The features of the ext2 volumes Rach2's driver writes, as
# tools/image/mkext2.sh gives them.
PROFILE=sparse_super,large_file,filetype,^dir_index,resize_inode,^ext_attr,^has_journal
PROFILE=$PROFILE,^extent,^64bit,^flex_bg,^metadata_csum,^huge_file,^dir_nlink,extra_isize

work=
trap '[ -z "$work" ] || { chmod -R u+w "$work"; rm -rf "$work"; }' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$(dirname "$volume")"
beside=$(cd "$(dirname "$volume")" && pwd)
work=$(mktemp -d "$beside/rach2-mkstore.XXXXXX")

nix --extra-experimental-features nix-command copy --no-check-sigs \
    --to "local?root=$work/root" "$@"
# The guest's accounts of Nix read the store's directories, as an installed
# system's do.
chmod 1775 "$work/root/nix/store"
kib=$(du -sk "$work/root/nix" | cut -f1)
kib=$((kib + kib / 4))
[ "$kib" -ge 32768 ] || kib=32768
rm -f "$volume"
unshare -r mke2fs -q -F -t ext2 -b 4096 -I 256 -L "Rach2 store" -O "$PROFILE" \
    -E root_owner=0:0 -d "$work/root/nix" "$volume" "${kib}k"
paths=$(find "$work/root/nix/store" -mindepth 1 -maxdepth 1 ! -name .links | wc -l)
echo "mkstore: $volume: $paths store paths"
