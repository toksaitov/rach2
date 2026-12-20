#!/bin/sh
# standins.sh [WORD...]: task 6628's acceptance in the dry-run guest with
# stand-ins for case 1's programs (case5-qemu.md): appload's four programs as
# the owner, uid 1000, for case 1's time, and mem_lock read every 5 s into
# /data/trial/6655/memlock.log; then `trial.sh run` with the WORDs, all five
# cases unless they say otherwise. Run from the worktree's root as
# `dryrun.sh in sh dev-log/92-apps/case5-qemu/standins.sh -s 6`, which names
# the guest in RACH2_MACHINE_ADDRESS and RACH2_MACHINE_KEY. APPLOAD names the
# static appload (../ssh-holds/ssh-holds.md's Building). The exit status is
# trial.sh's.
#
# Case 1 refuses to start while a program of the owner's whose command line
# holds rider, clion, Unity or steam runs, so the programs are named unity,
# ide1, ide2 and games. Each maps a 1 GiB file read-only and 256 MiB written,
# fills 768 MiB of heap and runs 16 threads, which with case 1's loads from
# its half leaves the guest of 16 GiB short of memory as the Lenovo was.

set -u
dir=/data/trial/6655
seconds=1860
g()
{
    ssh -i "$RACH2_MACHINE_KEY" -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=5 \
        -o ServerAliveCountMax=12 -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
        -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" "$@"
}

[ -f "${APPLOAD:-}" ] || {
    echo "standins: APPLOAD names no appload" >&2
    exit 1
}
g "mkdir -p /data/trial/6628 $dir && chmod a+x /data/trial /data/trial/6628 &&
   cat > $dir/appload && chmod 755 $dir/appload && chown owner $dir" < "$APPLOAD" || exit 1
# A first run of one second makes each program's files, so that case 1's
# programs begin at once.
g "cd $dir && for a in unity ide1 ide2 games; do
       setpriv --reuid=1000 --regid=100 --clear-groups ./appload app \$a $dir 1024 256 768 1 1 > /dev/null || exit 1
   done; sync" || exit 1
# Only the sampler is put in the background: a list such as `cd D && cmd &`
# leaves a subshell that holds the SSH session open.
g "cd $dir || exit 1
   [ ! -s memlock.pid ] || kill \$(cat memlock.pid) 2> /dev/null
   setsid nohup sh -c 'echo \$\$ > memlock.pid; while :; do
       echo U \$(cut -d\" \" -f1 /proc/uptime) \$(date +%s); cat /sys/kernel/debug/mem_lock; sleep 5; done' \
       > memlock.log 2>&1 < /dev/null &
   sleep 1; kill -0 \$(cat memlock.pid)" || exit 1
g "cd $dir || exit 1
   for a in unity ide1 ide2 games; do
       segv=; [ \$a = unity ] && segv=segv
       setsid nohup sh -c \"echo 0 > /proc/self/oom_score_adj; exec setpriv --reuid=1000 --regid=100 \
           --clear-groups ./appload app \$a $dir 1024 256 768 16 $seconds \$segv\" > \$a.out 2>&1 < /dev/null &
   done
   sleep 2; ps -o pid,user,args -C appload" || exit 1
echo "standins: the programs run; the acceptance begins at $(TZ=UTC-6 date +%T) UTC+6"
sh dev-log/92-apps/memaccept-trial/trial.sh run "$@"
rc=$?
out=$(cat build/tmp/6628/out)
g "cd $dir && kill \$(cat memlock.pid); cat memlock.log" > "$out/memlock.log"
g "cd $dir && cat *.out" > "$out/standins.out"
g "rm -rf $dir"
exit $rc
