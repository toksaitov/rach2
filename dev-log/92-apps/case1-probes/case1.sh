#!/bin/sh
# case1.sh OUT KERNEL [RDP-PROBE]: memaccept's case 1 on the LENOVO as the
# trials of 22 December ran it, with 4 GiB in the tmpfs, from the testing host.
# KERNEL is the kernel that runs there, and RDP-PROBE the remote desktop's
# client, which nix-build tools/lenovo/memaccept makes when it is not given.
# Beside the case run cpu.py on the LENOVO, pictures.py about the client, and
# standstill.py here. Everything goes to OUT, a new directory that keeps the
# run's password too: OUT/log has the verdict, and OUT/summary the logins'
# times and the gaps between new pictures.
#
# The caller holds the LENOVO's lock, and the owner is not signed in. The
# LENOVO's address and key are those of ~/.config/rach2/machine, as for
# lenovo_lock.sh. cpu.py and its record are in a directory of this run's,
# which goes on every exit path.

set -u
umask 077
here=$(cd "$(dirname "$0")" && pwd)
tree=$(cd "$here/../../.." && pwd)
[ $# -ge 2 ] && [ -f "$2" ] || { echo "usage: case1.sh OUT KERNEL [RDP-PROBE]" >&2; exit 2; }
kernel=$(cd "$(dirname "$2")" && pwd)/${2##*/}
probe=${3:-}
. "$HOME/.config/rach2/machine"
key=${RACH2_MACHINE_KEY:-$HOME/.ssh/id_ed25519_rach2_lenovo}
mkdir "$1" || exit 1
out=$(cd "$1" && pwd)
dir=/data/trial/case1-$(date +%Y%m%dT%H%M%S)-$$
still='' made='' run=''

l()
{
    ssh -i "$key" -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=5 \
        -o ServerAliveCountMax=12 -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
        -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" "$@"
}

fin()
{
    trap - EXIT
    # accept.sh cleans the LENOVO in its own trap, which is waited for.
    [ -z "$run" ] || { kill "$run" 2> /dev/null && wait "$run"; }
    [ -z "$still" ] || kill "$still" 2> /dev/null
    [ -z "$made" ] || {
        l "cat $dir/cpu.log" > "$out/cpu.log"
        l "kill \$(cat $dir/pid); rm -rf $dir" || echo "case1: $dir is left on the LENOVO"
    }
}
trap fin EXIT
trap 'exit 143' TERM INT HUP

exec 3>&1 > "$out/log" 2>&1
[ -n "$probe" ] || probe=$(nix-build "$tree/tools/lenovo/memaccept" -o "$out/rdp")/bin/rdp-probe
[ -x "$probe" ] || { echo "case1: no client of the remote desktop at $probe" | tee /dev/fd/3; exit 1; }

# The panel and the volume stand at 100 after a start.
l 'echo 1 > /sys/class/backlight/intel_backlight/brightness
python3 -c "
import fcntl, struct
f = open(\"/dev/mixer\", \"rb\", buffering=0)
fcntl.ioctl(f, 0xC0044D00, struct.pack(\"i\", 0x0101))"' || exit 1
made=1
l "mkdir -p $dir && cat > $dir/cpu.py" < "$here/cpu.py" || exit 1
l "cd $dir && { setsid python3 -I cpu.py > cpu.log 2> cpu.err < /dev/null & echo \$! > pid; }" || exit 1
python3 -I "$here/standstill.py" 3600 > "$out/standstill.log" &
still=$!

RDP_PROBE=$probe PICTURES=$out/pictures.log sh "$tree/tools/lenovo/memaccept/accept.sh" run -c 1 -l 4096,4096 \
    -P "$here/pictures.py" -k "$key" -K "$kernel" -o "$out/run" "$RACH2_MACHINE_ADDRESS" &
run=$!
wait "$run"
rc=$? run=''
l "grep '^page refusals' /sys/kernel/debug/dri/0/i915_gem_objects; grep 'oom_kill ' /proc/vmstat"
{
    grep -oE 'case 1 workload: (PASS|FAIL)[^;]*' "$out/log"
    python3 -I "$here/logintimes.py" "$out/run" "$out/log"
    python3 -I "$here/picturegaps.py" "$out/pictures.log"
    echo "this host's standstills:"
    cat "$out/standstill.log"
} > "$out/summary" 2>&1
cat "$out/summary" >&3
echo "accept.sh ended with $rc" >&3
exit "$rc"
