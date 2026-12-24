#!/bin/sh
# displays.sh KERNEL PROGRAM OUT [BOOT-LINE]: the row `displays` of virtio.c, while
# sizes.py asks QEMU's display for another size every 40 ms through VNC.
here=$(cd "$(dirname "$0")" && pwd)
d=$(mktemp -d "${TMPDIR:-/tmp}/displays.XXXXXX") || exit 1
trap 'rm -rf "$d"' EXIT
: >"$3"
python3 -B "$here/sizes.py" "$d/vnc" "$3" &
sizes=$!
sh "$here/guest.sh" "$1" "$2" "$3" "only=displays $4" -device virtio-vga -vnc "unix:$d/vnc"
kill $sizes 2>/dev/null
wait $sizes 2>/dev/null
