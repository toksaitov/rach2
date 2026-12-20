#!/bin/sh
# desk.sh: start the remote desktop's own Xfce session, the installed
# rdp-xfce, as an account on a desktop that no screen shows and no client
# reaches, on copies of named parts of the account's home, in a mount and
# network namespace where the account's home, /home and /data are read only.
#
#   sh desk.sh [-n] [-c PATH]... ACCOUNT OUT SECONDS [PROGRAM [ARG...]]
#   sh desk.sh -x OUT COMMAND [ARG...]
#   sh desk.sh -b OUT COMMAND [ARG...]
#
# Run as root on the installed LENOVO, from a file. The first form makes a
# home of the run's own under /var/tmp, of mode 0700, into which it copies,
# as ACCOUNT, each PATH of the account's home, relative to it, and in which
# it links the account's Nix profile as its own, so that the session's menu
# and PATH are the account's. In a namespace of its own, with the account's
# home, /home and /data bound read only, /dev/snd an empty directory, each
# camera and OSS device (/dev/video*, /dev/dsp*, /dev/audio*, /dev/mixer*)
# /dev/null and, without -n, only the loopback interface, it runs
# rdp-xfce as rdpd's session does, with that home as HOME, a runtime
# directory of its own and the GPU that rdpd names, and stdout, the
# session's sound, to /dev/null. rdp-xfce gives the session a D-Bus, a
# PulseAudio with a null sink and a headless labwc of its own, and runs
# xfce4-session there. Once the panel runs, PROGRAM, when given, starts in
# the session with its environment, as the menu starts it. The run lasts
# until SECONDS pass or the file OUT/stop appears.
#
# -x runs COMMAND as ACCOUNT in the namespace with the session's environment
# and waits for it; -b starts it so and returns, and the run's end stops it.
# Both put COMMAND in the run's control group, which the end sweeps. LIBX11
# and LIBXTST are set for nix/apps/rider/xtest.py, and wl.py, beside this
# file, drives the desktop's Wayland clients and takes its pictures.
#
# Before the session starts, a write to the account's home must fail. OUT,
# which must not exist and must not be under /data or /home, gets `ns`, the
# namespace's process, `group`, the control group, and `env`, the session's
# environment, one variable a line, while the run lasts; `session.log`, what
# rdp-xfce and its programs printed; `program.out`; `kernel.log`, the
# kernel's lines of the run; `written`, the name and time of each file of the
# account's home newer than the run's start, whoever wrote it; and `status`.
#
# A new session of the account in loginctl's list is its owner coming back:
# the run stops at once and leaves the machine to them. The status is 0 when
# the run was stopped by OUT/stop or SECONDS, 3 when a session of the
# account's appeared, 1 when the run could not start and 2 for a wrong
# usage. Every process the run started is found by the run's control group
# and stopped on every exit, and the copies are removed.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:$PATH
self=$(cd "$(dirname "$0")" && pwd)/$(basename "$0")
work=''
desktop=''
group=''
made=''

fail()
{
    echo "desk: $*" >&2
    exit 1
}

usage()
{
    echo 'usage: desk.sh [-n] [-c PATH]... ACCOUNT OUT SECONDS [PROGRAM [ARG...]]' >&2
    echo '       desk.sh -x OUT COMMAND [ARG...]' >&2
    echo '       desk.sh -b OUT COMMAND [ARG...]' >&2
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

# inside OUT MODE COMMAND...: run COMMAND as OUT's account in OUT's namespace
# with the session's environment, in the run's control group; MODE -b starts
# it in the background, with its output in OUT/bg-N.out.
inside()
{
    out=$1 mode=$2
    shift 2
    [ -s "$out/env" ] && [ -s "$out/ns" ] && [ -s "$out/group" ] || fail "no session runs for $out"
    owner=$(stat -c %U "$out") || exit 1
    echo $$ > "/sys/fs/cgroup$(cat "$out/group")/cgroup.procs" || fail "the run's control group is gone"
    set -- nsenter -t "$(cat "$out/ns")" -m -n -- runuser -u "$owner" -- \
        env -i PATH="$PATH" sh -c '
            while IFS= read -r v; do export "$v"; done < "$1"
            shift
            cd
            exec "$@"' sh "$out/env" "$@"
    if [ "$mode" = -b ]; then
        n=1
        while [ -e "$out/bg-$n.out" ]; do n=$((n + 1)); done
        setsid "$@" > "$out/bg-$n.out" 2>&1 < /dev/null &
        echo "desk: started as $! with its output in $out/bg-$n.out"
        exit 0
    fi
    exec "$@"
}

case ${1:-} in
    -x | -b)
        [ $# -ge 3 ] || usage
        out=$2 mode=$1
        shift 2
        inside "$out" "$mode" "$@"
        ;;
esac

# members: set m to the processes of the run's control group but this
# shell's own, read in this shell, since a subshell would be a member.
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
    [ -z "$work" ] || rm -rf --one-file-system "$work"
    [ -z "$made" ] || rm -f "$made/env" "$made/ns" "$made/group"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# sessions: the account's sessions in loginctl's list.
sessions()
{
    loginctl list-sessions --no-legend 2> /dev/null | awk -v u="$uid" '$2 == u { print $1 }'
}

net=--net
copies=''
while [ $# -gt 0 ]; do
    case $1 in
        -n) net='' ;;
        -c)
            [ $# -ge 2 ] || usage
            case $2 in '' | /* | *..*) usage ;; esac
            copies="$copies $2"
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
case $seconds in '' | *[!0-9]*) usage ;; esac
[ "$(id -u)" -eq 0 ] || fail "run as root"
uid=$(id -u "$account" 2> /dev/null) || fail "no account $account"
[ "$uid" -ge 1000 ] || fail "$account is a system account"
real=$(getent passwd "$account" | cut -d: -f6)
shell=$(getent passwd "$account" | cut -d: -f7)
case $out in /data/* | /home/* | /data | /home) fail "OUT must be outside /data and /home, which the run sees read only" ;; esac

# rdp-xfce beside rdpd's program, and the variables rdpd keeps for it.
rdpd=$(systemctl show -p MainPID --value rdpd 2> /dev/null)
[ -n "$rdpd" ] && [ "$rdpd" != 0 ] || fail "rdpd does not run"
prog=$(readlink "/proc/$rdpd/exe") || fail "rdpd's program cannot be read"
launcher=${prog%/*}/rdp-xfce
[ -f "$launcher" ] || fail "no rdp-xfce beside $prog"
kept=$(tr '\0' '\n' < "/proc/$rdpd/environ" | grep -E '^(XKB_DEFAULT_[A-Z]+|RDP_RENDER_NODE)=' | tr '\n' ' ')
node=$(echo "$kept" | tr ' ' '\n' | sed -n 's/^RDP_RENDER_NODE=//p')
if [ -z "$node" ] && [ -c /dev/dri/renderD128 ]; then
    node=/dev/dri/renderD128
    kept="$kept RDP_RENDER_NODE=$node"
fi
case $node in
    /dev/dri/*) runuser -u "$account" -- test -r "$node" -a -w "$node" || fail "$account cannot open $node" ;;
esac
x11=$(library '/nix/store/*-libx11-*/lib/libX11.so.6')
xtst=$(library '/nix/store/*-libxtst-*/lib/libXtst.so.6')
before=$(sessions)

group=/rach2-desk-$$
mkdir "/sys/fs/cgroup$group" && echo $$ > "/sys/fs/cgroup$group/cgroup.procs" ||
    fail "no control group of the run's own"

mkdir "$out" || exit 1
out=$(cd "$out" && pwd)
made=$out
work=$(mktemp -d /var/tmp/rach2-desk.XXXXXX) || exit 1
home=$work/home
mkdir -m 0700 "$work/run" "$home"
touch "$work/stamp"
chown -R "$account:" "$work" "$out" || fail "the scratch directory could not be given to $account"
echo "$group" > "$out/group"

# The copies, made as the account, and its profile under both names a
# session's PATH and XDG_DATA_DIRS give it.
profile=$real/.local/state/nix/profiles/profile
# shellcheck disable=SC2086 # copies is a list of relative paths without spaces
runuser -u "$account" -- sh -c '
    real=$1 home=$2 profile=$3
    shift 3
    umask 077
    for p in "$@"; do
        [ -e "$real/$p" ] || { echo "desk: no $real/$p to copy" >&2; continue; }
        mkdir -p "$home/$(dirname "$p")" && cp -a "$real/$p" "$home/$p" || exit 1
    done
    if [ -e "$profile" ]; then
        mkdir -p "$home/.local/state/nix"
        ln -s "$profile" "$home/.local/state/nix/profile"
        ln -s "$profile" "$home/.nix-profile"
    fi
' sh "$real" "$home" "$profile" $copies || fail "the copies could not be made"
echo "desk: copied $(du -sh "$home" | cut -f1) of $account's home to $home:$copies"
kernel_lines=$(dmesg | wc -l)

# The namespace: the account's home, /home and /data read only, a write to the
# home refused, no sound card or camera, and the loopback interface alone
# unless -n; then the session, as rdpd's starts it.
cat > "$work/ns" << EOF
set -e
ro()
{
    mountpoint -q "\$1" || mount --bind "\$1" "\$1"
    mount -o remount,bind,ro "\$1"
}
ro '$real'
ro /home
ro /data
if runuser -u '$account' -- touch '$real/.rach2-desk' 2> /dev/null; then
    rm -f '$real/.rach2-desk'
    echo 'desk: the home is writable in the namespace' >&2
    exit 1
fi
[ ! -d /dev/snd ] || mount -t tmpfs -o mode=0755,size=64k tmpfs /dev/snd
for v in /dev/video* /dev/dsp* /dev/audio* /dev/mixer*; do
    [ ! -c "\$v" ] || mount --bind /dev/null "\$v"
done
[ -z '$net' ] || ip link set lo up
echo "desk: namespace: \$(findmnt -no TARGET,OPTIONS '$real' | tr '\n' ' ')\$(ip -o link | awk '{ print \$2 }' | tr '\n' ' ')"
set +e
cd '$home'
exec runuser -u '$account' -- env -i HOME='$home' USER='$account' LOGNAME='$account' SHELL='$shell' \
    XDG_RUNTIME_DIR='$work/run' XDG_SESSION_TYPE=wayland \
    PATH=/run/wrappers/bin:/run/current-system/sw/bin:/usr/local/bin:/usr/bin:/bin $kept \
    timeout -k 10 $((seconds + 120)) '$launcher' > /dev/null 2> '$out/session.log'
EOF

echo "desk: starting $launcher as $account for at most $seconds s"
cd "$work" || exit 1
unshare --mount $net --propagation private sh "$work/ns" &
desktop=$!
echo "$desktop" > "$out/ns"

# The session's environment, the panel's, whose menu starts the programs,
# once the panel runs. Its program is a wrapper's, named by its first word.
i=0
panel=''
while [ $i -lt 120 ] && kill -0 "$desktop" 2> /dev/null; do
    for p in $(cat "/sys/fs/cgroup$group/cgroup.procs"); do
        a0=$(tr '\0' '\n' 2> /dev/null < "/proc/$p/cmdline" | head -n 1)
        case ${a0##*/} in
            xfce4-panel | .xfce4-panel-wrapped) panel=$p ;;
        esac
    done
    [ -z "$panel" ] || break
    i=$((i + 1))
    sleep 1
done
[ -n "$panel" ] || fail "no panel ran in $i s: $(tail -n 3 "$out/session.log")"
{
    tr '\0' '\n' < "/proc/$panel/environ" | grep -v -e '^LIBX11=' -e '^LIBXTST='
    echo "LIBX11=$x11"
    echo "LIBXTST=$xtst"
} > "$out/env.new"
chown "$account:" "$out/env.new"
mv "$out/env.new" "$out/env"
echo "desk: the panel runs as $panel after $i s; XDG_CONFIG_HOME: $(sed -n 's/^XDG_CONFIG_HOME=//p' "$out/env")"
if [ $# -gt 0 ]; then
    sleep 5
    sh "$self" -b "$out" "$@" > /dev/null
    mv "$out/bg-1.out" "$out/program.out" 2> /dev/null
fi

# The run ends with SECONDS, OUT/stop or the session, or as soon as a session
# of the account's appears.
connected=''
begin=$(date +%s)
status=0
while kill -0 "$desktop" 2> /dev/null && [ $(($(date +%s) - begin)) -lt "$seconds" ] && [ ! -e "$out/stop" ]; do
    sleep 2
    for s in $(sessions); do
        case " $(echo "$before" | tr '\n' ' ') " in *" $s "*) continue ;; esac
        connected=$s
    done
    [ -z "$connected" ] || break
done
if [ -n "$connected" ]; then
    echo "desk: $account has a new session, $connected; the run stops and leaves the machine to them" >&2
    status=3
fi
kill "$desktop" 2> /dev/null
sweep
wait "$desktop"
desktop=''
rm -f "$out/env" "$out/ns" "$out/group"

dmesg | tail -n +$((kernel_lines + 1)) > "$out/kernel.log"
find "$real" -newer "$work/stamp" -printf '%TY-%Tm-%Td %TH:%TM %p\n' 2> /dev/null | sort > "$out/written"
echo "$status" > "$out/status"
chown -R "$account:" "$out"
echo "desk: $(wc -l < "$out/written") files of $account's home are newer than the run's start"
echo "desk: result: status $status, output in $out"
exit "$status"
