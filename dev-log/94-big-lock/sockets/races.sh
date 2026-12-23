#!/bin/bash
# races.sh KERNEL LOAD [both]: force each race of ../sockets.md's packets beside
# each other once, in a guest of its own, on a kernel that apart.py's windows are
# in. Run it as root on the testing host, in a directory that holds the kernels
# as k/KERNEL, guest.py and the builds of socks.c as p/LOAD, and o/ and t/ for
# what it writes; KRFFS names the host's krffs. With `both` each race also runs
# without its protection. It prints for each the load's part, the words, how many
# windows opened and in how many what the packet used changed, and the first
# complaint of the kernel and of the load.
kernel=$1 load=$2 both=$3
export TMPDIR=$PWD/t LIMIT=${LIMIT:-15}

one() { # PART WORDS...
    part=$1
    shift
    out=o/race-$kernel-$(echo "$*" | tr ' ' '-').txt
    rm -f "$out" "$out.regs"
    python3 p/guest.py "k/$kernel" "p/$load" "$out" "so.cases=$part so.ms=700 $*" >/dev/null 2>&1
    rc=$?
    windows=$(grep -a "race: " "$out" | tail -1 | sed 's/.*race\.[a-z]*: //')
    end=$(grep -a "socks: done" "$out" | tail -1 | sed 's/socks: done, //')
    told=$(grep -a -v "timeout: 0" "$out" |
        grep -a "panic: \|exception: \|fault: in kernel\|kheap: \|net: net_lock" | head -1 | cut -c1-120)
    fault=$(grep -a "FAULT" "$out" | head -1 | cut -c1-90)
    printf '%-8s %s %-28s %s | %s%s %s\n' "$kernel" "$part" "$*" "${windows:-no window}" \
        "${end:-NOT ENDED ($rc)}" "${told:+ | $told}" "${fault:+| $fault}"
}

while read -r part window without; do
    [ "$both" = both ] && one "$part" "$window" "$without"
    one "$part" "$window"
done <<'END'
g race.route race.nowait
a race.addr race.nowait
k race.card race.nowait
h race.neigh race.nowait
u race.dgram race.nowait
o race.queue race.norx
c race.bucket race.nobucket
h race.frame race.nolink
c race.table race.noct
c race.flow race.noflow
c race.found race.norcu
z race.port race.first
z race.counter race.nocounter
y race.backlog race.noqueue
s race.segment race.nosock
x race.accept race.noend
END
