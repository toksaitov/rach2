#!/bin/sh
# keptcopy.sh: put back on the Lenovo's data partition the files that the
# native cases read there, which a clean install loses.
#
#   keptcopy.sh DIR ADDRESS KEY [PORT]
#
# Run on the computer that keeps the files in DIR, under the names they have
# on the partition, with KEY, root's key on the machine at ADDRESS, whose SSH
# server listens on PORT, 22 by default. The files and their digests are
# those of kept.sha256 and, in native/video/clips, of
# tests/graphics/ref/lenovo-video/data.sha256, or of KEPT_SUMS alone, a list
# like the first. They go to the partition /dev/disk0p6 where it is mounted
# whole, or, when it is not mounted, through a mount of this script's own on
# /run/rach2-kept, which ends with it.
#
# A file whose digest is right is left alone, so that a run before a root's
# update leaves display/kept its meaning: the case then reads what the update
# kept. The others must fit with RESERVE left free. Each is written under a
# name of its own, checked by its digest as the partition gives it back, and
# then renamed, so that a copy cut short leaves no file that a case would
# take. The partition's directory native, which is also the target of the
# native cases on the installed system, is made when it is absent, and gets
# the mode 0711 that native-deploy asks of a target, which refuses another
# only once that system runs. One that root does not own is refused. No other
# file of the partition is written.
#
# It prints `keptcopy: NAME: kept` or `keptcopy: NAME: copied` for each file,
# and `keptcopy: native: MODE, now 711` for a mode it changed, and ends 0 when
# every file is in place. A failure is named on stderr as
# `keptcopy: refused: WHY`, with exit status 1, or 2 for a usage error.
set -eu

[ $# -eq 3 ] || [ $# -eq 4 ] || { echo "usage: keptcopy.sh DIR ADDRESS KEY [PORT]" >&2; exit 2; }
dir=$1 address=$2 key=$3 port=${4:-22}
here=$(cd "$(dirname "$0")" && pwd)
data=/dev/disk0p6
own=/run/rach2-kept
mounted=0 partial=
# KiB the partition keeps free after the copies.
RESERVE=1048576

# machine COMMAND: run COMMAND on the machine as root.
machine()
{
    ssh -i "$key" -p "$port" -o BatchMode=yes -o IdentitiesOnly=yes -o ConnectTimeout=10 \
        -o ServerAliveInterval=15 -o ServerAliveCountMax=4 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no "root@$address" "$@"
}

refuse()
{
    echo "keptcopy: refused: $*" >&2
    exit 1
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    status=$?
    trap - EXIT
    [ -z "$partial" ] || machine "rm -f $partial" < /dev/null || status=1
    if [ "$mounted" = 1 ]; then
        machine "umount $own && rmdir $own" < /dev/null || {
            echo "keptcopy: $own is left mounted on the machine" >&2
            status=1
        }
    fi
    exit "$status"
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

# sums: the list, a line `DIGEST NAME` for each file, its name relative to
# the partition's root and of plain characters, which the commands below give
# the machine's shell unquoted.
sums()
{
    if [ -n "${KEPT_SUMS:-}" ]; then
        cat "$KEPT_SUMS"
    else
        cat "$here/kept.sha256"
        sed 's|^\([0-9a-f]\{64\}\)  |&native/video/clips/|' \
            "$here/../graphics/ref/lenovo-video/data.sha256"
    fi | sed -n 's|^\([0-9a-f]\{64\}\)  \([A-Za-z0-9_][A-Za-z0-9._/-]*\)$|\1 \2|p'
}

list=$(sums) || refuse "a list of digests could not be read"
[ -n "$list" ] || refuse "the lists name no file"
case $list in *..*) refuse "a list names a path with .." ;; esac
names=$(echo "$list" | cut -d ' ' -f 2 | tr '\n' ' ')

# The partition's own mount, by the device and the root of the mount within
# it: a bind of one of its directories names the same device.
at=$(machine "awk -v d=$data '{
        for (i = 7; i <= NF && \$i != \"-\"; i++) { }
        if (\$(i + 2) == d && \$4 == \"/\" && \$6 ~ /^rw/) { print \$5; exit }
    }' /proc/self/mountinfo" < /dev/null) || refuse "the machine does not answer"
if [ -z "$at" ]; then
    machine "mkdir -p $own && { mount -t ext4,ext3,ext2 $data $own || { rmdir $own; exit 1; }; }" < /dev/null ||
        refuse "$data is not mounted for writing on the machine and would not mount"
    mounted=1 at=$own
fi
case $at in *[!A-Za-z0-9._/-]*) refuse "$data is mounted on $at" ;; esac

machine "n=$at/native
    [ -e \$n ] || [ -L \$n ] || mkdir -m 0711 \$n || exit 1
    [ -d \$n ] && [ ! -L \$n ] && is=\$(stat -c %u:%a \$n) || exit 1
    [ \"\$is\" != 0:711 ] || exit 0
    [ \"\${is%:*}\" = 0 ] && chmod 0711 \$n && echo \"keptcopy: native: \${is#*:}, now 711\"" < /dev/null ||
    refuse "$at/native is not a directory of root's, or could not be given the mode 0711"

have=$(machine "cd $at && for n in $names; do [ ! -f \$n ] || sha256sum \$n; done" < /dev/null) ||
    refuse "the files on the machine could not be read"
missing='' need=0
for name in $names; do
    want=$(echo "$list" | sed -n "s|^\([0-9a-f]*\) $name\$|\1|p")
    if echo "$have" | grep -qxF "$want  $name"; then
        echo "keptcopy: $name: kept"
        continue
    fi
    [ -f "$dir/$name" ] || refuse "$dir has no $name"
    size=$(wc -c < "$dir/$name")
    missing="$missing $name"
    need=$((need + size / 1024 + 8))
done
[ -n "$missing" ] || exit 0

free=$(machine "df -Pk $at | awk 'NR == 2 { print \$4 }'" < /dev/null)
[ "${free:-0}" -gt "$((need + RESERVE))" ] ||
    refuse "the partition has ${free:-0} KiB free, and the files take $need with $RESERVE kept free"

for name in $missing; do
    want=$(echo "$list" | sed -n "s|^\([0-9a-f]*\) $name\$|\1|p")
    partial=$at/$name.new
    machine "umask 022 && mkdir -p $(dirname "$at/$name") && cat > $partial" < "$dir/$name" ||
        refuse "the copy of $name did not finish"
    got=$(machine "sync && sha256sum $partial" < /dev/null) || refuse "$name could not be read back"
    [ "${got%% *}" = "$want" ] || refuse "$name has SHA-256 ${got%% *} on the machine, not $want"
    machine "mv $partial $at/$name && sync" < /dev/null || refuse "$name could not be renamed"
    partial=
    echo "keptcopy: $name: copied"
done
