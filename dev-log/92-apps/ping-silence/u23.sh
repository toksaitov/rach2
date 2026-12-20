#!/bin/sh
# u23.sh TAG: the user test's U23 in the guest of ../stall-runaway/ahci.sh,
# already up with trial.sh's settings and wg.sh's guest end. As the desktop's
# account, owner (uid 1000), it starts a heartbeat that runs true and
# writes the time twice a second (u23beat.py, in /dev/shm), as a program of
# the desktop needs frames for each fork, and then U23's runaway, python3
# keeping 1 MiB of os.urandom at a time; meanwhile it pings the guest
# through wireguard-go every 0.2 s and probes SSH every 2 s as accept.sh
# does, until 20 s after the kernel logs a kill. The records go to
# build/tmp/6676/TAG.*: the heartbeat's times (beat), the probes (ssh:
# start, end, status), the pings (wgping), the console from the runaway's
# start (serial) and a summary of each (sum). From the worktree; the exit
# status is 0 when the runaway alone died.

set -u
cd "$(dirname "$0")/../../.." || exit 1
here=dev-log/92-apps
L=build/tmp/6676/$1
AHCI="sh $here/stall-runaway/ahci.sh"
mkdir -p build/tmp/6676
w='' s=''
trap '[ -z "$w" ] || kill -- "-$w" 2> /dev/null; [ -z "$s" ] || kill -- "-$s" 2> /dev/null' EXIT
trap 'exit 1' INT TERM

# R CMD: CMD as root in the guest.
R()
{
    # shellcheck disable=SC2016 # the namespace's shell expands them
    $AHCI in sh -c 'ssh -i "$RACH2_MACHINE_KEY" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" "$1"' sh "$1"
}

R 'cat > /dev/shm/u23beat.py && chmod 644 /dev/shm/u23beat.py && rm -f /dev/shm/u23beat.log &&
    (setsid runuser -u owner -- python3 -I /dev/shm/u23beat.py /dev/shm/u23beat.log > /dev/null 2>&1 < /dev/null &)
    sleep 2; pgrep -u owner -f "[u]23beat" > /dev/shm/u23beat.pid && test -s /dev/shm/u23beat.log' < $here/ping-silence/u23beat.py || exit 1
setsid sh $here/ping-silence/wg.sh ping 3600 > "$L.wgping" 2>&1 &
w=$!
# shellcheck disable=SC2016 # the namespace's shell expands them
setsid $AHCI in sh -c 'while :; do
    s=$(date +%s.%N)
    ssh -i "$RACH2_MACHINE_KEY" -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=15 \
        -o ServerAliveCountMax=40 -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
        -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" true < /dev/null > /dev/null 2>&1
    rc=$?
    e=$(date +%s.%N)
    echo "$s $e $rc"
    d=$(awk -v s="$s" -v e="$e" "BEGIN { d = s + 2 - e; print (d > 0 ? d : 0) }")
    sleep "$d"
done' > "$L.ssh" 2>&1 &
s=$!
sleep 20
lines=$(wc -l < build/tmp/6634/guest/serial.log)
start=$(date +%s.%N)
R "setsid runuser -u owner -- python3 -I -c 'import os
l = []
while True:
    l.append(os.urandom(1 << 20))' > /dev/null 2>&1 < /dev/null & sleep 1
    echo runaway: \$(pgrep -u owner -f '[o]s.urandom')" || exit 1
i=0
until tail -n +"$lines" build/tmp/6634/guest/serial.log | grep -q 'oom: killed pid'; do
    i=$((i + 1))
    [ $i -lt 1800 ] || break
    sleep 1
done
killed=$(date +%s.%N)
sleep 20
kill -- "-$w" "-$s" 2> /dev/null
w='' s=''
tail -n +"$lines" build/tmp/6634/guest/serial.log > "$L.serial"
R 'kill $(cat /dev/shm/u23beat.pid); cat /dev/shm/u23beat.log; rm -f /dev/shm/u23beat.*' > "$L.beat"
{
    echo "u23: runaway started at $start, kill seen at $killed"
    grep 'oom: ' "$L.serial"
    awk -v a="$start" -v b="$killed" '$1 >= a && $1 <= b + 10 { n++; d = $2 - $1; if ($3 != 0) f++; if (d > 3) o++;
        if (d > m) m = d } END { printf "u23: ssh probes %d, failed %d, over 3 s %d, longest %.2f s\n", n, f, o, m }' "$L.ssh"
    grep -o '^\[[0-9.]*\]' "$L.wgping" | tr -d '[]' | awk -v a="$start" -v b="$killed" '$1 >= a && $1 <= b + 10 {
        if (p) { d = $1 - p; if (d > 1) g++; if (d > m) m = d } p = $1 }
        END { printf "u23: wireguard ping: gaps over 1 s %d, longest %.2f s\n", g, m }'
    # The beat's times are the guest's clock, so its gaps are read over the
    # whole log, which has 20 s of calm at each end.
    awk '{ if (p) { d = $1 - p; if (d > 1) g++; if (d > m) m = d } p = $1 }
        END { printf "u23: heartbeat: %d beats, gaps over 1 s %d, longest %.2f s\n", NR, g, m }' "$L.beat"
} > "$L.sum"
cat "$L.sum"
n=$(grep -c 'oom: killed pid' "$L.serial")
[ "$n" = 1 ] && grep 'oom: killed pid' "$L.serial" | grep -q '(python3'
