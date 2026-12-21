#!/bin/sh
# lenovo.sh: the checks of task 6739 on the LENOVO's trial root, run as root
# over SSH once `trial.sh PASSWORD login` has logged test in at the window.
#
# Usage: lenovo.sh DIR
#
# DIR, mode 0755, holds tests/native/deskprobe.py, mode 0644, and takes the
# pictures. Each step prints `standard: STEP: pass` and what it read, or
# `standard: STEP: fail: WHY`, and the next step runs; the status is 1 when
# one failed. A picture is for the runner to read, as its step's line says.
# camera.png shows the room and stays off the repository. Every program a
# step starts, it stops.

set -u
dir=${1:?usage: lenovo.sh DIR}
status=0
step=start
want='1 2 3 4 5 23 6 19 22 24 20 7 8 9 10'

pass() { echo "standard: $step: pass${1:+: $1}"; }
fail()
{
    echo "standard: $step: fail: $*"
    status=1
}

# inside COMMAND: run a line in test's desktop session and wait for its end.
inside()
{
    systemd-run -q --user --machine=test@ --wait --pipe --collect -- \
        /run/current-system/sw/bin/bash -lc "export WAYLAND_DISPLAY=wayland-0; $1" < /dev/null
}

# start UNIT COMMAND: run a program in test's session as the unit UNIT, which
# stop UNIT ends with every process it started.
start()
{
    systemd-run -q --user --machine=test@ --unit="$1" --collect -- \
        /run/current-system/sw/bin/bash -lc "export WAYLAND_DISPLAY=wayland-0; exec $2" < /dev/null
}

stop() { systemctl --user --machine=test@ stop "$1" 2> /dev/null; }

# main UNIT: the process of UNIT's program.
main() { systemctl --user --machine=test@ show -P MainPID "$1"; }

# shot NAME: a picture of the screen, DIR/NAME.png.
shot()
{
    if inside "grim /tmp/standard-$1.png"; then
        mv "/tmp/standard-$1.png" "$dir/$1.png"
    else
        fail "no picture $1"
    fi
}

# windows: the session's windows, one `toplevel APP_ID<TAB>TITLE` each.
windows() { inside "python3 $dir/deskprobe.py toplevels" | grep '^toplevel ' | sort; }

# escape: press Escape on the keyboard, the AT keyboard before any other, as
# tests/native/xfce.sh finds it. A menu's grab takes no key of wtype's.
escape()
{
    kbd=''
    for node in /dev/input/event*; do
        [ -c "$node" ] || continue
        udevadm info --query=property --name="$node" 2> /dev/null |
            grep -qx 'ID_INPUT_KEYBOARD=1' || continue
        name=$(cat "/sys/class/input/${node##*/}/device/name" 2> /dev/null) || name=''
        case $name in
        'AT Translated Set 2 keyboard') kbd=$node; break ;;
        *) [ -n "$kbd" ] || kbd=$node ;;
        esac
    done
    [ -n "$kbd" ] && python3 "$dir/deskprobe.py" keys "$kbd" esc
}

home=$(getent passwd test | cut -d: -f6)

step=quiet
for light in /sys/class/backlight/*/brightness; do
    [ ! -e "$light" ] || echo 1 > "$light"
done
# SOUND_MIXER_WRITE_VOLUME, 1 of 100 on both sides.
if ! [ -e /dev/mixer ]; then
    pass "backlight 1, no mixer"
elif python3 -c 'import fcntl, os, struct
fcntl.ioctl(os.open("/dev/mixer", os.O_RDWR), 0xC0044D00, struct.pack("i", 0x0101))'; then
    pass "backlight 1, volume 1"
else
    fail "the volume was not set"
fi

step=panel
ids=$(inside "xfconf-query -c xfce4-panel -p /panels/panel-1/plugin-ids" | grep -x '[0-9][0-9]*' | tr '\n' ' ')
ids=${ids% }
panel=$(pgrep -u test xfce4-panel | head -n 1)
if [ "$ids" != "$want" ]; then
    fail "panel-1 has $ids, not $want"
elif ! grep -q libclipman.so "/proc/$panel/maps" ||
    ! grep -q libnotification-plugin.so "/proc/$panel/maps"; then
    fail "the panel $panel has not loaded both plugins"
elif ! [ -e "$home/.config/xfce4/panel/rach2-clipboard-item" ] ||
    ! [ -e "$home/.config/xfce4/panel/rach2-notifications-item" ]; then
    fail "panel-items left no notes"
else
    pass "$ids; panel.png: Clipman's icon before the volume, the battery, the bell"
fi
shot panel

step=clipboard
start standard-copy1 "wl-copy --foreground 'first copied line'"
sleep 2
start standard-copy2 "wl-copy --foreground 'second copied line'"
sleep 2
pasted=$(inside 'wl-paste -n')
inside xfce4-popup-clipman
sleep 2
shot clipman
escape || fail "no keyboard took Escape"
stop standard-copy1
stop standard-copy2
if [ "$pasted" = 'second copied line' ]; then
    pass "clipman.png: Clipman's menu lists second copied line and first copied line"
else
    fail "the clipboard holds '$pasted'"
fi

step=dnd
notify()
{
    inside "gdbus call --session --dest org.freedesktop.Notifications \
        --object-path /org/freedesktop/Notifications \
        --method org.freedesktop.Notifications.Notify \
        standard 0 '' '$1' '$2' '[]' '{}' 5000" > /dev/null
}
inside 'xfconf-query -c xfce4-notifyd -p /do-not-disturb -n -t bool -s true'
notify 'Lecture at ten' 'Held by Do Not Disturb'
sleep 2
shot held
inside 'xfconf-query -c xfce4-notifyd -p /do-not-disturb -s false'
notify 'Lecture at eleven' 'Shown at once'
sleep 1
shot shown
logged=$(python3 -c 'import sqlite3, sys
db = sqlite3.connect("file:%s?mode=ro" % sys.argv[1], uri=True)
print(" | ".join(r[0] for r in db.execute("select summary from notifications")))' \
    "$home/.cache/xfce4/notifyd/log.sqlite" 2>&1)
case "$logged" in
*'Lecture at eleven'*) fail "the log holds the one shown: $logged" ;;
*'Lecture at ten'*) pass "the log holds the one held alone; held.png: the bell crossed out, no popup; shown.png: Lecture at eleven's popup" ;;
*) fail "the log lacks the one held: $logged" ;;
esac

step=camera
if ! [ -c /dev/video0 ]; then
    fail "no /dev/video0"
elif ! inside 'test -r /dev/video0 && test -w /dev/video0'; then
    fail "test cannot open /dev/video0: $(ls -l /dev/video0)"
else
    windows > "$dir/before"
    start standard-guvcview guvcview
    sleep 10
    pid=$(main standard-guvcview)
    open=0
    for fd in "/proc/$pid/fd"/*; do
        case $(readlink "$fd" 2> /dev/null) in /dev/video*) open=$((open + 1)) ;; esac
    done
    new=$(windows | comm -13 "$dir/before" - | tr '\t\n' ' ')
    shot camera
    stop standard-guvcview
    rm -f "$dir/before"
    if [ "$open" -ge 1 ] && [ -n "$new" ]; then
        pass "guvcview $pid has /dev/video0 open, windows $new; camera.png: the camera's picture"
    else
        fail "guvcview $pid: $open descriptors of /dev/video, windows '$new'"
    fi
fi

step=entries
failed=$(inside 'menulibre-menu-validate 2>&1 > /dev/null' | grep '^Failed to load')
if [ -z "$failed" ]; then
    pass "MenuLibre's check found no invalid entry"
else
    fail "$failed"
fi

for program in seahorse menulibre xfce4-panel-profiles mate-calc baobab; do
    step=$program
    windows > "$dir/before"
    start "standard-$program" "$program"
    new=
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
        sleep 1
        new=$(windows | comm -13 "$dir/before" - | tr '\t\n' ' ')
        [ -z "$new" ] || break
    done
    sleep 2
    shot "$program"
    stop "standard-$program"
    if [ -n "$new" ]; then
        pass "$new"
    else
        fail "no window in 15 s"
    fi
done
rm -f "$dir/before"

step=healthy
failed=$(systemctl --failed --plain --no-legend
    systemctl --user --machine=test@ --failed --plain --no-legend)
if [ -z "$failed" ]; then
    pass
else
    fail "failed units: $failed"
fi
exit "$status"
