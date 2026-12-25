#!/bin/sh
#
# starts.sh: time the start of the installed system, of its desktop and of
# PROGRAMS, with several kernels or disks in turn.
#
# Usage: starts.sh prepare WORK DISK KERNEL PREPARED
#        starts.sh turns WORK ROUNDS OUT NAME=PREPARED,KERNEL...
#
# PROGRAMS is "thunar firefox code idea" when the environment has none, and
# in.sh knows chromium and blender besides. DISK is an installed machine's, as
# tests/fixtures/user-test/disk.py makes it, of a system that has them
# (NIX_MODULES names their modules, nix/apps/vscode, nix/apps/idea,
# nix/apps/blender and, for Chromium, nix/apps/gnu-programs, which runs it from
# the GNU root on partition 3). `prepare` starts it once by KERNEL, puts
# the timer in and starts each program once, which sets its profile up; what
# that wrote is PREPARED, an overlay of DISK. `turns` then makes ROUNDS rounds.
# In each, every NAME boots KERNEL on a new overlay of PREPARED, logs the
# account `test` in at the login window and starts each program once, so that
# every start finds an empty cache; the order turns from one round to the next.
# OUT gets a line for each, which table.py reads:
#
#     NAME WHAT: FIRST SECONDS READS SECTORS MILLISECONDS WRITES SECTORS [PROCESSORS]
#
# SECONDS is, for `boot`, the time from systemd's first step to the end of its
# start; for `login`, from the session's start to the picture that 199 of 200
# points of the last one have; and for a program, from its command to its drawn
# window (../../92-apps/start-profile/start.py). FIRST is the same from the
# kernel's start, to the picture's first nine tenths, and to the window. The
# login is the account's first on the disk. MILLISECONDS are the reads' own, all
# added up: a round in which they are many times another's was disturbed by the
# host, so a round begins once the host's load is below QUIET, 8 without it.
#
# The guest has 4 processors and 8 GiB, and its disk moves 500 MB a second and
# takes 1 ms for a flush, whatever the host's own does
# (../../92-apps/rename-wait/flushcost.c). WORK, in memory, gets the guests'
# files. It needs KVM, and in krffs/ the clone's keys and test password.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
top=$(git -C "$here" rev-parse --show-toplevel)
word=GPTID=1acef00d-0f1e-4d2c-8b3a-c0ffee000001
line="rach2.rootimage=$word,5:/nixos/root.ext2 rach2.root=$word,3 rach2.rootfstype=ext2
rach2.boot=$word,1 rach2.slot=candidate rach2.desktop=xfce"
programs=${PROGRAMS:-thunar firefox code idea}
dir=

fail()
{
    echo "starts: $*" >&2
    exit 1
}

guest()
{
    RACH2_REFERENCE=$dir sh "$top/nix/reference/run.sh" ssh "$@"
}

# end: end the guest that $dir has, if it still runs.
end()
{
    [ -z "$dir" ] || [ ! -s "$dir/pid" ] || kill "$(cat "$dir/pid")" 2> /dev/null || :
}

# boot BASE KERNEL: start a guest in $dir on a new overlay of BASE.
boot()
{
    mkdir -p "$dir"
    form=$(qemu-img info "$1" | sed -n 's/^file format: //p')
    qemu-img create -q -f qcow2 -F "$form" -b "$1" "$dir/disk.qcow2"
    (umask 077 && cp "$top/krffs/rach2_demo_ed25519" "$dir/key")
    echo 1000 > "$dir/flush"
    python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])' > "$dir/port"
    disk=file=disk.qcow2,format=qcow2,if=virtio,cache=writeback,aio=threads
    disk=$disk,throttling.bps-total=500000000,throttling.bps-total-max=500000000
    # QEMU runs in the guest's directory, where the pictures' driver finds it.
    # shellcheck disable=SC2086
    (cd "$dir" && FLUSHCOST=$dir/flush LD_PRELOAD=$work/flushcost.so exec setsid \
        python3 "$top/tests/system/guest_limit.py" 600 stopped qemu-system-x86_64 -nodefaults \
        -display none -accel kvm -cpu host -m 8G -smp 4 -no-reboot -kernel "$2" \
        -append "$(echo $line)" -drive "$disk" -device virtio-vga,xres=1366,yres=768 \
        -device qemu-xhci,id=xhci -device usb-kbd,bus=xhci.0 -device usb-tablet,bus=xhci.0 \
        -device virtio-rng-pci -nic "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:$(cat port)-:22" \
        -qmp unix:qmp,server=on,wait=off -serial file:serial.log > qemu.log 2>&1 < /dev/null) &
    echo $! > "$dir/pid"
    until RACH2_REFERENCE_PATIENCE=5 guest true < /dev/null 2> /dev/null; do
        kill -0 "$(cat "$dir/pid")" 2> /dev/null || fail "the guest ended: $(cat "$dir/qemu.log")"
        sleep 0.5
    done
    guest 'systemctl is-system-running --wait > /dev/null
        until systemctl is-active -q desktop-greeter; do sleep 0.2; done
        systemctl show -p UserspaceTimestampMonotonic -p FinishTimestampMonotonic | tr "\n" " "
        awk "\$3 == \"disk0\" { print \$4, \$6, \$7, \$8, \$10 }" /proc/diskstats' < /dev/null > "$dir/boot"
    tar -C "$work/bench" -cf - . | guest 'mkdir -p /data/bench && tar -C /data/bench -xf -'
}

# round NAME PREPARED KERNEL: one boot, one login and one start of each program.
round()
{
    dir=$work/$1
    rm -rf "$dir"
    boot "$2" "$3"
    awk -F'[ =]' '{ printf "boot: %.3f %.3f %s %s %s %s %s\n", $4 / 1e6, ($4 - $2) / 1e6, $5, $6, $7, $8, $9 }' "$dir/boot"
    guest 'cd /data/bench && bin/python3 login.py' < /dev/null > "$dir/login" 2>&1 &
    watcher=$!
    sleep 1.5
    RACH2_DESKTOP=$dir RACH2_DESKTOP_DISK=$2 sh "$top/tests/system/installed-desktop/run.sh" login
    wait "$watcher"
    cat "$dir/login"
    guest "loginctl terminate-user test; sleep 1; sh /data/bench/in.sh cold $programs" < /dev/null
    end
    wait "$(cat "$dir/pid")" 2> /dev/null || :
    rm -rf "$dir"
}

mode=${1:-} work=${2:-}
case $mode-$# in
prepare-5 | turns-[5-9]) shift 2 ;;
*)
    sed -n 's/^# Usage: /usage: /p; s/^#        starts/       starts/p' "$0" >&2
    exit 2
    ;;
esac
mkdir -p "$work"
work=$(cd "$work" && pwd)
trap end EXIT
trap 'exit 1' INT TERM HUP
cc -shared -fPIC -O2 -o "$work/flushcost.so" "$here/../../92-apps/rename-wait/flushcost.c"
rm -rf "$work/bench"
mkdir -p "$work/bench/bin"
cp "$here/in.sh" "$here/login.py" "$here/../../92-apps/start-profile/start.py" \
    "$here/../../92-apps/start-profile/desk.sh" "$top/tests/graphics/zoom.py" "$work/bench"
if [ "$mode" = prepare ]; then
    dir=$work/prepare
    rm -rf "$dir"
    boot "$(realpath "$1")" "$(realpath "$2")"
    # The system has no python3 in its path, but its closure does.
    guest 'ln -sf "$(ls -d /nix/store/*-python3-3*/bin/python3 | head -n 1)" /data/bench/bin/python3
        sh /data/bench/in.sh first '"$programs"'; sh /data/bench/desk.sh down; rm -rf /data/bench/out; sync; poweroff' \
        < /dev/null || :
    wait "$(cat "$dir/pid")" || :
    mv "$dir/disk.qcow2" "$3"
    exit
fi
rounds=$1 out=$2 n=1
shift 2
while [ "$n" -le "$rounds" ]; do
    turn=$*
    [ $((n % 2)) = 1 ] || turn=$(printf '%s\n' "$@" | tac)
    for arm in $turn; do
        name=${arm%%=*} rest=${arm#*=}
        until awk -v most="${QUIET:-8}" '{ exit !($1 < most) }' /proc/loadavg; do sleep 2; done
        round "$name" "$(realpath "${rest%%,*}")" "$(realpath "${rest#*,}")" | sed "s/^/$name /" | tee -a "$out"
    done
    n=$((n + 1))
done
