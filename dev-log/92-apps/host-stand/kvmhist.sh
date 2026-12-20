#!/bin/bash
# kvmhist.sh OUT STOP: as root in WSL, every second append to OUT each
# thread's KVM exits by reason, as "TIME x TID REASON COUNT", and its eight
# most frequent guest RIPs, as "TIME r TID RIP COUNT", then clear the counts;
# end when the file STOP exists, removing the triggers and the instance.
# On the testing host's AMD processor reason 120 is HLT and 96 an interrupt.
# TID is the vCPU thread's id in WSL's first pid namespace, not the one an
# account sees: kvmvms.sh maps each VM's vCPUs to it.
out=$1
stop=$2
I=/sys/kernel/tracing/instances/rach2_kvmhist
T=$I/events/kvm/kvm_exit/trigger
A='hist:keys=common_pid,exit_reason:vals=hitcount:sort=common_pid:size=4096'
B='hist:keys=common_pid,guest_rip.hex:vals=hitcount:sort=hitcount.descending:size=16384'
mkdir "$I" || exit 1
cleanup()
{
    echo "!$A" >> "$T"
    echo "!$B" >> "$T"
    rmdir "$I"
    rm -f "$out.cur"
}
trap cleanup EXIT
echo "$A" >> "$T" || exit 1
echo "$B" >> "$T" || exit 1
: > "$out"
chmod 644 "$out"
while [ ! -e "$stop" ]; do
    sleep 1
    t=$(date +%s.%N)
    cat "$I/events/kvm/kvm_exit/hist" > "$out.cur"
    echo "$A:clear" >> "$T"
    echo "$B:clear" >> "$T"
    awk -v t="$t" '
        /^\{ common_pid:/ {
            line = $0
            gsub(/[{},:]/, " ", line)
            n = split(line, w, " ")
            if (w[3] == "exit_reason") print t, "x", w[2], w[4], w[6]
            else if (seen[w[2]]++ < 8) print t, "r", w[2], w[4], w[6]
        }' "$out.cur" >> "$out"
done
