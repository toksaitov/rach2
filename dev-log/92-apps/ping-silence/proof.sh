#!/bin/sh
# proof.sh TAG CASES [WORDS...]: one run of task 6676's proof in the guest of
# ../stall-runaway/ahci.sh, already up with trial.sh's settings and wg.sh's
# guest end: ping the guest through wireguard-go every 0.2 s (wg.sh ping)
# while `trial.sh run -x rdp -c CASES WORDS` runs, then copy the guest's
# console. With WATCH=1, watch.sh takes snapshots of the threads whenever
# that ping has had no reply for 6 s (TAG.watch). From the worktree; the
# records go to build/tmp/6676/TAG.*, and TAG.run's last line names the
# run's own directory under build/runs. The exit status is trial.sh's.

set -u
cd "$(dirname "$0")/../../.." || exit 1
here=dev-log/92-apps
L=build/tmp/6676/$1
cases=$2
shift 2
mkdir -p build/tmp/6676
w='' v=''
trap '[ -z "$w" ] || kill -- "-$w" 2> /dev/null; [ -z "$v" ] || kill -- "-$v" 2> /dev/null' EXIT
trap 'exit 1' INT TERM
setsid sh $here/ping-silence/wg.sh ping 14400 > "$L.wgping" 2>&1 &
w=$!
if [ "${WATCH:-0}" = 1 ]; then
    setsid sh $here/ping-silence/watch.sh "$L.wgping" > "$L.watch" 2>&1 &
    v=$!
fi
sh $here/stall-runaway/ahci.sh in sh $here/memaccept-trial/trial.sh run -x rdp -c "$cases" "$@" > "$L.run" 2>&1
rc=$?
kill -- "-$w" 2> /dev/null
[ -z "$v" ] || kill -- "-$v" 2> /dev/null
w='' v=''
cp build/tmp/6634/guest/serial.log "$L.serial"
echo "proof: status $rc, run $(cat build/tmp/6628/out 2> /dev/null)" >> "$L.run"
exit $rc
