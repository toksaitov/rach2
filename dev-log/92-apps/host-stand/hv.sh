#!/bin/sh
# hv.sh OUT [SECONDS]: from WSL, once a second for SECONDS (1500 by default)
# write to OUT, as typeperf's CSV, the share of the PC's logical processors
# that Hyper-V itself ran, that it ran with its guests, and Windows' own
# load. A shell of a team account has no WSL_INTEROP, without which a
# Windows program fails with "Invalid argument"; this takes the first socket
# of /run/WSL that starts one.
out=$(realpath "$1") || exit 1
cd /tmp || exit 1
win=/mnt/c/Windows/System32
if [ -z "${WSL_INTEROP:-}" ]; then
	for s in /run/WSL/*_interop; do
		if WSL_INTEROP=$s timeout 20 $win/cmd.exe /c ver > /dev/null 2>&1; then
			export WSL_INTEROP="$s"
			break
		fi
	done
fi
exec $win/typeperf.exe -si 1 -sc "${2:-1500}" \
	'\Hyper-V Hypervisor Logical Processor(_Total)\% Hypervisor Run Time' \
	'\Hyper-V Hypervisor Logical Processor(_Total)\% Total Run Time' \
	'\Processor(_Total)\% Processor Time' > "$out" < /dev/null
