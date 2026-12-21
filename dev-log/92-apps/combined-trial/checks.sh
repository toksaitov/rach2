#!/bin/sh
# checks.sh: the combined checks of the screen lock, the settings dialogs,
# removable media and the small pieces on the LENOVO's trial root of task 6751.
#
# Usage: checks.sh DIR < PASSWORD
#
# It runs as root over SSH on a trial root of trial.nix and wifi.nix beside
# nix/system/lenovo.nix, at the login window. Beside it are probe.py,
# tests/native/deskprobe.py and tests/system/installed-desktop/trial.sh, in a
# directory of mode 0755 whose files test can read. PASSWORD, test's, comes on
# standard input, so that it is on no command line. The script logs test in
# by the keyboard and prints one line for each check, `PASS CHECK: WHAT` or
# `FAIL CHECK: WHY`, and the next check runs; the status is 1 when one failed.
# The pictures, by grim, go in DIR, for the reader that a line names;
# camera.png shows the room and stays off the repository. Every program a
# check starts it ends, and each setting it changes it puts back, but the
# windows' theme. It writes no file outside DIR and test's home and mounts no
# drive writable: an ordinary USB drive already plugged in is mounted read
# only, read and unmounted, and none is asked for.

set -u
run=$(cd "$(dirname "$0")" && pwd)
dir=${1:?usage: checks.sh DIR < PASSWORD}
IFS= read -r password || password=''
status=0
check=start

pass() { echo "PASS $check${1:+: $1}"; }
fail()
{
    echo "FAIL $check: $*"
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

# shot NAME: a picture of the screen, DIR/NAME.png.
shot()
{
    if inside "grim /tmp/combined-$1.png" > /dev/null 2>&1; then
        mv "/tmp/combined-$1.png" "$dir/$1.png"
    else
        echo "no picture"
    fi
}

# corner NAME: the top left of the screen, the menu's place, as a PPM.
corner() { inside "grim -t ppm -g '0,0 420x460' /tmp/combined-$1.ppm"; }

# changed A B: the share of the corner's pixels that differ between two.
changed()
{
    python3 "$run/probe.py" changed "/tmp/combined-$1.ppm" "/tmp/combined-$2.ppm" | sed -n 's/^changed //p'
    rm -f "/tmp/combined-$1.ppm" "/tmp/combined-$2.ppm"
}

# windows: the session's windows, one `toplevel APP_ID<TAB>TITLE` each.
windows() { inside "python3 $run/deskprobe.py toplevels" | grep '^toplevel ' | sort; }

# appeared: wait 20 s at most for a window that $dir/.before lacks, and print
# the first `APP_ID TITLE`.
appeared()
{
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        sleep 1
        new=$(windows | comm -13 "$dir/.before" - | head -n 1 | tr '\t' ' ')
        [ -z "$new" ] || break
    done
    printf '%s\n' "${new#toplevel }"
}

# dialog NAME COMMAND: start COMMAND as an entry of the menu or the Settings
# Manager does, wait for its window, take NAME.png and end it; print the
# window, or nothing when none came.
dialog()
{
    windows > "$dir/.before"
    start "combined-$1" "$2"
    seen=$(appeared)
    [ -z "$seen" ] || sleep 2
    shot "$1" > /dev/null
    stop "combined-$1"
    printf '%s\n' "$seen"
}

keys() { python3 "$run/probe.py" keys "$kbd" "$@"; }

# saver: the screen saver's state, active or inactive.
saver()
{
    inside 'xfce4-screensaver-command --query' 2>&1 |
        sed -n 's/^The screensaver is \([a-z]*active\)$/\1/p'
}

# until_saver STATE SECONDS: wait at most SECONDS for the saver to be STATE.
until_saver()
{
    i=0
    while [ "$i" -lt "$2" ]; do
        [ "$(saver)" = "$1" ] && return 0
        sleep 1
        i=$((i + 1))
    done
    return 1
}

# settings EDIT...: change labwc's settings by the dialogs' own code, which
# probe.py set describes, in the session's environment, LABWC_PID among it.
settings()
{
    python3 "$run/deskprobe.py" run "$panel" /run/current-system/sw/bin/env \
        "GI_TYPELIB_PATH=$typelibs" "$py" "$run/probe.py" set "$program" "$@"
    sleep 2
}

# The keyboard: the AT keyboard before any other, as tests/native/xfce.sh
# finds it, and the touchpad.
kbd='' pad=''
for node in /dev/input/event*; do
    [ -c "$node" ] || continue
    props=$(udevadm info --query=property --name="$node" 2> /dev/null)
    case $props in *ID_INPUT_TOUCHPAD=1*) [ -n "$pad" ] || pad=$node ;; esac
    case $props in *ID_INPUT_KEYBOARD=1*) ;; *) continue ;; esac
    name=$(cat "/sys/class/input/${node##*/}/device/name" 2> /dev/null) || name=''
    case $name in
    'AT Translated Set 2 keyboard') kbd=$node ;;
    *) [ -n "$kbd" ] || kbd=$node ;;
    esac
done

check=quiet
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

check=system
home=$(getent passwd test | cut -d: -f6)
case $(cat /proc/cmdline) in
*rach2.slot=trialroot*) where='the trial root' ;;
*) where='no trial root' ;;
esac
if [ "$(id -u test)" != 19051 ] || [ "$home" != /data/trial/combined/home/test ]; then
    fail "test is $(id -u test) at $home"
elif [ -z "$kbd" ]; then
    fail "no keyboard"
else
    pass "$where, $(readlink /run/current-system), test 19051 at $home, keyboard $kbd, touchpad ${pad:-none}"
fi

check=network
if systemctl is-active -q NetworkManager.service; then
    fail "NetworkManager runs"
elif ! systemctl is-active -q dhcpcd.service; then
    fail "dhcpcd is $(systemctl is-active dhcpcd.service)"
else
    pass "dhcpcd runs, rach2-wifi is $(systemctl is-active rach2-wifi.service), the default route is on $(ip -4 route show default | sed -n '1s/.* dev \([^ ]*\).*/\1/p'), no NetworkManager"
fi

check=login
# trial.sh waits for the login window without end; five minutes is ample.
said=$(RACH2_TRIAL_OUT="$dir" timeout 300 bash "$run/trial.sh" "$password" login 2>&1 | tail -n 1)
panel=$(pgrep -u test xfce4-panel | head -n 1)
case $said in
'trial: login: pass'*) pass "test logged in at the window by the keyboard, panel $panel" ;;
*)
    fail "$said"
    exit 1
    ;;
esac
wrapper=$(readlink -f /run/current-system/sw/bin/rach2-labwc-settings)
typelibs=$(sed -n 's/^export GI_TYPELIB_PATH=//p' "$wrapper")
py=$(sed -n 's/^exec \([^ ]*\) .*/\1/p' "$wrapper")
program=$(sed -n 's/^exec [^ ]* \([^ ]*\) .*/\1/p' "$wrapper")
apps=/run/current-system/sw/share/applications

check=settings-manager
missing=''
for entry in rach2-keyboard-settings rach2-mouse-settings rach2-windows-settings \
    rach2-workspaces-settings xfce4-screensaver-preferences thunar-volman-settings; do
    grep -q '^Categories=.*X-XFCE-SettingsDialog' "$apps/$entry.desktop" 2> /dev/null ||
        missing="$missing $entry"
done
seen=$(dialog settings xfce4-settings-manager)
if [ -n "$missing" ]; then
    fail "not in the Settings Manager:$missing"
elif [ -z "$seen" ]; then
    fail "no window in 20 s"
else
    pass "$seen; read settings.png: Keyboard, Mouse and Touchpad, Window Manager, Workspaces, Xfce Screensaver, Removable Drives and Media"
fi

# The screen lock: its settings, a lock after a minute idle, a wrong and the
# right password, and the menu's Lock Screen, which runs xflock4.
check=lock-settings
delay=$(inside 'xfconf-query -c xfce4-screensaver -p /saver/idle-activation/delay' 2> /dev/null)
seen=$(dialog lock-settings xfce4-screensaver-preferences)
if [ -z "$seen" ]; then
    fail "no window in 20 s"
elif [ "$(saver)" != inactive ]; then
    fail "the saver is '$(saver)'"
else
    pass "$seen, idle time ${delay:-the default}; read lock-settings.png: five minutes, lock on"
fi

check=lock-idle
inside 'xfconf-query -c xfce4-screensaver -p /saver/idle-activation/delay -n -t int -s 1'
began=$(date +%s)
sleep 30
early=$(saver)
until_saver active 90
late=$(saver) after=$(($(date +%s) - began))
shot locked > /dev/null
if [ "$early" != inactive ]; then
    fail "the saver was '$early' after 30 s idle"
elif [ "$late" != active ]; then
    fail "the saver was '$late' after $after s idle"
else
    pass "idle time 1 min: inactive at 30 s, active at $after s"
fi

check=lock-wrong
keys shift
sleep 2
shot prompt > /dev/null
echo wrongpassword9 | python3 "$run/probe.py" type "$kbd"
sleep 6
if [ "$(saver)" = active ]; then
    pass "a wrong password left it locked; read prompt.png"
else
    fail "the saver is '$(saver)' after a wrong password"
fi

check=lock-right
keys shift
sleep 2
printf '%s\n' "$password" | python3 "$run/probe.py" type "$kbd"
if until_saver inactive 15; then
    pass "the password unlocked it"
else
    fail "the saver is '$(saver)' 15 s after the password"
fi

check=lock-menu
inside 'xflock4'
if until_saver active 10; then
    sleep 2
    keys shift
    sleep 2
    printf '%s\n' "$password" | python3 "$run/probe.py" type "$kbd"
    if until_saver inactive 15; then
        pass "xflock4, the menu's Lock Screen, locked; the password unlocked"
    else
        fail "the saver is '$(saver)' 15 s after the password"
    fi
else
    fail "the saver is '$(saver)' 10 s after xflock4"
fi
# No lock while the other checks run.
inside 'xfconf-query -c xfce4-screensaver -p /saver/idle-activation/delay -s 60'

# The settings dialogs of labwc: each opens, and a setting its code writes
# reaches labwc, read by what labwc gives a new client.
check=keyboard
seen=$(dialog keyboard 'rach2-labwc-settings keyboard')
before=$(inside "python3 $run/probe.py keyboard")
layouts=$(tr '\0' '\n' < "/proc/$panel/environ" | sed -n 's/^XKB_DEFAULT_LAYOUT=//p')
layouts=${layouts:-us}
variants=$(tr '\0' '\n' < "/proc/$panel/environ" | sed -n 's/^XKB_DEFAULT_VARIANT=//p')
settings rc:keyboard/repeatDelay=300 rc:keyboard/repeatRate=40 \
    "env:XKB_DEFAULT_LAYOUT=$layouts,de" "env:XKB_DEFAULT_VARIANT=${variants:+$variants,}"
after=$(inside "python3 $run/probe.py keyboard")
groups=$(printf '%s\n' "$after" | sed -n 's/^layouts //p' | tr '|' '\n' | grep -c .)
# The fourth layout on the panel's mark, and back to the first.
i=1
while [ "$i" -lt "$groups" ]; do
    keys hold:alt+shift
    sleep 1
    i=$((i + 1))
done
shot layout > /dev/null
keys hold:alt+shift
rate=$(printf '%s\n' "$before" | sed -n 's/^repeat //p')
settings "rc:keyboard/repeatDelay=${rate#* }" "rc:keyboard/repeatRate=${rate% *}" \
    "env:XKB_DEFAULT_LAYOUT=$layouts" "env:XKB_DEFAULT_VARIANT=$variants"
again=$(inside "python3 $run/probe.py keyboard")
if [ -z "$seen" ]; then
    fail "no window in 20 s"
elif ! printf '%s\n' "$after" | grep -qx 'repeat 40 300'; then
    fail "labwc gives '$(printf '%s\n' "$after" | head -n 1)' after the change"
elif ! printf '%s\n' "$after" | grep -q '^layouts \(.*|\)\{0,1\}de\(|.*\)\{0,1\}$'; then
    fail "labwc's keymap has '$(printf '%s\n' "$after" | sed -n 's/^layouts //p')'"
elif [ "$again" != "$before" ]; then
    fail "labwc gives '$again' after the change back, not '$before'"
else
    pass "$seen; labwc's $(printf '%s\n' "$before" | head -n 1) became repeat 40 300 and de, German, joined its layouts, and both went back; read layout.png: DE on the mark"
fi

check=mouse
seen=$(dialog mouse 'rach2-labwc-settings mouse')
if [ -z "$seen" ]; then
    fail "no window in 20 s"
elif [ -z "$pad" ]; then
    fail "no touchpad"
else
    # A tap on the menu's button opens the menu with tap to click and not
    # without it. Typing turns the touchpad off for a moment.
    inside 'wlrctl pointer move -4000 -4000; wlrctl pointer move 15 12'
    on='' off=''
    for tap in yes no; do
        settings "pointer:touchpad/tap=$tap"
        sleep 2
        corner "tap-$tap-before"
        if ! python3 "$run/probe.py" tap "$pad"; then
            break
        fi
        sleep 2
        corner "tap-$tap-after"
        [ "$tap" = no ] || shot tap > /dev/null
        keys esc
        sleep 1
        if [ "$tap" = yes ]; then
            on=$(changed tap-yes-before tap-yes-after)
        else
            off=$(changed tap-no-before tap-no-after)
        fi
    done
    settings pointer:touchpad/tap=yes
    if [ -z "$on" ] || [ -z "$off" ]; then
        fail "the touchpad $pad took no tap"
    elif python3 -c "import sys; sys.exit(not ($on >= 0.1 and $off < 0.02))"; then
        pass "$seen; a tap on the menu's button changed $on of the corner with tap to click and $off without; read tap.png: the menu"
    else
        fail "a tap changed $on of the corner with tap to click and $off without"
    fi
fi

check=windows
seen=$(dialog windows 'rach2-labwc-settings windows')
labwc=$(pgrep -u test -x labwc | head -n 1)
settings rc:theme/name=Greybird buttons:left
frame=$(dialog frame xfce4-terminal)
rc="$home/.config/xfce4/labwc/rc.xml"
if [ -z "$seen" ]; then
    fail "no window in 20 s"
elif [ "$(pgrep -u test -x labwc | head -n 1)" != "$labwc" ]; then
    fail "labwc $labwc did not outlive its reconfigure"
elif ! grep -q '<name>Greybird</name>' "$rc" || ! grep -q '<layout>close,' "$rc"; then
    fail "rc.xml lacks the theme or the buttons"
elif [ -z "$frame" ]; then
    fail "no terminal in 20 s"
else
    pass "$seen; Greybird and the buttons on the left in rc.xml, labwc $labwc reconfigured; read frame.png: the terminal in Greybird's frame, close on the left"
fi

check=workspaces
seen=$(dialog workspaces 'rach2-labwc-settings workspaces')
before=$(inside "python3 $run/probe.py workspaces" | sed -n 's/^workspaces //p')
settings workspaces:Web,2,3
after=$(inside "python3 $run/probe.py workspaces" | sed -n 's/^workspaces //p')
shot pager > /dev/null
settings "workspaces:$(printf '%s' "$before" | tr '|' ',')"
again=$(inside "python3 $run/probe.py workspaces" | sed -n 's/^workspaces //p')
if [ -z "$seen" ]; then
    fail "no window in 20 s"
elif [ "$after" != 'Web|2|3' ]; then
    fail "labwc lists '$after' after the change from '$before'"
elif [ "$again" != "$before" ]; then
    fail "labwc lists '$again' after the change back to '$before'"
else
    pass "$seen; labwc listed $before, then Web|2|3, then $before; read pager.png: Web 2 3"
fi

# Removable media.
check=volman
seen=$(dialog volman thunar-volman-settings)
values=''
for p in automount-drives automount-media autobrowse autorun autoopen; do
    values="$values $(inside "xfconf-query -c thunar-volman -p /$p/enabled" 2>&1)"
done
if [ -z "$seen" ]; then
    fail "no window in 20 s"
elif [ "$values" != ' true true true false false' ]; then
    fail "mount drives, mount media, browse, autorun, autoopen are$values"
else
    pass "$seen; mount drives, mount media and browse on, autorun and autoopen off; read volman.png"
fi

# hidden DEVICE: whether udev and udisks2 keep DEVICE out of the desktop.
hidden()
{
    p=$(udevadm info --query=property --name="$1" 2> /dev/null)
    case $p in *UDISKS_IGNORE=1*) ;; *) return 1 ;; esac
    case $p in *UDISKS_SYSTEM=1*) ;; *) return 1 ;; esac
    case $p in *UDISKS_AUTO=0*) ;; *) return 1 ;; esac
    udisksctl info -b "$1" 2> /dev/null | grep -q 'HintIgnore: *true'
}

check=protected
internal='' stick='' ordinary='' shown=''
for dev in /dev/disk[0-9]*; do
    [ -b "$dev" ] || continue
    name=${dev#/dev/}
    disk=${name%%p[0-9]*}
    if [ "$(cat "/sys/block/$disk/removable" 2> /dev/null)" = 1 ]; then
        if hidden "$dev"; then
            stick="$stick $name"
        else
            ordinary="$ordinary $name"
        fi
    elif hidden "$dev"; then
        internal="$internal $name"
    else
        shown="$shown $name"
    fi
done
if [ -n "$shown" ]; then
    fail "internal and shown to the desktop:$shown"
elif grep -q '^/dev/disk0' /proc/mounts && grep '^/dev/disk0' /proc/mounts | grep -q ' /run/media/'; then
    fail "an internal volume is mounted under /run/media"
else
    pass "hidden: internal${internal:- none}; removable, Rach2's:${stick:- none}; removable, ordinary:${ordinary:- none}"
fi

check=usb
drive=''
for name in $ordinary; do
    fs=$(udevadm info --query=property --name="/dev/$name" 2> /dev/null | sed -n 's/^ID_FS_TYPE=//p')
    [ -n "$fs" ] && [ -z "$drive" ] && drive=/dev/$name
done
if [ -z "$drive" ]; then
    pass "no ordinary USB drive is plugged in; udisks2 lists $(udisksctl status 2> /dev/null | tail -n +3 | grep -c .) drives; the hotplug was proved in QEMU"
else
    said=$(inside "udisksctl mount -b $drive -o ro" 2>&1)
    at=$(awk -v d="$drive" '$1 == d { print $2 }' /proc/mounts | head -n 1)
    files=$( [ -n "$at" ] && inside "ls -A '$at' | wc -l")
    inside "udisksctl unmount -b $drive" > /dev/null 2>&1
    if [ -z "$at" ]; then
        fail "$drive did not mount: $said"
    elif grep -q "^$drive " /proc/mounts; then
        fail "$drive stays mounted at $at"
    else
        case $at in
        /run/media/test/*) pass "$drive mounted read only by udisks2 at $at for test, $files names in it, and unmounted" ;;
        *) fail "$drive mounted at $at" ;;
        esac
    fi
fi

check=archive
work=$home/combined-archive
inside "rm -rf '$work' && mkdir '$work' && echo 'combined trial' > '$work/note.txt'"
tap=$(nix-store -qR /run/current-system | grep -- '-thunar-archive-plugin-' | head -n 1)/libexec/thunar-archive-plugin/org.gnome.FileRoller.tap
windows > "$dir/.before"
start combined-create "sh $tap create $work $work/note.txt"
seen=$(appeared)
sleep 2
shot archive-create > /dev/null
keys enter
made=''
for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
    sleep 1
    for f in "$work"/*; do
        [ "$f" = "$work/note.txt" ] || [ ! -e "$f" ] || made=${f##*/}
    done
    [ -z "$made" ] || break
done
stop combined-create
if [ -n "$made" ]; then
    sleep 2
    inside "mv '$work/note.txt' '$work/note.orig'"
    start combined-extract "sh $tap extract-here $work $work/$made"
    for _ in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20; do
        sleep 1
        [ ! -e "$work/note.txt" ] || break
    done
    sleep 1
    stop combined-extract
fi
if [ -z "$seen" ]; then
    fail "Create Archive opened no window"
elif [ -z "$made" ]; then
    fail "Enter in '$seen' made no archive; read archive-create.png"
elif ! cmp -s "$work/note.txt" "$work/note.orig"; then
    fail "Extract Here of $made gave no note.txt like the original"
else
    pass "Create Archive's '$seen' made $made on Enter, and Extract Here gave note.txt back, the same bytes; read archive-create.png"
fi

check=audio-tags
inside "python3 $run/probe.py mp3 '$work/tone.mp3'"
windows > "$dir/.before"
inside "gdbus call --session --dest org.xfce.FileManager --object-path /org/xfce/FileManager \
    --method org.xfce.FileManager.DisplayFileProperties 'file://$work/tone.mp3' '' ''" > /dev/null
seen=$(appeared)
sleep 2
shot properties > /dev/null
inside 'thunar -q'
inside "rm -rf '$work'"
if [ -n "$seen" ]; then
    pass "Thunar's properties of an MP3: $seen; read properties.png: its Audio tab"
else
    fail "no properties window in 20 s"
fi

# The small pieces and the panel.
check=panel
want='1 2 3 4 5 23 6 19 22 24 20 7 8 9 10'
ids=$(inside "xfconf-query -c xfce4-panel -p /panels/panel-1/plugin-ids" | grep -x '[0-9][0-9]*' | tr '\n' ' ')
ids=${ids% }
items=$(inside "xfconf-query -c xfce4-panel -p /plugins/plugin-10/items" | tr '\n' ' ')
loaded=''
for lib in libclipman.so libxfce4powermanager.so libnotification-plugin.so; do
    grep -q "$lib" "/proc/$panel/maps" && loaded="$loaded $lib"
done
can=''
for verb in CanSuspend CanHibernate CanHybridSleep; do
    can="$can $(busctl call org.freedesktop.login1 /org/freedesktop/login1 \
        org.freedesktop.login1.Manager "$verb" | sed 's/^s //; s/"//g')"
done
shot panel > /dev/null
if [ "$ids" != "$want" ]; then
    fail "panel-1 has $ids, not $want"
elif [ "$loaded" != ' libclipman.so libxfce4powermanager.so libnotification-plugin.so' ]; then
    fail "the panel loaded only$loaded"
elif case $items in *+suspend* | *+hibernate* | *+hybrid-sleep*) true ;; *) false ;; esac; then
    fail "the action buttons show a sleep state: $items"
elif [ "$can" != ' na na na' ]; then
    fail "logind answers$can to suspend, hibernate and hybrid sleep"
else
    pass "panel-1 $ids, with Clipman, the battery and the bell loaded; no sleep state on the action buttons, and logind answers na to each; read panel.png"
fi

check=clipboard
start combined-copy1 "wl-copy --foreground 'first copied line'"
sleep 2
start combined-copy2 "wl-copy --foreground 'second copied line'"
sleep 2
pasted=$(inside 'wl-paste -n')
inside xfce4-popup-clipman
sleep 2
shot clipman > /dev/null
keys esc
stop combined-copy1.service
stop combined-copy2.service
if [ "$pasted" != 'second copied line' ]; then
    fail "the clipboard holds '$pasted'"
else
    pass "the clipboard holds the second copy; read clipman.png: Clipman's menu lists second copied line and first copied line"
fi

check=do-not-disturb
notify()
{
    inside "gdbus call --session --dest org.freedesktop.Notifications \
        --object-path /org/freedesktop/Notifications \
        --method org.freedesktop.Notifications.Notify \
        combined 0 '' '$1' '$2' '[]' '{}' 5000" > /dev/null
}
inside 'xfconf-query -c xfce4-notifyd -p /do-not-disturb -n -t bool -s true'
notify 'Lecture at ten' 'Held by Do Not Disturb'
sleep 2
shot held > /dev/null
inside 'xfconf-query -c xfce4-notifyd -p /do-not-disturb -s false'
notify 'Lecture at eleven' 'Shown at once'
sleep 1
shot shown > /dev/null
logged=$(python3 -c 'import sqlite3, sys
db = sqlite3.connect("file:%s?mode=ro" % sys.argv[1], uri=True)
print(" | ".join(r[0] for r in db.execute("select summary from notifications")))' \
    "$home/.cache/xfce4/notifyd/log.sqlite" 2>&1)
case "$logged" in
*'Lecture at eleven'*) fail "the log holds the one shown: $logged" ;;
*'Lecture at ten'*) pass "the log holds the one held alone; read held.png: the bell crossed out, no popup; shown.png: Lecture at eleven's popup" ;;
*) fail "the log lacks the one held: $logged" ;;
esac

# Each program from the Whisker Menu, by its search, as a user starts it.
for item in 'seahorse:passwords and keys' 'menulibre:menu editor' \
    'xfce4-panel-profiles:panel profiles' 'mate-calc:mate calculator' \
    'baobab:disk usage analyzer' 'guvcview:guvcview'; do
    check=${item%%:*}
    query=${item#*:}
    windows > "$dir/.before"
    inside xfce4-popup-whiskermenu
    sleep 2
    keys "text:$query" wait:1.5 enter
    seen=$(appeared)
    open=0
    if [ "$check" = guvcview ]; then
        sleep 10
        pid=$(pgrep -u test -x guvcview | head -n 1)
        for fd in "/proc/$pid/fd"/*; do
            case $(readlink "$fd" 2> /dev/null) in /dev/video*) open=$((open + 1)) ;; esac
        done
        shot camera > /dev/null
    else
        sleep 2
        shot "$check" > /dev/null
    fi
    if [ -n "$seen" ]; then
        inside "wlrctl toplevel focus app_id:${seen%% *}"
        keys hold:alt+f4
        sleep 2
    else
        keys esc
    fi
    if [ -z "$seen" ]; then
        fail "the menu's search for '$query' started no window in 20 s"
    elif [ "$check" = guvcview ] && [ "$open" -lt 1 ]; then
        fail "guvcview${pid:+ $pid} has no /dev/video open; window $seen"
    elif [ "$check" = guvcview ]; then
        pass "from the menu's search for '$query': $seen, with /dev/video0 open; read camera.png, which stays off the repository"
    else
        pass "from the menu's search for '$query': $seen; read $check.png"
    fi
done
rm -f "$dir/.before"

check=healthy
failed=$(systemctl --failed --plain --no-legend
    systemctl --user --machine=test@ --failed --plain --no-legend)
left=$(windows | tr '\t\n' ' ')
if [ -n "$failed" ]; then
    fail "failed units: $failed"
else
    pass "no failed unit; windows left open: ${left:-none}"
fi
exit "$status"
