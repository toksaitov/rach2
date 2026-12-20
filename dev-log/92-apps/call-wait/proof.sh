#!/bin/sh
# proof.sh KERNEL OUT [PORT]: task 6641's proof in memaccept's guest
# (tools/lenovo/memaccept/guest.sh): boot KERNEL, of the architecture ARCH
# names (x86_64 unless given), on os-real's image with MEM MiB of memory and
# a swap partition of SWAP MiB (4096 each unless given) and #6628's zswap
# and vm settings, run loops.sh's loops as test beside memaccept's case 3,
# and keep the loops' record, the run's table and the console's log in OUT;
# the guest is powered off on every exit path. Build os-real's image first
# (`make ARCH=... os-real-image`). A 32-bit runaway's address space is full
# at 2976 MiB, so i686's case 3 needs MEM=1024 SWAP=1024 to reach the reserve.
set -u
[ $# -ge 2 ] || { echo "usage: proof.sh KERNEL OUT [PORT]" >&2; exit 2; }
kernel=$1 port=${3:-2245} arch=${ARCH:-x86_64}
here=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$here/../../.." && pwd)
mkdir -p "$2" && S=$(cd "$2" && pwd) || exit 1
G=$S/guest
key=$T/krffs/rach2_demo_ed25519
g() { ssh -i "$key" -p "$port" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"; }
say() { echo "proof: $*"; }
end()
{
    [ ! -f "$G/console.log" ] || cp "$G/console.log" "$S/console.log"
    ARCH=$arch sh "$T/tools/lenovo/memaccept/guest.sh" down "$G" >> "$S/guest.log" 2>&1
}
trap end EXIT
trap 'exit 1' INT TERM
cd "$T" || exit 1
ARCH=$arch KERNEL=$kernel \
    sh tools/lenovo/memaccept/guest.sh up "$G" "${MEM:-4096}" "${SWAP:-4096}" "$port" 4 > "$S/guest.log" 2>&1 ||
    { say "the guest did not come up"; exit 1; }
say "up: $(tail -n 1 "$S/guest.log")"
g 'z=/sys/module/zswap/parameters
printf lz4 > $z/compressor; printf 20 > $z/max_pool_percent; printf Y > $z/enabled
for kv in swappiness=100 page-cluster=0 watermark_scale_factor=125 overcommit_memory=0; do
    echo ${kv#*=} > /proc/sys/vm/${kv%%=*}
done
echo "zswap $(cat $z/enabled) $(cat $z/compressor) $(cat $z/max_pool_percent);" \
    "swappiness $(cat /proc/sys/vm/swappiness), watermark_scale_factor $(cat /proc/sys/vm/watermark_scale_factor)"' > "$S/settings.txt" 2>&1
say "settings: $(cat "$S/settings.txt")"
g 'cat > /data/loops.sh' < "$here/loops.sh"
g 'cat > /data/forker.c' < "$here/forker.c"
g 'sh /data/loops.sh start' || { say "the loops did not start"; exit 1; }
sleep 5
say "loops started: rounds $(g 'cat /data/loops/1.n /data/loops/2.n /data/loops/3.n' | tr '\n' ' ')"
sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -u - -c 3 -k "$key" -p "$port" -o "$S/accept" 127.0.0.1 > "$S/accept.log" 2>&1
say "accept status $?"
g 'sh /data/loops.sh stop' > "$S/loops.txt" 2>&1
say "done"
