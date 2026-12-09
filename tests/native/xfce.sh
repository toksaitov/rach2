# shellcheck shell=sh
# xfce.sh: the Xfce session of the stack's native cases, sourced by
# desktops.sh, mic.sh and zoom.sh (tests/native/gpu.cases).
#
# The sourcing script runs as root in its case's workspace, which holds this
# file, deskprobe.py and tests/graphics/runners/frame.py; it sets `tag`, the
# first word of its lines, and installs its exit trap, which calls
# session_restore, before it calls desk_init. The functions:
#
#   desk_init        require root, the desktop account and its supervisor;
#                    record the session and the choice found; make `out`,
#                    the desktop user's directory of the workspace, mode
#                    0700, and set the umask to 077, so that a capture of the
#                    camera, the screen or the room is the user's alone
#   xfce_start       end whatever session runs and start Xfce in place of
#                    the saved choice, until its stop; wait until it serves
#                    and its xfce4-session runs, whose pid is $session_pid
#   session_stop     have the supervisor end the session, wait until none
#                    runs, and end the programs in_session started; fail,
#                    naming them, when other processes of the desktop user
#                    are left, which it does not signal
#   end_pids PID...  end the processes with TERM, then with KILL
#   session_restore  leave the session as desk_init found it: none, or the
#                    one that ran, started again and serving
#   as_user          run a command as the desktop user, with its groups, so
#                    that what it does in the user's home or in `out` it
#                    does with the user's rights alone
#   as_session       run a command as a program of the session: the desktop
#                    user, with xfce4-session's groups and environment, so
#                    its Wayland socket, session bus and PulseAudio
#   as_session_to LOG
#                    as_session, its output in the file LOG, which the user
#                    opens
#   as_desk          run a command as the desktop user, by BusyBox's su,
#                    with or without a session: for a file that user
#                    controls, which root must neither read nor write
#   in_session LOG   start a command so, in the background, its output in
#                    the file LOG, which the user opens; $started is then its
#                    pid, the command's own and not a subshell's, so that
#                    end_pids ends it, and session_stop ends it as well
#   press            write key presses to the keyboard's event device, as
#                    `deskprobe.py keys` reads them
#   capture FILE     the whole screen as a PNG, by xfce4-screenshooter, which
#                    asks labwc for the output
#   toplevels        the session's windows, `toplevel APP_ID<TAB>TITLE` each
#   has_toplevel     whether a window has the app id or the title given
#   open_menu NAME   open the Whisker menu by its key, the left Super key,
#                    type NAME and start the entry it finds with Enter
#   new_log LAST     the kernel's lines after the line LAST
#   linux_figure KEY Linux's figure KEY of the file $linux, the stack's
#                    reference (tests/graphics/ref/lenovo-desktops/linux), or
#                    nothing when the file has none yet
#
# The supervisor is vendor/gnu/desktop's: `desktopctl choose` lasts until the
# session's stop, so the saved choice is never written, and a session these
# functions started is ended by `desktopctl stop`.

desk=desktop
pidfile=/run/rach2-desktop.pid
tag=${tag:-xfce}
linux=${linux:-}
here=$(pwd)
probe=$here/deskprobe.py
out=$here/out
uid='' kbd='' session_pid='' started='' helpers=''
found_session='' found_choice='' session_touched=0

# wait_n TRIES TEST...: run TEST every 0.1 s until it succeeds, TRIES times
# at most; the status is TEST's last.
wait_n()
{
    tries_left=$1
    shift
    until "$@"; do
        tries_left=$((tries_left - 1))
        [ "$tries_left" -gt 0 ] || return 1
        sleep 0.1
    done
}

# wait_for TEST...: wait_n with 600 tries, a minute.
wait_for() { wait_n 600 "$@"; }

# desk_state KEY: the value of KEY in the supervisor's state, as desktopctl
# current prints it, or nothing when the supervisor has written none.
desk_state()
{
    desktopctl current 2> /dev/null | awk -v k="$1" '$1 == k { print $2 }'
}

# user_gone: whether no process of the desktop user is left; pgrep's status
# 1 alone counts as none, since a pgrep that could not read /proc says 2.
user_gone()
{
    status=0
    pgrep -u "$uid" > /dev/null 2>&1 || status=$?
    [ "$status" = 1 ]
}

supervisor_up() { [ -s "$pidfile" ] && [ -n "$(desk_state session)" ]; }

session_settled() { [ "$(desk_state state)" != starting ]; }

desk_init()
{
    [ "$(id -u)" = 0 ] || fail "run as root"
    uid=$(id -u "$desk" 2> /dev/null) || fail "no account $desk"
    [ -r "$probe" ] && [ -r "$here/frame.py" ] || fail "no deskprobe.py or frame.py in the workspace"
    command -v desktopctl > /dev/null || fail "no desktopctl: the root has no desktop supervisor"
    # The supervisor writes its pid once udev has settled and seatd is up,
    # which a case run just after the boot may come before.
    wait_for supervisor_up || fail "no desktop supervisor"
    wait_for session_settled || fail "the session found is still starting"
    found_session=$(desk_state session) found_choice=$(desk_state choice)
    [ "$found_session" != none ] || found_session=''
    chmod a+rx "$here"
    chmod a+r "$probe" "$here/frame.py"
    rm -rf "$out"
    install -d -o "$desk" -m 0700 "$out"
    # The session's commands inherit it through deskprobe.py.
    umask 077
    if command -v mixer > /dev/null; then mixer vol 1 > /dev/null || :; fi
    echo "$tag: session: found ${found_session:-none}, choice ${found_choice:--}"
}

# pids_gone PID...: whether none of the processes is left.
pids_gone()
{
    for pid in "$@"; do
        ! kill -0 "$pid" 2> /dev/null || return 1
    done
}

end_pids()
{
    [ $# -gt 0 ] || return 0
    kill -TERM "$@" 2> /dev/null || :
    wait_n 50 pids_gone "$@" || kill -KILL "$@" 2> /dev/null || :
    wait_n 50 pids_gone "$@"
}

session_idle() { [ "$(desk_state session)" = none ]; }

# own_helpers: those of the pids in_session started that are still
# processes of the desktop user.
own_helpers()
{
    for pid in $helpers; do
        [ "$(awk '$1 == "Uid:" { print $2 }' "/proc/$pid/status" 2> /dev/null)" != "$uid" ] || echo "$pid"
    done
}

session_stop()
{
    if ! session_idle; then
        desktopctl stop > /dev/null || return 1
    fi
    wait_for session_idle || return 1
    # A program the case started with in_session is no part of the
    # session's process group, so the supervisor's stop leaves it.
    # shellcheck disable=SC2046 # process ids
    end_pids $(own_helpers) || :
    helpers=''
    wait_n 100 user_gone && return 0
    echo "$tag: session: processes of uid $uid left, not the case's, not signalled: $(pgrep -u "$uid" -l | tr '\n' ' ')" >&2
    return 1
}

session_program() { session_pid=$(pgrep -u "$uid" -x xfce4-session | head -n 1) && [ -n "$session_pid" ]; }

xfce_start()
{
    session_pid=''
    session_touched=1
    session_stop || { echo "$tag: session: the session found did not end" >&2; return 1; }
    desktopctl choose xfce > /dev/null || { echo "$tag: session: xfce is not offered" >&2; return 1; }
    reply=$(desktopctl start) || { echo "$tag: session: start: $reply" >&2; return 1; }
    # desktopctl wait returns once the compositor accepts a connection, or
    # fails when the generation has ended; it sets no limit of its own.
    served=$(desktopctl wait "${reply#accepted }") || {
        echo "$tag: session: generation ${reply#accepted } $served" >&2
        return 1
    }
    echo "$tag: session: $reply, $served"
    case $served in
        'serving xfce '*) ;;
        *) return 1 ;;
    esac
    wait_for session_program || { echo "$tag: session: no xfce4-session" >&2; return 1; }
}

# session_restore's status is 1 when the session found is not serving
# again; processes of the desktop user that session_stop names do not
# keep it from starting the session found.
session_restore()
{
    [ "$session_touched" = 1 ] || return 0
    session_stop || session_idle || return 1
    session_touched=0
    [ -n "$found_session" ] || return 0
    [ "$found_session" = "$found_choice" ] || desktopctl choose "$found_session" > /dev/null || return 1
    reply=$(desktopctl start) || { echo "$tag: session: start: $reply" >&2; return 1; }
    served=$(desktopctl wait "${reply#accepted }") || {
        echo "$tag: session: generation ${reply#accepted } $served" >&2
        return 1
    }
    case $served in
        "serving $found_session "*) ;;
        *) echo "$tag: session: $served, not $found_session" >&2; return 1 ;;
    esac
}

as_user() { python3 "$probe" user "$desk" "$@"; }

as_session() { python3 "$probe" run "$session_pid" "$@"; }

# shellcheck disable=SC2016 # the inner shell expands them
as_session_to()
{
    log=$1
    shift
    as_session sh -c 'log=$1; shift; exec "$@" > "$log" 2>&1' sh "$log" "$@"
}
# shellcheck disable=SC2016 # the user's shell expands it
as_desk() { su -s /bin/sh "$desk" -c 'exec "$@"' sh "$@"; }

in_session()
{
    log=$1
    shift
    # The probe and the shell replace themselves with the command, so $!
    # is the command's.
    # shellcheck disable=SC2016 # the inner shell expands them
    python3 "$probe" run "$session_pid" sh -c 'log=$1; shift; exec "$@" > "$log" 2>&1' sh "$log" "$@" &
    # shellcheck disable=SC2034 # the sourcing script reads it
    started=$!
    helpers="$helpers $started"
}

# keyboard: set $kbd to the keyboard's event device: the first that udev
# calls a keyboard, the AT keyboard before any other.
keyboard()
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
    [ -n "$kbd" ]
}

press()
{
    [ -n "$kbd" ] || keyboard || { echo "$tag: keys: no keyboard among /dev/input/event*" >&2; return 1; }
    python3 "$probe" keys "$kbd" "$@"
}

capture()
{
    rm -f "$1"
    as_session_to "$out/capture.log" xfce4-screenshooter -f -s "$1" || :
    [ -s "$1" ] || { cat "$out/capture.log" >&2; return 1; }
}

toplevels() { as_session python3 "$probe" toplevels; }

# has_toplevel app|title VALUE: whether a window's app id or title is VALUE.
has_toplevel()
{
    toplevels 2> /dev/null | awk -F '\t' -v f="$1" -v v="$2" '
        { sub(/^toplevel /, "", $1) }
        (f == "app" ? $1 : $2) == v { found = 1 }
        END { exit !found }'
}

# panel_up: whether Xfce's panel has its name on the session bus, after
# which the Whisker menu's key reaches it.
panel_up()
{
    as_session dbus-send --session --print-reply --dest=org.freedesktop.DBus \
        /org/freedesktop/DBus org.freedesktop.DBus.NameHasOwner string:org.xfce.Panel 2> /dev/null |
        grep -q 'boolean true'
}

# manager_idle: whether Xfce's session manager is idle, its state 1, past
# the start of its clients; it leaves a logout asked in any other state
# unanswered, and xfce4-session-logout waits for the answer.
manager_idle()
{
    as_session dbus-send --session --print-reply=literal --dest=org.xfce.SessionManager \
        /org/xfce/SessionManager org.xfce.Session.Manager.GetState 2> /dev/null |
        awk '$NF == 1 { found = 1 } END { exit !found }'
}

open_menu()
{
    wait_for panel_up || { echo "$tag: menu: xfce4-panel is not on the session bus" >&2; return 1; }
    # labwc runs the menu on the key's release; the menu maps and takes
    # the keys a second later at most.
    press super wait:2 "text:$1" wait:1 enter
}

new_log()
{
    dmesg | awk -v last="$1" '$0 == last { n = 0; next } { line[++n] = $0 }
        END { for (i = 1; i <= n; i++) print line[i] }'
}

linux_figure() { awk -v k="$1" '$1 == k { print $2; exit }' "$linux"; }
