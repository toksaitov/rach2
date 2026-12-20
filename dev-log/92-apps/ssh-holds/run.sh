#!/bin/sh
# run.sh: case 1's load and probes in a QEMU guest (ssh-holds.md): the
# tree's x86-64 kernel on the os-real image, 16 GiB and four processors
# under KVM, an AHCI disk with a 12 GiB ext2 volume at /data and 8 GiB of
# swap, the trial's memory settings, and SSH on a port of the host.
#
#   sh run.sh up DIR [PORT]
#   sh run.sh load DIR SECONDS
#   sh run.sh down DIR
#
# up makes DIR, which must not exist, boots the guest and copies appload and
# memload, built beside this script's copy in DIR's parent, to /data. load
# runs the stand-in for case 1 for SECONDS: four programs (appload app), and
# from SECONDS/2 2 GiB in a tmpfs and a cycler of 4 GiB, as target.sh's
# workload; at SECONDS the cycler is stopped, the tmpfs read back and
# unmounted, and the programs end, the first by SIGSEGV. Meanwhile an SSH
# probe every 2 s from the host (DIR/ssh.log: start, end, status), a guest
# thread timing uname every 10 ms (DIR/tick.log) and bkl/long drained every
# second (DIR/long.log, each drain after a line `uptime U`); DIR/end.txt has
# the kernel's counts at the end, bkl/calls among them. THREADS sets each
# program's threads, 16 unless given, and CALLS has them make a system call
# every CALLS touches (appload.c). KERNEL names another kernel.

set -eu
D=$(cd "$(dirname "$0")" && pwd)
T=$(cd "$D/../../.." && pwd)
KEY=$T/krffs/rach2_demo_ed25519

[ $# -ge 2 ] || { echo 'usage: run.sh up|load|down DIR ...' >&2; exit 2; }
cmd=$1 dir=$2
port=$(cat "$dir/port" 2> /dev/null || echo "${3:-2244}")
g() { ssh -i "$KEY" -p "$port" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"; }
now() { perl -MTime::HiRes=time -e 'printf "%.3f\n", time'; }

expect()
{
    i=0
    until tail -c 300 "$dir/console.log" | tr -d '\r' | grep -q "$1"; do
        i=$((i + 1))
        [ $i -lt 240 ] || { echo "run: no \"$1\" on the console; see $dir/console.log" >&2; exit 1; }
        sleep 0.5
    done
}

stop()
{
    g 'sync; poweroff -f' > /dev/null 2>&1 || :
    pid=$(cat "$dir/qemu.pid" 2> /dev/null || :)
    i=0
    while [ -n "$pid" ] && kill -0 "$pid" 2> /dev/null && [ $i -lt 20 ]; do
        sleep 1
        i=$((i + 1))
    done
    [ -z "$pid" ] || ! kill -0 "$pid" 2> /dev/null || kill "$pid"
    for f in reader.pid holder.pid; do
        p=$(cat "$dir/$f" 2> /dev/null || :)
        [ -z "$p" ] || kill "$p" 2> /dev/null || :
    done
    rm -f "$dir/serial.in" "$dir/serial.out" "$dir/qemu.pid" "$dir/reader.pid" "$dir/holder.pid"
}

case $cmd in
up)
    mkdir "$dir"
    dir=$(cd "$dir" && pwd)
    echo "$port" > "$dir/port"
    chmod 600 "$KEY"
    make -s -C "$T" build/tools/image/mkmbr
    . "$T/tools/setup/e2fsprogs_path.sh"
    disk=$dir/disk.img
    dd if=/dev/zero of="$disk" bs=1048576 count=0 seek=$((1 + 12288 + 8192)) 2> /dev/null
    "$T/build/tools/image/mkmbr" --lba "$disk" 2048:25165824:83 25167872:16777216:82
    mke2fs -q -F -t ext2 -b 4096 -E offset=1048576 "$disk" 3145728
    mkswap -q -o $((25167872 * 512)) "$disk" $((8192 * 1024)) > /dev/null
    : > "$dir/console.log"
    mkfifo "$dir/serial.in" "$dir/serial.out"
    qemu-system-x86_64 -accel kvm -cpu host,invtsc=on -m 16384 -smp 4 \
        -kernel "${KERNEL:-$T/build/x86_64/rach2/kernel}" -initrd "$T/build/x86_64/images/os-real.krffs" \
        -drive "file=$disk,format=raw,if=none,id=d0,cache=unsafe" -device ahci,id=ahci \
        -device ide-hd,drive=d0,bus=ahci.0 \
        -netdev "user,id=n0,hostfwd=tcp:127.0.0.1:$port-:22" -device virtio-net-pci,netdev=n0 \
        -display none -chardev "pipe,id=s0,path=$dir/serial" -serial chardev:s0 \
        -pidfile "$dir/qemu.pid" -daemonize
    cat "$dir/serial.out" >> "$dir/console.log" 2> /dev/null < /dev/null &
    echo $! > "$dir/reader.pid"
    sleep 86400 > "$dir/serial.in" 2> /dev/null &
    echo $! > "$dir/holder.pid"
    expect 'login: *$'
    printf 'root\r' > "$dir/serial.in"
    expect 'assword: *$'
    printf '%s\r' "$(cat "$T/krffs/rach2_demo_password")" > "$dir/serial.in"
    expect '# *$'
    printf 'mkdir -p /etc/dropbear && /bin/dropbearmulti dropbear -R -p 22\r' > "$dir/serial.in"
    i=0
    until g true 2> /dev/null; do
        i=$((i + 1))
        [ $i -lt 120 ] || { echo "run: no SSH in 120 s" >&2; exit 1; }
        sleep 1
    done
    g 'mkdir -p /data && mount -t ext2 /dev/disk0p1 /data && swapon /dev/disk0p2 &&
       echo lz4 > /sys/module/zswap/parameters/compressor &&
       echo 20 > /sys/module/zswap/parameters/max_pool_percent &&
       echo Y > /sys/module/zswap/parameters/enabled &&
       echo 100 > /proc/sys/vm/swappiness && echo 0 > /proc/sys/vm/page-cluster &&
       echo 125 > /proc/sys/vm/watermark_scale_factor && cat /proc/swaps'
    for p in appload memload; do
        g "cat > /data/$p && chmod 755 /data/$p" < "$dir/../$p"
    done
    uname -a > /dev/null
    echo "run: up on port $port"
    ;;
load)
    seconds=$3 half=$(($3 / 2))
    g 'cat /proc/version; cat /sys/kernel/debug/mem_lock'
    (
        set +e
        while :; do
            s=$(now)
            g true < /dev/null > /dev/null 2>> "$dir/ssh.err"
            rc=$?
            e=$(now)
            echo "$s $e $rc"
            perl -MTime::HiRes=sleep -e 'sleep shift if $ARGV[0] > 0' -- \
                "$(awk -v s="$s" -v e="$e" 'BEGIN { print s + 2 - e }')"
        done
    ) > "$dir/ssh.log" &
    probe=$!
    g 'cd /data && echo 0 > /sys/kernel/debug/bkl/long && echo 0 > /sys/kernel/debug/bkl/calls &&
       { setsid nohup sh -c "while :; do echo uptime \$(cut -d\" \" -f1 /proc/uptime); cat /sys/kernel/debug/bkl/long; echo 0 > /sys/kernel/debug/bkl/long; sleep 1; done" > long.log 2>&1 < /dev/null & echo $! > long.pid; } &&
       { setsid nohup ./appload tick > tick.log 2>&1 < /dev/null & echo $! > tick.pid; } && echo started'
    echo "run: load begins at $(now), guest uptime $(g 'cut -d" " -f1 /proc/uptime')"
    g "cd /data && for a in unity rider clion steam; do
           setsid nohup ./appload app \$a /data 1536 256 1536 ${THREADS:-16} $seconds \$([ \$a = unity ] && echo segv) ${CALLS:+calls=$CALLS} > \$a.out 2>&1 < /dev/null &
       done; echo programs started"
    sleep "$half"
    g "cd /data && mkdir -p tmpfs && mount -t tmpfs -o size=2200m memaccept tmpfs &&
       ./memload fill tmpfs/fill 2048 11 > tmpfs.out 2>&1;
       setsid nohup ./memload cycle 4096 0 > cycler.out 2>&1 < /dev/null & echo \$! > cycler.pid;
       echo heavy at \$(cut -d' ' -f1 /proc/uptime)"
    sleep $((seconds - half))
    g "cd /data && echo end at \$(cut -d' ' -f1 /proc/uptime); kill -TERM \$(cat cycler.pid);
       while kill -0 \$(cat cycler.pid) 2> /dev/null; do sleep 1; done;
       echo cycler gone at \$(cut -d' ' -f1 /proc/uptime);
       ./memload check tmpfs/fill 2048 11; umount tmpfs; echo tmpfs gone at \$(cut -d' ' -f1 /proc/uptime)"
    sleep 60
    g 'cd /data && cat *.out; cat /proc/vmstat | grep -E "^(pswp|zswp|pgscan|pgsteal|workingset_refault)"; cat /sys/kernel/debug/mem_lock; cat /proc/pressure/memory; cat /sys/kernel/debug/bkl/calls' > "$dir/end.txt" || :
    kill "$probe"
    g 'cd /data && kill $(cat tick.pid) $(cat long.pid); sleep 1; cat tick.log' > "$dir/tick.log" || :
    g 'cat /data/long.log' > "$dir/long.log" || :
    echo "run: load ends at $(now)"
    ;;
down)
    stop
    rm -f "$dir/disk.img"
    echo "run: down"
    ;;
*)
    echo "run: no command $cmd" >&2
    exit 2
    ;;
esac
