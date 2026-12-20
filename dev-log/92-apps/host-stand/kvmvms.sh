#!/bin/sh
# kvmvms.sh: as root in WSL, print one line for each KVM VM: its debugfs
# name, PID-FD with the QEMU's pid in WSL's first pid namespace, vCPU 0's
# TSC offset, whose negative over the TSC's rate (4192 MHz on the testing
# host) is the host's uptime in seconds when the VM started, and each vCPU's
# thread id as kvmhist.sh's lines name it.
for d in /sys/kernel/debug/kvm/*-*/; do
	[ -d "$d" ] || continue
	printf '%s %s' "$(basename "$d")" "$(cat "$d/vcpu0/tsc-offset" 2>/dev/null)"
	for v in "$d"vcpu*; do
		printf ' %s=%s' "$(basename "$v")" "$(cat "$v/pid" 2>/dev/null)"
	done
	echo
done
