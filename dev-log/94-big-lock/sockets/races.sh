#!/bin/bash
# races.sh KERNEL LOAD [both]: force each race of ../sockets.md's packets beside
# each other once, in a guest of its own, on a kernel that apart.py's windows are
# in; with WINDOWS=closes or WINDOWS=netlinks those of closes.py or netlinks.py,
# on a kernel with theirs. Run it as root on the testing host, in a directory
# that holds the kernels as k/KERNEL, guest.py and the builds of socks.c as
# p/LOAD, and o/ and t/ for what it writes; KRFFS names the host's krffs. With
# `both` each race also runs without its protection. It prints for each the
# load's part, the words, how many windows opened and in how many what was used
# changed, and the first complaint of the kernel and of the load.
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

while read -r windows part window without; do
    [ "$windows" = "${WINDOWS:-apart}" ] || continue
    [ "$both" = both ] && one "$part" "$window" "$without"
    one "$part" "$window"
done <<'END'
apart g race.route race.nowait
apart a race.addr race.nowait
apart k race.card race.nowait
apart h race.neigh race.nowait
apart u race.dgram race.nowait
apart o race.queue race.norx
apart c race.bucket race.nobucket
apart h race.frame race.nolink
apart c race.table race.noct
apart c race.flow race.noflow
apart c race.found race.norcu
apart z race.port race.first
apart z race.counter race.nocounter
apart y race.backlog race.noqueue
apart s race.segment race.nosock
apart x race.accept race.noend
closes w race.share race.nolock
closes j race.owner race.nobracket
closes j race.name race.nocard
closes j race.group race.nocss
netlinks N race.groups race.noone
netlinks N race.sender race.nosock
netlinks N race.table race.nobig
netlinks N race.lend race.nobig
END
