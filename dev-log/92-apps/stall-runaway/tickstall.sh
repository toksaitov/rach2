#!/bin/sh
# tickstall.sh TAG KERNEL PORT SECONDS: task 6668's load, which makes every
# tick of the guest's processor 0 end past the next, as the host's slow ticks
# did for 8 s in case 1, while other work takes the big lock. KERNEL is
# built with tickdelay.patch, whose write of "d US SECONDS" to bkl/long has
# processor 0's tick wait US us in its handler for SECONDS. From the top of
# a clone on the testing host, after `make ARCH=x86_64 os-real-image` and
# `sh dev-log/92-apps/unity-segv/run.sh build`:
#
#   git apply dev-log/92-apps/stall-runaway/tickdelay.patch
#   make ARCH=x86_64 rach2 && cp build/x86_64/rach2/kernel build/tmp/kernel-d
#   git checkout rach2/sys/arch/x86/isr.c rach2/sys/proc/smp.c
#   sh dev-log/92-apps/stall-runaway/tickstall.sh TAG build/tmp/kernel-d PORT SECONDS
#
# It boots os-real with KERNEL through a copy of tools/lenovo/memaccept/
# guest.sh, in a user and network namespace of its own whose tap puts the
# guest at 10.77.0.2, which ping probes five times a second; drains bkl/long
# every second; and runs gcstorm as `test` when GC is 1 (the default; it is
# an x86-64 program), FORKS shell loops that each start `cat` again and
# again (0), and case 1's loads through accept.sh when LOADS is set, as
# `LOADS=2048,4096`. From WARM seconds on (40) the guest has its tick wait
# DELAY us (5000) for BURST seconds (30), then REST seconds (20), until
# SECONDS; a WARM past SECONDS runs the load alone, on any kernel. ARCH
# (x86_64) picks the guest. The records go to
# build/tmp/tickstall/r-TAG: ping.log, the guest's long.log, bursts.log,
# tick.txt and console.log, and gcstorm's result. The output ends with
# ping's gaps over a second and the longest holds.
set -u
TAG=$1 K=$2 PORT=$3 SECS=$4
S=build/tmp/tickstall
if [ -z "${TICKSTALL_IN-}" ]; then
    mkdir -p "$S"
    TICKSTALL_IN=1 exec unshare -rnm sh "$0" "$@"
fi
ARCH=${ARCH:-x86_64} WARM=${WARM:-40} DELAY=${DELAY:-5000} BURST=${BURST:-30} REST=${REST:-20}
G=$PWD/$S/g-$TAG
O=$PWD/$S/r-$TAG
KEY=krffs/rach2_demo_ed25519
# guest.sh with a second network device, the tap, and without its make,
# which the site's launcher does not admit from inside the namespace. Runs
# in parallel share the copy, so each replaces it whole, never under a
# shell that is reading it.
sed -e 's|-device virtio-net-pci,netdev=n0 \\|-device virtio-net-pci,netdev=n0 ${NETX:-} \\|' \
    -e 's|^\( *\)make -s -C "\$T" build/tools/image/mkmbr|\1[ -x "$T/build/tools/image/mkmbr" ] \|\| make -s -C "$T" build/tools/image/mkmbr|' \
    -e 's|^D=.*|D=$(cd tools/lenovo/memaccept \&\& pwd)|' \
    tools/lenovo/memaccept/guest.sh > "$S/guest.sh.$$" && mv -f "$S/guest.sh.$$" "$S/guest.sh"
g() { ssh -i "$KEY" -p "$PORT" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"; }
pids=
cleanup() {
    [ -z "$pids" ] || kill $pids 2> /dev/null
    ARCH=$ARCH sh "$S/guest.sh" down "$G" > /dev/null 2>&1
}
trap cleanup EXIT
trap 'exit 1' INT TERM
# ssh refuses the system's configuration, which belongs to no one here.
mount -t tmpfs none /etc/ssh/ssh_config.d || exit 1
ip link set lo up && ip tuntap add dev tap0 mode tap && ip addr add 10.77.0.1/24 dev tap0 &&
    ip link set tap0 up || { echo "tickstall: no tap"; exit 1; }
rm -rf "$G" "$O"
mkdir -p "$O"
NETX="-netdev tap,id=t0,ifname=tap0,script=no,downscript=no -device virtio-net-pci,netdev=t0,mac=52:54:00:6d:61:01" \
ARCH=$ARCH KERNEL=$K CPU=host,invtsc=on,avx512f=off,pku=off \
    sh "$S/guest.sh" up "$G" "${MEM:-6144}" "${SWAP:-8192}" "$PORT" 4 || exit 1
g 'for i in /sys/class/net/*; do
       [ "$(cat $i/address)" = 52:54:00:6d:61:01 ] && ifconfig ${i##*/} 10.77.0.2 netmask 255.255.255.0 up
   done
   z=/sys/module/zswap/parameters
   [ -w $z/enabled ] && echo 1 > $z/enabled && echo lz4 > $z/compressor && echo 20 > $z/max_pool_percent
   for s in swappiness=100 page-cluster=0 watermark_scale_factor=125 overcommit_memory=0; do
       f=/proc/sys/vm/${s%%=*}; [ -w $f ] && echo ${s#*=} > $f
   done
   mkdir -p /data/t && chown test:test /data/t
   [ -e /sys/kernel/debug/bkl/long ] || mount -t debugfs none /sys/kernel/debug'
ping -c 2 -W 2 10.77.0.2 > /dev/null || { echo "tickstall: the tap does not answer"; exit 1; }
ping -D -i 0.2 10.77.0.2 > "$O/ping.log" 2>&1 &
pids="$pids $!"
g "echo 0 > /sys/kernel/debug/bkl/long; setsid sh -c 'while :; do cat /sys/kernel/debug/bkl/long; echo 0 > /sys/kernel/debug/bkl/long; sleep 1; done > /data/t/long.log 2>&1' > /dev/null 2>&1 < /dev/null &"
if [ "${GC:-1}" = 1 ]; then
    g 'cat > /data/t/gcstorm && chmod 755 /data/t/gcstorm' < build/tmp/unity-segv/gcstorm
    g "setsid sh -c 'cd /data/t; busybox chpst -u test:test /data/t/gcstorm /data/t $SECS 24 1024 512 > out 2> err; echo \$? > status' > /dev/null 2>&1 < /dev/null &"
fi
g "i=0; while [ \$i -lt ${FORKS:-0} ]; do
       setsid sh -c 'end=\$((\$(cut -d. -f1 /proc/uptime) + $SECS)); while [ \$(cut -d. -f1 /proc/uptime) -lt \$end ]; do cat /proc/uptime > /dev/null; done' > /dev/null 2>&1 < /dev/null &
       i=\$((i + 1))
   done"
# The guest starts each burst itself, so that a guest that answers nothing
# still ends it; the kernel ends the wait after BURST seconds.
g "setsid sh -c 'sleep $WARM; t=$WARM; while [ \$t -le $((SECS - BURST)) ]; do
       echo \"burst at \$(cat /proc/uptime)\" >> /data/t/bursts.log
       echo \"d $DELAY $BURST\" > /sys/kernel/debug/bkl/long
       sleep $((BURST + REST)); t=\$((t + $((BURST + REST))))
   done' > /dev/null 2>&1 < /dev/null &"
echo "tickstall: from $(date +%s.%N) for $SECS s"
apid=
if [ -n "${LOADS-}" ]; then
    sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -u - -c 1 -w "$((SECS - 60))" -l "$LOADS" \
        -k "$KEY" -p "$PORT" -o "$O/ma" 127.0.0.1 > "$O/accept.out" 2>&1 &
    apid=$!
fi
sleep "$SECS"
n=0
while [ "${GC:-1}" = 1 ] && ! g 'test -s /data/t/status' 2> /dev/null && [ $n -lt 30 ]; do
    sleep 10
    n=$((n + 1))
done
[ "${GC:-1}" = 1 ] && g 'cd /data/t; echo "gcstorm: status $(cat status 2> /dev/null || echo none)"; tail -n 1 out; head -n 20 err' > "$O/gcstorm.txt" 2>&1
g 'cat /data/t/long.log' > "$O/long.log" 2>&1
g 'cat /data/t/bursts.log' > "$O/bursts.log" 2>&1
g 'cat /sys/kernel/debug/bkl/tick' > "$O/tick.txt" 2>&1
cp "$G/console.log" "$O/console.log" 2> /dev/null
[ -z "$apid" ] || wait "$apid"
cat "$O/gcstorm.txt" "$O/bursts.log" 2> /dev/null
awk '/bytes from/ { t = substr($1, 2, length($1) - 2) + 0; if (p && t - p > 1) printf "tickstall: ping: gap %.2f s after %.3f\n", t - p, p; if (p && t - p > g) g = t - p; p = t; n++ }
    END { printf "tickstall: ping: %d replies, longest gap %.2f s\n", n, g }' "$O/ping.log"
echo "tickstall: longest holds (clock_us age_us steal_us gap_us cpu pid comm vector syscall pc[8]):"
awk '$1 ~ /^[0-9]+$/ && $2 ~ /^[0-9]+$/ && NF >= 10' "$O/long.log" | sort -k2,2nr | head -n 8
