#!/bin/sh
#
# stage.sh: put a NixOS generation on a machine's data partition, the first
# step of installing the NixOS system beside the GNU root.
#
# Usage: stage.sh NIX-INIT GENERATION DATA [NIX-COPY-OPTION ...]
#
# DATA is the data partition's directory, /data on an installed machine. The
# script copies the closure of GENERATION, a generation's top level, into
# DATA/nix with `nix copy`, which takes the options after DATA: `--from
# http://MAC:8093` takes it from the package cache, and with no option it
# comes from this machine's own store. It then makes GENERATION the first of
# the system profile, pins it as the running generation (rach2-generation(8)),
# makes DATA/home, and builds the root image
# DATA/nixos/root.ext2 that starts it, with mkroot.sh and the nix-init program
# NIX-INIT. The image gets the time zone of the system this runs on, the GNU
# root on an installed machine, unless NIX_ROOT_ZONE names another. What is
# left is bootctl's part, which nix/Readme.md gives.
#
# mkroot.sh leaves holes in the image, and they are filled with zeros here: a
# write into a hole needs a block of the data partition, and on a full one it
# fails, which makes the running system's root read-only. The image has the name
# root.ext2.part until it is filled and on the disk, so that a loss of power
# before that leaves no root.ext2, and the script can be run again.
#
# The image is the installed system's state once it has booted, so a DATA that
# has one already is refused. NIX_ROOT_SIZE is the image's size, 4G unless it
# says otherwise. Needs Nix, and what mkroot.sh needs.

set -eu
umask 022

[ $# -ge 3 ] || {
    echo "usage: stage.sh NIX-INIT GENERATION DATA [NIX-COPY-OPTION ...]" >&2
    exit 2
}
here=$(cd "$(dirname "$0")" && pwd)
init=$1 generation=$2 data=$3
shift 3
[ -d "$data" ] || { echo "stage: $data is not a directory" >&2; exit 1; }
# Nix takes no store below a symbolic link.
data=$(cd "$data" && pwd -P)
image=$data/nixos/root.ext2
[ ! -e "$image" ] || { echo "stage: $image is there already" >&2; exit 1; }

mkdir -p "$data/nixos" "$data/home" "$data/nix/var/nix/profiles"
nix --extra-experimental-features nix-command copy --to "local?root=$data" "$@" "$generation"
# An installed system's accounts of Nix read the store's directories.
chmod 1775 "$data/nix/store"
profiles=$data/nix/var/nix/profiles
# The store is not at /nix here, so a profile's links lead nowhere.
[ -e "$profiles/system" ] || [ -L "$profiles/system" ] || {
    ln -sfn "$generation" "$profiles/system-1-link"
    ln -sfn system-1-link "$profiles/system"
}
# The pin is of its own, since the profile's links may go, and a profile that
# was here keeps the links it had. mkroot.sh writes every file system to the
# disk before the image gets its name, so no image is there without it.
pins=$data/nix/var/nix/gcroots/rach2
mkdir -p "$pins"
ln -sfn "$generation" "$pins/running"
sh "$here/mkroot.sh" "$init" "$generation" "$image.part" "${NIX_ROOT_SIZE:-4G}"
said=$(dd if="$image.part" of="$image.part" bs=1M conv=notrunc,fsync 2>&1) || {
    rm -f "$image.part"
    echo "stage: $image: not written in full: $said" >&2
    exit 1
}
mv -f "$image.part" "$image"
sync
echo "stage: $data: starts $generation"
