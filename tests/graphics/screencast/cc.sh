#!/bin/sh
# Compile the pattern client and the consumer in a Debian 13 guest, or in
# Rach2's GNU root for the desktops suite.
#
#   cc.sh SRC OUT
#
# SRC holds pattern.c, consumer.c and pattern.h; OUT receives `pattern`,
# `consumer` and the xdg-shell protocol code that wayland-scanner makes for
# the client. The guest needs the packages DEPS names, which build.sh and
# debian.sh install from its snapshot for the boot alone. CC names the
# compiler, cc unless given; in Rach2's GNU root cc is TinyCC, which links
# static programs alone, and the desktops probe gives gcc.
set -eu
src=$1
out=$2
# Rach2's GNU root has the pkgconf port, which searches /usr/lib/pkgconfig
# and /usr/share/pkgconfig alone; Debian's .pc files are in the multiarch
# directory, which Debian's own pkgconf already searches.
PKG_CONFIG_PATH=${PKG_CONFIG_PATH:+$PKG_CONFIG_PATH:}/usr/lib/x86_64-linux-gnu/pkgconfig
export PKG_CONFIG_PATH
mkdir -p "$out"
xml=/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml
wayland-scanner client-header "$xml" "$out/xdg-shell-client-protocol.h"
wayland-scanner private-code "$xml" "$out/xdg-shell-protocol.c"
cc=${CC:-cc}
flags='-std=gnu99 -O2 -g -Wall -Wextra -Werror'
# shellcheck disable=SC2046,SC2086 # flags and pkg-config's output are words
$cc $flags -I"$out" -I"$src" -o "$out/pattern" "$src/pattern.c" \
    "$out/xdg-shell-protocol.c" $(pkg-config --cflags --libs wayland-client)
# shellcheck disable=SC2046,SC2086 # flags and pkg-config's output are words
$cc $flags -I"$src" -o "$out/consumer" "$src/consumer.c" \
    $(pkg-config --cflags --libs libpipewire-0.3 gio-unix-2.0 egl glesv2 gbm)
