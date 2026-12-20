#!/bin/sh
# start.sh: start one program of the run's account from its menu entry in the
# account's running Xfce session, as the menu does, wait for its first
# window, keep a picture of the screen, and end the program. Task 6696's.
#
#   sh start.sh NAME ENTRY WAIT SETTLE [TITLE]
#
# Runs as root in the guest, with spawn.py, wl.py and zoom.py beside it, while
# the account MENU_ACCOUNT, `apprun` by default, has one session whose panel
# runs. ENTRY is the file name of a menu entry, found as the menu finds it:
# in XDG_DATA_HOME, then in each directory of XDG_DATA_DIRS, of the panel's
# environment. Its Exec line, without the field codes, runs in the account's
# systemd manager with the panel's environment and in the home, and through
# exo-open's terminal when the entry has Terminal=true, as Xfce's menu runs
# it. ENTRY `-COMMAND` runs COMMAND so, for a program the menu has no entry
# for.
#
# It waits up to WAIT seconds for a toplevel that was not there before, one
# whose title and application id, separated by a tab, match the extended
# expression TITLE when that is given, then SETTLE seconds more while the
# program draws, prints the new toplevels, writes the screen to
# MENU_OUT/NAME.png, with the program's output in MENU_OUT/NAME.log, asks
# each new toplevel to close, and stops the program's unit. It prints
# `start: NAME: window after N s` or `start: NAME: no window: ...`, and exits
# 0 when a window came, 1 otherwise.

set -u

here=$(cd "$(dirname "$0")" && pwd)
user=${MENU_ACCOUNT:-apprun}
out=${MENU_OUT:-/tmp/menu/shots}

[ $# -eq 4 ] || [ $# -eq 5 ] || {
    echo "usage: start.sh NAME ENTRY WAIT SETTLE [TITLE]" >&2
    exit 2
}
name=$1 entry=$2 wait=$3 settle=$4 title=${5:-}
unit=menu-$name

fail()
{
    echo "start: $name: $*" >&2
    exit 1
}

pid=$(pgrep -o -u "$user" xfce4-panel)
[ -n "$pid" ] || fail "no panel of $user runs"
mkdir -p "$out"
env=$out/$name.env
cp "/proc/$pid/environ" "$env" || fail "cannot read the panel's environment"
chown "$user" "$env"
chmod 600 "$env"

# getenv VAR: the panel's VAR.
getenv()
{
    tr '\0' '\n' < "$env" | sed -n "s/^$1=//p" | head -n 1
}

home=$(getenv HOME)
runtime=$(getenv XDG_RUNTIME_DIR)
display=$(getenv WAYLAND_DISPLAY)

# wl COMMAND...: wl.py on the session's compositor, as root.
wl()
{
    XDG_RUNTIME_DIR=$runtime WAYLAND_DISPLAY=$display python3 "$here/wl.py" "$@"
}

# tops: the session's toplevels, title and application id, one a line.
tops()
{
    wl tops | cut -f 1,2 | sort -u
}

case $entry in
    -*)
        cmd=${entry#-}
        file="(none)"
        ;;
    *)
        file=
        data=$(getenv XDG_DATA_HOME)
        dirs=${data:-$home/.local/share}:$(getenv XDG_DATA_DIRS)
        old_ifs=$IFS
        IFS=:
        for d in $dirs; do
            if [ -n "$d" ] && [ -f "$d/applications/$entry" ]; then
                file=$d/applications/$entry
                break
            fi
        done
        IFS=$old_ifs
        [ -n "$file" ] || fail "no menu entry $entry in $dirs"
        # The keys of the [Desktop Entry] group alone, not of its actions.
        key()
        {
            awk -v k="$1" '/^\[/ { g = $0; next }
                g == "[Desktop Entry]" && index($0, k "=") == 1 { print substr($0, length(k) + 2); exit }' "$file"
        }
        cmd=$(key Exec | sed 's/ *%[fFuUdDnNickvm]//g; s/%%/%/g')
        [ -n "$cmd" ] || fail "$file has no Exec"
        case $(key Terminal) in
            true | 1) cmd="exo-open --launch TerminalEmulator $cmd" ;;
        esac
        ;;
esac
echo "start: $name: entry $file"
echo "start: $name: command $cmd"

tops > "$out/$name.before"
: > "$out/$name.log"
chown "$user" "$out/$name.log"
systemctl --user -M "$user@" reset-failed "$unit.service" 2> /dev/null
begin=$(date +%s)
systemd-run -q --user -M "$user@" --unit="$unit" --collect -p ExitType=cgroup \
    -p TimeoutStopSec=20 -- /run/current-system/sw/bin/python3 "$here/spawn.py" "$env" "$out/$name.log" "$cmd" ||
    fail "systemd-run refused the unit"

found=
while [ $(($(date +%s) - begin)) -lt "$wait" ]; do
    tops > "$out/$name.now"
    new=$(grep -vxFf "$out/$name.before" "$out/$name.now")
    if [ -n "$title" ]; then
        new=$(printf '%s\n' "$new" | grep -E -- "$title")
    fi
    if [ -n "$new" ]; then
        found=$(($(date +%s) - begin))
        break
    fi
    sleep 1
done

if [ -n "$found" ]; then
    echo "start: $name: window after $found s"
    sleep "$settle"
fi
tops > "$out/$name.now"
grep -vxFf "$out/$name.before" "$out/$name.now" > "$out/$name.windows"
sed "s/^/start: $name: toplevel: /" "$out/$name.windows"
wl shot "$out/$name.png" || echo "start: $name: no picture" >&2
if [ -z "$found" ]; then
    state=$(systemctl --user -M "$user@" show "$unit.service" -p ActiveState -p Result --value 2> /dev/null |
        tr '\n' ' ')
    echo "start: $name: no window: after $wait s, the unit ${state:-has ended}"
fi

# End it: each new toplevel is asked to close, as its close button does, and
# then the unit and what is left in it stop.
cut -f 2 "$out/$name.windows" | sort -u | while IFS= read -r id; do
    [ -z "$id" ] || wl close "$id" > /dev/null 2>&1
done
sleep 2
systemctl --user -M "$user@" stop "$unit.service" 2> /dev/null
left=$(tops | grep -vxFf "$out/$name.before")
if [ -n "$left" ]; then
    printf '%s\n' "$left" | cut -f 1 | while IFS= read -r t; do
        [ -z "$t" ] || wl close "$t" > /dev/null 2>&1
    done
    sleep 2
    left=$(tops | grep -vxFf "$out/$name.before")
    [ -z "$left" ] || printf '%s\n' "$left" | sed "s/^/start: $name: left open: /"
fi
rm -f "$env" "$out/$name.now"
[ -n "$found" ]
