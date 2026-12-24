#!/bin/sh
# stoprace.sh TAG OFF FAMILY [KIND...]: stoprace.c on TAG's kernels of
# stopoff.py, a guest for each KIND, and for each the lines the shutdown printed
# for the volume, what went wrong, and the state e2fsck finds it in.
S=$(cd "$(dirname "$0")" && pwd)
W=${W:-/tmp/last-places}; export W
export PROGS="$S" KEEP=1 QUIET=1 LIMIT="${LIMIT:-30}" CPUS=4 WORDS="off=$2 only=$3"
tag=$1 off=$2 family=$3
shift 3
[ $# -gt 0 ] || set -- 64 32 mix dep
c=stoprace-$off-$family
cp "$S/stoprace.c" "$S/$c.c"
sh "$S/../last-reads/guest.sh" "$c" "$tag" "$@" > "$W/r/$c.out" 2>&1
rm -f "$S/$c.c"
for k in "$@"; do
    o=$W/r/$c-$tag-$k
    echo "off=$off $family on $k: $(grep -ac 'shutdown: /dev/disk0: unmounted' "$o.log") written," \
        "$(grep -ac '_PTS(5) run' "$o.log") by the firmware, $(grep -ac 'the unmount returned' "$o.log") unmount; $(e2fsck -fn "$o.disk" 2>&1 | grep -aE 'not cleanly|WARNING|error' | head -2 | tr '\n' ' ')" \
        "$(dumpe2fs -h "$o.disk" 2> /dev/null | grep -a 'state')" \
        "$(tr -d '\r' < "$o.log" | grep -aE 'wrong|panic: |CPU exception|lockdep: |lockup|page fault' | head -3 | cut -c1-150 | tr '\n' ';')" \
        "$(grep -a "$k: qemu ended" "$W/r/$c.out")"
    rm -f "$o.disk"
done
