#!/bin/sh
# Build the console system with Docker and containerd and boot the check of
# their containers, from the top of the tree. Needs Nix; the system is x86-64.

set -eu
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

out=build/nix/containers
TMPDIR=$PWD/build/tmp
mkdir -p "$TMPDIR" build/nix
export TMPDIR

make -s ARCH=x86_64 rach2 nix-init
nix-build nix/system -A toplevel --arg modules "[ $PWD/nix/systemd/console.nix \
    $PWD/nix/containers/default.nix $PWD/nix/containers/fixture.nix ]" -o "$out"
# The disk is written anew only when Nix built another generation than the
# one it holds; the check boots an overlay of it.
new=$(readlink -f "$out")
if [ "$(cat "$out.made" 2>/dev/null)" != "$new" ] || [ ! -e "$out.disk" ]; then
    sh tests/system/systemd/mkdisk.sh build/x86_64/nix-init/nix-init "$new" "$out.disk"
    echo "$new" > "$out.made"
fi
python3 -I tests/system/containers/runtime/engine/check.py "$@" "$out.disk"
