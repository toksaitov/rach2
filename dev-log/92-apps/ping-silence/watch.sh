#!/bin/sh
# watch.sh WGPING: while wg.sh's ping writes WGPING, start QEMU's gdb stub in
# the guest of ../stall-runaway/ahci.sh through QMP and, whenever the ping
# has had no reply for 6 s, print a snapshot of every thread with
# ../stall-runaway/threads.py, runnable ones and wireguard-go's, sshd's and
# memload's calls among them; at most one in 10 s and 12 in all. Each
# snapshot stops the guest while gdb reads it, about a second. From the
# worktree; the exit status is 0.

set -u
cd "$(dirname "$0")/../../.." || exit 1
log=$1
port=1234
python3 -I - build/tmp/6634/guest/qmp "$port" << 'EOF'
import json
import socket
import sys

s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
f = s.makefile('rw')
f.readline()
for cmd in ({'execute': 'qmp_capabilities'},
            {'execute': 'human-monitor-command',
             'arguments': {'command-line': 'gdbserver tcp:127.0.0.1:%s' % sys.argv[2]}}):
    f.write(json.dumps(cmd) + '\n')
    f.flush()
    print('watch: qmp:', f.readline().strip())
EOF
n=0 last=0
while [ $n -lt 12 ]; do
    sleep 1
    t=$(tail -n 1 "$log" | sed -n 's/^\[\([0-9]*\)\..*/\1/p')
    [ -n "$t" ] || continue
    now=$(date +%s)
    if [ $((now - t)) -ge 6 ] && [ $((now - last)) -ge 10 ]; then
        n=$((n + 1))
        last=$now
        echo "watch: snapshot $n at $now, no reply for $((now - t)) s"
        THREADS_RUNNABLE=1 THREADS_NAMES="wireguard-go memload" sh dev-log/92-apps/stall-runaway/ahci.sh in \
            gdb -batch -nx -ex "target remote 127.0.0.1:$port" -x dev-log/92-apps/stall-runaway/threads.py \
            build/x86_64/rach2/kernel.debug 2>&1
        echo "watch: snapshot $n done at $(date +%s.%N)"
    fi
done
exit 0
