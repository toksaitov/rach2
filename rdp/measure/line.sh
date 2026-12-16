#!/bin/sh
#
# line.sh: run a command behind a poor line.
#
# The command runs in a network namespace of its own, joined to this one
# through a second namespace that stands for the line. Both directions of the
# line lose, delay and slow every packet with netem, so that the server's own
# TCP, across the line, meets the loss. The server is reached at its usual
# address, and one on this machine at 10.92.0.1.
#
#   -d MS    the round trip the line adds, half of it each way
#   -j MS    how far each way's delay wanders
#   -l PCT   the packets lost each way, in percent
#   -r KBIT  the line's rate each way; its queue then holds 200 ms
#   -t HOST:PORT
#            carry one TCP service alone, without root: the command finds it
#            at 10.92.0.1:PORT
#
# Without -t it needs root, for the namespaces and, while it runs, for
# forwarding and address translation of 10.92.1.0/30. With -t everything is
# in a user namespace, and two relays, socat's, join the service to the near
# end of the line over a UNIX socket, which no network namespace bounds. The
# loss then meets the near relay's TCP and not the server's, and the relays'
# buffers are small, so that the server feels the line's rate. A server in
# the caller's own private namespace needs neither: `unshare -cnm --keep-caps
# sh -c 'SERVER & line.sh ... CLIENT'`. Everything goes when the command ends.
#
# Usage: line.sh [-d MS] [-j MS] [-l PCT] [-r KBIT] [-t HOST:PORT]
#                COMMAND [ARG ...]
#
set -eu

# usage: say how to call it, and fail.
usage() {
    echo "usage: line.sh [-d MS] [-j MS] [-l PCT] [-r KBIT] [-t HOST:PORT] COMMAND [ARG ...]" >&2
    exit 2
}

DELAY=0
JITTER=0
LOSS=0
RATE=0
SERVICE=
while getopts d:j:l:r:t: opt; do
    case $opt in
    d) DELAY=$OPTARG ;;
    j) JITTER=$OPTARG ;;
    l) LOSS=$OPTARG ;;
    r) RATE=$OPTARG ;;
    t) SERVICE=$OPTARG ;;
    *) usage ;;
    esac
done
shift $((OPTIND - 1))
[ $# -gt 0 ] || usage

# The outer half of -t: the far relay, which reaches the service, and this
# script again in a user namespace, where LINE_DIR and LINE_PORT tell it
# where the socket is and the port to relay.
relay_cleanup() {
    if [ -n "$relay" ]; then
        kill "$relay" 2> /dev/null || true
        wait "$relay" || true
    fi
    [ -z "$work" ] || rm -rf "$work"
}

if [ -n "$SERVICE" ]; then
    case $SERVICE in
    *:*[!0-9]* | *: | :*) usage ;;
    *:*) ;;
    *) usage ;;
    esac
    command -v socat > /dev/null || {
        echo "line.sh: socat: not found; -t relays the service with it" >&2
        exit 1
    }
    work=
    relay=
    trap relay_cleanup EXIT
    trap 'exit 130' HUP INT TERM
    work=$(mktemp -d)
    (cd "$work" && exec socat -d0 UNIX-LISTEN:line,fork "TCP:$SERVICE,nodelay,rcvbuf=65536") &
    relay=$!
    until [ -S "$work/line" ]; do
        kill -0 "$relay" || exit 1
        sleep 0.05
    done
    status=0
    LINE_DIR=$work LINE_PORT=${SERVICE##*:} unshare -cnm --keep-caps \
        sh "$0" -d "$DELAY" -j "$JITTER" -l "$LOSS" -r "$RATE" "$@" || status=$?
    exit "$status"
fi

# Beyond this machine the packets need forwarding and this machine's address.
BEYOND=
if ip route show default | grep -q .; then
    BEYOND=1
    command -v iptables > /dev/null || {
        echo "line.sh: iptables: not found; it carries the line beyond this machine" >&2
        exit 1
    }
fi

LINE=
FAR=
RELAY=
FORWARD=
NAT=

# Undo what was set up, in the reverse order. The namespaces and the devices
# in them go with the two processes that hold them.
cleanup() {
    trap - EXIT HUP INT TERM
    [ -z "$NAT" ] || iptables -t nat -D POSTROUTING -s 10.92.1.0/30 -j MASQUERADE || true
    [ -z "$NAT" ] || iptables -D FORWARD -s 10.92.1.0/30 -j ACCEPT || true
    [ -z "$NAT" ] || iptables -D FORWARD -d 10.92.1.0/30 -j ACCEPT || true
    [ -z "$FORWARD" ] || echo "$FORWARD" > /proc/sys/net/ipv4/ip_forward
    [ -z "$RELAY" ] || kill "$RELAY" 2> /dev/null || true
    [ -z "$FAR" ] || kill "$FAR" 2> /dev/null || true
    [ -z "$LINE" ] || kill "$LINE" 2> /dev/null || true
    wait
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# namespace: start a process that holds a new network namespace, as $HELD.
namespace() {
    unshare -n sh -c 'exec sleep 1000000' &
    HELD=$!
    until [ "$(readlink "/proc/$HELD/ns/net")" != "$(readlink /proc/self/ns/net)" ]; do
        kill -0 "$HELD" || exit 1
        sleep 0.05
    done
}

# within PID COMMAND...: run a command in the namespace PID holds.
within() {
    held=$1
    shift
    nsenter -t "$held" -n "$@"
}

# impair PID DEVICE: make one direction of the line poor. netem's queue holds
# what is under way as well as what waits, so it gets room for both.
impair() {
    set -- "$1" "$2" delay "$((DELAY * 500))us" "$((JITTER * 1000))us" loss "$LOSS%"
    if [ "$RATE" -gt 0 ]; then
        set -- "$@" rate "${RATE}kbit" limit "$((RATE * (200 + DELAY / 2 + JITTER) / 12000 + 8))"
    else
        set -- "$@" limit 100000
    fi
    held=$1
    dev=$2
    shift 2
    within "$held" tc qdisc add dev "$dev" root netem "$@"
}

namespace
LINE=$HELD
namespace
FAR=$HELD

# gso_max_segs 1 has each device send packets one at a time, so that netem
# loses and delays packets and not bundles of them.
ip link add rdpline0 type veth peer name up0 netns "$LINE"
within "$LINE" ip link add down0 type veth peer name line0 netns "$FAR"
ip addr add 10.92.0.1/30 dev rdpline0
ip link set rdpline0 gso_max_segs 1 up
within "$LINE" ip addr add 10.92.0.2/30 dev up0
within "$LINE" ip addr add 10.92.1.1/30 dev down0
within "$LINE" ip link set up0 gso_max_segs 1 up
within "$LINE" ip link set down0 gso_max_segs 1 up
within "$LINE" ip route add default via 10.92.0.1
within "$LINE" sh -c 'echo 1 > /proc/sys/net/ipv4/ip_forward'
within "$FAR" ip addr add 10.92.1.2/30 dev line0
within "$FAR" ip link set line0 gso_max_segs 1 up
within "$FAR" ip link set lo up
within "$FAR" ip route add default via 10.92.1.1
ip route add 10.92.1.0/30 via 10.92.0.2
impair "$LINE" down0
impair "$FAR" line0

if [ -n "$BEYOND" ]; then
    FORWARD=$(cat /proc/sys/net/ipv4/ip_forward)
    echo 1 > /proc/sys/net/ipv4/ip_forward
    NAT=1
    iptables -t nat -A POSTROUTING -s 10.92.1.0/30 -j MASQUERADE
    iptables -I FORWARD -s 10.92.1.0/30 -j ACCEPT
    iptables -I FORWARD -d 10.92.1.0/30 -j ACCEPT
fi

# The inner half of -t: the near relay.
if [ -n "${LINE_DIR-}" ]; then
    (cd "$LINE_DIR" && exec socat -d0 \
        "TCP-LISTEN:$LINE_PORT,bind=10.92.0.1,reuseaddr,fork,nodelay,sndbuf=131072" UNIX-CONNECT:line) &
    RELAY=$!
    until ss -ltn "sport = :$LINE_PORT" | grep -q LISTEN; do
        kill -0 "$RELAY" || exit 1
        sleep 0.05
    done
fi

status=0
within "$FAR" "$@" || status=$?
exit "$status"
