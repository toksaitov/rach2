#!/bin/sh
#
# payload.sh: build what the Lenovo's trial of the NixOS system puts on its
# data partition, as one tar file.
#
# Usage: payload.sh OUT
#
# The tar holds, from the data partition's root: the store with the closures
# of the generations l1 and l3 of default.nix and its database, the system
# profile at l1, /home, and the root image /nixos/root.ext2 that starts l1,
# all of it root's; and /nixos/trial, which names l1 and l3, a line each.
# Unpacked with `tar -xpf OUT -C /data` on a data partition that has no nix/
# and no nixos/, it is what nix/boot/stage.sh leaves there, but that the zeros
# of the root image are holes, so that the tar stays small. Runs on a Linux
# host with Nix, after `make ARCH=x86_64 nix-init`; it works beside OUT.

set -eu
umask 022

[ $# -eq 1 ] || { echo "usage: payload.sh OUT" >&2; exit 2; }
repo=$(cd "$(dirname "$0")/../../.." && pwd)
out=$1
init=$repo/build/x86_64/nix-init/nix-init
[ -f "$init" ] || { echo "payload: $init: not built" >&2; exit 1; }

work=
trap '[ -z "$work" ] || { chmod -R u+w "$work"; rm -rf "$work"; }; rm -f "$out.new"' EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir -p "$(dirname "$out")"
work=$(mktemp -d "$(cd "$(dirname "$out")" && pwd)/rach2-payload.XXXXXX")

l1=$(nix-build "$repo/tests/system/generations" -A l1 -o "$work/l1")
l3=$(nix-build "$repo/tests/system/generations" -A l3 -o "$work/l3")
mkdir "$work/data"
TMPDIR=$work sh "$repo/nix/boot/stage.sh" "$init" "$l1" "$work/data" --no-check-sigs
nix --extra-experimental-features nix-command copy --no-check-sigs \
    --to "local?root=$work/data" "$l3"
printf 'l1 %s\nl3 %s\n' "$l1" "$l3" > "$work/data/nixos/trial"
tar -C "$work/data" --sparse --hole-detection=raw --numeric-owner --owner=0 --group=0 \
    -cf "$out.new" nix nixos home
mv -f "$out.new" "$out"
echo "payload: $out: l1 $l1, l3 $l3"
