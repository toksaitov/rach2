#!/bin/sh
# Make Sway's background, Debian's wallpaper with the note on the keys of
# keys.svg, in the GNU root that install_root.sh is installing.
#
# Usage: install.sh TREE
#
# install_root.sh runs it once every desktop's tree is in TREE. It writes
# /usr/share/backgrounds/rach2/sway-keys.svg, which 90-rach2.conf gives
# swaybg: keys.svg with the line @WALLPAPER@ replaced by the base64 of the
# wallpaper sway-backgrounds installed. gdk-pixbuf's SVG loader, through
# which swaybg reads an SVG, resolves no file the SVG names, so the
# wallpaper goes in whole as a data URL; the line breaks base64 writes are
# white space, which a data URL's base64 ignores. A root without Sway gets
# nothing.

set -eu

TREE=$1
HERE=$(cd "$(dirname "$0")" && pwd)
WALLPAPER=usr/share/backgrounds/sway/Sway_Wallpaper_Blue_1920x1080.png
BACKGROUND=usr/share/backgrounds/rach2/sway-keys.svg

if [ ! -e "$TREE/usr/bin/sway" ]; then
    echo "gnu: install: sway: no /usr/bin/sway in the root; no background made"
    exit 0
fi
if [ ! -f "$TREE/$WALLPAPER" ]; then
    echo "gnu: install: refused: sway: the root has no /$WALLPAPER" >&2
    exit 1
fi
if [ -e "$TREE/$BACKGROUND" ] || [ -L "$TREE/$BACKGROUND" ]; then
    echo "gnu: install: refused: sway: /$BACKGROUND is already in the root" >&2
    exit 1
fi
if [ "$(grep -c '^@WALLPAPER@$' "$HERE/keys.svg")" -ne 1 ]; then
    echo "gnu: install: refused: sway: keys.svg does not have one line @WALLPAPER@" >&2
    exit 1
fi

if [ ! -d "$TREE/${BACKGROUND%/*}" ]; then
    mkdir -p "$TREE/${BACKGROUND%/*}"
    chmod 0755 "$TREE/${BACKGROUND%/*}"
fi
{
    sed '/^@WALLPAPER@$/,$d' "$HERE/keys.svg"
    base64 < "$TREE/$WALLPAPER"
    sed '1,/^@WALLPAPER@$/d' "$HERE/keys.svg"
} > "$TREE/$BACKGROUND"
chmod 0644 "$TREE/$BACKGROUND"
echo "gnu: install: sway: background /$BACKGROUND"
