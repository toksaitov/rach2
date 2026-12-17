#!/bin/sh
#
# drive.sh MINUTES: start two desktop guests of build/nix/desktop.disk on
# fresh overlays, g1 as tests/system/installed-desktop/run.sh starts it and g2
# with io_uring refused to its QEMU, capture both cards through FIFOs into
# memory, run hostprobe.py, threads.py and each guest's guestgap.sh, run
# load.sh on both for the same MINUTES with the counters read before and
# after, and switch them off. Everything is in build/tmp/two-guests, or the
# directory RACH2_TWO_GUESTS names; analyze.py reads it.
#
set -u
here=$(cd "$(dirname "$0")" && pwd)
R=$(cd "$here/../../.." && pwd)
T=${RACH2_TWO_GUESTS:-$R/build/tmp/two-guests}
desk=$R/tests/system/installed-desktop/run.sh
cd "$R" || exit 1
mkdir -p "$T/g1" "$T/g2" "$T/host"
cc -O2 -o "$T/nouring" "$here/nouring.c" || exit 1
python3 -I -c 'import socket
s = [socket.socket() for _ in range(2)]
for x in s:
    x.bind(("127.0.0.1", 0))
print(*[x.getsockname()[1] for x in s])' > "$T/markports"
read -r M1 M2 < "$T/markports"
for g in g1 g2; do
    RACH2_DESKTOP=$T/$g sh "$desk" reset > /dev/null
done
# Each guest forwards a closed port, whose SYNs mark when QEMU's loop took the
# host's connect.
(RACH2_DESKTOP=$T/g1 RACH2_DESKTOP_NET=hostfwd=tcp:127.0.0.1:$M1-:9 sh "$desk" start) &
s1=$!
(RACH2_DESKTOP=$T/g2 RACH2_DESKTOP_NET=hostfwd=tcp:127.0.0.1:$M2-:9 "$T/nouring" sh "$desk" start) &
s2=$!
wait $s1 || exit 1
wait $s2 || exit 1
for g in g1 g2; do
    p=$(cat "$T/$g/pid")
    echo "== $g pid $p"
    grep -E 'Seccomp:' "/proc/$p/status"
    for fd in "/proc/$p/fd"/*; do readlink "$fd"; done | grep -E 'anon_inode:\[(io_uring|eventpoll)' | sort | uniq -c
done > "$T/fds.txt"
cat "$T/fds.txt"
for g in g1 g2; do
    RACH2_DESKTOP=$T/$g sh "$desk" login || exit 1
    for f in user.js churn.sh guestgap.sh; do
        RACH2_DESKTOP=$T/$g sh "$desk" ssh "cat > /root/$f" < "$here/$f"
    done
done
sinks=
for g in g1 g2; do
    rm -f "$T/$g.fifo"
    mkfifo "$T/$g.fifo"
    python3 -I "$here/pcapsink.py" "$T/$g.fifo" "$T/$g.pcap" &
    sinks="$sinks $!"
    python3 -I "$here/capture.py" "$T/$g/qmp" "$T/$g.fifo" || exit 1
    RACH2_DESKTOP=$T/$g sh "$desk" ssh 'rm -f /root/gaps; systemd-run -q --unit=t6414gap bash /root/guestgap.sh'
done
python3 -I "$here/hostprobe.py" "$T/host" "$M1" "$M2" &
probe=$!
python3 -I "$here/threads.py" "$T/host/threads" "$(cat "$T/g1/pid")" "$(cat "$T/g2/pid")" &
sampler=$!
# clock G: the guest's wall clock less the host's, by the quickest of five
# questions, and the question's length.
clock()
{
    for _ in 1 2 3 4 5; do
        a=$(date +%s.%N)
        g=$(RACH2_DESKTOP=$T/$1 sh "$desk" ssh 'date +%s.%N')
        b=$(date +%s.%N)
        echo "$a $g $b"
    done | awk '{ d = $3 - $1; if (!n++ || d < best) { best = d; off = $2 - ($1 + $3) / 2 } }
        END { printf "%.6f %.6f\n", off, best }'
}
counters='date +%s.%N; cat /proc/net/snmp /proc/net/netstat /proc/net/snmp6 2> /dev/null'
for g in g1 g2; do
    clock $g > "$T/$g.clock0"
    RACH2_DESKTOP=$T/$g sh "$desk" ssh "$counters" > "$T/$g.before"
done
deadline=$(($(date +%s) + $1 * 60))
echo "load from $(date +%s) until $deadline"
loads=
for g in g1 g2; do
    sh "$here/load.sh" "$T/$g" "$T/$g.load" "$deadline" > "$T/$g.rounds" 2>&1 &
    loads="$loads $!"
done
# shellcheck disable=SC2086 # one PID a word
wait $loads
for g in g1 g2; do
    RACH2_DESKTOP=$T/$g sh "$desk" ssh "$counters" > "$T/$g.after"
    clock $g > "$T/$g.clock1"
    RACH2_DESKTOP=$T/$g sh "$desk" ssh 'systemctl stop t6414gap; cat /root/gaps' > "$T/$g.gaps"
done
kill "$probe" "$sampler"
wait "$probe" "$sampler"
for g in g1 g2; do
    RACH2_DESKTOP=$T/$g sh "$desk" stop
done
# shellcheck disable=SC2086 # one PID a word
wait $sinks
echo "done $(date +%s)"
