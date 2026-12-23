#!/bin/sh
# check.sh LABWC [LIBDIR]: does this labwc, with the wlroots of LIBDIR when one
# is given, show every X11 window that is drawn once? Four headless desktops
# at once on this PC's Linux, each with a /tmp and processes of its own:
#   plain  windows one after another, nothing forced
#   late   labwc reads its X socket 20 ms late, so a picture comes first
#   queue  libxcb takes the X events that come within 20 ms into its queue
#   fresh  each client connects while a new Xwayland starts, nothing forced
# A line for each, in about a minute, and status 1 when a window was missing.
# TURNS sets the windows of each, 4 by default; KEEP names a directory that
# gets the logs.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
top=$(cd "$here/../../.." && pwd)
labwc=$(readlink -f "$1")
lib=${2:-}
turns=${TURNS:-4}
scratch=$(mktemp -d "${TMPDIR:-/tmp}/x11-lost-window.XXXXXX")
trap 'rm -rf "$scratch"' EXIT
trap 'exit 1' HUP INT TERM
out=${KEEP:-$scratch}
mkdir -p "$out" "$scratch/config"
echo '<labwc_config/>' > "$scratch/config/rc.xml"
cc -O2 -Wall -Wextra -shared -fPIC -o "$scratch/late.so" "$here/late.c"

cat > "$scratch/desk.sh" <<'IN'
# desk.sh SCRATCH LABWC LIB LATE QUEUE CLIENT...: one desktop and its client.
scratch=$1 labwc=$2 lib=$3 late=$4 queue=$5
shift 5
mount -t tmpfs none /tmp
mkdir -p /tmp/run /tmp/home
chmod 700 /tmp/run
unset DISPLAY WAYLAND_DISPLAY
export HOME=/tmp/home XDG_RUNTIME_DIR=/tmp/run LABWC_UPDATE_ACTIVATION_ENV=0
export WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WLR_RENDERER=pixman
env LD_PRELOAD="$scratch/late.so" LATE_MS="$late" QUEUE_MS="$queue" LD_LIBRARY_PATH="$lib" \
    "$labwc" -d --config-dir "$scratch/config" \
    --session 'sh -c "cat /proc/self/environ > /tmp/part; mv /tmp/part /tmp/env; exec sleep 600"' >&2 &
i=0
until [ -s /tmp/env ]; do
    i=$((i + 1))
    [ "$i" -lt 200 ] || { echo "no desktop"; exit 2; }
    sleep 0.1
done
ENV=/tmp/env "$@"
IN

# desk NAME LATE QUEUE GAP: run one desktop in the background.
desk() {
    PYTHONPATH="$top/tests/graphics" unshare -Urnmpf --kill-child --mount-proc \
        timeout 110 sh "$scratch/desk.sh" "$scratch" "$labwc" "$lib" "$2" "$3" \
        python3 "$here/once.py" "$turns" "$4" 8 > "$out/$1.out" 2> "$out/$1.log" &
}
desk plain 0 0 0
desk late 20 0 0
desk queue 0 20 0
desk fresh 0 0 11.2
wait
status=0
for name in plain late queue fresh; do
    result=$(tail -n 1 "$out/$name.out")
    echo "$name: $result"
    [ "$result" = "once: 0 of $turns windows missing" ] || status=1
done
exit $status
