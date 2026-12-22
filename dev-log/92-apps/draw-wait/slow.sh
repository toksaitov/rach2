#!/bin/sh
# slow.sh: desktop guests with processors about as slow as the LENOVO's, and
# rounds beside gemforce in them, of newbuf (task 6802) or of the remote
# desktop's pictures (task 6804).
#
# Usage: slow.sh disk DIR
#        slow.sh boot DIR GUEST:KERNEL...
#        slow.sh rounds DIR COUNT SECONDS GUEST...
#        slow.sh pictures DIR COUNT SECONDS GUEST...
#        slow.sh stop DIR GUEST...
#
# From the repository's root on the testing host, with DIR a whole path under
# build/tmp. `disk` makes DIR/one.disk of build/nix/rdp/xfce.disk, which `make
# ARCH=x86_64 build/nix/rdp/xfce.disk` builds, with 16 GiB of swap behind the
# system on the one AHCI disk, as on the LENOVO. `boot` starts each GUEST with
# its KERNEL, 8 GiB of memory given at the start, the kernel's fake i915 and the
# disk's writes held to BPS bytes a second, 60000000 unless the environment
# says otherwise, and then holds the whole of QEMU to CAP of one processor, 70%,
# by a scope of the user's systemd. The desktop's compositor and encoder draw on
# the fake i915, whose pictures are blank and whose buffers are real. `rounds` needs DIR/bin with
# static newbuf, gemforce and memload; each round fills 2 GiB of a tmpfs and
# runs newbuf with 64, 280 and 975 pages beside gemforce for SECONDS, in all
# guests at once, into DIR/rounds-GUEST.log. `pictures` needs DIR/bin with what
# gaps.py names, and build/nix/rdp/rdp-probe; it runs gaps.py in all guests at
# once, into DIR/pictures-GUEST, which must not exist, and then waits.py. Task
# 6804 ran it with CAP=300% and BPS=20000000.
#
# A round whose line `swapped out N pages` has a small N never came short of
# memory and says nothing. The cap also stops a processor that holds a lock, so
# the times are the guest's and not the LENOVO's: compare kernels, side by side.
# The exit status is 0, 1 when a step failed, or 2 for a wrong usage.
set -u
[ $# -ge 2 ] || { sed -n 's/^# Usage: /usage: /p; s/^#        slow/       slow/p' "$0" >&2; exit 2; }
verb=$1 dir=$2
shift 2

# in_guest GUEST COMMAND: run COMMAND as root in GUEST.
in_guest()
{
    ssh -F none -o BatchMode=yes -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null \
        -o LogLevel=ERROR -i "$dir/$1/key" -p "$(cat "$dir/$1/port")" root@127.0.0.1 "$2"
}

case $verb in
disk)
    cp --sparse=always build/nix/rdp/xfce.disk "$dir/one.disk" && truncate -s 32770M "$dir/one.disk" &&
        sfdisk -q --relocate gpt-bak-std "$dir/one.disk" &&
        echo "size=33554432, type=swap" | sfdisk -q --append "$dir/one.disk" || exit 1
    start=$(sfdisk -q -l -o Start "$dir/one.disk" | tail -n 1 | tr -d ' ')
    mkswap -q -L swap -o $((start * 512)) "$dir/one.disk" 16777216
    ;;
boot)
    # The copy is outside its directory, so it is told the repository's root.
    sed "s|^repo=.*|repo='$PWD'|; s|-drive file=disk.qcow2,format=qcow2,if=virtio|-drive file=disk.qcow2,format=qcow2,if=none,id=d0,throttling.bps-write=${BPS:-60000000} -device ahci,id=ahci0 -device ide-hd,drive=d0,bus=ahci0.0|" \
        tests/system/installed-desktop/run.sh > "$dir/run.sh"
    grep -q 'bus=ahci0.0' "$dir/run.sh" || { echo "slow: run.sh's drive line has changed" >&2; exit 1; }
    for pair; do
        (
            g=${pair%%:*}
            mkdir -p "$dir/$g"
            RACH2_DESKTOP=$dir/$g RACH2_DESKTOP_DISK=$dir/one.disk RACH2_DESKTOP_MEMORY=8G \
                RACH2_DESKTOP_KERNEL=${pair#*:} RACH2_DESKTOP_DEVICES="-mem-prealloc -device edu" \
                systemd-run --user --scope --quiet --unit="slow-$g" sh "$dir/run.sh" start rach2.i915fake \
                > "$dir/$g.log" 2>&1 || { echo "slow: $g: no boot: see $dir/$g.log" >&2; exit 1; }
            in_guest "$g" 'grep -q disk0p2 /proc/swaps || swapon -p 10 /dev/disk0p2
                d=/run/systemd/system/rdpd.service.d; mkdir -p $d
                printf "[Service]\nEnvironment=RDP_RENDER_NODE=/dev/dri/renderD128\nSupplementaryGroups=render\n" > $d/gpu.conf
                systemctl daemon-reload; systemctl restart rdpd'
            systemctl --user set-property --runtime "slow-$g.scope" CPUQuota=${CAP:-70%} CPUQuotaPeriodSec=4ms
        ) &
        pids="${pids:-} $!"
    done
    for pid in ${pids:-}; do wait "$pid" || failed=1; done
    exit "${failed:-0}"
    ;;
rounds)
    [ $# -ge 3 ] || exit 2
    count=$1 seconds=$2
    shift 2
    for g; do
        (
            tar -C "$dir/bin" -cf - newbuf gemforce memload | in_guest "$g" 'mkdir -p /run/b/fill && tar -xf - -C /run/b'
            in_guest "$g" "cd /run/b; out() { awk '/^pswpout/ { print \$2 }' /proc/vmstat; }
                for r in \$(seq $count); do dmesg -C; a=\$(out)
                mount -t tmpfs -o size=2100m tmpfs fill; ./memload fill fill/file 2030 1 > /dev/null
                for p in 64 280 975; do ./newbuf $seconds \$p > n\$p & done
                sleep 1; ./gemforce $((seconds - 3)) 2048 > gf; wait
                echo \"round \$r: swapped out \$((\$(out) - a)) pages\"
                cat n64 n280 n975; grep longest gf; dmesg | grep 'i915\|oom:'; umount fill; done" > "$dir/rounds-$g.log" 2>&1
        ) &
    done
    wait
    ;;
pictures)
    [ $# -ge 3 ] || exit 2
    count=$1 seconds=$2
    shift 2
    here=dev-log/92-apps/draw-wait
    for g; do
        python3 -I "$here/gaps.py" "$dir/pictures-$g" "$PWD/build/nix/rdp/rdp-probe" "$dir/bin" \
            "$(cat "$dir/$g/port")" "$dir/$g/key" "$seconds" "$count" > "$dir/pictures-$g.log" 2>&1 &
        pids="${pids:-} $!"
    done
    for pid in ${pids:-}; do wait "$pid" || failed=1; done
    for g; do
        grep 'round\|quiet:\|FAIL' "$dir/pictures-$g.log"
        python3 -I "$here/waits.py" "$dir/pictures-$g"
    done
    exit "${failed:-0}"
    ;;
stop)
    for g; do RACH2_DESKTOP=$dir/$g sh "$dir/run.sh" stop & done
    wait
    ;;
*)
    exec sh "$0"
    ;;
esac
