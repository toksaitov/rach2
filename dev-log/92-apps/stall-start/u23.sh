#!/bin/sh
# u23.sh OUT [ROUNDS]: U23's runaway on the user test's QEMU machine that
# RACH2_DESKTOP names, logged in with U23's load open and, in front, a
# terminal that runs keylog.py into /dev/shm/keys.log. Beside it run SSH
# probes every 2 s (qemu.sh probe) and the keys a to z every 0.25 s
# (keysend.py); ROUNDS runaways, 2 unless given, each started as the
# desktop's account and waited for until the console logs a kill, 30 s
# apart. OUT gets probe.txt, keysend.txt, runaway.txt with each start and
# kill's host time, keys.log, the console's lines of memory's kills and
# refusals in kernel.txt, and the guest's clock against the host's with free
# and swapon in after.txt. From the top of a worktree.
set -u
out=$1
rounds=${2:-2}
here=$(dirname "$0")
R=tests/system/installed-desktop/run.sh
Q=tests/fixtures/user-test/qemu.sh
con=$RACH2_DESKTOP/serial.log
mkdir -p "$out"
host() { date +%s.%N | cut -c1-14; }
sh $Q probe 900 > "$out/probe.txt" 2>&1 &
probe=$!
python3 -I "$here/keysend.py" "$RACH2_DESKTOP/qmp" 900 > "$out/keysend.txt" 2>&1 &
keys=$!
trap 'kill $probe $keys 2> /dev/null' EXIT INT TERM
echo 'import os; a = [os.urandom(1 << 20) for _ in iter(int, 1)]' |
    sh $R ssh 'cat > /tmp/runaway.py; chmod 644 /tmp/runaway.py'
sleep 20
r=1
while [ $r -le "$rounds" ]; do
    n0=$(grep -a -c 'oom: killed' "$con")
    echo "runaway $r: started $(host)" >> "$out/runaway.txt"
    sh $R app python3 /tmp/runaway.py
    until [ "$(grep -a -c 'oom: killed' "$con")" -gt "$n0" ]; do sleep 1; done
    echo "runaway $r: kill seen $(host)" >> "$out/runaway.txt"
    sleep 30
    r=$((r + 1))
done
kill $keys $probe 2> /dev/null
wait $keys
sh $R ssh 'cat /dev/shm/keys.log' > "$out/keys.log" 2>&1
grep -a -E 'oom|refused' "$con" > "$out/kernel.txt"
{
    echo "host $(host) guest $(sh $R ssh 'date +%s.%N' | cut -c1-14) host $(host)"
    sh $R ssh 'free -m; swapon --show'
} > "$out/after.txt" 2>&1
