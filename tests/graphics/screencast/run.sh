#!/bin/sh
# Run one ScreenCast check inside a running Wayland session.
#
#   run.sh [-f] [-n FRAMES] BIN OUT
#
# Run as the session's user with WAYLAND_DISPLAY and DBUS_SESSION_BUS_ADDRESS
# of the session, whose portal offers ScreenCast through
# xdg-desktop-portal-wlr with its chooser off. It replaces the running
# portal-wlr, or starts it, with one that logs at TRACE level to
# OUT/xdpw.log, starts BIN/pattern (full screen with -f), waits for its first
# frame, runs BIN/consumer for FRAMES frames (60) into OUT/consumer.log and
# stops the client. It then compares the buffer types: every frame's type in
# the consumer's log, and every type portal-wlr logged as it added a buffer
# to the stream, must be the same one. It prints the consumer's lines and
# portal-wlr's lines about buffers, and
#
#   screencast: result: pass|fail: consumer TYPES, portal-wlr TYPES
#
# and exits 0 when the consumer passed and the types agree.
set -eu
full='' frames=60
while getopts fn: o; do
    case $o in
        f) full=-f ;;
        n) frames=$OPTARG ;;
        *) exit 2 ;;
    esac
done
shift $((OPTIND - 1))
[ $# -eq 2 ] || { echo "usage: run.sh [-f] [-n FRAMES] BIN OUT" >&2; exit 2; }
bin=$1
out=$2
mkdir -p "$out"

client='' xdpw=''
# shellcheck disable=SC2329 # the trap below calls it
cleanup()
{
    [ -z "$client" ] || kill "$client" 2>/dev/null || true
    [ -z "$client" ] || wait "$client" 2>/dev/null || true
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# await FILE PATTERN WHAT: wait for a line of FILE, while the writer lives.
await()
{
    tries=0
    until grep -q "$2" "$1" 2>/dev/null; do
        tries=$((tries + 1))
        [ "$tries" -lt 300 ] || { echo "screencast: $3 did not start" >&2; return 1; }
        sleep 0.2
    done
}

for path in /usr/libexec/xdg-desktop-portal-wlr /usr/lib/xdg-desktop-portal-wlr; do
    [ -x "$path" ] && xdpw=$path && break
done
[ -n "$xdpw" ] || { echo "screencast: no xdg-desktop-portal-wlr" >&2; exit 1; }
# The replacement outlives this script, as the bus's own would.
"$xdpw" -l TRACE -r > "$out/xdpw.log" 2>&1 &
until dbus-send --session --print-reply --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.NameHasOwner \
        string:org.freedesktop.impl.portal.desktop.wlr 2>/dev/null |
        grep -q 'boolean true'; do
    sleep 0.2
done

"$bin/pattern" $full > "$out/pattern.log" 2>&1 &
client=$!
await "$out/pattern.log" '^pattern: drawing ' pattern
cat "$out/pattern.log"

status=0
"$bin/consumer" -n "$frames" > "$out/consumer.log" 2>&1 || status=$?
cat "$out/consumer.log"
kill "$client" 2>/dev/null || true
wait "$client" 2>/dev/null || true
client=''
grep '^pattern: result:' "$out/pattern.log" || true

grep -i 'buffer' "$out/xdpw.log" | sed 's/^/xdpw: /' || true
exit "$status"
