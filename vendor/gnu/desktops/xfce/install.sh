#!/bin/sh
# Make the Rach2 theme's GTK 3 part in the GNU root that install_root.sh is
# installing: Greybird's dark theme with its blue turned to the terracotta
# of the Rach2 wallpapers.
#
# Usage: install.sh TREE
#
# install_root.sh runs it once every desktop's tree is in TREE. It copies
# /usr/share/themes/Greybird-dark/gtk-3.0, which greybird-gtk-theme
# installed, to /usr/share/themes/Rach2/gtk-3.0, beside the index.theme and
# the frames of labwc that this desktop's tree holds, and rewrites each
# colour of its style sheets whose hue is blue to the same shade of
# terracotta. A root without Xfce gets nothing.

set -eu

TREE=$1
BASE=usr/share/themes/Greybird-dark/gtk-3.0
THEME=usr/share/themes/Rach2/gtk-3.0

if [ ! -e "$TREE/usr/bin/xfce4-session" ]; then
    echo "gnu: install: xfce: no /usr/bin/xfce4-session in the root; no theme made"
    exit 0
fi
if [ ! -f "$TREE/$BASE/gtk.css" ]; then
    echo "gnu: install: refused: xfce: the root has no /$BASE/gtk.css" >&2
    exit 1
fi
if [ -e "$TREE/$THEME" ] || [ -L "$TREE/$THEME" ]; then
    echo "gnu: install: refused: xfce: /$THEME is already in the root" >&2
    exit 1
fi
if ! command -v python3 > /dev/null; then
    echo "gnu: install: refused: xfce: no python3 to recolour the theme with" >&2
    exit 1
fi

mkdir -p "$TREE/${THEME%/*}"
cp -R "$TREE/$BASE" "$TREE/$THEME"
python3 - "$TREE/$THEME" <<'PY'
import colorsys
import os
import re
import sys

# The hue of terracotta, and the hues that count as the base theme's blue.
TARGET, LOW, HIGH = 14 / 360, 185 / 360, 265 / 360


def turned(r, g, b):
    """Return a blue's shade of terracotta, or the colour as it was."""
    h, l, s = colorsys.rgb_to_hls(r / 255, g / 255, b / 255)
    if s < 0.2 or not LOW <= h <= HIGH:
        return r, g, b
    l = min(1.0, l * 1.2) if l < 0.5 else l
    return tuple(int(v * 255 + 0.5) for v in colorsys.hls_to_rgb(TARGET, l, s * 0.85))


def hexed(m):
    return "#%02x%02x%02x" % turned(*(int(m.group(i), 16) for i in (1, 2, 3)))


def listed(m):
    return "%s(%d, %d, %d" % ((m.group(1),) + turned(*(int(m.group(i)) for i in (2, 3, 4))))


changed = 0
for name in sorted(os.listdir(sys.argv[1])):
    if not name.endswith(".css"):
        continue
    path = os.path.join(sys.argv[1], name)
    with open(path, encoding="utf-8") as f:
        old = f.read()
    new = re.sub(r"#([0-9a-fA-F]{2})([0-9a-fA-F]{2})([0-9a-fA-F]{2})\b", hexed, old)
    new = re.sub(r"\b(rgba?)\((\d+), ?(\d+), ?(\d+)", listed, new)
    changed += sum(1 for a, b in zip(old, new) if a != b) > 0
    with open(path, "w", encoding="utf-8") as f:
        f.write(new)
if not changed:
    sys.exit("gnu: install: refused: xfce: the base theme has no blue to turn")
PY
echo "gnu: install: xfce: made /$THEME"
