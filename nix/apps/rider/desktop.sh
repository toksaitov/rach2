#!/bin/sh
# desktop.sh: start Rider, or another program, as an account on a desktop of
# its own that no screen shows, keep it there while someone drives it by
# keyboard and pointer from outside, and keep pictures of it and its logs.
#
#   sh -s -- [-n NODE] [-g WxH] ACCOUNT OUT SECONDS [PROGRAM [ARG...]] < desktop.sh
#   sh -s -- -x OUT COMMAND [ARG...] < desktop.sh
#   sh -s -- -p OUT NAME < desktop.sh
#
# Run as root on the machine. The first form starts the desktop and PROGRAM
# on it, `rider` unless given, and lasts until PROGRAM ends, SECONDS pass or
# the file OUT/stop appears; then PROGRAM, the desktop and every process the
# run started are stopped. ACCOUNT is the account, numbered 1000 or above,
# whose program it is. OUT is a directory to make, which must not exist. -x
# runs COMMAND as the account on the running desktop of OUT, with its
# DISPLAY, WAYLAND_DISPLAY and runtime directory, and LIBX11 and LIBXTST set
# for xtest.py, which drives it; -p keeps a picture of that desktop as
# OUT/NAME.png, with xfce4-screenshooter's settings on a copy, so that the
# picture writes nothing in the account's home.
#
# NODE is the render node the desktop draws on, /dev/dri/renderD128 unless
# given, or `pixman` for a desktop drawn by the processor. WxH is the
# desktop's size, 1920x1080 unless given. The program gets the account's
# ~/.config and ~/.cache, where Rider keeps its settings, licence and logs, at
# the machine and over the remote desktop alike (nix/rdp-server/xfce.nix).
#
# The desktop is labwc's headless output with Xwayland, as a remote session's
# is, and Rider's frontend draws through Xwayland. The program gets the
# environment a session of the system gives every program, /etc/set-environment
# and /etc/rach2/session.d, a runtime directory and a D-Bus of its own from
# dbus-run-session, and none of the account's sessions. Its sound goes to a
# null sink of a PulseAudio of its own, so that nothing reaches the speakers,
# and it dumps no core. The home is written only by the program itself.
#
# OUT gets `env`, the desktop's variables; `program.out`, what the program
# printed; `labwc.log`; `pulse.log`; `glxinfo.txt`; `kernel.log`, the
# kernel's lines of the run; the pictures that -p keeps; and `status`. OUT is
# the account's.
#
# A new remote session of the account, one that loginctl lists as remote and
# that was not there at the start, is its owner connecting: the run is stopped
# at once and leaves the machine to them. The status is 0 when the run was
# stopped by OUT/stop or SECONDS, the program's own when it ended sooner, 3
# when the account's owner connected, 1 when the run could not start and 2 for
# a wrong usage. Every process the run started, Rider's backend and the
# build servers its builds leave among them, is found by the run's own
# control group and stopped on every exit, and the scratch directory removed.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
work=''
desktop=''
pulse=''
group=''

fail()
{
    echo "desktop: $*" >&2
    exit 1
}

usage()
{
    echo 'usage: desktop.sh [-n NODE] [-g WxH] ACCOUNT OUT SECONDS [PROGRAM [ARG...]]' >&2
    echo '       desktop.sh -x OUT COMMAND [ARG...]' >&2
    echo '       desktop.sh -p OUT NAME' >&2
    exit 2
}

# library PATTERN: the first 64-bit library that the glob PATTERN finds in the
# store, for xtest.py, since the store holds i686 builds of the same names.
library()
{
    for f in $1; do
        [ "$(od -An -tx1 -j4 -N1 "$f" 2> /dev/null | tr -d ' ')" = 02 ] && echo "$f" && return
    done
}

# quote WORD: WORD as one word of sh.
quote()
{
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

# inside OUT COMMAND...: run COMMAND as OUT's account on OUT's desktop.
inside()
{
    [ -s "$1/env" ] || fail "no desktop runs for $1"
    owner=$(stat -c %U "$1") || exit 1
    env=$1/env
    shift
    # shellcheck disable=SC2046 # env holds NAME=VALUE words without spaces
    exec runuser -u "$owner" -- env -i HOME="$(getent passwd "$owner" | cut -d: -f6)" \
        PATH="$PATH" $(cat "$env") "$@"
}

# picture OUT NAME: keep a picture of OUT's desktop as OUT/NAME.png.
# xfce4-screenshooter reads its settings from XDG_CONFIG_HOME at its start and
# writes them back at its exit, with OUT as the folder of the last picture, so
# it runs with its XDG directories in a scratch directory that holds a copy of
# the account's settings, made as the account, and goes at the exit; the
# account's home is not written.
picture()
{
    [ -s "$1/env" ] || fail "no desktop runs for $1"
    owner=$(stat -c %U "$1") || exit 1
    rc=$(getent passwd "$owner" | cut -d: -f6)/.config/xfce4/xfce4-screenshooter
    work=$(mktemp -d /run/rach2-picture.XXXXXX) || exit 1
    mkdir -p "$work/config/xfce4" "$work/data" "$work/cache" "$work/state"
    chown -R "$owner:" "$work" || fail "the scratch directory could not be given to $owner"
    # shellcheck disable=SC2016 # the inner shell expands its own arguments
    runuser -u "$owner" -- sh -c '[ ! -f "$1" ] || cp "$1" "$2"' sh "$rc" "$work/config/xfce4/" ||
        fail "the settings in $rc could not be copied"
    (inside "$1" env XDG_CONFIG_HOME="$work/config" XDG_DATA_HOME="$work/data" \
        XDG_CACHE_HOME="$work/cache" XDG_STATE_HOME="$work/state" \
        timeout -k 5 30 xfce4-screenshooter -f -s "$1/$2.png")
}

# members: set m to the processes of the run's control group but this
# shell's own. It reads the list in this shell, since a command substitution's
# subshell or a cat would be a member that the list always holds.
members()
{
    m=''
    [ -n "$group" ] && [ -r "/sys/fs/cgroup$group/cgroup.procs" ] || return 0
    while read -r _p; do
        [ "$_p" = $$ ] || m="$m $_p"
    done < "/sys/fs/cgroup$group/cgroup.procs"
}

# sweep: end every process of the run's control group, by TERM and after 30 s
# by KILL.
sweep()
{
    members
    [ -n "$m" ] || return 0
    # shellcheck disable=SC2086 # m is a list of pids
    kill -TERM $m 2> /dev/null
    i=0
    while members && [ -n "$m" ] && [ $i -lt 30 ]; do
        i=$((i + 1))
        sleep 1
    done
    members
    # shellcheck disable=SC2086 # m is a list of pids
    [ -z "$m" ] || kill -KILL $m 2> /dev/null
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$desktop" ] || kill "$desktop" 2> /dev/null
    sweep
    if [ -n "$group" ]; then
        echo $$ > /sys/fs/cgroup/cgroup.procs 2> /dev/null
        rmdir "/sys/fs/cgroup$group" 2> /dev/null
    fi
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

case $1 in
    -x)
        [ $# -ge 3 ] || usage
        out=$2
        shift 2
        inside "$out" "$@"
        ;;
    -p)
        [ $# -eq 3 ] || usage
        case $3 in '' | */* | .*) usage ;; esac
        picture "$2" "$3"
        exit
        ;;
esac

# remote_sessions: the account's sessions that loginctl lists as remote.
remote_sessions()
{
    loginctl list-sessions --no-legend 2> /dev/null | awk -v u="$uid" '$2 == u { print $1 }' |
        while read -r s; do
            [ "$(loginctl show-session "$s" -p Remote --value 2> /dev/null)" = yes ] && echo "$s"
        done
}

node=/dev/dri/renderD128 size=1920x1080
while [ $# -gt 0 ]; do
    case $1 in
        -n | -g) [ $# -ge 2 ] || usage ;;
    esac
    case $1 in
        -n)
            node=$2
            shift
            ;;
        -g)
            case $2 in [1-9]*x[1-9]*) ;; *) usage ;; esac
            size=$2
            shift
            ;;
        --)
            shift
            break
            ;;
        -*) usage ;;
        *) break ;;
    esac
    shift
done
[ $# -ge 3 ] || usage
account=$1 out=$2 seconds=$3
shift 3
[ $# -gt 0 ] || set -- rider
case $seconds in '' | *[!0-9]*) usage ;; esac
[ "$(id -u)" -eq 0 ] || fail "run as root"
uid=$(id -u "$account" 2> /dev/null) || fail "no account $account"
[ "$uid" -ge 1000 ] || fail "$account is a system account"
home=$(getent passwd "$account" | cut -d: -f6)
config=$home/.config cache=$home/.cache
case $node in
    pixman) ;;
    /dev/dri/*)
        [ -c "$node" ] || fail "$node is no device"
        runuser -u "$account" -- test -r "$node" -a -w "$node" || fail "$account cannot open $node"
        ;;
    *) usage ;;
esac
x11=$(library '/nix/store/*-libx11-*/lib/libX11.so.6')
xtst=$(library '/nix/store/*-libxtst-*/lib/libXtst.so.6')
[ -n "$x11" ] && [ -n "$xtst" ] || fail "no libX11 or libXtst in the store for xtest.py"
pa=''
for f in /nix/store/*-pulseaudio-*/bin/pulseaudio; do
    [ -e "$f" ] || continue
    pa=$f
    break
done
[ -n "$pa" ] || fail "no PulseAudio in the store for a null sink, and the program could play aloud"
before=$(remote_sessions)

# A control group of the run's own, which every process it starts inherits,
# so that a daemon that leaves its session is still found at the end.
group=/rach2-desktop-$$
{ mkdir "/sys/fs/cgroup$group" && echo $$ > "/sys/fs/cgroup$group/cgroup.procs"; } ||
    fail "no control group of the run's own"

mkdir "$out" || exit 1
out=$(cd "$out" && pwd)
work=$(mktemp -d /run/rach2-desktop.XXXXXX) || exit 1
mkdir -m 0700 "$work/config" "$work/run" "$work/pa"
chown -R "$account:" "$work" "$out" || fail "the scratch directory could not be given to $account"
kernel_lines=$(dmesg | wc -l)

printf '%s\n' "load-module module-native-protocol-unix socket=$work/sound" \
    'load-module module-null-sink sink_name=desktop rate=48000 channels=2' \
    'set-default-sink desktop' > "$work/pulse.pa"
chown "$account:" "$work/pulse.pa"
runuser -u "$account" -- env -i HOME="$work/pa" XDG_RUNTIME_DIR="$work/pa" \
    "$pa" -nF "$work/pulse.pa" --daemonize=no --use-pid-file=no \
    --exit-idle-time=-1 > "$out/pulse.log" 2>&1 &
pulse=$!
i=0
until [ -S "$work/sound" ]; do
    i=$((i + 1))
    { [ $i -lt 100 ] && kill -0 "$pulse" 2> /dev/null; } || fail "the null sink did not start: $(tail -n 1 "$out/pulse.log")"
    sleep 0.1
done

# The program's command, with the session's environment.
{
    echo "echo \$\$ > $(quote "$out/program.pid")"
    echo "export XDG_CONFIG_HOME=$(quote "$config") XDG_CACHE_HOME=$(quote "$cache")"
    echo "export PULSE_SERVER=unix:$work/sound"
    echo "ulimit -c 0"
    printf 'exec'
    for word in "$@"; do
        printf ' %s' "$(quote "$word")"
    done
    echo
} > "$work/program.sh"

# What runs inside the desktop: its size, its variables for -x, glxinfo, then
# the program until it ends, SECONDS pass or OUT/stop appears.
cat > "$work/inside" << EOF
. /etc/set-environment
for fragment in /etc/rach2/session.d/*; do
    [ -r "\$fragment" ] && . "\$fragment"
done
if command -v wlr-randr > /dev/null; then
    wlr-randr --output "\$(wlr-randr | awk 'NR == 1 { print \$1 }')" --custom-mode $size
fi
echo "DISPLAY=\$DISPLAY WAYLAND_DISPLAY=\$WAYLAND_DISPLAY XDG_RUNTIME_DIR=\$XDG_RUNTIME_DIR DBUS_SESSION_BUS_ADDRESS=\$DBUS_SESSION_BUS_ADDRESS LIBX11=$x11 LIBXTST=$xtst" > '$out/env'
timeout -k 5 60 glxinfo -B > '$out/glxinfo.txt' 2>&1
cd
begin=\$(date +%s)
setsid sh '$work/program.sh' > '$out/program.out' 2>&1 &
program=\$!
while kill -0 \$program 2> /dev/null && [ \$((\$(date +%s) - begin)) -lt $seconds ] && [ ! -e '$out/stop' ]; do
    sleep 1
done
if kill -0 \$program 2> /dev/null; then
    kill -TERM -- -\$program 2> /dev/null
    i=0
    while kill -0 \$program 2> /dev/null && [ \$i -lt 60 ]; do
        i=\$((i + 1))
        sleep 1
    done
    kill -KILL -- -\$program 2> /dev/null
    wait \$program
    status=0
else
    wait \$program
    status=\$?
fi
echo "desktop: the program's status: \$status" >> '$out/program.out'
echo \$status > '$work/status'
rm -f '$out/env'
labwc --exit
EOF
chown "$account:" "$work/inside" "$work/program.sh"

renderer=''
[ "$node" = pixman ] && renderer=WLR_RENDERER=pixman || renderer=WLR_RENDER_DRM_DEVICE=$node
echo "desktop: starting $* as $account for at most $seconds s, drawn on $node"
cd "$work" || exit 1
runuser -u "$account" -- env -i HOME="$home" USER="$account" LOGNAME="$account" PATH="$PATH" \
    XDG_RUNTIME_DIR="$work/run" WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 "$renderer" \
    WLR_LIBINPUT_NO_DEVICES=1 LABWC_UPDATE_ACTIVATION_ENV=0 \
    dbus-run-session -- timeout -k 10 $((seconds + 120)) labwc --config-dir "$work/config" -s "sh $work/inside" \
    > "$out/labwc.log" 2>&1 &
desktop=$!

# The run ends with the desktop, or as soon as the account's owner connects.
connected=''
while kill -0 "$desktop" 2> /dev/null; do
    sleep 5
    for s in $(remote_sessions); do
        case " $(echo "$before" | tr '\n' ' ') " in *" $s "*) continue ;; esac
        connected=$s
    done
    [ -z "$connected" ] || break
done
if [ -n "$connected" ]; then
    echo "desktop: $account connected, in session $connected; the run stops and leaves the machine to them" >&2
    echo 3 > "$work/status"
    kill "$desktop" 2> /dev/null
    sweep
fi
wait "$desktop"
desktop=''
sweep
rm -f "$out/env"

dmesg | tail -n +$((kernel_lines + 1)) > "$out/kernel.log"
status=$(cat "$work/status" 2> /dev/null || echo 1)
echo "$status" > "$out/status"
chown -R "$account:" "$out"
tail -n 5 "$out/program.out"
echo "desktop: result: status $status, output in $out"
exit "$status"
