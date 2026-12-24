#!/bin/sh
# camera.sh KERNEL PROGRAM OUT [BOOT-LINE]: camera.c against the emulated USB camera
# of tests/fixtures/uvcredir, unplugged and plugged in again eight times once the
# guest says that the pulls begin.
here=$(cd "$(dirname "$0")" && pwd) top=$(git rev-parse --show-toplevel) out=$3
d=$(mktemp -d "${TMPDIR:-/tmp}/camera.XXXXXX") || exit 1
trap 'exec 9>&-; kill $server 2>/dev/null; wait $server 2>/dev/null; rm -rf "$d"' EXIT
mkfifo "$d/commands" && : >"$out" || exit 1
python3 -B "$top/tests/fixtures/uvcredir/uvcredir.py" "$d/camera" <"$d/commands" >"$out.camera" 2>&1 &
server=$!
exec 9>"$d/commands"
n=0
while [ ! -S "$d/camera" ] && [ $n -lt 50 ]; do sleep 0.1; n=$((n + 1)); done
(
    n=0
    until grep -aq "pulls begin" "$out" || [ $n -ge 400 ]; do sleep 0.1; n=$((n + 1)); done
    for t in 0.9 1.3 0.7 1.6 1.1 0.8 1.9 1.2; do
        sleep $t; echo unplug >&9; sleep 0.25; echo plug >&9
    done
) &
pulls=$!
sh "$here/guest.sh" "$1" "$2" "$out" "uvc $4" -device qemu-xhci,id=xhci \
    -chardev "socket,id=cam,path=$d/camera" -device usb-redir,chardev=cam,bus=xhci.0
kill $pulls 2>/dev/null
wait $pulls 2>/dev/null
