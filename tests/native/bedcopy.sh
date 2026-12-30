#!/bin/sh
# bedcopy.sh: copy the test bed's VM disks to the Lenovo's data partition,
# where the native cases bed/* read them.
#
#   bedcopy.sh DIR ADDRESS KEY [PORT]
#
# Run on the computer that keeps the disks in DIR, with KEY, root's key on the
# machine at ADDRESS, whose SSH server listens on PORT, 22 by default. The
# files and their digests are those of tests/kvm/ref/lenovo-bed.sha256, or of
# BED_SUMS, and go to /data/native/bed, which is removed by hand after the
# last case that reads them. A machine with nothing mounted on /data is
# refused, since the disks would fill its root, and so is one whose
# /data/native is not root's; an absent one is made with the mode 0711 that
# native-deploy asks of a target. A file there whose digest is right is kept.
# The others must fit, with RESERVE left free, in what the partition has free
# and the blocks of the wrong copies they replace that have no other name,
# before any file there is removed, and in what it has free once those are
# removed, before any is written. Each is written a MiB at a time under a name
# of its own, a MiB of zeros left as a hole, checked by its digest as the
# partition gives it back, and then renamed, so that a copy cut short leaves no
# file that a case would take. The machine has GNU dd, whose conv=sparse
# BusyBox's lacks; this computer has perl, which counts the MiB that dd will
# write.
#
# It prints `bedcopy: NAME: kept` or `bedcopy: NAME: copied` for each file and
# ends 0 when every file is in place. A failure is named on stderr as
# `bedcopy: refused: WHY`, with exit status 1, or 2 for a usage error.
set -eu

[ $# -eq 3 ] || [ $# -eq 4 ] || { echo "usage: bedcopy.sh DIR ADDRESS KEY [PORT]" >&2; exit 2; }
dir=$1 address=$2 key=$3 port=${4:-22}
sums=${BED_SUMS:-$(dirname "$0")/../kvm/ref/lenovo-bed.sha256}
to=/data/native/bed
partial=
# KiB the partition keeps free after the copies, for the system and the cases.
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
    echo "bedcopy: refused: $*" >&2
    exit 1
}

# written FILE: the number of FILE's MiB that hold a byte other than zero,
# which dd bs=1M conv=sparse writes and leaves the others as holes, however
# little of each the source has allocated.
written()
{
    perl -e '
        open(my $f, "<:raw", $ARGV[0]) or die "$ARGV[0]: $!\n";
        my ($n, $got, $buf) = (0);
        while ($got = read($f, $buf, 1048576)) {
            $n++ if $buf =~ tr/\0//c;
        }
        defined($got) or die "$ARGV[0]: $!\n";
        print "$n\n";' "$1"
}

# shellcheck disable=SC2329 # the exit trap runs it
cleanup()
{
    [ -z "$partial" ] || machine "rm -f $partial" < /dev/null || :
}
trap cleanup EXIT
trap 'exit 129' HUP
trap 'exit 130' INT
trap 'exit 143' TERM

[ -f "$sums" ] || refuse "no $sums"
names=$(sed -n 's/^[0-9a-f]\{64\}  \([A-Za-z0-9._-]*\)$/\1/p' "$sums")
[ -n "$names" ] || refuse "$sums names no file"

machine "awk '\$2 == \"/data\" { m = 1 } END { exit !m }' /proc/mounts" < /dev/null ||
    refuse "the machine does not answer, or has no partition mounted on /data"

# The target keeps the mode native-deploy asks of it.
machine "n=/data/native
    [ -e \$n ] || [ -L \$n ] || mkdir -m 0711 \$n || exit 1
    [ -d \$n ] && [ ! -L \$n ] && [ \"\$(stat -c %u \$n)\" = 0 ] || exit 1
    mkdir -p -m 0755 $to && rm -f $to/*.new" < /dev/null ||
    refuse "$to could not be made on the machine, or /data/native is not a directory of root's"

# What is there already, by its digest, what the others need in KiB, and the
# KiB that removing the wrong copies they replace gives back: the blocks of
# each that has no other name, since a file with another gives back none. A
# written MiB takes 1024 KiB and at most 8 more of the file system's indirect
# blocks of every level, with blocks of 1 KiB or 4 KiB alike, and a file 1 MiB
# more for its own.
missing='' need=0 old=0
for name in $names; do
    want=$(sed -n "s/^\([0-9a-f]*\)  $name\$/\1/p" "$sums")
    have=$(machine "[ ! -f $to/$name ] || sha256sum $to/$name" < /dev/null) ||
        refuse "the machine does not answer"
    if [ "${have%% *}" = "$want" ]; then
        echo "bedcopy: $name: kept"
        continue
    fi
    [ -f "$dir/$name" ] || refuse "$dir has no $name"
    count=$(written "$dir/$name") || refuse "$dir/$name could not be read"
    room=$(machine "[ ! -f $to/$name ] || stat -c '%h %b %B' $to/$name |
        awk '\$1 == 1 { print int(\$2 * \$3 / 1024) }'" < /dev/null) ||
        refuse "the machine does not answer"
    missing="$missing $name"
    need=$((need + count * 1032 + 1024))
    old=$((old + ${room:-0}))
done
[ -n "$missing" ] || exit 0

free=$(machine "df -k $to | awk 'NR == 2 { print \$4 }'" < /dev/null)
[ "$((${free:-0} + old))" -gt "$((need + RESERVE))" ] ||
    refuse "the data partition has ${free:-0} KiB free and $old in wrong copies, and the files take up to $need with $RESERVE kept free"

# A file there with a wrong digest gives its room back first. A process that
# holds one open keeps its blocks, so the space is read again.
for name in $missing; do
    machine "rm -f $to/$name" < /dev/null || refuse "the old $name could not be removed"
done
free=$(machine "df -k $to | awk 'NR == 2 { print \$4 }'" < /dev/null)
[ "${free:-0}" -gt "$((need + RESERVE))" ] ||
    refuse "the data partition has ${free:-0} KiB free once the wrong copies are removed, and the files take up to $need with $RESERVE kept free"

for name in $missing; do
    want=$(sed -n "s/^\([0-9a-f]*\)  $name\$/\1/p" "$sums")
    partial=$to/$name.new
    machine "dd of=$partial bs=1M iflag=fullblock conv=sparse,fsync status=none" < "$dir/$name" ||
        refuse "the copy of $name did not finish"
    have=$(machine "sha256sum $partial" < /dev/null) || refuse "$name could not be read back"
    [ "${have%% *}" = "$want" ] || refuse "$name has SHA-256 ${have%% *} on the machine, not $want"
    machine "mv $partial $to/$name && sync" < /dev/null || refuse "$name could not be renamed"
    partial=
    echo "bedcopy: $name: copied"
done
