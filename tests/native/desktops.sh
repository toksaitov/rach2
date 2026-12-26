#!/bin/sh
# desktops.sh: the Xfce desktop on the Lenovo's own GPU and panel, as the
# native cases desktops/* of gpu.cases check it on the release's trial boot:
# the session rows the desktops suite checks in QEMU, with keys written to
# the keyboard's event device in place of QMP's, and the ScreenCast of the
# whole panel judged against Linux's on the same machine.
#
#   desktops.sh xfce
#   desktops.sh screencast LINUX
#
# Run as root by etude-guest in the case's workspace, which holds xfce.sh,
# deskprobe.py and frame.py, for `xfce` also tests/graphics/zoom.py, which
# opens the menu, and the ScreenCast test's sources and scripts,
# pattern.c, pattern.h, consumer.c, cc.sh and run.sh of
# tests/graphics/screencast, which the script compiles with the root's GCC.
# LINUX, tests/graphics/ref/lenovo-desktops/linux, has Linux's figures.
#
#   xfce        session   the supervisor starts Xfce; labwc and xfce4-session
#                         run as uid 1001 and descend from the supervisor
#               draw      the test client's pattern in a window, and a
#                         capture of the screen that shows it over an area
#                         of the window's size
#               menu      the Whisker menu, opened by its key, starts foot by
#                         its name, Foot, and foot's window appears
#               cast      a portal ScreenCast session gives the consumer 60
#                         frames of the panel's size, each pattern step later
#                         than the last, each buffer's type printed
#               bus       the id of the bus that foot's environment names is
#                         the one PipeWire, WirePlumber and the portal have,
#                         and each of them holds a connection to it, by the
#                         peer pids the bus gives
#               sigusr2   SIGUSR2 to the supervisor ends the session, no
#                         process of uid 1001 is left and the kernel's log
#                         has the console's return
#               logout    a second session, ended by Xfce's own logout,
#                         leaves no process of uid 1001 either
#   screencast  the test client full screen at the panel's native mode, and
#               the consumer, which offers DMA-BUF with the GPU's modifiers
#               as well as memory, for as many frames as Linux's run took:
#               every frame's step later than the last, the consumer's
#               buffer type the one portal-wlr logged, the rate at least 80%
#               of Linux's, and DMA-BUF when Linux's run had DMA-BUF
#
# Both checks write the desktop user's portal-wlr settings,
# ~/.config/xdg-desktop-portal-wlr/config, with the chooser off, since no
# person is there to choose the output, and put back the file they found, or
# remove the one they made, on every exit, as the desktop user. They then
# leave the session as they found it, and fail when either is not put back.
# Each row prints `desktops: ROW: ...`; the last line is
# `desktops: result: CHECK: pass` or `fail: why`, and the status 0 on a pass.
set -eu

check=${1:-}
tag=desktops
chooser_state='' chooser_dir_made=0 client=''

fail()
{
    echo "desktops: result: $check: fail: $*"
    exit 1
}

# chooser_restore: put back the portal-wlr settings chooser_set found, as
# the desktop user.
# shellcheck disable=SC2329 # the exit trap runs it
chooser_restore()
{
    case $chooser_state in
        kept) as_user cp -p "$out/chooser.found" "$chooser" || return 1 ;;
        absent)
            as_user rm -f "$chooser" || return 1
            [ "$chooser_dir_made" = 0 ] || as_user rmdir "${chooser%/*}" 2> /dev/null || :
            ;;
    esac
    chooser_state=''
}

# cleanup: end the case's programs, put back the chooser before the session
# found starts again, so that its portal reads the user's own settings, and
# turn a pass into a failure when either is not put back.
# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    status=$?
    left=''
    [ -z "$client" ] || end_pids "$client" || :
    # shellcheck disable=SC2046 # process ids
    [ -z "$uid" ] || end_pids $(own_portal) || :
    chooser_restore || left="$chooser was not put back"
    session_restore || left="${left:+$left; }the session was not left as it was found"
    [ -n "$left" ] || return 0
    if [ "$status" = 0 ]; then
        echo "desktops: result: $check: fail: $left"
        exit 1
    fi
    echo "desktops: cleanup: $left" >&2
}

# shellcheck source=tests/native/xfce.sh
. ./xfce.sh
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# own_portal: the pids of the portal-wlr that run.sh started in place of the
# session's, which logs at TRACE level and belongs to no session's group.
own_portal() { pgrep -u "$uid" -f 'xdg-desktop-portal-wlr -l TRACE' || :; }

# chooser_set: turn portal-wlr's chooser off in the desktop user's own
# settings, keeping the file found in `out` for chooser_restore. The home is
# the user's to change, links included, so the user's rights do the work.
chooser_set()
{
    home=$(getent passwd "$desk" | cut -d : -f 6)
    [ -d "$home" ] || fail "no home of $desk"
    chooser=$home/.config/xdg-desktop-portal-wlr/config
    if as_user test -e "$chooser"; then
        as_user cp -p "$chooser" "$out/chooser.found" || fail "$chooser could not be kept"
        chooser_state=kept
    elif as_user test -L "$chooser"; then
        fail "$chooser is a link to nothing"
    else
        as_user test -d "${chooser%/*}" || chooser_dir_made=1
        chooser_state=absent
    fi
    # shellcheck disable=SC2016 # the inner shell expands it
    as_user sh -c 'mkdir -p "${1%/*}" && printf "[screencast]\nchooser_type=none\n" > "$1"' sh "$chooser" ||
        fail "$chooser could not be written"
}

# build: compile the test client and the consumer into bin, with GCC, since
# /bin/cc on the path of a native case may be TinyCC.
build()
{
    for f in pattern.c pattern.h consumer.c cc.sh run.sh; do
        [ -r "$f" ] || fail "no $f in the workspace"
    done
    rm -rf bin
    PATH=/usr/bin:$PATH sh cc.sh "$here" "$here/bin" > build.out 2>&1 || {
        cat build.out
        fail "the test client and the consumer did not compile"
    }
    chmod -R a+rX bin run.sh
}

# panel_mode: the first mode of the connected output, its preferred one.
panel_mode()
{
    for status in /sys/class/drm/card*-*/status; do
        [ "$(cat "$status" 2> /dev/null)" = connected ] || continue
        head -n 1 "${status%status}modes"
        return
    done
}

# ancestor PID OLD: whether process OLD is PID or one of its ancestors.
ancestor()
{
    p=$1
    while [ -n "$p" ] && [ "$p" -gt 1 ]; do
        [ "$p" != "$2" ] || return 0
        p=$(sed 's/^.*) [^ ]* \([0-9]*\) .*/\1/' "/proc/$p/stat" 2> /dev/null) || return 1
    done
    return 1
}

# cast OPTION...: run.sh with OPTIONs in the session, its lines into
# cast.out; the status is run.sh's.
cast()
{
    rm -rf "$out/screencast"
    status=0
    as_session sh "$here/run.sh" "$@" "$here/bin" "$out/screencast" > cast.out 2>&1 || status=$?
    cat cast.out
    # shellcheck disable=SC2046 # process ids
    end_pids $(own_portal) || :
    return "$status"
}

# cast_field KEY: the value after `KEY ` on the consumer's result line.
cast_field()
{
    sed -n "s/^consumer: result: .*[ ,]$1 \([^ ,]*\).*/\1/p" cast.out | tail -n 1
}

case $check in
    xfce) [ $# -eq 1 ] || check='' ;;
    screencast) [ $# -eq 2 ] || check='' ;;
    *) check='' ;;
esac
[ -n "$check" ] || {
    echo "usage: desktops.sh xfce | screencast LINUX" >&2
    exit 2
}
desk_init
build
chooser_set
mode=$(panel_mode)
[ -n "$mode" ] || fail "no connected output with a mode"

if [ "$check" = screencast ]; then
    linux=$(cd "$(dirname "$2")" && pwd)/$(basename "$2")
    [ -r "$linux" ] || fail "no $2"
    linux_rate=$(linux_figure screencast-rate) linux_type=$(linux_figure screencast-type)
    frames=$(linux_figure screencast-frames)
    [ -n "$linux_rate" ] && [ -n "$linux_type" ] && [ -n "$frames" ] ||
        fail "Linux's screencast-rate, screencast-type or screencast-frames is not recorded in $2 yet"
    xfce_start || fail "the Xfce session did not start"
    # The desktop's own clients map before the pattern's window.
    wait_for panel_up || fail "xfce4-panel is not on the session bus"
    cast -f -n "$frames" || fail "$(grep '^screencast: result: ' cast.out || tail -n 1 cast.out)"
    size=$(sed -n 's/^consumer: portal: stream node [0-9]* size //p' cast.out | tail -n 1)
    rate=$(cast_field rate)
    types=$(sed -n 's/^screencast: result: pass: consumer \(.*\), portal-wlr .*/\1/p' cast.out)
    echo "desktops: screencast: $size, $frames frames, rate ${rate:-none}, $types; Linux's rate $linux_rate, $linux_type"
    [ "$size" = "$mode" ] || fail "the stream is $size, and the panel's mode $mode"
    [ -n "$rate" ] || fail "the consumer printed no rate"
    awk -v r="$rate" -v l="$linux_rate" 'BEGIN { exit !(r >= 0.8 * l) }' ||
        fail "the rate, $rate, is under 80% of Linux's $linux_rate"
    if [ "$linux_type" = DmaBuf ] && [ "$types" != DmaBuf ]; then
        fail "the frames came as $types where Linux's came as DmaBuf"
    fi
    echo "desktops: result: screencast: pass"
    exit 0
fi

# session
xfce_start || fail "the Xfce session did not start"
sup=$(cat "$pidfile")
for name in labwc xfce4-session; do
    pid=$(pgrep -x "$name" | head -n 1) || pid=''
    [ -n "$pid" ] || fail "session: no $name runs"
    owner=$(awk '$1 == "Uid:" { print $2, $3, $4, $5 }' "/proc/$pid/status")
    [ "$owner" = "$uid $uid $uid $uid" ] || fail "session: $name runs as uid $owner"
    ancestor "$pid" "$sup" || fail "session: $name, pid $pid, does not descend from the supervisor, pid $sup"
    echo "desktops: session: $name pid $pid uid $uid under the supervisor $sup"
done
[ "$(desk_state state)" = serving ] || fail "session: the supervisor's state is $(desk_state state)"

# draw
wait_for panel_up || fail "draw: xfce4-panel is not on the session bus"
in_session "$out/pattern.log" "$here/bin/pattern"
client=$started
drawing() { grep -q '^pattern: drawing ' "$out/pattern.log"; }
wait_for drawing || fail "draw: the test client drew nothing: $(tail -n 1 "$out/pattern.log")"
drawn=$(sed -n 's/^pattern: drawing \([0-9]*x[0-9]*\) .*/\1/p' "$out/pattern.log" | tail -n 1)
sleep 1
capture "$out/draw.png" || fail "draw: no capture of the screen"
found=$(python3 "$probe" pattern "$out/draw.png") || fail "draw: the capture shows no pattern: $found"
echo "desktops: draw: window $drawn; $found"
box=$(echo "$found" | sed -n 's/.* box [0-9]*,[0-9]* \([0-9]*x[0-9]*\)$/\1/p')
# The decoder samples one pixel in 8 and pairs it with the square 32 to
# its right, so the area it finds is the window's within a square.
awk -v a="$drawn" -v b="$box" 'BEGIN {
    split(a, w, "x"); split(b, f, "x")
    dw = w[1] - f[1]; dh = w[2] - f[2]
    exit !(dw <= 48 && dw >= -48 && dh <= 48 && dh >= -48)
}' || fail "draw: the pattern covers $box of the capture, and the window is $drawn"
end_pids "$client" || :
client=''

# menu
foot_up() { has_toplevel app foot; }
! foot_up || fail "menu: a foot window is there before the menu started one"
open_menu Foot || fail "menu: the menu did not start foot"
wait_for foot_up || fail "menu: no foot window appeared: $(toplevels 2>&1 | tr '\n' ' ')"
foot=$(pgrep -u "$uid" -x foot | head -n 1) || foot=''
[ -n "$foot" ] || fail "menu: no foot process of uid $uid"
echo "desktops: menu: foot pid $foot, $(toplevels | grep -c '^toplevel ') windows"

# cast
cast -n 60 || fail "cast: $(grep '^screencast: result: ' cast.out || tail -n 1 cast.out)"
size=$(sed -n 's/^consumer: portal: stream node [0-9]* size //p' cast.out | tail -n 1)
[ "$size" = "$mode" ] || fail "cast: the stream is $size, and the panel's mode $mode"
echo "desktops: cast: $(grep '^screencast: result: ' cast.out), $size"

# bus
bus_id() { python3 "$probe" run "$1" python3 "$probe" bus session 2> /dev/null | awk '$1 == "id" { print $2 }'; }
python3 "$probe" run "$foot" python3 "$probe" bus session > bus.out 2>&1 || {
    cat bus.out
    fail "bus: foot's environment reaches no session bus"
}
menu_id=$(awk '$1 == "id" { print $2 }' bus.out)
[ -n "$menu_id" ] || fail "bus: the session bus gave no id"
for name in pipewire wireplumber xdg-desktop-portal; do
    pids=$(pgrep -u "$uid" -f "(^|/)$name( |\$)" | tr '\n' ' ') || pids=''
    pid=${pids%% *}
    [ -n "$pid" ] || fail "bus: no $name of uid $uid"
    id=$(bus_id "$pid")
    # The bus's peer pids: a connection of any process of the program.
    held=$(awk -v p=" $pids" '$1 == "conn" && index(p, " " $3 " ") { n++ } END { print n + 0 }' bus.out)
    echo "desktops: bus: $name pid $pids: id ${id:-none}, $held connections"
    [ "$id" = "$menu_id" ] || fail "bus: $name has the bus ${id:-none}, and foot $menu_id"
    [ "$held" -gt 0 ] || fail "bus: $name holds no connection to the bus foot has"
done
echo "desktops: bus: id $menu_id"

# sigusr2
last=$(dmesg | tail -n 1)
kill -USR2 "$sup"
wait_for session_idle || fail "sigusr2: the session did not end"
wait_n 100 user_gone ||
    fail "sigusr2: processes of uid $uid remain: $(pgrep -u "$uid" -l | tr '\n' ' ')"
console_back() { new_log "$last" | grep -q 'console: card[0-9]*: taken back from a master'; }
wait_n 50 console_back || fail "sigusr2: the kernel's log has no console return"
echo "desktops: sigusr2: no process of uid $uid; $(new_log "$last" | grep 'console: card' | tail -n 1)"

# logout
xfce_start || fail "logout: the second session did not start"
wait_for panel_up || fail "logout: xfce4-panel is not on the session bus"
wait_for manager_idle || fail "logout: Xfce's session manager did not become idle"
as_session_to "$out/logout.log" xfce4-session-logout --logout --fast ||
    fail "logout: xfce4-session-logout exited $?: $(tail -n 1 "$out/logout.log")"
wait_for session_idle || fail "logout: the session did not end"
wait_n 100 user_gone ||
    fail "logout: processes of uid $uid remain: $(pgrep -u "$uid" -l | tr '\n' ' ')"
echo "desktops: logout: no process of uid $uid"
echo "desktops: result: xfce: pass"
