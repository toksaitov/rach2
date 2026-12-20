#!/bin/sh
# i686.sh VERB DIR: task 6650's guest as i686 takes it, for task 6671's soak.
# os-real's image on the i686 kernel with 3583 MiB, the most QEMU's PC machine
# places below 4 GiB, four processors with the LENOVO's floating-point state,
# the disk on AHCI with its writes held to WRITE_BPS bytes a second, 60000000
# unless given, near the LENOVO's 58 MB/s, a 4 GiB ext2 volume at /data and a
# 4 GiB swap partition, which the kernel encrypts, as memaccept's guest.sh
# changed by ../swap-runs/guest.sed makes them. A second network card on a
# tap of a network namespace of this user's makes the guest 10.77.0.2, so
# that memaccept's ping and SSH probes reach it from outside, as dryrun.sh's
# namespace does for the x86-64 guest. Run from a worktree on the testing
# host, after `make ARCH=i686 rach2 os-real-image`:
#
#   hold DIR      make the namespace and its tap, 10.77.0.1/24, and keep them
#                 until `down`; run it under etude-launch, which books the
#                 guest
#   up DIR        boot the guest on a new disk and give it the list's
#                 settings and the sampler of ../swap-runs/prep.sh
#   in DIR CMD    run CMD in the namespace, with RACH2_MACHINE_ADDRESS and
#                 RACH2_MACHINE_KEY naming the guest and root's key there
#   loads DIR [c1]
#                 start five copies of ../sigreturn-heap/sigloop.c as the
#                 account test, whose children are BusyBox's date and sleep;
#                 each counts the SIGCHLDs it takes, two a round; with c1 also
#                 case 1's stand-ins for the LENOVO's programs, task 6658's
#                 scaled to this guest's memory: a cold tmpfs of 720 MiB at
#                 /run/cold, 336 MiB from /dev/urandom and 252 MiB more of it
#                 in base64, and memload's busy load as test, four workers of
#                 1344 MiB in all, a third of it files on /data, touching
#                 their last 25%
#   counts DIR    each sigloop's rounds and SIGCHLDs taken, and its status
#                 if it ended; the busy load's last line and status
#   run DIR OUT ARG...
#                 memaccept's `accept.sh run ARG...` against the guest into
#                 OUT, with bkl/long drained every second on the guest into
#                 OUT/bkl-long.log, and the guest's console and sampler into
#                 OUT/serial.log and OUT/heap.log
#   down DIR      power the guest off, end the holder and remove DIR
#
# KERNEL names another kernel, as guest.sh takes it. The exit status is the
# verb's, accept.sh's for run, and 1 when a step failed.

set -u
[ $# -ge 2 ] || {
    echo "usage: i686.sh hold|up|in|loads|counts|run|down DIR [ARG...]" >&2
    exit 2
}
verb=$1
mkdir -p "$2"
S=$(cd "$2" && pwd)
shift 2
here=$(cd "$(dirname "$0")" && pwd)
GUEST=10.77.0.2
TAP_MAC=52:54:00:6d:61:01
KEY=$(pwd)/krffs/rach2_demo_ed25519

fail()
{
    echo "i686: $*" >&2
    exit 1
}

# ns CMD: CMD in the holder's namespaces, of users, the network and mounts,
# as the namespace's root, with this user's groups, kvm among them.
ns()
{
    [ -s "$S/ns.pid" ] && kill -0 "$(cat "$S/ns.pid")" 2> /dev/null || fail "no holder: run hold first"
    nsenter --preserve-credentials -U -n -m --wd="$PWD" -t "$(cat "$S/ns.pid")" "$@"
}

# g CMD: CMD as root on the guest, over the tap.
g()
{
    ns ssh -i "$KEY" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no "root@$GUEST" "$@"
}

case $verb in
    hold)
        rm -f "$S/stop" "$S/ns.pid"
        mkdir -p "$S/empty"
        # ssh refuses a file of its system's configuration whose owner, root,
        # has no number in the namespace, so an empty directory covers them.
        # shellcheck disable=SC2016 # the namespace's shell expands them
        exec unshare -rnm sh -c '
            mount --bind "$1/empty" /etc/ssh/ssh_config.d &&
                ip link set lo up && ip tuntap add dev tap0 mode tap &&
                ip addr add 10.77.0.1/24 dev tap0 && ip link set tap0 up || exit 1
            echo $$ > "$1/ns.pid"
            echo "i686: hold: namespace of pid $$, tap0 10.77.0.1/24"
            while [ ! -e "$1/stop" ]; do sleep 2; done
            echo "i686: hold: ended"' sh "$S"
        ;;
    up)
        [ ! -e "$S/g" ] || fail "$S/g exists: run down first"
        # The first card, QEMU's user network, carries guest.sh's own SSH;
        # the second, on the tap, the probes'. make runs here, outside the
        # namespace, where the testing host's admission can take it.
        make -s build/tools/image/mkmbr || fail "mkmbr did not build"
        sed -f "$here/../swap-runs/guest.sed" tools/lenovo/memaccept/guest.sh |
            sed "/make -s -C .*mkmbr/d
                s|format=raw\" -device ahci|format=raw,throttling.bps-write=${WRITE_BPS:-60000000}\" -device ahci|
                s|-device virtio-net-pci,netdev=n0|-device virtio-net-pci,netdev=n0,mac=52:54:00:12:34:56 -netdev tap,id=t0,ifname=tap0,script=no,downscript=no -device virtio-net-pci,netdev=t0,mac=$TAP_MAC -append \"rach2.ifaddr=52:54:00:12:34:56,10.0.2.15/24,10.0.2.2 rach2.ifaddr=$TAP_MAC,$GUEST/24\"|" \
                > "$S/guest.sh"
        grep -q 'throttling.bps-write' "$S/guest.sh" && grep -q 'ifname=tap0' "$S/guest.sh" &&
            ! grep -q 'make -s' "$S/guest.sh" ||
            fail "guest.sh's drive or network line has changed"
        ns env ARCH=i686 CPU=host,invtsc=on,avx512f=off,pku=off sh "$S/guest.sh" up "$S/g" 3583 4096 2222 4 ||
            fail "the guest did not start"
        ns ping -c 3 -i 0.2 "$GUEST" | tail -n 2
        g 'sh -s' < "$here/../swap-runs/prep.sh" || fail "prep.sh failed"
        echo "i686: up: host $(date +%s.%N | cut -c1-14), guest's uptime $(g 'cut -d" " -f1 /proc/uptime')"
        ;;
    in)
        ns env RACH2_MACHINE_ADDRESS=$GUEST RACH2_MACHINE_KEY="$KEY" "$@"
        ;;
    loads)
        # The root is read-only, so the children are links to BusyBox in
        # /data/t, which takes its applet from the name.
        m=vendor/musl/install
        sed 's|"/bin/date"|"/data/t/date"|; s|"/bin/sleep"|"/data/t/sleep"|' \
            "$here/../sigreturn-heap/sigloop.c" > "$S/sigloop.c"
        i686-elf-gcc -m32 -msse2 -static -nostdlib -nostartfiles -isystem $m/include -O2 -o "$S/sigloop" \
            $m/lib/crt1.o $m/lib/crti.o "$S/sigloop.c" $m/lib/libc.a \
            "$(i686-elf-gcc -m32 -print-libgcc-file-name)" $m/lib/crtn.o || fail "sigloop did not build"
        g 'mkdir -p /data/t && chown 1000:1000 /data/t && cat > /data/t/sigloop && chmod 755 /data/t/sigloop &&
            ln -sf /bin/busybox /data/t/date && ln -sf /bin/busybox /data/t/sleep && /data/t/date +%T' < "$S/sigloop" ||
            fail "sigloop could not be staged"
        for i in 1 2 3 4 5; do
            g "setsid sh -c 'busybox chpst -u test:test /data/t/sigloop /data/t/loop$i.count; echo \$? > /data/t/loop$i.status' > /dev/null 2>&1 < /dev/null &"
        done
        [ "${1:-}" = c1 ] || exit 0
        # memload is target.sh's copy, built static as the run builds it.
        g 'cat > /data/t/memload.c && cd /data/t && cc -O2 -static -o memload memload.c && chmod 755 memload' \
            < tools/lenovo/memaccept/memload.c || fail "memload did not build"
        g 'mkdir -p /run/cold && mount -t tmpfs -o size=720m cold /run/cold &&
            head -c 352321536 /dev/urandom > /run/cold/random && base64 /run/cold/random | head -c 264241152 > /run/cold/text &&
            du -sh /run/cold' || fail "the cold tmpfs failed"
        g "setsid sh -c 'busybox chpst -u test:test /data/t/memload load /data/t 1344 33 25 4 0 1900 0 > /data/t/load.out 2>&1; echo \$? > /data/t/load.status' > /dev/null 2>&1 < /dev/null &
            sleep 20; tail -n 2 /data/t/load.out; free -m"
        ;;
    counts)
        g 'for i in 1 2 3 4 5; do echo "loop$i $(cat /data/t/loop$i.count 2> /dev/null) status $(cat /data/t/loop$i.status 2> /dev/null || echo -)"; done
            [ ! -f /data/t/load.out ] || { tail -n 1 /data/t/load.out; echo "load status $(cat /data/t/load.status 2> /dev/null || echo -)"; }'
        ;;
    run)
        [ $# -ge 1 ] || fail "run needs OUT"
        out=$1
        shift
        mkdir -p "$out"
        g "grep -q ' /sys/kernel/debug ' /proc/mounts || mount -t debugfs debugfs /sys/kernel/debug
            echo 0 > /sys/kernel/debug/bkl/long && cd /data || exit 1
            setsid sh -c 'echo \$\$ > long.pid; echo -1000 > /proc/self/oom_score_adj
                while :; do cat /sys/kernel/debug/bkl/long; echo 0 > /sys/kernel/debug/bkl/long; sleep 1; done' \
                > long.log 2>&1 < /dev/null &
            sleep 2; kill -0 \$(cat long.pid)" || fail "bkl/long's drain did not start"
        echo "i686: run: host $(date +%s.%N | cut -c1-14), guest's uptime $(g 'cut -d" " -f1 /proc/uptime')" | tee "$out/clock.txt"
        ns sh tools/lenovo/memaccept/accept.sh run -k "$KEY" -o "$out" "$@" "$GUEST"
        rc=$?
        g 'kill $(cat /data/long.pid); cat /data/long.log' > "$out/bkl-long.log" ||
            echo "i686: bkl/long's records could not be fetched; they are in /data/long.log"
        g 'cat /data/heap.log' > "$out/heap.log" || echo "i686: the sampler's log could not be fetched"
        cp "$S/g/console.log" "$out/serial.log"
        exit $rc
        ;;
    down)
        [ ! -d "$S/g" ] || ns sh "$S/guest.sh" down "$S/g"
        : > "$S/stop"
        i=0
        while [ -s "$S/ns.pid" ] && kill -0 "$(cat "$S/ns.pid")" 2> /dev/null && [ $i -lt 10 ]; do
            sleep 1
            i=$((i + 1))
        done
        rm -rf "$S"
        ;;
    *)
        echo "usage: i686.sh hold|up|in|loads|counts|run|down DIR [ARG...]" >&2
        exit 2
        ;;
esac
