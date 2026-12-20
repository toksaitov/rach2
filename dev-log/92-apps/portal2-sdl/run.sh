#!/bin/sh
# run.sh: have Steam start Portal 2, as an account, on a headless desktop of
# its own, in the environment that a given rach2-xfce launcher gives its
# session, and keep what shows whether the game reached its menu (task 6678).
#
#   sh -s -- DESKTOP ACCOUNT LAUNCHER OUT < run.sh
#
# Run as root on the LENOVO. DESKTOP is a copy of nix/apps/rider/desktop.sh,
# which gives the desktop: labwc's headless output at 1920x1080 drawn on the
# GPU, with Xwayland, a runtime directory and a D-Bus of its own, sound in a
# null sink and no core dumps. LAUNCHER is the rach2-xfce to take the
# environment from: the installed one, whose path the desktop-session@
# unit's wrapper names, or another. OUT is a directory to make outside /data.
#
# The environment is the launcher's own: the wrapper of the unit, with
# LAUNCHER in place of the installed one, runs in a login shell as the account
# with the variables that desktop-session@ and pam_systemd give, and with
# stand-ins for labwc, which writes down the environment it was given and
# returns, and for systemctl, which does nothing. Of what it wrote, the
# desktop's own display, runtime directory, bus and sound server stay the
# desktop's; Steam gets the rest. The launcher writes nothing that the
# account's login at the machine has not already made.
#
# OUT gets `env`, the variables Steam got; `desktop/`, desktop.sh's output
# with `shot-N.png`, a picture every 15 s of the game's first 120 s;
# `steam.log`, what Steam's console log gained, with the game's `SDL video
# target`; `journal.log`; `game.txt`, how the watch ended. The run stops at
# once when a logind session of ACCOUNT appears that was not there at its
# start, and leaves no process, binding or file of its own behind.
#
# The status is 0 when the game ran for the whole watch with no fault of the
# kernel's for it, 1 when it did not, 2 for a wrong usage and 3 when the run
# stopped for the owner.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
work=''
run=''

fail()
{
    echo "run: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    if [ -n "$run" ]; then
        [ ! -d "$out/desktop" ] || touch "$out/desktop/stop"
        i=0
        while kill -0 "$run" 2> /dev/null && [ "$i" -lt 120 ]; do
            i=$((i + 1))
            sleep 1
        done
        kill "$run" 2> /dev/null
        wait "$run" 2> /dev/null
    fi
    [ -z "$work" ] || rm -rf "$work"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# owner: exit 3 when a session of the account appears that was not there at
# the start.
owner()
{
    now=$(loginctl list-sessions --no-legend | awk -v u="$uid" '$2 == u { print $1 }' | sort)
    new=$(echo "$now" | grep -vxF "$before")
    if [ -n "$new" ]; then
        echo "run: a new session of $account: $new; stopping" >&2
        exit 3
    fi
}

[ $# -eq 4 ] || {
    echo "usage: sh -s -- DESKTOP ACCOUNT LAUNCHER OUT < run.sh" >&2
    exit 2
}
desktop=$1 account=$2 launcher=$3 out=$4
[ "$(id -u)" -eq 0 ] || fail "run as root"
[ -f "$desktop" ] || fail "$desktop: no such file"
[ -f "$launcher" ] || fail "$launcher: no such file"
uid=$(id -u "$account" 2> /dev/null) || fail "no account $account"
[ "$uid" -ge 1000 ] || fail "$account is a system account"
home=$(getent passwd "$account" | cut -d: -f6)
shell=$(getent passwd "$account" | cut -d: -f7)
bash=$(command -v bash) || fail "no bash"
steam_dir=$home/.local/share/Steam
game="$steam_dir/steamapps/common/Portal 2/portal2_linux"
[ -f "$game" ] || fail "no Portal 2 in $steam_dir"
case $out in /data/* | /home/*) fail "OUT must be outside /data" ;; esac
before=$(loginctl list-sessions --no-legend | awk -v u="$uid" '$2 == u { print $1 }' | sort)
# A Steam of another session would take the request and open the game there.
! pgrep -u "$uid" -f "$steam_dir/(ubuntu12_|steamrt64/)" > /dev/null ||
    fail "a Steam of $account runs"

wrapper=$(systemctl show "desktop-session@$account.service" -p ExecStart --value |
    grep -o "/nix/store/[^ ']*-rach2-xfce" | head -n 1)
[ -n "$wrapper" ] || fail "desktop-session@$account names no rach2-xfce"
installed=$(sed -n 's|^exec [^ ]* \(/nix/store/[^ ]*-rach2-xfce\) "\$@"$|\1|p' "$wrapper")
[ -f "$installed" ] || fail "$wrapper runs no rach2-xfce of the store"

mkdir "$out" || exit 1
work=$(mktemp -d /run/rach2-portal2.XXXXXX) || exit 1
chmod 0711 "$work"
mkdir "$work/shims"
mkdir -m 0700 "$work/acct"
chown "$account:" "$work/acct" "$out"
install -m 0555 "$launcher" "$work/launcher"
sed "s|$installed|$work/launcher|" "$wrapper" > "$work/wrapper"
chmod 0555 "$work/wrapper"
cat > "$work/shims/labwc" << EOF
#!/bin/sh
PATH=\${PATH#$work/shims:}
export PATH
env -0 > $work/acct/dump
EOF
printf '#!/bin/sh\nexit 0\n' > "$work/shims/systemctl"
chmod 0555 "$work/shims/labwc" "$work/shims/systemctl"
{
    echo "installed $installed $(sha256sum < "$installed" | cut -d' ' -f1)"
    echo "tried $launcher $(sha256sum < "$work/launcher" | cut -d' ' -f1)"
} > "$out/launcher.txt"

# The launcher's environment, as desktop-session@ starts it.
(cd "$home" && runuser -u "$account" -- env -i HOME="$home" USER="$account" \
    LOGNAME="$account" SHELL="$shell" XDG_SEAT=seat0 XDG_SESSION_TYPE=wayland \
    XDG_SESSION_CLASS=user XDG_SESSION_DESKTOP=xfce XDG_CURRENT_DESKTOP=XFCE \
    "$bash" -lc "export PATH=$work/shims:\$PATH; exec $work/wrapper") ||
    fail "the launcher ended with $?"
[ -s "$work/acct/dump" ] || fail "the launcher gave labwc no environment"

# Steam's start: the launcher's variables but the desktop's own, then Steam.
python3 -I - "$work/acct/dump" > "$work/acct/program" << 'EOF' || fail "the environment could not be read"
import shlex, sys
own = {"WAYLAND_DISPLAY", "DISPLAY", "XDG_RUNTIME_DIR", "DBUS_SESSION_BUS_ADDRESS",
       "PULSE_SERVER", "PWD", "OLDPWD", "SHLVL", "_", "HOME", "USER", "LOGNAME"}
for word in open(sys.argv[1], "rb").read().split(b"\0"):
    name, _, value = word.decode().partition("=")
    if name and name not in own:
        print("export %s=%s" % (name, shlex.quote(value)))
EOF
echo 'exec steam -applaunch 620 -novid' >> "$work/acct/program"
chown "$account:" "$work/acct/program"
grep -v '^exec ' "$work/acct/program" | sed 's/^export //' | sort > "$out/env"
echo "run: SDL_VIDEODRIVER: $(grep '^SDL_VIDEODRIVER=' "$out/env" || echo unset)"

console=$steam_dir/logs/console-linux.txt
console_size=$(stat -c %s "$console" 2> /dev/null || echo 0)
since=$(date '+%Y-%m-%d %H:%M:%S')
sh "$desktop" "$account" "$out/desktop" 900 sh "$work/acct/program" > "$out/desktop.log" 2>&1 &
run=$!

pid=''
i=0
until pid=$(pgrep -o -u "$uid" -f "$game"); do
    owner
    kill -0 "$run" 2> /dev/null || break
    i=$((i + 1))
    [ $i -lt 300 ] || break
    sleep 1
done
result='the game did not start in 300 s'
status=1
if [ -n "$pid" ]; then
    echo "run: the game runs as $pid after $i s"
    n=0
    begin=$(date +%s)
    while :; do
        sleep 1
        owner
        now=$(($(date +%s) - begin))
        if ! kill -0 "$pid" 2> /dev/null; then
            result="the game ended after $now s"
            break
        fi
        if [ $((now / 15)) -gt $n ]; then
            n=$((n + 1))
            sh "$desktop" -p "$out/desktop" "shot-$n" > /dev/null 2>&1
        fi
        if [ $now -ge 120 ]; then
            result='the game ran for the whole watch of 120 s'
            status=0
            break
        fi
    done
fi
touch "$out/desktop/stop"
wait "$run"
run=''
journalctl --since "$since" --no-pager -o short-precise > "$out/journal.log" 2>&1
if [ -n "$pid" ] && grep -q "vm: fault: killing pid $pid:" "$out/journal.log"; then
    result="$result; the kernel killed it"
    status=1
fi
echo "game ${pid:-none}: $result" > "$out/game.txt"
cat "$out/game.txt"
[ ! -f "$console" ] || tail -c +$((console_size + 1)) "$console" > "$out/steam.log"
grep 'SDL video target' "$out/steam.log"
! pgrep -u "$uid" -f "$steam_dir/(ubuntu12_|steamrt64/|steamapps/common/)" > /dev/null ||
    echo "run: a process of $account's Steam is left" >&2
exit $status
