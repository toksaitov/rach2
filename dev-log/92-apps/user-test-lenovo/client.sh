#!/bin/sh
# client.sh: use the Lenovo's remote desktop from the testing host as a person
# does, for the user test's U25: the round's own listener, which
# tools/lenovo/memaccept/target.sh's enrol starts on the Lenovo's loopback,
# reached through an SSH tunnel over the tailnet, and FreeRDP's X11 client on
# a screen of its own, as tests/fixtures/user-test/qemu.sh's client does.
#
#   sh client.sh start|stop
#   sh client.sh xdotool ARG...
#   sh client.sh shot NAME
#   sh client.sh measure ARG...
#
# Run from the top of a clone, with RACH2_MACHINE_ADDRESS and
# RACH2_MACHINE_KEY naming the Lenovo and the key that reaches its root, as
# ~/.config/rach2/machine does, and with `nix-build rdp/measure -o
# build/user-test/rdp-measure` and `nix-build rdp/measure -A desktop -o
# build/user-test/rdp-desktop` built. The account is `test` and its password
# the word after `test-rdp` in build/flow/user-test/passwords; the
# listener's port on the Lenovo is RDP_PORT, 33890 unless given. `start`
# opens the tunnel, a screen of 1400x800 and a window manager, and connects
# the client, each unless it runs; `stop` ends them. `xdotool` gives the
# screen keys and the pointer, `shot` keeps a picture of it as
# build/user-test/round-5/lenovo/NAME.png, and `measure` runs rdp-measure
# with its options through the same tunnel. The client's state is in
# build/user-test/client.

set -eu

top=$(pwd)
bin=$top/build/user-test/rdp-desktop/bin
state=$top/build/user-test/client
pictures=$top/build/user-test/round-5/lenovo
remote=${RDP_PORT:-33890}

fail()
{
    echo "client: $*" >&2
    exit 1
}

running()
{
    [ -s "$state/$1.pid" ] && kill -0 "$(cat "$state/$1.pid")" 2> /dev/null
}

spawn()
{
    name=$1
    shift
    setsid nohup "$@" > "$state/$name.log" 2>&1 < /dev/null &
    echo $! > "$state/$name.pid"
}

connection()
{
    echo "/v:127.0.0.1:$(cat "$state/port") /u:test /size:1366x768 /cert:tofu"
}

[ -x "$bin/xfreerdp" ] || fail "no client in $bin"
[ -n "${RACH2_MACHINE_ADDRESS:-}" ] && [ -n "${RACH2_MACHINE_KEY:-}" ] || fail "name the Lenovo in RACH2_MACHINE_ADDRESS and RACH2_MACHINE_KEY"
mkdir -p "$state/home" "$pictures"
action=${1:-}
[ $# -eq 0 ] || shift
if [ "$action" != start ] && [ "$action" != stop ]; then
    running xvfb || fail "no screen runs; start it first"
    DISPLAY=:$(cat "$state/display")
    HOME=$state/home
    export DISPLAY HOME
fi
case $action in
    start)
        (umask 077 && awk '$1 == "test-rdp" { print $2 }' build/flow/user-test/passwords > "$state/password") 2> /dev/null || :
        [ -s "$state/password" ] || fail "no password test-rdp in build/flow/user-test/passwords"
        if ! running tunnel; then
            python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])' > "$state/port"
            spawn tunnel ssh -N -o BatchMode=yes -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no -o LogLevel=ERROR -o ExitOnForwardFailure=yes -o ServerAliveInterval=10 \
                -i "$RACH2_MACHINE_KEY" -L "127.0.0.1:$(cat "$state/port"):127.0.0.1:$remote" \
                "root@$RACH2_MACHINE_ADDRESS"
            sleep 3
            running tunnel || fail "the tunnel ended; see $state/tunnel.log"
        fi
        if ! running xvfb; then
            rm -f "$state/display"
            # Xvfb writes the number of its display on its third descriptor.
            spawn xvfb "$bin/Xvfb" -displayfd 3 -screen 0 1400x800x24 -nolisten tcp 3> "$state/display"
            until [ -s "$state/display" ]; do
                running xvfb || fail "Xvfb ended; see $state/xvfb.log"
                sleep 1
            done
        fi
        DISPLAY=:$(cat "$state/display")
        HOME=$state/home
        export DISPLAY HOME
        running openbox || spawn openbox "$bin/openbox"
        if ! running freerdp; then
            # shellcheck disable=SC2046 # the options are words
            setsid nohup "$bin/xfreerdp" $(connection) /from-stdin:force < "$state/password" \
                > "$state/freerdp.log" 2>&1 &
            echo $! > "$state/freerdp.pid"
        fi
        echo "client: on display $DISPLAY, its log $state/freerdp.log"
        ;;
    xdotool)
        "$bin/xdotool" "$@"
        ;;
    shot)
        [ $# -eq 1 ] || fail "usage: client.sh shot NAME"
        case $1 in '' | */* | .*) fail "a picture's name is a word: $1" ;; esac
        [ ! -e "$pictures/$1.png" ] || fail "$pictures/$1.png: taken already"
        "$bin/scrot" -o "$pictures/$1.png"
        echo "$pictures/$1.png"
        ;;
    measure)
        # shellcheck disable=SC2046 # the options are words
        "$top/build/user-test/rdp-measure/bin/rdp-measure" "$@" -- $(connection) /from-stdin:force < "$state/password"
        ;;
    stop)
        for name in freerdp openbox xvfb tunnel; do
            ! running "$name" || kill "$(cat "$state/$name.pid")"
            rm -f "$state/$name.pid"
        done
        rm -f "$state/password"
        ;;
    *)
        fail "usage: client.sh start|stop | xdotool ARG... | shot NAME | measure ARG..."
        ;;
esac
