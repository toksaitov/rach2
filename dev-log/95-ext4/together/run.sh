#!/bin/sh
# run.sh OUT TAG [GUEST...]: the programs of call-refused and ring-refused
# together, after build.sh, on the kernels OUT/k/TAG.64 and OUT/k/TAG.32. A
# GUEST is BITS-LOAD, all of these unless named:
#
#   BITS  64, 32, or mixed for i386 programs on the x86-64 kernel
#   LOAD  cache  every program at once beside a full file cache
#         none-PROG  one program, call, net, mem, other or ring, with no memory
#                to be had
#         burst, heard, scan, heap  one program alone beside the cache, for
#                the loads that call.c, other.c and ring.c have beside those
#
# JOBS guests run at once, 3 unless set, and twice as many of those without
# memory, which wait most of their time. MEM is the memory of a guest in MiB,
# LIMIT the seconds it may take. Each leaves OUT/r/TAG-GUEST.log, its console,
# and a line here: what is wrong in it, or that nothing is. e2fsck reads both
# volumes that the writers of all.c wrote.
set -eu
S=$(cd "$(dirname "$0")" && pwd)

if [ "${1:-}" != -one ]; then
    out=$1 tag=$2
    shift 2
    if [ $# -eq 0 ]; then
        for load in cache burst heard scan heap none-call none-net none-mem none-other none-ring; do
            set -- "$@" "64-$load" "32-$load" "mixed-$load"
        done
    fi
    for waits in 0 1; do
        for guest; do
            case $guest in
            *-none-*) [ $waits -eq 1 ] && echo "$guest" ;;
            *) [ $waits -eq 0 ] && echo "$guest" ;;
            esac
        done | xargs -r -P $((${JOBS:-3} * (waits + 1))) -n 1 sh "$S/run.sh" -one "$out" "$tag"
    done
    exit
fi

out=$2 tag=$3 guest=$4
bits=${guest%%-*} load=${guest#*-}
o=$out/r/$tag-$guest
case $bits in
64) q=qemu-system-x86_64 kernel=64 root=64 ;;
mixed) q=qemu-system-x86_64 kernel=64 root=32 ;;
*) q=qemu-system-i386 kernel=32 root=32 ;;
esac
mem=${MEM:-128}
case $load in
cache) words="c.load=cache r.load=cache c.time=24 c.rounds=5 r.time=2" mem=${MEM:-256} ;;
none-*) words="a.progs=${load#none-} a.how=after a.gap=50000 c.load=none r.load=none" ;;
burst) words="a.progs=call c.load=burst c.time=20" ;;
heard | scan) words="a.progs=other c.load=$load c.time=20" ;;
heap) words="a.progs=ring r.load=heap" ;;
*) echo "run: no load $load" >&2 && exit 2 ;;
esac
for disk in big second written; do
    cp --sparse=always "$out/r/$disk.disk" "$o.$disk"
done
# The kernel's records of a refusal of memory, which is what the loads are for;
# without memory also that nobody may be ended for it.
refusals='no room or no frame|lines of refusals suppressed|user page: (refused: free|no free) frames|: no memory'
case $load in
none-*) refusals="$refusals|memory: oom: (refused|stall)|bcache: get: no free buffer" ;;
esac
began=$(date +%s)
ended=0
python3 "$S/../../../tests/system/guest_limit.py" "${LIMIT:-300}" "$o.stopped" "$q" -nodefaults \
    -accel kvm -cpu max -smp 4 -m "$mem" -kernel "$out/k/$tag.$kernel" \
    -append "rach2.loglevel=4 $words" -initrd "$out/r/all-$root.root" \
    -drive "file=$o.big,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$o.second,format=raw,if=virtio,cache=unsafe" \
    -drive "file=$o.written,format=raw,if=virtio,cache=unsafe" \
    -vga none -display none -serial "file:$o.log" -no-reboot < /dev/null > "$o.qemu" 2>&1 || ended=$?
tr -d '\r' < "$o.log" > "$o.text"
{
    [ $ended -eq 0 ] || echo "qemu ended with $ended"
    grep -aq '^ALL end, 0 faults' "$o.text" || echo "all.c did not end without a fault"
    # What no load may show. Of the other records left out three tell of the
    # guest's devices, one of the listener whose backlog net.c fills, and one of
    # lines that the serial port had no time for, which all.c has read from
    # /dev/kmsg. A bridge that is there already (17) is that of other.c's first
    # process.
    grep -aE '^ALL FAULT|^KERNEL|panic|BUG|lockdep:|NOT mounted|oom_kill [1-9]| was ended|^OTHER (no |process)|^(NET|MEM) process [0-9]' "$o.text" |
        grep -avE "$refusals" |
        grep -avE 'klog: dropped: |no MBR signature|no supported network card|tsc: behind|backlog of port|^OTHER no bridge: 17'
    if [ "${load#none}" = "$load" ]; then # every call has the memory that the cache can give
        grep -aE ' [1-9][0-9]* (failed|short)|ENOBUFS [1-9]| [1-9][0-9]* requests refused' "$o.text" |
            grep -avE '; 0 of [0-9]+ failed'
    else
        grep -aE 'frames back: ' "$o.text" | grep -avE 'back: ([0-9]+ )?made(, then no error.*)?$|timer_create.* 64 made'
    fi
    for v in written after; do
        [ $v = written ] || debugfs -R "dump /after.ext2 $o.after" "$o.written" 2> /dev/null
        e2fsck -fn "$o.$v" > "$o.$v.fsck" 2>&1 || echo "e2fsck of $v: $(tail -n 2 "$o.$v.fsck" | head -n 1)"
    done
} > "$o.wrong" 2>&1 || :
echo "== $tag $guest, $(($(date +%s) - began)) s: $(wc -l < "$o.wrong") wrong"
sed 's/^/   /' "$o.wrong" | head -n 40
rm -f "$o.big" "$o.second" "$o.written" "$o.after"
