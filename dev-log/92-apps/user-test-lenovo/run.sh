#!/bin/sh
# run.sh: run one program of the user test's Lenovo half as the owner, on a
# desktop of its own (nix/apps/rider/desktop.sh), on copies of the owner's
# files, with the owner's home read only and no network, so that nothing of
# the owner's is written or reached.
#
#   sh run.sh start NAME SECONDS "PATH..." "BIND..." PROGRAM [ARG...]
#   sh run.sh x NAME COMMAND [ARG...]
#   sh run.sh shot NAME PICTURE
#   sh run.sh stop NAME
#
# Run as root on the installed Lenovo, from a directory under /data/trial that
# also holds desktop.sh, xtest.py and the user test's files in `files/`.
# `start` copies each PATH, relative to the owner's home, as the owner into a
# scratch directory of mode 0700 beside this script, which is the program's
# HOME, with XDG_CONFIG_HOME, XDG_DATA_HOME and XDG_CACHE_HOME in it; puts a
# copy of `files/` there as `user-test`; copies each BIND likewise and mounts
# the copy over the owner's path, so that a program that names the owner's
# path gets the copy; runs NAME.prep beside this script, when there is one,
# as the owner with the scratch directory as its argument; and starts PROGRAM
# on desktop.sh in a mount namespace where the owner's home and /data/home are
# read only and a network namespace with only the loopback. It lasts until
# SECONDS pass, `stop` is run or the owner's sessions change, and removes the
# scratch on every exit. NAME/written then lists each file of the owner's
# home newer than the start, which must be none.
#
# `x` runs COMMAND as the owner on NAME's desktop, in its namespaces and with
# its HOME; `shot` keeps a picture of the desktop as NAME/PICTURE.png. The
# status is desktop.sh's: 0 when the run was stopped or its time passed, 3
# when the owner connected, 1 when it could not start.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
dir=$(cd "$(dirname "$0")" && pwd)
owner=toksaitov
home=/home/$owner

fail()
{
    echo "run: $*" >&2
    exit 1
}

# inside NAME COMMAND...: COMMAND as the owner on NAME's desktop.
inside()
{
    name=$1
    shift
    pid=$(cat "$dir/$name.pid" 2> /dev/null) && kill -0 "$pid" 2> /dev/null || fail "no run $name"
    s=$(cat "$dir/$name.scratch") || exit 1
    exec nsenter -t "$pid" -m -n -- sh "$dir/desktop.sh" -x "$dir/$name" env HOME="$s/home" \
        XDG_CONFIG_HOME="$s/home/.config" XDG_DATA_HOME="$s/home/.local/share" \
        XDG_CACHE_HOME="$s/home/.cache" "$@"
}

case $1 in
    x)
        shift
        inside "$@"
        ;;
    shot)
        inside "$2" timeout -k 5 30 xfce4-screenshooter -f -s "$dir/$2/$3.png"
        ;;
    stop)
        touch "$dir/$2/stop"
        exit
        ;;
    start) shift ;;
    *) fail "usage: run.sh start|x|shot|stop NAME ..." ;;
esac

[ $# -ge 5 ] || fail "usage: run.sh start NAME SECONDS PATHS BINDS PROGRAM [ARG...]"
name=$1 seconds=$2 paths=$3 binds=$4
shift 4
out=$dir/$name
[ ! -e "$out" ] || fail "$out exists"
scratch=''
watch=''
# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$watch" ] || kill "$watch" 2> /dev/null
    [ -z "$scratch" ] || rm -rf --one-file-system "$scratch"
    rm -f "$dir/$name.pid" "$dir/$name.scratch"
}
stopping=''
trap cleanup EXIT
# A signal stops the desktop, and the run ends with it, so that the scratch
# is removed only once nothing uses it.
trap 'stopping=1; touch "$out/stop" 2> /dev/null' HUP INT TERM

sessions()
{
    loginctl list-sessions --no-legend | awk -v u="$owner" '$3 == u { print $1 }' | sort | tr '\n' ' '
}
base=$(sessions)
echo "run: the owner's sessions: ${base:-none}"

scratch=$(mktemp -d "$dir/copy.XXXXXX") || exit 1
chmod 0700 "$scratch"
chown "$owner:" "$scratch"
touch "$scratch/stamp"
runuser -u "$owner" -- mkdir -p "$scratch/home/.config" "$scratch/home/.local/share" \
    "$scratch/home/.cache" "$scratch/bind"
runuser -u "$owner" -- cp -R "$dir/files" "$scratch/home/user-test" || fail "cannot copy the test's files"
for p in $paths; do
    [ -e "$home/$p" ] || {
        echo "run: no $home/$p to copy" >&2
        continue
    }
    runuser -u "$owner" -- mkdir -p "$scratch/home/$(dirname "$p")"
    runuser -u "$owner" -- cp -a "$home/$p" "$scratch/home/$p" || fail "cannot copy $p"
done
for p in $binds; do
    runuser -u "$owner" -- mkdir -p "$scratch/bind/$(dirname "$p")"
    runuser -u "$owner" -- cp -a "$home/$p" "$scratch/bind/$p" || fail "cannot copy $p"
done
[ ! -f "$dir/$name.prep" ] || runuser -u "$owner" -- sh "$dir/$name.prep" "$scratch" || fail "$name.prep failed"
# What would hand the program's start to a copy of the owner's that runs.
find "$scratch" \( -name 'Singleton*' -o -name .lock -o -name .port \) -prune -exec rm -rf {} +
echo "$scratch" > "$dir/$name.scratch"
echo "run: $(du -sh "$scratch" | cut -f1) copied to $scratch"

mounts="mount --bind $home $home && mount -o remount,bind,ro $home"
if [ -d "/data/home/$owner" ]; then
    mounts="$mounts && mount --bind /data/home/$owner /data/home/$owner && mount -o remount,bind,ro /data/home/$owner"
fi
for p in $binds; do
    mounts="$mounts && mount --bind $scratch/bind/$p $home/$p"
done
[ -z "$stopping" ] || exit 143
unshare -m -n --propagation private sh -c "ip link set lo up && $mounts && exec \"\$@\"" sh \
    sh "$dir/desktop.sh" -n /dev/dri/renderD128 -g 1366x768 "$owner" "$out" "$seconds" \
    env HOME="$scratch/home" XDG_CONFIG_HOME="$scratch/home/.config" \
    XDG_DATA_HOME="$scratch/home/.local/share" XDG_CACHE_HOME="$scratch/home/.cache" "$@" &
run=$!
echo "$run" > "$dir/$name.pid"

# A change of the owner's sessions stops the run at once.
(
    while kill -0 "$run" 2> /dev/null; do
        sleep 2
        now=$(sessions)
        if [ "$now" != "$base" ]; then
            echo "run: the owner's sessions are now ${now:-none}; stopping"
            touch "$out/stop"
            exit
        fi
    done
) &
watch=$!
while :; do
    wait "$run"
    status=$?
    kill -0 "$run" 2> /dev/null || break
done
find "$home" /data/home/$owner -xdev -newer "$scratch/stamp" -printf '%TY-%Tm-%Td %TH:%TM %p\n' 2> /dev/null |
    sort > "$out/written"
echo "run: desktop.sh status $status; $(wc -l < "$out/written") files of the owner's home newer than the start"
exit "$status"
