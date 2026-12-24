#!/bin/sh
# session.sh KERNEL PROGRAM DISK OUT: the holds of a desktop in which a terminal
# draws, for 5 s, by bkl/calls. PROGRAM is session.c. DISK is an ext2 file system
# with labwc, foot, seatd, bash, coreutils and Mesa from nixpkgs in /nix/store, a
# /bin with links to them, /graphics with Mesa's folder, a /fonts.conf, and the
# files session and draw of this folder in its root. It is not written to.
here=$(cd "$(dirname "$0")" && pwd)
MEM=2048 exec sh "$here/guest.sh" "$1" "$2" "$4" "" -device virtio-vga-gl -display egl-headless \
    -drive "file=$3,format=raw,if=virtio,snapshot=on"
