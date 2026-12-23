#!/bin/bash
#
# guest.sh: the LENOVO's installed system in a guest whose disks answer as one
# SATA SSD (ssd.c), on Rach2's kernel or on NixOS's Linux, for the first start
# of its programs.
#
# Usage: guest.sh start DIR rach2|linux KERNEL [WORD...]
#        guest.sh ssh DIR COMMAND
#        guest.sh put DIR FILE...
#        guest.sh cold DIR PROGRAM...
#        guest.sh stop DIR
#
# DIR, best in memory, holds the guest's overlay, its console and its records.
# KERNEL is a Rach2 kernel, or what start-profile/linux.nix builds. `start`
# boots it with the drive answering at once and mounts the programs. `cold`
# has the drive modelled and starts each PROGRAM once, with nothing read of it
# before, by start-profile/start.py; its counts go to DIR/PROGRAM.json and the
# requests that the drive had meanwhile to DIR/PROGRAM.req, which reads.py
# reads. A guest that does not stop within 40 s has its processors' registers
# read twice, a second apart, before it is ended.
#
# With TRACE=1 `cold` also keeps what every thread slept on, in
# DIR/PROGRAM.trace, for sleeps.py.
#
# DISKS holds the images, which only overlays write: base.disk with
# g/disk.qcow2 above it, programs.ext2, gnu.ext2, and the key. SSD_LAT,
# SSD_CMD, SSD_RATE and SSD_DEPTH go to ssd.c. The disks say that they do not
# rotate, since Linux reads 8 MiB ahead on one that does (blk_apply_bdi_limits,
# block/blk-settings.c). `stop` removes the overlays unless KEEP is set.
set -u
HERE=$(cd "$(dirname "$0")" && pwd)
DISKS=${DISKS:-/home/testing/rach2/build/worktrees/m1/build/tmp.disk/6858}
IMAGE=rach2.rootimage=GPTID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001,5:/nixos/root.ext2
case ${1:-} in
start | ssh | put | cold | stop) [ $# -ge 2 ] && mkdir -p "$2" && d=$(cd "$2" && pwd) || exit 2 ;;
*)
    sed -n 's/^# Usage: /usage: /p; s/^#        guest/       guest/p' "$0" >&2
    exit 2
    ;;
esac

# G COMMAND: run it in the guest as root.
G()
{
    ssh -F none -i "$DISKS/key" -p "$(cat "$d/port")" -o BatchMode=yes -o StrictHostKeyChecking=no \
        -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR -o ConnectTimeout=5 root@127.0.0.1 "$@"
}

# trace start|stop: record every sleep of a thread in the kernel, with its
# stack, for sleeps.py: by the tracer of Linux, or by Rach2's bkl/trace in a
# kernel with sleeps.patch. `stop` prints the record.
trace()
{
    G sh -s "$1" << 'X'
cd /sys/kernel/debug/bkl 2> /dev/null && {
    [ "$1" = stop ] || { echo start > trace; exit; }
    echo stop > trace; cat trace; exit
}
mountpoint -q /sys/kernel/tracing || mount -t tracefs tracefs /sys/kernel/tracing
cd /sys/kernel/tracing || exit 1
[ "$1" = stop ] && { echo 0 > tracing_on; cat trace; exit; }
echo 0 > tracing_on; echo > trace; echo 40000 > buffer_size_kb
echo 'stacktrace if prev_state & 2' > events/sched/sched_switch/trigger
for i in sched/sched_switch sched/sched_waking sched/sched_process_fork cgroup/cgroup_attach_task; do
    echo 1 > events/$i/enable
done
echo 1 > tracing_on
X
}

# requests: how many the drive has had.
requests()
{
    od -An -t u8 -N 8 "$d/log" | tr -d ' '
}

verb=$1
shift 2
case $verb in
start)
    kind=$1 kernel=$2
    shift 2
    line="$IMAGE rach2.desktop=console"
    if [ "$kind" = linux ]; then
        boot="-kernel $kernel/bzImage -initrd $kernel/initrd"
        for unit in rach2-health tailscaled docker containerd rdpd systemd-timesyncd; do
            line="$line systemd.mask=$unit.service"
        done
        line="$line start.data=6e03fa14-fcc0-4500-a533-1013f3f618b5 start.gnu=52616368-3200-4578-7432-000000000001 systemd.mask=docker.socket systemd.swap=no systemd.restore_state=0 net.ifnames=0 delayacct panic=10 console=ttyS0,115200n8"
    else
        boot="-kernel $kernel"
    fi
    # What g/disk.qcow2 names as the image below it.
    [ -e /tmp/build-tmp-testing/m1/6858 ] || ln -s "$DISKS" /tmp/build-tmp-testing/m1/6858
    rm -f "$d"/*.qcow2 "$d/log" "$d/ctl"
    # Subclusters of 4 KiB, so that no write of the guest's has QEMU read the
    # rest of a cluster.
    qemu-img create -q -f qcow2 -o cluster_size=128k,extended_l2=on -F qcow2 -b "$DISKS/g/disk.qcow2" "$d/disk.qcow2" || exit 1
    for i in programs gnu; do
        qemu-img create -q -f qcow2 -o cluster_size=128k,extended_l2=on -F raw -b "$DISKS/$i.ext2" "$d/$i.qcow2" || exit 1
    done
    head -c 4096 /dev/zero > "$d/ctl"
    python3 -I -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])' > "$d/port"
    # shellcheck disable=SC2086 # $boot is words
    LD_PRELOAD=$HERE/ssd.so SSD_CTL=$d/ctl SSD_LOG=$d/log SSD_IMAGES=base.disk,g/disk.qcow2,programs.ext2,gnu.ext2,/disk.qcow2,/programs.qcow2,/gnu.qcow2 \
        setsid nohup qemu-system-x86_64 -nodefaults -display none -machine q35 -accel kvm -cpu host,invtsc=on -m 8G -smp 4 -no-reboot \
        -object main-loop,id=loop,thread-pool-min=40,thread-pool-max=64 $boot -append "$line $*" \
        -drive "file=$d/disk.qcow2,format=qcow2,if=none,id=disk,aio=threads" -device ide-hd,drive=disk,bus=ide.0,rotation_rate=1 \
        -drive "file=$d/programs.qcow2,format=qcow2,if=none,id=p,aio=threads" -device ide-hd,drive=p,bus=ide.1,rotation_rate=1 \
        -drive "file=$d/gnu.qcow2,format=qcow2,if=none,id=q,aio=threads" -device ide-hd,drive=q,bus=ide.2,rotation_rate=1 \
        -device virtio-vga,xres=1366,yres=768 -device virtio-rng-pci \
        -nic "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:$(cat "$d/port")-:22" \
        -monitor "unix:$d/mon,server=on,wait=off" -serial "file:$d/serial.log" > "$d/qemu.log" 2>&1 < /dev/null &
    echo $! > "$d/pid"
    n=0
    until G true < /dev/null 2> /dev/null; do
        kill -0 "$(cat "$d/pid")" 2> /dev/null || { cat "$d/qemu.log"; exit 1; }
        n=$((n + 1))
        [ $n -lt 120 ] || { echo "guest: no answer" >&2; tail -c 1500 "$d/serial.log"; exit 1; }
        sleep 1
    done
    G sh -s << 'X'
mkdir -p /mnt/p /run/rach2-gnu
for d in /dev/disk0 /dev/disk1 /dev/disk2 /dev/sda /dev/sdb /dev/sdc; do
    [ -b $d ] || continue
    case $(blkid -o value -s LABEL $d) in
    programs) at=/mnt/p ;;
    rach2) at=/run/rach2-gnu ;;
    *) continue ;;
    esac
    # The system may have the installed disk's own GNU root there.
    [ "$(stat -c %d $at)" = "$(stat -c %r $d)" ] || mount -t ext2 -o ro $d $at 2> /dev/null || mount -t ext4 -o ro,noload $d $at
done
for i in /mnt/p/*-upstream; do mount --bind $i /nix/store/${i##*/} || echo "guest: no $i"; done
cut -c 1-100 /proc/version
X
    echo "guest: up after $n s"
    ;;
ssh) G "$@" ;;
put) scp -q -O -F none -i "$DISKS/key" -P "$(cat "$d/port")" -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
    -o LogLevel=ERROR "$@" root@127.0.0.1:/data/trial/6858/ ;;
cold)
    G 'cd /data/trial/6858 && START_SOFTWARE=1 sh desk.sh up; sleep 3; sync' < /dev/null || exit 1
    for program in "$@"; do
        case $program in
        firefox) how="-n -t Firefox" ;;
        chromium) how="-n -t chromium\\$" ;;
        code | blender) how="-n -s 8" ;;
        idea) how="-n -w 120" ;;
        *) how="-w 600 -s 8" ;;
        esac
        [ -z "${TRACE:-}" ] || trace start
        before=$(requests)
        printf 1 | dd of="$d/ctl" conv=notrunc status=none
        G "cd /data/trial/6858 && python3 start.py $how $program-cold $program" < /dev/null
        printf 0 | dd of="$d/ctl" conv=notrunc status=none
        after=$(requests)
        [ -z "${TRACE:-}" ] || trace stop > "$d/$program.trace"
        tail -c +$((4097 + before * 32)) "$d/log" | head -c $(((after - before) * 32)) > "$d/$program.req"
        G "cat /data/trial/6858/out/$program-cold.json" > "$d/$program.json" < /dev/null
    done
    G 'cd /data/trial/6858 && sh desk.sh down' < /dev/null
    ;;
stop)
    p=$(cat "$d/pid")
    timeout 20 ssh -F none -i "$DISKS/key" -p "$(cat "$d/port")" -o BatchMode=yes -o StrictHostKeyChecking=no \
        -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR root@127.0.0.1 poweroff < /dev/null > /dev/null 2>&1
    n=0
    while kill -0 "$p" 2> /dev/null; do
        n=$((n + 1))
        if [ $n -ge 40 ]; then
            for i in 1 2; do
                python3 -I - "$d/mon" << 'X'
import socket, sys, time
s = socket.socket(socket.AF_UNIX)
s.connect(sys.argv[1])
s.settimeout(2)
s.sendall(b"info registers -a\n")
time.sleep(0.5)
print(s.recv(1 << 20).decode(errors="replace"))
X
                sleep 1
            done > "$d/stuck"
            echo "guest: did not stop; its registers are in $d/stuck" >&2
            kill "$p"
            break
        fi
        sleep 1
    done
    [ -n "${KEEP:-}" ] || rm -f "$d"/*.qcow2
    ;;
esac
