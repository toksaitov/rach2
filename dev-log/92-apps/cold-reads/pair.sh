#!/bin/bash
#
# pair.sh: one first start of each program on Rach2 and on Linux, a boot for
# each, the two kernels at the same time, and what the reads were.
#
# Usage: pair.sh OUT KERNEL PROGRAM...
#
# KERNEL is a Rach2 kernel, or - for Linux alone; LINUX= (empty) leaves Linux
# out. The records go to OUT/rach2 and OUT/linux.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
DISKS=${DISKS:-/home/testing/rach2/build/worktrees/m1/build/tmp.disk/6858}
LINUX=${LINUX-$DISKS/linux}
[ $# -ge 3 ] || { sed -n 's/^# Usage: /usage: /p' "$0" >&2; exit 2; }
out=$1 kernel=$2
shift 2
mkdir -p "$out"

# each KIND KERNEL PROGRAM...
each()
{
    kind=$1 k=$2
    shift 2
    for program in "$@"; do
        bash "$HERE/guest.sh" start "$out/$kind" "$kind" "$k" ${WORDS:-} && bash "$HERE/guest.sh" cold "$out/$kind" "$program"
        bash "$HERE/guest.sh" stop "$out/$kind"
    done < /dev/null 2>&1 | sed "s/^/$kind: /"
}

[ "$kernel" = - ] || each rach2 "$kernel" "$@" &
[ -z "$LINUX" ] || each linux "$LINUX" "$@" &
wait
for kind in rach2 linux; do
    [ -e "$out/$kind/$1.req" ] && echo "== $kind" && python3 -I "$HERE/reads.py" ${READS:-} "$DISKS" "$out/$kind" "$@"
done
