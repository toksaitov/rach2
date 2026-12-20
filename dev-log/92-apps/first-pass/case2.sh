#!/bin/sh
# case2.sh NAME: task 6674's run of memaccept's case 2 alone in the guest of
# ../stall-runaway/ahci.sh, its disk's writes held to 60 MB/s, with
# lruread.py reading reclaim's state beside it, then down. From a worktree
# on the testing host after `ahci.sh disk`, with `ahci.sh hold` up, whose
# booking down ends. The records go in OUT, build/tmp/first-pass/NAME unless
# given: lru.log, the run's own files and the guest's serial.log.
#
#   KDIR     a directory with another kernel and its kernel.debug to boot
#   GDBPORT  start QEMU's gdb stub on that port, take a snapshot with snap.py
#            before the case, snap-0.txt, and run stopwatch.py beside it
#   FORCE    "US SECONDS PIN": run force.sh in the guest, on a kernel built
#            with ../stall-runaway/tickdelay.patch
#
# The exit status is trial.sh's.
set -u
name=$1
here=$(cd "$(dirname "$0")" && pwd)
out=${OUT:-build/tmp/first-pass/$name}
A=dev-log/92-apps/stall-runaway/ahci.sh
Q=build/tmp/6634/guest/qmp
K=${KDIR:-build/x86_64/rach2}
SSH="ssh -i krffs/rach2_demo_ed25519 -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no root@10.77.0.2"
[ -z "${KDIR:-}" ] || export RACH2_DESKTOP_KERNEL=$KDIR/kernel
mkdir -p "$out"
cp "$K/kernel.debug" "$out/kernel.debug"
echo "case2: $(date +%H:%M:%S): up"
WRITE_BPS=60000000 sh $A up > "$out/up.log" 2>&1 || {
    echo "case2: up failed" >&2
    exit 1
}
sh $A in sh dev-log/92-apps/memaccept-trial/trial.sh settings > "$out/settings.log" 2>&1
if [ -n "${GDBPORT:-}" ]; then
    sh $A in python3 -I -c 'import json, socket, sys
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
f = s.makefile("rw")
f.readline()
for c in ({"execute": "qmp_capabilities"}, {"execute": "human-monitor-command",
          "arguments": {"command-line": "gdbserver tcp:127.0.0.1:" + sys.argv[2]}}):
    f.write(json.dumps(c) + "\n")
    f.flush()
    while True:
        r = json.loads(f.readline())
        if "return" in r or "error" in r:
            print(r)
            break' $Q "$GDBPORT" > "$out/gdbserver.log" 2>&1
    sh $A in gdb -batch -nx -ex "target remote 127.0.0.1:$GDBPORT" -x "$here/snap.py" \
        "$out/kernel.debug" > "$out/snap-0.txt" 2>&1
fi
sh $A in python3 -I "$here/lruread.py" $Q 1500 "$out/kernel.debug" > "$out/lru.log" 2> "$out/lru.err" &
rpid=$!
wpid=
if [ -n "${GDBPORT:-}" ]; then
    sleep 2
    python3 -I "$here/stopwatch.py" "$out/lru.log" "$out" "$GDBPORT" "$out/kernel.debug" > "$out/stopwatch.log" 2>&1 &
    wpid=$!
fi
if [ -n "${FORCE:-}" ]; then
    sh $A in $SSH "cat > /tmp/force.sh; setsid sh /tmp/force.sh $FORCE > /tmp/force.log 2>&1 < /dev/null &" \
        < "$here/force.sh" > "$out/force-start.log" 2>&1
fi
echo "case2: $(date +%H:%M:%S): run"
sh $A in sh dev-log/92-apps/memaccept-trial/trial.sh run -x rdp -c 2 -s 6 > "$out/run.log" 2>&1
rc=$?
echo "case2: $(date +%H:%M:%S): run ended with $rc"
[ -z "${FORCE:-}" ] || sh $A in $SSH "cat /tmp/force.log" > "$out/force.log" 2>&1
kill "$rpid" 2> /dev/null
[ -z "$wpid" ] || kill "$wpid" 2> /dev/null
cp build/tmp/6634/guest/serial.log "$out/" 2> /dev/null
dir=$(sed -n 's/^accept: run of .* into \([^,]*\),.*/\1/p' "$out/run.log" | head -n 1)
[ -z "$dir" ] || [ ! -d "$dir" ] || { cp -r "$dir"/. "$out/" && rm -rf "$dir"; }
sh $A down > "$out/down.log" 2>&1
echo "case2: $(date +%H:%M:%S): down; records in $out"
exit $rc
