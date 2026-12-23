#!/bin/sh
# view.sh: a throwaway view of an account's home, in which memaccept's case 1
# runs the owner's programs and nothing of the owner's is written.
#
#   sh view.sh start [-e] VIEW OWNER RUN [UNITY]
#   sh view.sh in [-s] VIEW COMMAND [ARG...]
#   sh view.sh stop VIEW
#   sh view.sh written OWNER STAMP LIST
#
# Run as root. `start` makes VIEW, a scratch directory of mode 0700 that must
# not exist and whose name ends in `.view`, on ext2 or tmpfs, and a mount and
# a network namespace that a process of its own holds. In them OWNER's home is
# an overlay: its lower layer is the real home, bound read only, and its upper
# layer is in VIEW, so that a program finds every file at its own path and
# what it writes goes to VIEW. /home, /data/home and /data are read only
# beside it, but for RUN, the directory where the programs' runners write. The
# network is the loopback interface alone. /tmp, /var/tmp and /dev/shm are the
# view's own, and OWNER's /run/user directory, the system's bus and the name
# service's socket are empty directories, so that no program reaches a
# session, a keyring or a service outside the view, or has a name looked up
# for it. A Steam in the home is put in offline mode there. `start` fails
# unless OWNER can write the home in the view and nobody the real one there.
#
# With -e the home is an empty directory in place of the overlay, and the
# network and the name service are the machine's: a program's first start on
# an empty profile.
#
# `in` runs COMMAND as root in the view and keeps its process number, so that
# `stop` finds the control group of a desktop.sh it ran; loginctl still
# reaches the system's bus there, by a name only root can follow. With -s,
# /data shows the view of the home, since Steam's launcher wants Steam's
# directory on the file system mounted at /data.
#
# `stop` ends the runners that `in` started, which end their desktops, and
# then every process left of the view, by TERM and after 15 s by KILL, and
# with the last of them the namespaces and their mounts go; then it removes
# VIEW, whose files may hold sign-ins and are never listed. It may be run
# again, and after a `start` that failed.
#
# `written` writes to LIST the time and name of each file under OWNER's real
# home that was written, made or changed since STAMP was, and prints how many
# there are of how many. A name removed or renamed counts by its directory.
# STAMP must be on the home's file system, so that both have times of one
# grain.
#
# The exit status is 0 when the command did its work, 1 when it did not, and
# 2 for a wrong usage; `in` gives COMMAND's, and `written` 1 when LIST is not
# empty.

PATH=/run/wrappers/bin:/run/current-system/sw/bin:/bin:/sbin:/usr/bin:/usr/sbin:$PATH
export PATH
CG=/sys/fs/cgroup
S=/run/memaccept-view # in the view, a tmpfs that only root enters
TRY=.memaccept-view-try

fail()
{
    echo "view: $*" >&2
    exit 1
}
usage()
{
    sed -n '/^#   sh view.sh/s/^#  *//p' "$0" >&2
    exit 2
}

# home_of ACCOUNT: ACCOUNT's home.
home_of() { getent passwd "$1" | cut -d: -f6; }

# ro DIR: bind DIR onto itself, read only.
ro() { { mount --bind "$1" "$1" && mount -o remount,bind,ro "$1"; } || fail "$1 could not be bound read only"; }

# hide DIR MODE UID: an empty directory over DIR, when there is one.
hide()
{
    [ -d "$1" ] || return 0
    mount -t tmpfs -o "mode=$2,uid=$3,size=16m" tmpfs "$1" || fail "$1 could not be hidden"
}

# clear_locks HOME UNITY: remove stale single-instance files in the overlay.
# Resolve each directory first, since a profile may contain symbolic links.
clear_locks()
{
    lock_home=$1 project=$2
    for profile in "$lock_home"/.config/JetBrains/* "$lock_home"/.cache/JetBrains/* \
        "$lock_home"/.local/share/JetBrains/* "$lock_home"/.config/unity3d \
        "$lock_home"/.config/unityhub "$project/Temp"; do
        case ${profile##*/} in Rider* | CLion* | IntelliJIdea* | IdeaIC* | unity3d | unityhub | Temp) ;; *) continue ;; esac
        [ -d "$profile" ] || continue
        resolved=$(realpath -e "$profile") || return 1
        case $resolved in "$lock_home"/*) ;; *) continue ;; esac
        rm -f -- "$resolved/.lock" "$resolved/.port" "$resolved/.pid" || return 1
        [ "$profile" != "$project/Temp" ] || rm -f -- "$resolved/UnityLockfile" || return 1
    done
}

# hold VIEW OWNER RUN EMPTY UNITY: make the mounts in the new namespaces, say
# so in VIEW/ready, and sleep until `stop`. S keeps the mounts a read-only bind
# of /data would cover.
hold()
{
    v=$1 owner=$2 run=$3 empty=$4
    home=$(home_of "$owner") uid=$(id -u "$owner")
    { mkdir -p "$S" && mount -t tmpfs -o mode=0700,size=1m tmpfs "$S"; } || fail "no tmpfs at $S"
    mkdir "$S/lower" "$S/v" "$S/home" "$S/run" "$S/dbus" || exit 1
    { mount --bind "$v" "$S/v" && mount --bind "$run" "$S/run"; } || fail "$v and $run could not be bound"
    { mount --bind "$home" "$S/lower" && mount -o remount,bind,ro "$S/lower"; } ||
        fail "the home could not be bound read only"
    if [ -n "$empty" ]; then
        mount --bind "$S/v/upper" "$S/home" || fail "the empty home could not be bound"
    else
        ip link set lo up || fail "no loopback interface"
        mount -t overlay overlay -o "lowerdir=$S/lower,upperdir=$S/v/upper,workdir=$S/v/work" "$S/home" ||
            fail "no overlay over the home"
        hide /run/nscd 0755 0
    fi
    for d in /home /data/home /data; do
        [ ! -d "$d" ] || ro "$d"
    done
    { mount --bind "$S/home" "$home" && mount --bind "$S/run" "$run"; } || fail "the view could not be bound at $home"
    { mount --bind "$S/v/tmp" /tmp && mount --bind "$S/v/vartmp" /var/tmp; } || fail "no /tmp of the view's own"
    mount -t tmpfs -o mode=1777,nosuid,nodev tmpfs /dev/shm || fail "no /dev/shm of the view's own"
    [ ! -d /run/dbus ] || mount --bind /run/dbus "$S/dbus" || fail "the system's bus could not be kept for root"
    hide /run/dbus 0755 0
    hide "/run/user/$uid" 0700 "$uid"

    # The proof of the mounts: the view's home takes a file of OWNER's that
    # the real one does not get, and no other path to the real one takes any.
    runuser -u "$owner" -- touch "$home/$TRY" || fail "$owner cannot write the view of the home"
    for d in "/data/home/${home##*/}" "$S/lower"; do
        [ ! -e "$d/$TRY" ] || fail "a file made in the view is in the real home, at $d"
    done
    (cd "$home" && rm -f "$TRY")
    for d in "/data/home/${home##*/}" "$S/lower" /data/home /data; do
        [ -d "$d" ] || continue
        ! touch "$d/$TRY" 2> /dev/null || {
            (cd "$d" && rm -f "$TRY")
            fail "$d is writable in the view"
        }
    done

    if [ -z "$empty" ]; then
        clear_locks "$home" "${5:-$home/Ball}" || fail "the view's stale program locks could not be removed"
        vdf=$home/.local/share/Steam/config/loginusers.vdf
        if [ -f "$vdf" ]; then
            runuser -u "$owner" -- sed -i \
                -e 's/^\([[:space:]]*"WantsOfflineMode"[[:space:]]*\)"0"/\1"1"/' \
                -e 's/^\([[:space:]]*"SkipOfflineModeWarning"[[:space:]]*\)"0"/\1"1"/' "$vdf"
            grep -q '"WantsOfflineMode"[[:space:]]*"1"' "$vdf" || fail "Steam's copy does not ask for offline mode"
        fi
        # RUN's place in the /data that Steam sees, which is the home's view.
        case $run in
            /data/*)
                runuser -u "$owner" -- mkdir -p "$home/${run#/data/}" || fail "no place for $run in Steam's /data"
                ;;
        esac
        unshare -m --propagation private sh "$0" steam "$run" &
        i=0
        until [ -s "$S/v/steam.pid" ]; do
            i=$((i + 1))
            { [ $i -lt 100 ] && kill -0 $! 2> /dev/null; } || fail "no namespace for Steam"
            sleep 0.1
        done
    fi
    echo $$ > "$S/v/ready"
    exec sleep 2147483647
}

# steam RUN: in a mount namespace inside the view's, show the home at /data,
# with RUN at its own path.
steam()
{
    if [ -d /data ]; then
        mount --bind "$S/home" /data || fail "the view could not be bound at /data"
        case $1 in /data/*) mount --bind "$S/run" "$1" || fail "$1 could not be bound in Steam's /data" ;; esac
    fi
    echo $$ > "$S/v/steam.pid"
    exec sleep 2147483647
}

# processes VIEW: the view's processes: the members of its control group and
# of the groups of the desktops it ran, and every process in one of its
# namespaces, by which one that left its group is found.
processes()
{
    {
        cat "$CG/$(cat "$1/group")/cgroup.procs" 2> /dev/null
        while read -r _d; do
            [ ! -d "$CG/rach2-desktop-$_d" ] || cat "$CG/rach2-desktop-$_d/cgroup.procs"
        done < "$1/pids" 2> /dev/null
        [ ! -s "$1/spaces" ] || find /proc/[0-9]*/ns -maxdepth 1 \( -name mnt -o -name net \) \
            -printf '%l %p\n' 2> /dev/null | awk -v f="$1/spaces" '
                BEGIN { while ((getline s < f) > 0) own[s] = 1 }
                $1 in own { split($2, w, "/"); print w[3] }'
    } | sort -un | grep -vx $$
}

do_start()
{
    empty=''
    [ "${1-}" != -e ] || {
        empty=1
        shift
    }
    { [ $# -eq 3 ] || [ $# -eq 4 ]; } || usage
    v=$1 owner=$2 run=$3 unity=${4:-}
    home=$(home_of "$owner")
    [ -n "$home" ] && [ -d "$home" ] || fail "$owner has no home"
    [ "$(id -u "$owner")" -ge 1000 ] || fail "$owner is a system account"
    [ -d "$run" ] || fail "no directory $run"
    case $v$run in *[!A-Za-z0-9/._-]*) fail "a plain path, please: $v $run" ;; esac
    case $v in /?*/?*.view) ;; *) fail "the scratch must be named NAME.view: $v" ;; esac
    mkdir -m 0700 "$v" || exit 1
    : > "$v/pids"
    echo "${v##*/}" > "$v/group"
    mkdir -m 0700 "$v/upper" "$v/work"
    mkdir "$v/tmp" "$v/vartmp" "$v/tmp/.X11-unix" "$v/tmp/.ICE-unix"
    chmod 1777 "$v/tmp" "$v/vartmp" "$v/tmp/.X11-unix" "$v/tmp/.ICE-unix"
    # The overlay's root has the upper directory's owner and mode.
    chown --reference="$home" "$v/upper" && chmod --reference="$home" "$v/upper" || exit 1
    # The holder joins the group before anything it starts, and this shell not.
    mkdir "$CG/${v##*/}" || fail "no control group of the view's own"
    net=-n
    [ -z "$empty" ] || net=''
    # The inner shell expands its words, and net is an option or none.
    # shellcheck disable=SC2016,SC2086
    sh -c 'echo $$ > "$1" && shift && exec "$@"' sh "$CG/${v##*/}/cgroup.procs" \
        unshare -m $net --propagation private sh "$0" hold "$v" "$owner" "$run" "$empty" "$unity" \
        > "$v/log" 2>&1 < /dev/null &
    p=$!
    i=0
    until [ -s "$v/ready" ]; do
        i=$((i + 1))
        { [ $i -lt 600 ] && kill -0 "$p" 2> /dev/null; } || fail "the view was not made: $(tail -n 1 "$v/log")"
        sleep 0.1
    done
    {
        readlink "/proc/$p/ns/mnt"
        [ -n "$empty" ] || readlink "/proc/$p/ns/net" "/proc/$(cat "$v/steam.pid")/ns/mnt"
    } > "$v/spaces.new"
    # A name of the machine's own here would have `stop` end every process.
    for k in mnt net; do
        ! grep -qxF "$(readlink "/proc/$$/ns/$k")" "$v/spaces.new" || fail "the view has no $k namespace of its own"
    done
    mv "$v/spaces.new" "$v/spaces"
    if [ -n "$empty" ]; then
        echo "view: an empty home for $owner, with the machine's network"
    else
        echo "view: $owner's home is an overlay on the real one, which is read only; the network is the loopback alone"
    fi
}

do_in()
{
    name=ready
    [ "${1-}" != -s ] || {
        name=steam.pid
        shift
    }
    [ $# -ge 2 ] || usage
    v=$1
    shift
    [ -s "$v/$name" ] || fail "no view at $v"
    echo $$ >> "$v/pids"
    echo $$ > "$CG/$(cat "$v/group")/cgroup.procs" || fail "the view's control group is gone"
    exec nsenter -t "$(cat "$v/$name")" -m -n -- env \
        DBUS_SYSTEM_BUS_ADDRESS=unix:path=$S/dbus/system_bus_socket "$@"
}

do_stop()
{
    [ $# -eq 1 ] || usage
    v=$1
    case $v in /?*/?*.view) ;; *) usage ;; esac
    [ -d "$v" ] || return 0
    if [ -s "$v/group" ]; then
        # The runners first, which stop their desktops and remove their own
        # scratch in /run.
        n=0
        while [ $n -lt 60 ] && p=$(processes "$v" | grep -xF -f "$v/pids"); do
            # shellcheck disable=SC2086 # p is a list of pids
            [ $n -ne 0 ] || kill -s TERM $p 2> /dev/null
            n=$((n + 1))
            sleep 1
        done
        n=0
        while p=$(processes "$v") && [ -n "$p" ]; do
            [ $n -lt 45 ] || fail "processes of the view do not end: $(echo "$p" | tr '\n' ' ')"
            sig=TERM
            [ $n -lt 15 ] || sig=KILL
            # shellcheck disable=SC2086 # p is a list of pids
            [ $((n % 15)) -ne 0 ] || kill -s $sig $p 2> /dev/null
            n=$((n + 1))
            sleep 1
        done
        while read -r d; do
            [ ! -d "$CG/rach2-desktop-$d" ] || rmdir "$CG/rach2-desktop-$d"
        done < "$v/pids"
        rmdir "$CG/$(cat "$v/group")" "$S" 2> /dev/null
    fi
    size=$(du -sm "$v/upper" 2> /dev/null | cut -f1)
    rm -rf --one-file-system "$v"
    [ ! -e "$v" ] || fail "$v could not be removed; remove it by hand"
    echo "view: ended; the programs' writes took ${size:-0} MiB, and the scratch is removed"
}

do_written()
{
    [ $# -eq 3 ] || usage
    home=$(home_of "$1") stamp=$2 list=$3
    [ -n "$home" ] && [ -d "$home" ] && [ -f "$stamp" ] || fail "no home or no $stamp"
    (umask 077 && : > "$list") || exit 1
    all=$(find "$home/" -xdev \( \( -newer "$stamp" -o -cnewer "$stamp" \) \
        -printf 'W %TY-%Tm-%Td %TH:%TM %p\n' -o -printf '.\n' \) |
        awk -v list="$list" '/^W / { print substr($0, 3) >> list } { n++ } END { print n + 0 }')
    n=$(wc -l < "$list")
    echo "view: written: $n of the real home's $all files are newer than the start"
    [ "$all" -gt 0 ] && [ "$n" -eq 0 ]
}

[ $# -ge 1 ] || usage
cmd=$1
shift
[ "$(id -u)" -eq 0 ] || fail "run as root"
case $cmd in
    start) do_start "$@" ;;
    in) do_in "$@" ;;
    stop) do_stop "$@" ;;
    written) do_written "$@" ;;
    hold) hold "$@" ;;
    steam) steam "$@" ;;
    *) usage ;;
esac
