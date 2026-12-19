#!/bin/sh
# headless.sh: start a native Linux game of Steam's library as Steam starts
# it, in the Steam Linux Runtime's container, as an account, on a desktop of
# its own that no screen shows, and keep what it printed, pictures of that
# desktop and, with -t, a trace of every call it made.
#
#   sh -s -- [-t] [-s] [-a] [-e NAME=VALUE]... ACCOUNT APPID OUT SECONDS GAME [ARG...] < headless.sh
#
# Run as root on the machine. ACCOUNT is the account, numbered 1000 or above,
# whose Steam library under ~/.local/share/Steam holds the game, the Steam
# Linux Runtime (SteamLinuxRuntime_soldier) and the scout runtime
# (SteamLinuxRuntime). APPID is the game's number in Steam. OUT is a
# directory to make, which must not exist. SECONDS bounds the game's run, and
# a picture is taken every 15 s of it. GAME is the game's start script or
# program, relative to steamapps/common, and the ARGs its arguments: for
# Portal 2, `'Portal 2/portal2.sh' -game portal2 -steam`. The command is the
# one Steam runs for a native game of the scout runtime, without Steam's
# wrapper, reaper and overlay, through steam-run, in the game's directory,
# with Steam's variables that name the game and the runtimes' verbose logs on.
#
# -e puts NAME=VALUE in the command's environment, as a game's launch
# options would, for a variable the game or the runtime reads.
#
# -t runs that command under `strace -f`, whose trace goes to OUT/trace, and
# prints the end of each process that ran a file of the game's directory and
# the last calls of the last one. -s starts Steam on the desktop first, when
# no Steam of the account runs, and stops it afterwards; a Steam that runs, in
# another session of the account, is used as it is and left alone. A game
# that needs Steam, as Portal 2 does, gets past its start only while one
# runs. -a has Steam start the game itself, by `steam -applaunch APPID ARG...`,
# in place of the command; it needs a Steam of this desktop, which -s gives,
# and the run then lasts while a process of the game's directory runs. Steam
# opens the game on the desktop of the Steam that takes the request, so -a
# with a Steam of another session opens it there, and is refused.
#
# The desktop is labwc's headless output drawn by the processor, with
# Xwayland, as a remote session's is (nix/rdp-server/xfce.nix), and sound
# goes to a null sink of a private PulseAudio, so that neither the panel nor
# the speakers change. The account's own session's runtime directory and bus
# are used when they exist; without a bus, as after a boot with no login of
# the account, the desktop gets a private one from dbus-run-session, since
# Steam's runtime launcher refuses to start without one. OUT gets `game.log`, the command's output and its
# status; `trace`; `shot-N.png`; `labwc.log`; `kernel.log`, the kernel's
# lines of the run; `steam.log`, what Steam's console log gained; `dumps/`,
# the crash dumps written during the run; `stack.txt`, the stack permission
# that each program and library of the game's directory asks for; and
# `steam.txt`, which Steam ran. OUT is the account's.
#
# The status is the command's own when it ended within SECONDS, 124 when it
# was stopped then, 1 when the run could not start and 2 for a wrong usage.
# The scratch directory and every process of the run are removed on every
# exit; the home is written only by Steam and the game themselves.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
work=''
desktop=''
pulse=''

fail()
{
    echo "headless: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$desktop" ] || kill "$desktop" 2> /dev/null
    if [ -n "$pulse" ]; then
        kill "$pulse" 2> /dev/null
        wait "$pulse" 2> /dev/null
    fi
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

usage()
{
    echo 'usage: headless.sh [-t] [-s] [-a] [-e NAME=VALUE]... ACCOUNT APPID OUT SECONDS GAME [ARG...]' >&2
    exit 2
}

# quote WORD: WORD as one word of sh.
quote()
{
    printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

# stack FILE: the stack's permission that FILE's PT_GNU_STACK asks for, RW or
# RWE, or `none` for an ELF file without one, then the file's name; nothing
# for a file that is not ELF.
stack()
{
    [ "$(od -An -tx1 -N4 "$1" 2> /dev/null | tr -d ' \n')" = 7f454c46 ] || return 0
    case $(od -An -tu1 -j4 -N1 "$1" | tr -d ' ') in
        1)
            phoff=$(od -An -tu4 -j28 -N4 "$1") size=$(od -An -tu2 -j42 -N2 "$1")
            num=$(od -An -tu2 -j44 -N2 "$1") flags=24
            ;;
        2)
            phoff=$(od -An -tu8 -j32 -N8 "$1") size=$(od -An -tu2 -j54 -N2 "$1")
            num=$(od -An -tu2 -j56 -N2 "$1") flags=4
            ;;
        *) return 0 ;;
    esac
    i=0
    while [ "$i" -lt "$num" ]; do
        at=$((phoff + i * size))
        if [ "$(od -An -tx4 -j"$at" -N4 "$1" | tr -d ' ')" = 6474e551 ]; then
            if [ $(($(od -An -tu4 -j$((at + flags)) -N4 "$1") & 1)) -eq 1 ]; then
                echo "RWE $1"
            else
                echo "RW $1"
            fi
            return 0
        fi
        i=$((i + 1))
    done
    echo "none $1"
}

trace='' start_steam='' applaunch='' environment=''
while [ $# -gt 0 ]; do
    case $1 in
        -t) trace=1 ;;
        -e)
            case $2 in [A-Za-z_]*=*) ;; *) usage ;; esac
            environment="$environment export $(quote "$2");"
            shift
            ;;
        -s) start_steam=1 ;;
        -a) applaunch=1 ;;
        --)
            shift
            break
            ;;
        -*) usage ;;
        *) break ;;
    esac
    shift
done
[ $# -ge 5 ] || usage
account=$1 appid=$2 out=$3 seconds=$4 game=$5
shift 5
case $appid in '' | *[!0-9]*) usage ;; esac
case $seconds in '' | *[!0-9]*) usage ;; esac
[ "$(id -u)" -eq 0 ] || fail "run as root"
uid=$(id -u "$account" 2> /dev/null) || fail "no account $account"
[ "$uid" -ge 1000 ] || fail "$account is a system account"
home=$(getent passwd "$account" | cut -d: -f6)
steam=$home/.local/share/Steam
common=$steam/steamapps/common
soldier=$common/SteamLinuxRuntime_soldier
scout=$common/SteamLinuxRuntime
[ -x "$soldier/_v2-entry-point" ] || fail "$soldier has no _v2-entry-point"
[ -x "$scout/scout-on-soldier-entry-point-v2" ] || fail "$scout has no scout-on-soldier-entry-point-v2"
[ -f "$common/$game" ] || fail "$common/$game: no such file"
command -v steam-run > /dev/null || fail "this system has no steam-run"
[ -z "$trace" ] || command -v strace > /dev/null || fail "this system has no strace"
steam_was=$(pgrep -u "$uid" -x steam | head -n 1)
steam_up=''
[ -z "$start_steam" ] || [ -n "$steam_was" ] || steam_up=1
[ -z "$applaunch" ] || [ -n "$steam_up" ] ||
    fail "-a needs a Steam of this desktop, which -s starts when $account runs none"
mkdir "$out" || exit 1
out=$(cd "$out" && pwd)
gamedir=$(dirname "$common/$game")
top=$common/${game%%/*}
# The scratch directory holds the sound server's socket, which the game
# reaches inside Steam's environment, whose /tmp is a tmpfs of its own.
work=$(mktemp -d /run/rach2-headless.XXXXXX) || exit 1
mkdir -m 0700 "$work/config"
mkdir "$out/dumps"
touch "$work/start"

# The account's session's runtime directory and bus, or private ones.
run=/run/user/$uid
[ -d "$run" ] || {
    run=$work/run
    mkdir -m 0700 "$run"
}
bus=''
private_bus=''
if [ -S "$run/bus" ]; then
    bus="unix:path=$run/bus"
else
    # A session bus of the desktop's own, on a socket in the scratch
    # directory, which dbus-run-session ends with the desktop.
    private_bus=$(command -v dbus-run-session || ls /nix/store/*-dbus-*/bin/dbus-run-session 2> /dev/null | head -n 1)
    [ -n "$private_bus" ] || fail "$account has no session bus and this system has no dbus-run-session"
    cat > "$work/bus.conf" << EOF
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:path=$work/bus</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
EOF
fi

# Sound goes to a null sink, as a remote session's goes, of the PulseAudio
# that the remote desktop runs, and SDL is held to it, so that nothing
# reaches the account's own audio server or the card.
pa=$(ls /nix/store/*-pulseaudio-*/bin/pulseaudio 2> /dev/null | head -n 1)
[ -n "$pa" ] || fail "no PulseAudio in the store for a null sink, and the game would play aloud"
mkdir -m 0700 "$work/pa"
printf '%s\n' "load-module module-native-protocol-unix socket=$work/sound" \
    'load-module module-null-sink sink_name=headless rate=48000 channels=2' \
    'set-default-sink headless' > "$work/pulse.pa"
chown -R "$account:" "$work" "$out" || fail "the scratch directory could not be given to $account"
runuser -u "$account" -- env -i HOME="$work/pa" XDG_RUNTIME_DIR="$work/pa" \
    "$pa" -nF "$work/pulse.pa" --daemonize=no --use-pid-file=no \
    --exit-idle-time=-1 > "$out/pulse.log" 2>&1 &
pulse=$!
i=0
until [ -S "$work/sound" ]; do
    i=$((i + 1))
    [ $i -lt 100 ] && kill -0 "$pulse" 2> /dev/null || fail "the null sink did not start: $(tail -n 1 "$out/pulse.log")"
    sleep 0.1
done

# Which Steam runs, before the run, and where the logs stand.
{
    echo "before:"
    pgrep -u "$uid" -a -x steam || echo "no steam of $account"
} > "$out/steam.txt"
console=$steam/logs/console_log.txt
console_size=$(stat -c %s "$console" 2> /dev/null || echo 0)
kernel_lines=$(dmesg | wc -l)

# What the game's files ask of the stack.
find "$top" -type f \( -perm -u+x -o -name '*.so*' \) 2> /dev/null | while read -r f; do
    stack "$f"
done > "$out/stack.txt"

# The game's command, as Steam's for a native game of the scout runtime, or
# with -a Steam's own launch of it, with its variables, in a file that the
# desktop runs in a session of its own, so that all of it can be stopped.
# With -a the run lasts while a process of the game's directory runs.
{
    echo "echo \$\$ > $(quote "$work/game.pid")"
    echo "export SteamAppId=$appid SteamGameId=$appid SteamEnv=1 SteamClientLaunch=1"
    echo "export STEAM_COMPAT_APP_ID=$appid STEAM_COMPAT_CLIENT_INSTALL_PATH=$(quote "$steam")"
    echo "export STEAM_COMPAT_INSTALL_PATH=$(quote "$top") STEAM_COMPAT_LIBRARY_PATHS=$(quote "$steam/steamapps")"
    echo "export STEAM_LINUX_RUNTIME_VERBOSE=1 PRESSURE_VESSEL_VERBOSE=1"
    [ -z "$environment" ] || echo "$environment"
    echo "export PULSE_SERVER=unix:$work/sound SDL_AUDIODRIVER=pulseaudio"
    if [ -n "$applaunch" ]; then
        printf 'steam -applaunch %s' "$appid"
        for a in "$@"; do
            printf ' %s' "$(quote "$a")"
        done
        echo
        echo "i=0"
        echo "until pgrep -u $uid -f $(quote "$top/") > /dev/null; do"
        echo "    i=\$((i + 1)); [ \$i -lt 120 ] || exit 1; sleep 1"
        echo "done"
        echo "while pgrep -u $uid -f $(quote "$top/") > /dev/null; do sleep 1; done"
    else
        [ -z "$trace" ] || printf 'strace -f -tt -s 256 -o %s ' "$(quote "$out/trace")"
        printf 'steam-run %s --verb=waitforexitandrun -- %s -- %s' \
            "$(quote "$soldier/_v2-entry-point")" "$(quote "$scout/scout-on-soldier-entry-point-v2")" \
            "$(quote "$common/$game")"
        for a in "$@"; do
            printf ' %s' "$(quote "$a")"
        done
        echo
    fi
} > "$work/game.sh"

# What runs inside the desktop: Steam first with -s, until its client runs and
# a minute more for it to sign in as it remembers, then the game, a picture
# every 15 s, and the end of the Steam that this run started. Each wait is
# bounded, and the desktop as a whole by SECONDS and 15 minutes.
cat > "$work/inside" << EOF
cd $(quote "$gamedir") || exit 1
if [ -n '$steam_up' ]; then
    PULSE_SERVER=unix:$work/sound steam -silent > '$out/steam-run.log' 2>&1 &
    i=0
    until p=\$(pgrep -o -u $uid -f $(quote "$steam/(ubuntu12_32|steamrt64)/steam")); do
        i=\$((i + 1))
        [ \$i -lt 300 ] || break
        sleep 1
    done
    echo "steam: up after \$i s as \${p:-nothing}" >> '$out/steam.txt'
    sleep 60
fi
begin=\$(date +%s)
setsid sh '$work/game.sh' > '$out/game.log' 2>&1 &
game=\$!
n=0
while kill -0 \$game 2> /dev/null && [ \$((\$(date +%s) - begin)) -lt $seconds ]; do
    sleep 1
    if [ \$(((\$(date +%s) - begin) / 15)) -gt \$n ]; then
        n=\$((n + 1))
        timeout -k 5 30 xfce4-screenshooter -f -s '$out/shot-'\$n.png > /dev/null 2>&1
    fi
done
if kill -0 \$game 2> /dev/null; then
    kill -TERM -- -\$(cat '$work/game.pid') 2> /dev/null
    [ -z '$applaunch' ] || pkill -TERM -u $uid -f $(quote "$top/")
    sleep 10
    kill -KILL -- -\$(cat '$work/game.pid') 2> /dev/null
    [ -z '$applaunch' ] || pkill -KILL -u $uid -f $(quote "$top/")
    wait \$game
    status=124
else
    wait \$game
    status=\$?
fi
echo "headless: the command's status: \$status" >> '$out/game.log'
echo \$status > '$work/status'
[ -z '$steam_up' ] || timeout -k 10 120 steam -shutdown > /dev/null 2>&1
labwc --exit
EOF
chown "$account:" "$work/inside" "$work/game.sh"
chown -R "$account:" "$out"

echo "headless: starting $game as $account for at most $seconds s"
cd "$work" || exit 1
runuser -u "$account" -- env -i HOME="$home" USER="$account" LOGNAME="$account" PATH="$PATH" \
    XDG_RUNTIME_DIR="$run" ${bus:+DBUS_SESSION_BUS_ADDRESS="$bus"} \
    WLR_BACKENDS=headless WLR_HEADLESS_OUTPUTS=1 WLR_RENDERER=pixman \
    WLR_LIBINPUT_NO_DEVICES=1 LABWC_UPDATE_ACTIVATION_ENV=0 \
    timeout -k 10 $((seconds + 900)) ${private_bus:+"$private_bus" --config-file="$work/bus.conf" --} labwc --config-dir "$work/config" -s "sh $work/inside" \
    > "$out/labwc.log" 2>&1 &
desktop=$!
wait "$desktop"
desktop=''
# The processes of the Steam that this run started, its updater and helpers
# among them, by the path of the account's Steam directory, which no other
# command line holds: a minute to end after its shutdown, then killed.
if [ -n "$steam_up" ]; then
    pkill -TERM -u "$uid" -f "$steam/(ubuntu12_|steamrt64/)"
    i=0
    while pgrep -u "$uid" -f "$steam/(ubuntu12_|steamrt64/)" > /dev/null && [ $i -lt 60 ]; do
        i=$((i + 1))
        sleep 1
    done
    pkill -KILL -u "$uid" -f "$steam/(ubuntu12_|steamrt64/)"
fi
{
    echo "after:"
    pgrep -u "$uid" -a -x steam || echo "no steam of $account"
} >> "$out/steam.txt"

dmesg | tail -n +$((kernel_lines + 1)) > "$out/kernel.log"
[ ! -f "$console" ] || tail -c +$((console_size + 1)) "$console" > "$out/steam.log"
find /tmp/dumps "$steam/dumps" -type f -newer "$work/start" -exec cp {} "$out/dumps/" \; 2> /dev/null
chown -R "$account:" "$out"
status=$(cat "$work/status" 2> /dev/null || echo 1)

tail -n 20 "$out/game.log"
if [ -f "$out/trace" ]; then
    # Each program run from the first of the game's directory on, and how its
    # process ended, then the last calls of the last process to run one.
    first=$(grep -nF "execve(\"$top/" "$out/trace" | grep -v ' = -1 ' | head -n 1 | cut -d: -f1)
    if [ -n "$first" ]; then
        tail -n +"$first" "$out/trace" | grep ' execve(' | grep -v ' = -1 ' | while read -r pid rest; do
            end=$(grep -E "^$pid .*\+\+\+ (exited|killed)" "$out/trace" | tail -n 1)
            echo "headless: $pid ran $(echo "$rest" | cut -d'"' -f2): ${end:-no end in the trace}"
        done
        last=$(tail -n +"$first" "$out/trace" | grep ' execve(' | grep -v ' = -1 ' | tail -n 1 | cut -d' ' -f1)
        grep "^$last " "$out/trace" | tail -n 40
        # The calls refused as missing and the signals, from there on.
        tail -n +"$first" "$out/trace" | grep -E 'ENOSYS|--- SIG' | grep -v SIGCHLD | head -n 40
    fi
fi
grep -v '^RW ' "$out/stack.txt" | head -n 20
echo "headless: result: status $status, output in $out"
exit "$status"
