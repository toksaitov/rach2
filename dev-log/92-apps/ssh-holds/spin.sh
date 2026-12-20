#!/bin/sh
# spin.sh: SSH logins timed from the host while N shells spin in a guest
# that run.sh started (ssh-holds.md), five before the load and one every 2 s
# for half of SECONDS under it.
#
# Usage: spin.sh DIR N SECONDS
set -u
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../../.." && pwd)
KEY=$T/krffs/rach2_demo_ed25519
[ $# -eq 3 ] || { echo 'usage: spin.sh DIR N SECONDS' >&2; exit 2; }
dir=$1 n=$2 secs=$3
port=$(cat "$dir/port")
g() { ssh -i "$KEY" -p "$port" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"; }
now() { perl -MTime::HiRes=time -e 'printf "%.3f\n", time'; }

# probe K: K logins, each line its start, end and status.
probe()
{
    k=$1
    while [ "$k" -gt 0 ]; do
        s=$(now)
        g true < /dev/null > /dev/null
        rc=$?
        e=$(now)
        echo "$s $e $rc"
        perl -MTime::HiRes=sleep -e 'sleep shift if $ARGV[0] > 0' -- \
            "$(awk -v s="$s" -v e="$e" 'BEGIN { print s + 2 - e }')"
        k=$((k - 1))
    done
}

echo "spin: before the load"
probe 5
g "cd /data && rm -f spin.pids && i=0
   while [ \$i -lt $n ]; do
       setsid nohup sh -c 'while :; do :; done' > /dev/null 2>&1 < /dev/null &
       echo \$! >> spin.pids; i=\$((i + 1))
   done; echo spin: \$(wc -l < spin.pids) shells"
sleep 3
echo "spin: under the load: $(g 'cat /proc/loadavg')"
probe $((secs / 2))
echo "spin: at the end: $(g 'cat /proc/loadavg')"
g 'cd /data && kill $(cat spin.pids) && rm -f spin.pids && echo spin: stopped'
