#!/bin/sh
# step.sh: start an account's desktop on seat0 as the login window does, with
# a given launcher bound over the installed one, have Steam start Portal 2 in
# it, and keep what shows whether the game reached its menu (task 6678).
#
#   sh -s -- ACCOUNT LAUNCHER OUT < step.sh
#
# Run as root on the LENOVO while ACCOUNT has no logind session of class user.
# LAUNCHER is the file to try in place of rach2-xfce, the script that the
# desktop-session@ unit's wrapper runs; it is bound over the installed one for
# the run alone. OUT is a directory to make outside /data, which gets:
# `session.txt`, the session's id and the SDL, display and toolkit variables
# of its panel; `steam-run.log`, what `steam -applaunch` printed;
# `steam.log`, what Steam's console log gained, with the game's `SDL video
# target` lines; `journal.log`, the system's journal of the run; `shot-N.png`,
# a picture of the screen every 15 s of the game's first 120 s; `game.txt`,
# the game's pid and how the watch ended.
#
# The session is started by `systemctl start desktop-session@ACCOUNT`, as
# desktop-login@ starts it after a password, without the unlock of the login
# keyring. Steam and the game get the environment of the session's panel, as
# a start from the panel gives them, with three changes: sound goes to a null
# sink of a private PulseAudio, so that the speakers stay silent; SDL's audio
# is held to it; and the core size is 0, so that a crash writes no core into
# the game's directory. The run ends as soon as a user-class session of
# ACCOUNT other than its own appears, or an RDP login, and on every exit it
# ends Steam and the game, stops the session, removes the binding, gives
# seat0 back to the login window and removes its scratch.
#
# The status is 0 when the game ran for the whole watch with no fault of the
# kernel's for it, 1 when it did not, 2 for a wrong usage and 3 when the run
# stopped for the owner.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
work=''
bound=''
started=''
pulse=''
uid=''
steam_dir=''

fail()
{
    echo "step: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    if [ -n "$started" ]; then
        # The game and the Steam of this run, by the path of the account's
        # Steam directory, which no other command line holds.
        pkill -TERM -u "$uid" -f "$steam_dir/steamapps/common/Portal 2/" 2> /dev/null
        pkill -TERM -u "$uid" -f "$steam_dir/(ubuntu12_|steamrt64/)" 2> /dev/null
        i=0
        while pgrep -u "$uid" -f "$steam_dir/(ubuntu12_|steamrt64/|steamapps/common/)" > /dev/null && [ "$i" -lt 60 ]; do
            i=$((i + 1))
            sleep 1
        done
        pkill -KILL -u "$uid" -f "$steam_dir/(ubuntu12_|steamrt64/|steamapps/common/)" 2> /dev/null
        timeout 120 systemctl stop "desktop-session@$account.service"
    fi
    if [ -n "$pulse" ]; then
        kill "$pulse" 2> /dev/null
        wait "$pulse" 2> /dev/null
    fi
    [ -z "$bound" ] || umount "$bound" || echo "step: $bound is still bound" >&2
    if [ -n "$started" ]; then
        systemctl is-active -q desktop-greeter.service ||
            systemctl list-units --plain --no-legend --state=active,activating \
                'desktop-session@*.service' | grep -q . ||
            systemctl start --no-block desktop-greeter.service
    fi
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# owner: exit 3 when ACCOUNT has a user-class session other than $1, or an
# RDP login.
owner()
{
    other=$(loginctl list-sessions --no-legend | awk -v u="$uid" -v s="$1" \
        '$2 == u && $6 == "user" && $1 != s { print $1 }')
    rdp=$(loginctl list-sessions --no-legend | awk -v u="$uid" '$2 == u { print $1 }' |
        while read -r id; do
            [ "$(loginctl show-session "$id" -p Service --value)" != rdp-session ] || echo "$id"
        done)
    if [ -n "$other$rdp" ]; then
        echo "step: the owner's session $other$rdp appeared; stopping" >&2
        exit 3
    fi
}

[ $# -eq 3 ] || {
    echo "usage: sh -s -- ACCOUNT LAUNCHER OUT < step.sh" >&2
    exit 2
}
account=$1
launcher=$2
out=$3
[ "$(id -u)" -eq 0 ] || fail "run as root"
uid=$(id -u "$account" 2> /dev/null) || fail "no account $account"
[ "$uid" -ge 1000 ] || fail "$account is a system account"
home=$(getent passwd "$account" | cut -d: -f6)
steam_dir=$home/.local/share/Steam
[ -f "$steam_dir/steamapps/common/Portal 2/portal2.sh" ] || fail "no Portal 2 in $steam_dir"
[ -f "$launcher" ] || fail "$launcher: no such file"
case $out in /data/* | /home/*) fail "OUT must be outside /data" ;; esac
owner ''
! systemctl is-active -q "desktop-session@$account.service" ||
    fail "desktop-session@$account runs"
! pgrep -u "$uid" -f "$steam_dir/(ubuntu12_|steamrt64/)" > /dev/null || fail "a Steam of $account runs"

# The installed launcher: the file that the unit's wrapper runs.
wrapper=$(systemctl show "desktop-session@$account.service" -p ExecStart --value |
    grep -o "/nix/store/[^ ']*-rach2-xfce" | head -n 1)
[ -n "$wrapper" ] || fail "desktop-session@$account names no rach2-xfce"
installed=$(sed -n 's|^exec [^ ]* \(/nix/store/[^ ]*-rach2-xfce\) "\$@"$|\1|p' "$wrapper")
[ -f "$installed" ] || fail "$wrapper runs no rach2-xfce of the store"

mkdir "$out" || exit 1
work=$(mktemp -d /run/rach2-6678.XXXXXX) || exit 1
install -m 0555 "$launcher" "$work/rach2-xfce"
mkdir -m 0700 "$work/pa"
{
    echo "installed $installed $(sha256sum < "$installed" | cut -d' ' -f1)"
    echo "tried $launcher $(sha256sum < "$work/rach2-xfce" | cut -d' ' -f1)"
} > "$out/session.txt"

# Sound to a null sink, as headless.sh gives it.
# shellcheck disable=SC2012 # store paths hold no odd characters
pa=$(ls /nix/store/*-pulseaudio-*/bin/pulseaudio 2> /dev/null | head -n 1)
[ -n "$pa" ] || fail "no PulseAudio in the store for a null sink, and the game would play aloud"
printf '%s\n' "load-module module-native-protocol-unix socket=$work/pa/sound" \
    'load-module module-null-sink sink_name=step rate=48000 channels=2' \
    'set-default-sink step' > "$work/pulse.pa"
chown -R "$account:" "$work/pa" "$work/pulse.pa" "$out"
chmod 0711 "$work"
runuser -u "$account" -- env -i HOME="$work/pa" XDG_RUNTIME_DIR="$work/pa" \
    "$pa" -nF "$work/pulse.pa" --daemonize=no --use-pid-file=no \
    --exit-idle-time=-1 > "$out/pulse.log" 2>&1 &
pulse=$!
i=0
until [ -S "$work/pa/sound" ]; do
    i=$((i + 1))
    if [ $i -ge 100 ] || ! kill -0 "$pulse" 2> /dev/null; then
        fail "the null sink did not start"
    fi
    sleep 0.1
done

console=$steam_dir/logs/console-linux.txt
console_size=$(stat -c %s "$console" 2> /dev/null || echo 0)
since=$(date '+%Y-%m-%d %H:%M:%S')

mount --bind "$work/rach2-xfce" "$installed" || fail "the launcher could not be bound"
bound=$installed
cmp -s "$installed" "$launcher" || fail "the binding does not show $launcher"

echo "step: starting desktop-session@$account"
started=1
systemctl start "desktop-session@$account.service" || fail "desktop-session@$account did not start"
session=''
i=0
while [ -z "$session" ]; do
    for id in $(loginctl show-user "$account" -p Sessions --value 2> /dev/null); do
        [ "$(loginctl show-session "$id" -p Service --value)" = desktop-session ] && session=$id
    done
    i=$((i + 1))
    [ $i -lt 60 ] || fail "no logind session of desktop-session@$account"
    sleep 1
done
i=0
until [ -e "/run/user/$uid/rach2-shown.$session" ]; do
    owner "$session"
    i=$((i + 1))
    [ $i -lt 180 ] || fail "the panel of session $session did not load in 180 s"
    sleep 1
done
# The panel's program is a wrapper's, named xfce4-panel by its argv[0] alone.
panel=$(pgrep -n -u "$uid" -f '^xfce4-panel( |$)') || fail "no panel of $account"
cp "/proc/$panel/environ" "$work/pa/environ"
chown "$account:" "$work/pa/environ"
{
    echo "session $session, panel $panel, shown after $i s"
    tr '\0' '\n' < "$work/pa/environ" |
        grep -E '^(SDL_[A-Z_]*|WAYLAND_DISPLAY|DISPLAY|GDK_BACKEND|QT_QPA_PLATFORM|XDG_SESSION_ID|XDG_SEAT)=' |
        sort
} >> "$out/session.txt"
cat "$out/session.txt"

# as_session CMD...: run CMD as the account in the session's environment.
as_session()
{
    # shellcheck disable=SC2016 # bash expands them, as the account
    runuser -u "$account" -- bash -c '
        mapfile -d "" -t e < "$1"
        shift
        cd ~ && exec env -i "${e[@]}" "$@"' bash "$work/pa/environ" "$@"
}

echo "step: steam -applaunch 620"
as_session PULSE_SERVER="unix:$work/pa/sound" SDL_AUDIODRIVER=pulseaudio \
    sh -c 'ulimit -c 0; exec setsid steam -applaunch 620 -novid' \
    > "$out/steam-run.log" 2>&1 < /dev/null &
game=''
i=0
until game=$(pgrep -o -u "$uid" -f "$steam_dir/steamapps/common/Portal 2/portal2_linux"); do
    owner "$session"
    i=$((i + 1))
    [ $i -lt 300 ] || break
    sleep 1
done
result='the game did not start in 300 s'
status=1
if [ -n "$game" ]; then
    echo "step: the game runs as $game after $i s"
    n=0
    begin=$(date +%s)
    while :; do
        sleep 1
        owner "$session"
        now=$(($(date +%s) - begin))
        if ! kill -0 "$game" 2> /dev/null; then
            result="the game ended after $now s"
            break
        fi
        if [ $((now / 15)) -gt $n ]; then
            n=$((n + 1))
            as_session timeout -k 5 30 xfce4-screenshooter -f -s "$out/shot-$n.png" > /dev/null 2>&1
        fi
        if [ $now -ge 120 ]; then
            result='the game ran for the whole watch of 120 s'
            status=0
            break
        fi
    done
fi
journalctl --since "$since" --no-pager -o short-precise > "$out/journal.log" 2>&1
if [ -n "$game" ] && grep -q "vm: fault: killing pid $game:" "$out/journal.log"; then
    result="$result; the kernel killed it"
    status=1
fi
echo "game ${game:-none}: $result" > "$out/game.txt"
cat "$out/game.txt"
as_session timeout -k 10 120 steam -shutdown > /dev/null 2>&1
[ ! -f "$console" ] || tail -c +$((console_size + 1)) "$console" > "$out/steam.log"
grep 'SDL video target' "$out/steam.log"
chown -R "$account:" "$out"
exit $status
