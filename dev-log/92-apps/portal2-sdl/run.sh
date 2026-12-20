#!/bin/sh
# run.sh: have Steam start Portal 2, as an account, on a headless desktop of
# its own, in the environment that a given rach2-xfce launcher gives its
# session, and keep what shows whether the game reached its menu (task 6678).
#
#   sh run.sh [-m | -s] DESKTOP ACCOUNT LAUNCHER OUT
#
# Run as root on the LENOVO, from a file, since the run starts it again in a
# mount namespace of its own. DESKTOP is a copy of nix/apps/rider/desktop.sh,
# which gives the desktop: labwc's headless output at 1920x1080 drawn on the
# GPU, with Xwayland, a runtime directory and a D-Bus of its own, sound in a
# null sink and no core dumps. LAUNCHER is the rach2-xfce to take the
# environment from: the installed one, whose path the desktop-session@
# unit's wrapper names, or another. OUT is a directory to make under
# /var/tmp. With -m, Steam starts by the command of the menu's Steam entry,
# the first steam.desktop in the session's XDG_DATA_HOME and XDG_DATA_DIRS,
# as Xfce's menu finds it, and not by `steam` on the session's PATH. With
# -s, Steam starts by the command of the system's own entry,
# /run/current-system/sw/share/applications/steam.desktop, with its `steam`
# taken from /run/current-system/sw/bin: what the menu starts once no profile
# of the account's names another Steam.
#
# No file of the account's is written. The run is in a mount namespace of its
# own, in which the account's home is bound read only and
# what Steam writes goes to copies in a scratch directory under /var/tmp:
# Steam's directory is an overlay whose lower layer is the account's, bound
# read only; ~/.steam, ~/.local/share/vulkan and ~/.config/xfce4 are copies
# bound over theirs, and ~/.cache is an empty directory. The var directories
# of Steam's two container runtimes are empty directories too, outside the
# overlay: pressure-vessel makes each start's copy of its runtime there by
# hard links, and the overlay can link a file of the lower layer only after
# copying it up and syncing it, at about 2 MB/s. /data shows Steam's
# overlay, since the Steam module's check wants Steam on /data's device.
# /dev/shm is a file system of the run's own, so that a Steam that the account
# starts elsewhere meanwhile shares no memory with this one. /tmp stays the
# system's: Steam's sandbox binds the X server's socket there onto itself, and
# on tmpfs the kernel refused that bind with ENOTDIR.
# The copy of loginusers.vdf asks for offline mode, so that Steam signs in
# from what is on disk and renews no sign-in token. The network is the
# system's: in a network namespace of its own, whose /proc/net/tcp listed none
# of its sockets, Steam's client rejected every loopback connection of its web
# helper.
#
# The environment is the launcher's own: the wrapper of the unit, with
# LAUNCHER in place of the installed one, runs in a login shell as the account
# with the variables that desktop-session@ and pam_systemd give, and with
# stand-ins for labwc, which writes down the environment it was given and
# returns, and for systemctl, which does nothing. Of what it wrote, the
# desktop's own display, runtime directory, bus and sound server stay the
# desktop's; Steam gets the rest, and EGL_LOG_LEVEL=debug, which has Mesa's
# EGL print each error of an EGL call. The launcher writes nothing that the
# account's login at the machine has not already made.
#
# OUT gets `env`, the variables Steam got; `start.txt`, the menu's Steam
# entry, its command and the `steam` of the session's PATH; `desktop/`, desktop.sh's output with
# `shot-N.png`, a picture every 15 s of the game's first 120 s; `steam.log`,
# what Steam's console log gained, with the game's `SDL video target`;
# `strace.txt`, the trace of the game's script and the game from when the script
# or the game appears; `steam-logs/`, the logs Steam wrote in the run, which
# hold the account's name and number and stay on the machine; `journal.log`;
# `game.txt`, how the watch ended; `home.txt`, the files of the account's own
# Steam directories and ~/.config/xfce4 changed during the run, which the run
# cannot have written. The run stops at once when a logind session of ACCOUNT
# appears that was not there at its start, or a Steam of the account runs that
# is not the run's, and when less than 1 GiB is free under /var/tmp. A process
# is the run's when it or a parent is in the desktop's control group or has its
# runtime directory, since Steam starts each game in a scope of the account's
# systemd, outside that group. The run leaves no process, scope, mount or file
# of its own behind.
#
# The status is 0 when the game ran for the whole watch with no fault of the
# kernel's for it, 1 when it did not, 2 for a wrong usage and 3 when the run
# stopped for the owner.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
work=''
run=''
scratch=''
rt=''
tracer=''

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
        kill "$tracer" 2> /dev/null
        tracer=''
        i=0
        while kill -0 "$run" 2> /dev/null && [ "$i" -lt 120 ]; do
            i=$((i + 1))
            sleep 1
        done
        kill "$run" 2> /dev/null
        wait "$run" 2> /dev/null
        strays
    fi
    [ -z "$tracer" ] || kill "$tracer" 2> /dev/null
    [ -z "$work" ] || rm -rf "$work"
    # Outside the run's mount namespace, where the scratch holds no mount.
    [ -z "$scratch" ] || rm -rf --one-file-system "$scratch"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# ours PID: true when the process PID or one of its parents is the run's:
# desktop.sh, a process in its control group, or one with the run desktop's
# runtime directory, rt, which desktop.sh names in OUT/desktop/env while it
# runs. Steam's sandboxes clear their environment.
ours()
{
    [ -n "$rt" ] || rt=$(sed -n 's/.*XDG_RUNTIME_DIR=\([^ ]*\).*/\1/p' "$out/desktop/env" 2> /dev/null)
    _p=$1
    _n=0
    while [ -n "$_p" ] && [ "$_p" -gt 1 ] && [ $_n -lt 64 ]; do
        [ "$_p" != "$run" ] || return 0
        case $(cat "/proc/$_p/cgroup" 2> /dev/null) in
            *"::/rach2-desktop-$run" | *"::/rach2-desktop-$run/"*) return 0 ;;
        esac
        [ -z "$rt" ] || ! tr '\0' '\n' 2> /dev/null < "/proc/$_p/environ" |
            grep -qxF "XDG_RUNTIME_DIR=$rt" || return 0
        _p=$(awk '/^PPid:/ { print $2 }' "/proc/$_p/status" 2> /dev/null)
        _n=$((_n + 1))
    done
    return 1
}

# strays: end the processes of each of the account's app-steam scopes that
# holds one of the run's.
# shellcheck disable=SC2013 # cgroup.procs holds one number a line
strays()
{
    [ -n "$rt" ] || return 0
    for s in /sys/fs/cgroup/user.slice/user-"$uid".slice/user@"$uid".service/app.slice/app-steam-*.scope; do
        mine=''
        for p in $(cat "$s/cgroup.procs" 2> /dev/null); do
            ! ours "$p" || mine=$p
        done
        [ -n "$mine" ] || continue
        echo "run: ending ${s##*/}, which holds $mine" >&2
        for sig in TERM KILL; do
            for p in $(cat "$s/cgroup.procs" 2> /dev/null); do
                kill -s "$sig" "$p" 2> /dev/null
            done
            i=0
            while [ -n "$(cat "$s/cgroup.procs" 2> /dev/null)" ] && [ $i -lt 15 ]; do
                i=$((i + 1))
                sleep 1
            done
        done
    done
}

# guard: exit 3 when a session of the account appears that was not there at
# the start, or a Steam of the account runs that is not the run's; exit 1 when
# less than 1 GiB is free for the copies.
guard()
{
    now=$(loginctl list-sessions --no-legend | awk -v u="$uid" '$2 == u { print $1 }' | sort)
    new=$(echo "$now" | grep -vxF "$before")
    if [ -n "$new" ]; then
        echo "run: a new session of $account: $new; stopping" >&2
        exit 3
    fi
    # A process that is ending may show no environment, so a stranger counts
    # only when it still runs a second later.
    for p in $(pgrep -u "$uid" -f "$steam_dir/(ubuntu12_|steamrt64/)"); do
        ours "$p" && continue
        sleep 1
        ! ours "$p" && [ -n "$(tr -d '\0' 2> /dev/null < "/proc/$p/environ")" ] || continue
        echo "run: a Steam of $account that is not the run's runs as $p:" \
            "$(tr '\0' ' ' < "/proc/$p/cmdline" 2> /dev/null | cut -c1-200); stopping" >&2
        exit 3
    done
    free=$(df -Pk /var/tmp | awk 'NR == 2 { print $4 }')
    [ "${free:-0}" -ge 1048576 ] || fail "less than 1 GiB is free under /var/tmp"
}

menu=''
case ${1:-} in -m | -s)
    menu=$1
    shift
    ;;
esac
[ $# -eq 4 ] || {
    echo "usage: sh run.sh [-m | -s] DESKTOP ACCOUNT LAUNCHER OUT" >&2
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
case $out in /var/tmp/?*) ;; *) fail "OUT must be under /var/tmp" ;; esac
# A Steam of another session would take the request and open the game there.
! pgrep -u "$uid" -f "$steam_dir/(ubuntu12_|steamrt64/)" > /dev/null ||
    fail "a Steam of $account runs"
copied=$home/.steam' '$home/.local/share/vulkan' '$home/.config/xfce4

# The first start makes OUT and the scratch directory, starts the run again
# in its mount namespace, and lists afterwards what changed in the account's
# own directories.
if [ -z "${RACH2_PORTAL2_COPIES:-}" ]; then
    self=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
    mkdir "$out" || exit 1
    scratch=$(mktemp -d /var/tmp/rach2-portal2.XXXXXX) || exit 1
    chmod 0711 "$scratch"
    touch "$scratch/mark"
    RACH2_PORTAL2_COPIES=$scratch unshare -m --propagation private \
        sh "$self" $menu "$desktop" "$account" "$launcher" "$out"
    status=$?
    # shellcheck disable=SC2086 # copied is a list of paths without spaces
    find "$steam_dir" $copied -newer "$scratch/mark" > "$out/home.txt" 2>&1
    echo "run: files of $account's that changed during the run: $(wc -l < "$out/home.txt")"
    exit $status
fi

# The run's mount namespace: the copies and /dev/shm.
copies=$RACH2_PORTAL2_COPIES
mount -t tmpfs -o mode=1777,nosuid,nodev tmpfs /dev/shm || fail "no /dev/shm of the run's own"
mkdir "$copies/lower" "$copies/upper" "$copies/work" "$copies/copy" || exit 1
# The overlay's root takes the upper directory's owner and mode.
chown "$account:" "$copies/upper" && chmod 0700 "$copies/upper" || exit 1
{ mount --bind "$steam_dir" "$copies/lower" && mount -o remount,bind,ro "$copies/lower"; } ||
    fail "Steam's directory could not be bound read only"
{ mount --bind "$home" "$home" && mount -o remount,bind,ro "$home"; } ||
    fail "the home could not be bound read only"
case ,$(findmnt -no OPTIONS --mountpoint "$home"), in
    *,ro,*) ;;
    *) fail "the home is not read only" ;;
esac
mount -t overlay overlay -o "lowerdir=$copies/lower,upperdir=$copies/upper,workdir=$copies/work" \
    "$steam_dir" || fail "no overlay over Steam's directory"
mount --bind "$steam_dir" /data || fail "Steam's copy could not be bound at /data"
n=0
for v in "$steam_dir/steamrt64/pv-runtime/steam-runtime-steamrt/var" \
    "$steam_dir/steamapps/common/SteamLinuxRuntime_soldier/var"; do
    [ -d "$v" ] || continue
    n=$((n + 1))
    { mkdir "$copies/var-$n" && chown "$account:" "$copies/var-$n" &&
        chmod --reference="$v" "$copies/var-$n" && mount --bind "$copies/var-$n" "$v"; } ||
        fail "no directory of the run's own for $v"
done
for d in $copied; do
    [ -d "$d" ] || continue
    c=$copies/copy/$(echo "${d#"$home"/}" | tr / _)
    { cp -a "$d" "$c" && mount --bind "$c" "$d"; } || fail "no copy of $d"
done
if [ -d "$home/.cache" ]; then
    { mkdir -m 0700 "$copies/cache" && chown "$account:" "$copies/cache" &&
        mount --bind "$copies/cache" "$home/.cache"; } || fail "no ~/.cache of the run's own"
fi
vdf=$steam_dir/config/loginusers.vdf
runuser -u "$account" -- sed -i \
    -e 's/^\([[:space:]]*"WantsOfflineMode"[[:space:]]*\)"0"/\1"1"/' \
    -e 's/^\([[:space:]]*"SkipOfflineModeWarning"[[:space:]]*\)"0"/\1"1"/' "$vdf" ||
    fail "the copy of loginusers.vdf could not be changed"
{ grep -q '"WantsOfflineMode"[[:space:]]*"1"' "$vdf" &&
    grep -q '"SkipOfflineModeWarning"[[:space:]]*"1"' "$vdf"; } ||
    fail "the copy of loginusers.vdf does not ask for offline mode"
[ "$(stat -c %d /data)" = "$(stat -c %d "$steam_dir/steamapps/common")" ] ||
    fail "Steam's copy is not on /data's device"
echo "run: the home is read only, Steam's directory a copy in offline mode"
before=$(loginctl list-sessions --no-legend | awk -v u="$uid" '$2 == u { print $1 }' | sort)

wrapper=$(systemctl show "desktop-session@$account.service" -p ExecStart --value |
    grep -o "/nix/store/[^ ']*-rach2-xfce" | head -n 1)
[ -n "$wrapper" ] || fail "desktop-session@$account names no rach2-xfce"
installed=$(sed -n 's|^exec [^ ]* \(/nix/store/[^ ]*-rach2-xfce\) "\$@"$|\1|p' "$wrapper")
[ -f "$installed" ] || fail "$wrapper runs no rach2-xfce of the store"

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
# The menu's Steam entry and the session's steam, found as the account.
# shellcheck disable=SC2016 # the account's shell expands them
runuser -u "$account" -- env -i HOME="$home" sh -c '
    . "$1"
    IFS=:
    for d in "${XDG_DATA_HOME:-$HOME/.local/share}" $XDG_DATA_DIRS; do
        [ ! -f "$d/applications/steam.desktop" ] || {
            echo "entry $d/applications/steam.desktop"
            break
        }
    done
    echo "path $(command -v steam)"' sh "$work/acct/program" > "$out/start.txt"
entry=$(sed -n 's/^entry //p' "$out/start.txt")
[ -n "$entry" ] || [ "$menu" != -m ] || fail "the session's menu has no Steam entry"
if [ "$menu" = -s ]; then
    entry=/run/current-system/sw/share/applications/steam.desktop
    [ -f "$entry" ] || fail "the system has no Steam entry"
    echo "system $entry" >> "$out/start.txt"
fi
if [ -n "$entry" ]; then
    # The entry's own command, with its field code for URLs left out.
    cmd=$(sed -n '/^\[Desktop Entry\]/,/^\[/s/^Exec=//p' "$entry" | head -n 1 |
        sed 's/ %[A-Za-z]//g')
    [ "$menu" != -s ] ||
        cmd=$(echo "$cmd" | sed 's,^steam\( \|$\),/run/current-system/sw/bin/steam\1,')
    echo "exec $cmd" >> "$out/start.txt"
fi
cat "$out/start.txt"
echo 'export EGL_LOG_LEVEL=debug' >> "$work/acct/program"
if [ -n "$menu" ]; then
    echo "exec $cmd -applaunch 620 -novid" >> "$work/acct/program"
else
    echo 'exec steam -applaunch 620 -novid' >> "$work/acct/program"
fi
chown "$account:" "$work/acct/program"
grep -v '^exec ' "$work/acct/program" | sed 's/^export //' | sort > "$out/env"
echo "run: SDL_VIDEODRIVER: $(grep '^SDL_VIDEODRIVER=' "$out/env" || echo unset)"

console=$steam_dir/logs/console-linux.txt
console_size=$(stat -c %s "$console" 2> /dev/null || echo 0)
since=$(date '+%Y-%m-%d %H:%M:%S')
sh "$desktop" "$account" "$out/desktop" 900 sh "$work/acct/program" > "$out/desktop.log" 2>&1 &
run=$!

# The trace of the game from its script on, the first of them to appear,
# which shows how the game ends when no signal ends it.
(
    while kill -0 "$run" 2> /dev/null; do
        p=$(pgrep -o -u "$uid" -f "^([^ ]*/)?(ba)?sh [^ ]*/common/Portal 2/portal2\.sh|/common/Portal 2/portal2_linux")
        [ -z "$p" ] || exec strace -f -tt -s 128 -o "$out/strace.txt" -p "$p" 2> "$out/strace.err"
        sleep 0.1
    done
) &
tracer=$!

pid=''
i=0
until pid=$(pgrep -o -u "$uid" -f "$game"); do
    guard
    kill -0 "$run" 2> /dev/null || break
    i=$((i + 1))
    [ $i -lt 600 ] || break
    sleep 1
done
result="the game did not start in $i s"
status=1
if [ -n "$pid" ]; then
    echo "run: the game runs as $pid after $i s"
    n=0
    begin=$(date +%s)
    while :; do
        sleep 1
        guard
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
        kill "$tracer" 2> /dev/null
tracer=''
wait "$run"
run=''
strays
# The logs Steam wrote in the run, which go with the copy.
[ ! -d "$copies/upper/logs" ] || cp -a "$copies/upper/logs" "$out/steam-logs"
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
