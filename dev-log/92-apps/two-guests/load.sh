#!/bin/sh
#
# load.sh STATE OUT DEADLINE: m1's rounds of Firefox (#6410, #6411), first
# starts with new profiles, each quit after the plugin's download while a
# bridge comes and goes, on the machine whose state is STATE, until the epoch
# second DEADLINE. A stalled round keeps its log and the rounds go on. The
# guest needs churn.sh and user.js in /root.
#
export RACH2_DESKTOP="$1"
out=$2
deadline=$3
cd "$(dirname "$0")/../../.." || exit 1
r="sh tests/system/installed-desktop/run.sh"
mkdir -p "$out"
n=0
while [ "$(date +%s)" -lt "$deadline" ]; do
    n=$((n + 1))
    t0=$(date +%s.%N)
    $r ssh "P=/home/test/p; pkill -x crashreporter; pkill -KILL -f 'lib/firefox/firefo[x]'; sleep 1; rm -rf \$P; mkdir -m 700 \$P; cp /root/user.js \$P; chown -R test \$P; date +%s > /root/since" || { echo "round $n: no ssh"; break; }
    $r app firefox --new-instance --profile /home/test/p about:blank
    $r ssh 'cat > /root/wait.sh; bash /root/wait.sh' <<'W' > "$out/$n.a"
[ -e /root/nochurn ] || (sleep 7; bash /root/churn.sh 10) > /tmp/churn.out 2>&1 &
got=no; for i in $(seq 120); do [ -n "$(ls -d /home/test/p/gmp-gmpopenh264/*/libgmpopenh264.so 2>/dev/null)" ] && { got=$i; break; }; [ $i = 34 ] && { date +%T.%N; cat /proc/net/snmp /proc/net/tcp; ss -tnie; sleep 2; date +%T.%N; cat /proc/net/snmp /proc/net/tcp; ss -tnie; } > /root/stall.txt 2>&1; sleep 0.5; done
echo "plugin after $got half seconds"
W
    $r ssh 'date +%s.%N > /root/quit'; $r keys ctrl+q
    $r ssh 'cat > /root/quit.sh; bash /root/quit.sh' <<'W' > "$out/$n.b"
t0=$(cat /root/quit); for i in $(seq 100); do pgrep -f "bin/firefox --new-instanc[e]" > /dev/null || { echo "gone $i"; break; }; sleep 0.2; done
m=$(pgrep -f "bin/firefox --new-instanc[e]" | head -1)
if [ -n "$m" ]; then echo HANG $m; cat /proc/net/tcp /proc/net/tcp6; ls -l /proc/$m/fd | grep socket; for t in /proc/$m/task/*; do echo "$(cat $t/comm) $(cat $t/wchan 2>/dev/null) $(cat $t/syscall 2>/dev/null)"; done; fi
cat /tmp/churn.out; sort /tmp/churn.err | uniq -c | head -5
journalctl -b --no-pager -o short-precise _UID=1000 --since "@$(cat /root/since)" | grep "bash\[" | cut -c1-400
W
    echo "round $n: $t0 $(date +%s.%N) $(cat "$out/$n.a") $(grep -a '^gone\|^HANG\|^churned' "$out/$n.b" | tr '\n' ' ') $(grep -ac 'updateTask succeeded' "$out/$n.b") $(grep -a 'threw\|Failed to switch\|Falling back\|Failed down' "$out/$n.b" | cut -c60-200 | head -3)"
    h=$(sed -n 's/plugin after \([0-9]*\) .*/\1/p' "$out/$n.a")
    if grep -q ^HANG "$out/$n.b" || [ "${h:-99}" -gt 35 ]; then
        $r ssh 'cat /root/stall.txt' > "$out/$n.stall"
        echo "round $n: stalled, log kept"
    fi
done
