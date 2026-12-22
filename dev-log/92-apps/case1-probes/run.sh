#!/bin/sh
# run.sh OUT SECONDS: one run of task 6762's stand-in for case 1 on the guest
# of guest.sh, which must be up with idxload and its tree in /data/t6762.
# Four programs of idxload (app) run as the owner, each in a session of its
# own but in none of logind's, which accept.sh would take for the owner's,
# beside memaccept's case 1 with no programs of its own (accept.sh -u owner
# -l 1,1, since the guest has none of them), whose probes run as on the
# Lenovo. Meanwhile it records Hyper-V's share of the testing host each
# second (OUT/hv.csv) and sshd's banner every second, with snapshots of the
# threads when it is late (catch.py: OUT/banner.log, OUT/snap-*), and on the
# guest times a start of true every 250 ms (OUT/watch.log) and a stat of
# true's path every 20 ms (OUT/statw.log), and drains bkl/long every second
# after a line `uptime U` (OUT/long.log). THREADS gives the programs'
# indexers, `12 16 12 6` unless given, HEAP and RATE each one's heap in MiB
# and its growth in MiB a second, 2600 and 8 unless given, and RECORDS=no
# has the indexers write no records, so that the programs change no names.

set -u
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
main=$(cd "$(git -C "$tree" rev-parse --git-common-dir)/.." && pwd)
[ $# -eq 2 ] || { echo 'usage: run.sh OUT SECONDS' >&2; exit 2; }
mkdir "$1" || exit 1
out=$(cd "$1" && pwd) seconds=$2
G() { sh "$here/guest.sh" g "$@"; }
set -- ${THREADS:-12 16 12 6}

sh "$tree/dev-log/92-apps/host-stand/hv.sh" "$out/hv.csv" $((seconds + 300)) > /dev/null 2>&1 &
hv=$!
G "cat /proc/version; echo 1 > /proc/sys/kernel/sched_schedstats
   rm -rf /data/t6762/run && mkdir -p /data/t6762/run && chown owner /data/t6762/run && cd /data/t6762/run &&
   grep -q ' /sys/kernel/debug ' /proc/mounts || mount -t debugfs debugfs /sys/kernel/debug
   echo 0 > /sys/kernel/debug/bkl/long
   setsid nohup sh -c 'while :; do echo uptime \$(cut -d\" \" -f1 /proc/uptime); cat /sys/kernel/debug/bkl/long; echo 0 > /sys/kernel/debug/bkl/long; sleep 1; done' > long.log 2>&1 < /dev/null & echo \$! > long.pid
   setsid nohup ../idxload watch 250 $((seconds + 60)) > watch.log 2>&1 < /dev/null &
   setsid nohup ../idxload statw /run/current-system/sw/bin/true 20 $((seconds + 60)) > statw.log 2>&1 < /dev/null &
   i=0; for a in p1 p2 p3 p4; do
       i=\$((i + 1)); n=\$(echo $* | cut -d' ' -f\$i)
       (cd /data/t6762 && exec setsid setpriv --reuid=owner --regid=users --init-groups ./idxload app \$a tree \$n ${HEAP:-2600} ${RATE:-8} $seconds $([ "${RECORDS:-}" = no ] && echo norecords)) > \$a.out 2>&1 < /dev/null &
   done; sleep 1; pgrep -c idxload" || exit 1
echo "run: load from $(date +%s.%N | cut -c1-14), guest uptime $(G 'cut -d" " -f1 /proc/uptime')" | tee "$out/times"
sh "$here/guest.sh" in python3 "$here/catch.py" "$out" "$seconds" "$tree/build/x86_64/rach2/kernel.debug" &
catch=$!
sh "$here/guest.sh" in sh "$tree/tools/lenovo/memaccept/accept.sh" run -c 1 -w "$seconds" -u owner -l 1,1 \
    -P "$main/build/memaccept-rdp/bin/rdp-probe" -k "$main/krffs/rach2_demo_ed25519" -o "$out/accept" 10.77.0.2 \
    > "$out/accept.out" 2>&1
echo "run: accept.sh ended with $? at $(date +%s.%N | cut -c1-14)" | tee -a "$out/times"
wait "$catch"
sleep 70
G 'cd /data/t6762/run && kill $(cat long.pid); cat *.out; cat /proc/vmstat | grep -E "^(pswp|zswp|pgscan|pgsteal|workingset_refault|allocstall)"; cat /proc/pressure/memory /proc/pressure/io /proc/pressure/cpu' > "$out/end.txt" 2>&1
G 'cat /data/t6762/run/long.log' > "$out/long.log"
G 'cat /data/t6762/run/watch.log' > "$out/watch.log"
G 'cat /data/t6762/run/statw.log' > "$out/statw.log"
G 'dmesg' > "$out/dmesg.txt"
kill "$hv" 2> /dev/null
echo "run: done"
