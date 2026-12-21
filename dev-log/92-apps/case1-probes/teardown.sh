#!/bin/sh
# teardown.sh OUT ROUNDS: task 6770's load on the guest of guest.sh, which must
# be up with idxload and its tree in /data/t6762: ROUNDS times, run.sh's four
# programs run for LIFE seconds, 35 unless given, and end together, with
# heaps of HEAP MiB, 2600 unless given, that are full when they end, beside
# SSH probes every half second with thread snapshots of the late ones
# (steps.py: OUT/steps.log, OUT/snap-*). The guest records the rounds' ends
# (OUT/rounds.log), statw's stats, watch's starts, bkl/long, and each second
# its processors' time with the host's steal and the count of runnable
# threads (OUT/cpu.log).
#
# bkl/trace records the scheduler and the big lock from a second before each
# round's end to 2 s after the last program is gone, or until its buffer is
# full (OUT/trace.N, which waits.py reads, with the threads' names in OUT/ps.N).
#
# STARTERS, when given, has that many loops on the guest start true one after
# another, so that many programs fault on libc's pages at once.
# IOPS, when given, holds the guest's disk to that many requests a second by
# QEMU's throttling, as a busy host's disk would.
# HOGS, when given, puts that many busy loops on the host's processors CPUS,
# such as 28-31, and QEMU's threads on the same ones, so that the host takes
# the guest's processors from it and from nobody else.

set -u
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
main=$(cd "$(git -C "$tree" rev-parse --git-common-dir)/.." && pwd)
[ $# -eq 2 ] || { echo 'usage: teardown.sh OUT ROUNDS' >&2; exit 2; }
mkdir "$1" || exit 1
out=$(cd "$1" && pwd) rounds=$2 life=${LIFE:-35} heap=${HEAP:-2600}
total=$((rounds * (life + 10)))
hogs='' q=$(cat "$tree/build/tmp/6762/guest/qemu.pid")
G() { sh "$here/guest.sh" g "$@"; }
finish()
{
    for h in $hogs; do kill "$h" 2> /dev/null; done
    [ -z "${IOPS:-}" ] || iops 0
    taskset -a -p -c "0-$(($(nproc --all) - 1))" "$q" > /dev/null 2>&1
}
# iops N: hold the guest's disk to N requests a second, 0 for no limit.
iops()
{
    python3 -I "$here/iops.py" "$tree/build/tmp/6762/guest/qmp" "$1"
}
trap finish EXIT
trap 'exit 1' INT TERM
if [ -n "${HOGS:-}" ]; then
    taskset -a -p -c "$CPUS" "$q" > /dev/null || exit 1
    i=0
    while [ $i -lt "$HOGS" ]; do
        taskset -c "$CPUS" timeout $((total + 60)) sh -c 'while :; do :; done' &
        hogs="$hogs $!"
        i=$((i + 1))
    done
fi
[ -z "${IOPS:-}" ] || iops "$IOPS" || exit 1
G "rm -rf /data/t6762/run; mkdir -p /data/t6762/run; chown owner /data/t6762/run; cd /data/t6762/run
   echo 1 > /proc/sys/kernel/sched_schedstats
   grep -q ' /sys/kernel/debug ' /proc/mounts || mount -t debugfs debugfs /sys/kernel/debug
   echo 0 > /sys/kernel/debug/bkl/long
   setsid nohup timeout $((total + 5)) sh -c 'while :; do echo \$(cut -d\" \" -f1 /proc/uptime) \$(head -1 /proc/stat) \$(grep procs_r /proc/stat) \$(grep MemAvail /proc/meminfo) \$(grep pgmajfault /proc/vmstat) disk \$(grep -w disk0 /proc/diskstats | cut -d\" \" -f1-); sleep 1; done' > cpu.log 2>&1 < /dev/null &
   setsid nohup ../idxload watch 250 $total > watch.log 2>&1 < /dev/null &
   setsid nohup ../idxload statw /run/current-system/sw/bin/true 20 $total > statw.log 2>&1 < /dev/null &
   i=0; while [ \$i -lt ${STARTERS:-0} ]; do
       i=\$((i + 1))
       setsid nohup timeout $((total + 5)) sh -c 'while :; do /run/current-system/sw/bin/true; done' > /dev/null 2>&1 < /dev/null &
   done
   cat > rounds.sh <<'R'
r=0
while [ \$r -lt $rounds ]; do
    r=\$((r + 1)) i=0 p=''
    echo \"round \$r start \$(date +%s.%N | cut -c1-14) up \$(cut -d' ' -f1 /proc/uptime)\"
    for n in ${THREADS:-12 16 12 6}; do
        i=\$((i + 1))
        (cd /data/t6762 && exec setsid setpriv --reuid=owner --regid=users --init-groups ./idxload app p\$i tree \$n $heap $((heap / (life - 8) + 1)) $life) &
    done
    sleep $((life - 1))
    echo start > /sys/kernel/debug/bkl/trace
    sleep 1
    echo \"round \$r end \$(date +%s.%N | cut -c1-14) up \$(cut -d' ' -f1 /proc/uptime)\"
    wait
    echo \"round \$r gone \$(date +%s.%N | cut -c1-14) up \$(cut -d' ' -f1 /proc/uptime)\"
    sleep 2
    echo stop > /sys/kernel/debug/bkl/trace
    cat /sys/kernel/debug/bkl/trace > trace.\$r
    ps -eLo tid,pid,comm > ps.\$r
    echo clear > /sys/kernel/debug/bkl/trace
    sleep 2
done
R
   setsid nohup bash rounds.sh > rounds.log 2>&1 < /dev/null &" || exit 1
sh "$here/guest.sh" in python3 -I "$here/steps.py" "$out" "$((total - 5))" "$tree/build/x86_64/rach2/kernel.debug" \
    "$main/krffs/rach2_demo_ed25519"
finish
hogs=''
G 'i=0; while pgrep -f "bash [r]ounds.sh" > /dev/null && [ $i -lt 60 ]; do sleep 1; i=$((i + 1)); done'
G 'cat /sys/kernel/debug/bkl/long' > "$out/long.log"
for f in cpu watch statw rounds; do G "cat /data/t6762/run/$f.log" > "$out/$f.log"; done
G 'cd /data/t6762/run && tar cf - trace.* ps.*' | tar xf - -C "$out"
G 'journalctl -b -o short-precise --no-pager | tail -n 4000' > "$out/journal.log"
grep -v bkl "$out/rounds.log"
awk '{ n++; if ($2 > m) m = $2; if ($2 > 3) l++ } END { printf "probes %d, over 3 s %d, longest %.2f s\n", n, l, m }' "$out/steps.log"
