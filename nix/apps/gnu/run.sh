#!/usr/bin/env bash
#
# run.sh: run a program of the GNU root in the installed system's session,
# in a bubblewrap file system of the root's own programs, libraries and
# configuration around the session's devices, sockets and homes.
#
# Usage: run.sh PROGRAM [ARGUMENT...]
#
# PROGRAM is a path in the GNU root, such as /usr/bin/obs. The root is the
# directory RACH2_GNU_ROOT names, /run/rach2-gnu by default, where the module
# beside this file mounts the GNU root's partition read only. The file system
# has the root's /bin, /lib, /lib64, /sbin, /usr, /opt and /var, read only,
# and an /etc of the root's files but for those that name this machine and its
# accounts, which are the system's: passwd, group, hosts, hostname,
# resolv.conf, machine-id and the time zone. Every other directory at the top
# is the system's, /dev, /proc, /sys, /run, /tmp, /home and /data among them,
# so the program reaches the session's Wayland and X11 sockets, PipeWire,
# PulseAudio, the session's bus with its portals, the camera and the user's
# files as a program of the system does. A variable whose value names the Nix
# store or a profile is dropped, since a library of the GNU root would load
# what it names, and PATH, XDG_DATA_DIRS and XDG_CONFIG_DIRS are the root's.
# A program of the root that the root lacks, or a root that is not there, is
# said on stderr and in a notice of the desktop.
#
# The exit status is the program's, 1 when the root or the program is
# missing and 2 for a wrong usage.

bwrap=@bwrap@
coreutils=@coreutils@
notify=@notify@
root=${RACH2_GNU_ROOT:-/run/rach2-gnu}

# fail TEXT: say TEXT on stderr and in a notice, and exit 1.
fail()
{
    echo "rach2-gnu: $1" >&2
    "$notify" -a "$program" "The program cannot start" "$1" 2> /dev/null
    exit 1
}

if [ $# -lt 1 ] || [ "${1#/}" = "$1" ]; then
    echo "usage: run.sh PROGRAM [ARGUMENT...]" >&2
    exit 2
fi
program=$1
shift

[ -d "$root/usr/bin" ] && [ -d "$root/etc" ] ||
    fail "$root: the GNU root is not mounted"
[ -e "$root$program" ] || [ -L "$root$program" ] ||
    fail "$program: not in the GNU root at $root"

args=(--die-with-parent --dev-bind /dev /dev --proc /proc --ro-bind /sys /sys)

# The root's own directories, read only, and its links as they are.
own=" "
for name in bin lib lib32 lib64 libx32 sbin usr opt var; do
    path=$root/$name
    if [ -L "$path" ]; then
        args+=(--symlink "$("$coreutils/readlink" "$path")" "/$name")
    elif [ -d "$path" ]; then
        args+=(--ro-bind "$path" "/$name")
    else
        continue
    fi
    own="$own$name "
done
# The root's /var/run is the directory its /run links to.
[ ! -d "$root/var/run" ] || [ -L "$root/var/run" ] || args+=(--bind /run /var/run)
vartmp=
[ ! -d "$root/var/tmp" ] || [ ! -d /var/tmp ] || {
    args+=(--bind /var/tmp /var/tmp)
    vartmp=1
}

# Every other directory at the top is the system's.
for path in /*; do
    name=${path#/}
    case " dev proc sys etc $own" in
        *" $name "*) continue ;;
    esac
    [ ! -d "$path" ] || [ -L "$path" ] || args+=(--bind "$path" "$path")
done

# The time zone: the system's, by its name in the root's own zoneinfo, as
# programs read the name from the link.
zone=$("$coreutils/readlink" /etc/localtime)
zone=${zone##*/zoneinfo/}
host=" passwd group hosts hostname resolv.conf machine-id localtime timezone "
args+=(--tmpfs /etc)
for path in "$root"/etc/* "$root"/etc/.[!.]*; do
    name=${path##*/}
    case $host in
        *" $name "*) continue ;;
    esac
    if [ -L "$path" ]; then
        args+=(--symlink "$("$coreutils/readlink" "$path")" "/etc/$name")
    elif [ -e "$path" ]; then
        args+=(--ro-bind "$path" "/etc/$name")
    fi
done
for name in passwd group hosts hostname resolv.conf machine-id; do
    path=$("$coreutils/readlink" -f "/etc/$name") && [ -f "$path" ] &&
        args+=(--ro-bind "$path" "/etc/$name")
done
if [ -n "$zone" ] && [ -f "$root/usr/share/zoneinfo/$zone" ]; then
    args+=(--symlink "/usr/share/zoneinfo/$zone" /etc/localtime)
    args+=(--ro-bind-data 3 /etc/timezone)
else
    path=$("$coreutils/readlink" -f /etc/localtime) && [ -f "$path" ] &&
        args+=(--ro-bind "$path" /etc/localtime)
    zone=
fi

# The directory the program starts in: the one it was started from, in which
# a terminal program's arguments name their files, wherever the file system
# has the system's directory, /var/tmp among them; the home at / and under the
# root's own directories and /etc, which hold other files than the system's.
top=${PWD#/}
top=${top%%/*}
start=${HOME:-/}
case "$vartmp $PWD/" in
    "1 /var/tmp/"*) top=var/tmp ;;
esac
case " etc$own" in
    *" $top "*)
        echo "rach2-gnu: $PWD: the GNU root's files in the program's file system; starting in $start" >&2
        ;;
    *)
        [ -z "$top" ] || [ ! -d "/$top" ] || [ -L "/$top" ] || start=$PWD
        ;;
esac
args+=(--chdir "$start")

names=()
while IFS= read -r -d '' entry; do
    names+=("${entry%%=*}")
done < <("$coreutils/env" -0)
for name in "${names[@]}"; do
    case $name in
        PATH | XDG_DATA_DIRS | XDG_CONFIG_DIRS | LD_* | LOCALE_ARCHIVE* | NIX_* | TZDIR)
            unset "$name"
            continue
            ;;
    esac
    case ${!name} in
        */nix/* | */run/current-system* | */etc/profiles/* | */.nix-profile* | */run/wrappers* | */run/opengl-driver*)
            unset "$name"
            ;;
    esac
done
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/local/sbin:/usr/sbin:/sbin
export XDG_DATA_DIRS=/usr/local/share:/usr/share
# The configuration that the GNU root's Xfce session gives its programs.
if [ -d "$root/etc/xdg/rach2-xfce" ]; then
    export XDG_CONFIG_DIRS=/etc/xdg/rach2-xfce:/etc/xdg
else
    export XDG_CONFIG_DIRS=/etc/xdg
fi

if [ -n "$zone" ]; then
    exec "$bwrap" "${args[@]}" "$program" "$@" 3<<< "$zone"
fi
exec "$bwrap" "${args[@]}" "$program" "$@"
