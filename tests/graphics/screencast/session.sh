#!/bin/sh
# Start a desktop session in the Debian guest and run run.sh inside it.
#
#   session.sh xfce|sway BIN OUT [RUN_OPTION...]
#
# Run as the guest's user, who has sudo. It starts seatd as root with
# SEATD_VTBOUND=0, as Rach2's rach2-desktop does, unless it runs already;
# turns portal-wlr's chooser off and, for Xfce, chooses wlr for ScreenCast
# in the user's xfce-portals.conf, as Rach2's Xfce desktop does; and, under
# one session bus from dbus-run-session, starts PipeWire, WirePlumber and
# the desktop: labwc running xfce4-session with XDG_CURRENT_DESKTOP=XFCE, or
# Sway with Debian's configuration and XDG_CURRENT_DESKTOP=sway. Once the
# compositor's socket appears it pushes WAYLAND_DISPLAY to the bus, runs
# run.sh with RUN_OPTIONs, BIN and OUT, and ends the session. The logs of
# the session's programs go to OUT; the status is run.sh's.
set -eu
here=$(cd "$(dirname "$0")" && pwd)

if [ "${1:-}" = --inner ]; then
    shift
    desktop=$1 bin=$2 out=$3
    shift 3
    comp='' pw='' wp=''
    # shellcheck disable=SC2329 # the trap below calls it
    stop_all()
    {
        for pid in $comp $wp $pw; do
            kill "$pid" 2>/dev/null || true
            wait "$pid" 2>/dev/null || true
        done
    }
    trap stop_all EXIT
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM
    export LIBSEAT_BACKEND=seatd XDG_SESSION_TYPE=wayland
    pipewire > "$out/pipewire.log" 2>&1 &
    pw=$!
    tries=0
    until [ -S "$XDG_RUNTIME_DIR/pipewire-0" ]; do
        tries=$((tries + 1))
        if ! kill -0 "$pw" 2>/dev/null || [ "$tries" -ge 100 ]; then
            cat "$out/pipewire.log"
            echo "screencast: pipewire made no socket" >&2
            exit 1
        fi
        sleep 0.1
    done
    wireplumber > "$out/wireplumber.log" 2>&1 &
    wp=$!
    before=$(ls "$XDG_RUNTIME_DIR")
    case $desktop in
        xfce)
            export XDG_CURRENT_DESKTOP=XFCE
            labwc --session xfce4-session > "$out/compositor.log" 2>&1 &
            ;;
        sway)
            export XDG_CURRENT_DESKTOP=sway
            sway > "$out/compositor.log" 2>&1 &
            ;;
    esac
    comp=$!
    tries=0 socket=''
    while [ -z "$socket" ]; do
        for path in "$XDG_RUNTIME_DIR"/wayland-*; do
            name=${path##*/}
            case $name in
                wayland-[0-9]*.lock) ;;
                wayland-[0-9]*)
                    echo "$before" | grep -qx "$name" || socket=$name ;;
            esac
        done
        [ -n "$socket" ] && break
        if ! kill -0 "$comp" 2>/dev/null; then
            cat "$out/compositor.log"
            echo "screencast: $desktop ended" >&2
            exit 1
        fi
        tries=$((tries + 1))
        [ "$tries" -lt 300 ] || { echo "screencast: $desktop made no socket" >&2; exit 1; }
        sleep 0.2
    done
    export WAYLAND_DISPLAY="$socket"
    echo "screencast: $desktop on $WAYLAND_DISPLAY"
    dbus-update-activation-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE
    # The desktop's own clients map before the pattern's window.
    sleep 5
    sh "$here/run.sh" "$@" "$bin" "$out"
    exit
fi

[ $# -ge 3 ] || { echo "usage: session.sh xfce|sway BIN OUT [RUN_OPTION...]" >&2; exit 2; }
case $1 in xfce|sway) ;; *) echo "screencast: no desktop $1" >&2; exit 2 ;; esac
mkdir -p "$3"
XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
export XDG_RUNTIME_DIR
[ -d "$XDG_RUNTIME_DIR" ] || sudo install -d -m 0700 -o "$(id -un)" -g "$(id -gn)" "$XDG_RUNTIME_DIR"
if [ ! -S /run/seatd.sock ]; then
    # shellcheck disable=SC2024 # the user writes the log, not root
    sudo env SEATD_VTBOUND=0 seatd -u "$(id -un)" -g "$(id -gn)" > "$3/seatd.log" 2>&1 &
    until [ -S /run/seatd.sock ]; do sleep 0.2; done
fi
mkdir -p "$HOME/.config/xdg-desktop-portal-wlr" "$HOME/.config/xdg-desktop-portal"
printf '[screencast]\nchooser_type=none\n' > "$HOME/.config/xdg-desktop-portal-wlr/config"
printf '[preferred]\ndefault=gtk;\norg.freedesktop.impl.portal.ScreenCast=wlr;\norg.freedesktop.impl.portal.Screenshot=wlr;\n' \
    > "$HOME/.config/xdg-desktop-portal/xfce-portals.conf"
exec dbus-run-session -- sh "$0" --inner "$@"
