#!/bin/sh
# trial.sh STEP: the steps of task 6628's trial boot on the Lenovo, the
# memory list's acceptance on the milestone head's kernel with the list's
# settings for that boot, run from the task's worktree on the testing host or
# the Mac, with the Lenovo's lock taken for every step but qemu.
#
#   qemu      boot the trial kernel in QEMU, os-real's image, and run case 5
#   stage     check for no session of the owner's, the release's kernel in
#             both slots and room on /data; save the release's kernel, write
#             the 16 GiB swap file of zeros unless a partition is labelled
#             swap, copy the trial kernel, and arm one boot of it with a block
#             that keeps this boot's line less `rach2.noncq`, so that the
#             disk queues commands as the head's kernel does by default
#   reboot    reboot and wait up to 10 minutes for ssh
#   show      the running kernel, its line, its sessions and slots, swap and
#             mem_lock; the backlight and the volume to their lowest
#   settings  the list's settings for this boot (settings.sh)
#   run       the acceptance, all five cases (memaccept's accept.sh run),
#             with bkl/long drained every second on the machine; its last
#             line gives the writeback thread's longest hold of the big lock
#             of 16 ms or more, and the longest of any thread. Words after
#             `run` go to accept.sh before the machine, as `-w 600`
#   back      empty the menu and put the release's kernel in the candidate
#   commit    on the release booted as the candidate: end Weston, commit,
#             copy to the fallback, check both slots
#   after     case 4's last part, on the boot after the run's
#   clean     remove /data/trial/6628
#
# RACH2_MACHINE_ADDRESS and RACH2_MACHINE_KEY name the Lenovo and root's key
# there, from the environment or ~/.config/rach2/machine. RELEASE is the
# SHA-256 of the release's kernel in both slots, from the release record.
# Every step that touches the machine stops first, with status 3, when a
# session of the owner's is open; accept.sh and target.sh watch for one
# through the run. The exit status is 0 when the step passed and 1 when it
# did not.

set -u
here=$(cd "$(dirname "$0")" && pwd)
M=$(cd "$(git rev-parse --git-common-dir)/.." && pwd)
T=build/tmp/6628
K=build/x86_64/rach2/kernel
D=/data/trial/6628
RELEASE=${RELEASE:-b3f35e973a6084b049388a693b9a5320b2851fe15bff7fb8484c56e54dc8e126}
SWAP_GIB=16
B='b=$(command -v rach2-bootctl || echo bootctl);'

if [ -z "${RACH2_MACHINE_ADDRESS-}" ] && [ -f "$HOME/.config/rach2/machine" ]; then
    # shellcheck disable=SC1091 # the account's own settings
    . "$HOME/.config/rach2/machine"
fi
key=${RACH2_MACHINE_KEY:-$HOME/.ssh/id_ed25519_rach2_lenovo}
mkdir -p "$T"

fail()
{
    echo "trial: $*" >&2
    exit 1
}

# L CMD: run CMD as root on the Lenovo, bounded by ssh's keep-alive, which
# outlasts a login that waits 25 s for logind's scope.
L()
{
    [ -n "${RACH2_MACHINE_ADDRESS-}" ] || fail "RACH2_MACHINE_ADDRESS names no machine"
    ssh -i "$key" -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=5 \
        -o ServerAliveCountMax=12 -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
        -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" "$@"
}

# owner: stop with status 3 when the owner's account, numbered 1000, has a
# session that is not its user manager's.
owner()
{
    s=$(L "loginctl list-sessions --no-legend | awk '\$2 == 1000 && \$6 !~ /manager/'") ||
        fail "the machine did not answer"
    [ -z "$s" ] || {
        echo "trial: a session of the owner's is open, so the step stops here: $s"
        exit 3
    }
}

# slots [SAVE OUT]: both slots' kernels, which must be the release's.
slots()
{
    out=$(L "sh -s $*" < dev-log/92-apps/rtl8168-poll/slots.sh) || exit 1
    echo "$out"
    [ "$(echo "$out" | awk '$1 == "candidate" { print $3 }')" = "$RELEASE" ] &&
        [ "$(echo "$out" | awk '$1 == "fallback" { print $3 }')" = "$RELEASE" ] ||
        fail "the slots do not both hold the release's kernel, $RELEASE"
}

case ${1:-} in
qemu)
    [ -f "$K" ] || fail "no $K: make ARCH=x86_64 rach2 os-real-image first"
    rm -rf "$T/guest" "$T/qemu"
    port=$(python3 -c 'import socket; s = socket.socket(); s.bind(("127.0.0.1", 0)); print(s.getsockname()[1])')
    chmod 600 krffs/rach2_demo_ed25519
    KERNEL=$PWD/$K sh tools/lenovo/memaccept/guest.sh up "$T/guest" 2048 1024 "$port" || fail "the guest did not boot"
    sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -c 5 -k krffs/rach2_demo_ed25519 -p "$port" \
        -o "$T/qemu" 127.0.0.1
    sh tools/lenovo/memaccept/guest.sh down "$T/guest"
    grep -q '^memaccept: case 5 lock: ' "$T/qemu/case-5.txt" || fail "case 5 gave no verdict in QEMU"
    echo "trial: the trial kernel booted in QEMU and ran case 5"
    ;;
stage)
    owner
    L "cat /etc/rach2/release; mkdir -p $D && chmod a+x /data/trial $D" || exit 1
    slots candidate $D/release.kernel
    have=$(L "sha256sum $D/release.kernel" | cut -c 1-64)
    [ "$have" = "$RELEASE" ] || fail "the saved release kernel reads $have"
    want=$(sha256sum "$K" | cut -c 1-64)
    echo "trial: $(L "$B \$b status" | awk '$2 == "candidate:" && $3 == "first"'); trial kernel $(wc -c < "$K") bytes"
    # The swap file, written in GiB with a look for the owner between, and
    # taken up again where an earlier stage stopped; none when the disk has
    # a partition labelled swap, which settings.sh then takes.
    area=$(L "blkid -L swap 2> /dev/null")
    gib=$SWAP_GIB
    [ -z "$area" ] || {
        gib=0
        echo "trial: swap is $area, labelled swap, so no swap file is written"
    }
    size=$(L "stat -c %s $D/swapfile 2> /dev/null || echo 0") || fail "the machine did not answer"
    free=$(L "df -Pk /data | awk 'NR == 2 { print \$4 }'") || fail "the machine did not answer"
    need=$((gib ? (gib * 1048576 - size / 1024) + 8 * 1048576 : 8 * 1048576))
    [ "$free" -ge "$need" ] || fail "/data has $free KiB free; the swap file and the cases' files need $need"
    i=$((size / 1073741824))
    while [ $i -lt $gib ]; do
        owner
        L "dd if=/dev/zero of=$D/swapfile bs=1M count=1024 seek=$((i * 1024)) conv=notrunc 2> /dev/null" ||
            fail "the swap file's GiB $i was not written"
        i=$((i + 1))
    done
    [ "$gib" = 0 ] || L "chmod 600 $D/swapfile && sync && ls -l $D/swapfile && df -h /data | tail -n 1" || exit 1
    owner
    L "cat > $D/trial.kernel" < "$K" || exit 1
    have=$(L "sha256sum $D/trial.kernel" | cut -c 1-64)
    [ "$have" = "$want" ] || fail "the staged kernel reads $have, not $want"
    echo "trial: trial kernel $want"
    L "$B \$b kernel $D/trial.kernel && \$b status | grep -e saved_entry -e next_entry -e 'root image'" || exit 1
    L 'w=$(tr " " "\n" < /proc/cmdline | grep "^netconsole=" | tail -1); sh -s -- "$w" -rach2.noncq' \
        < dev-log/78-intel/78-20/candidate.sh | grep -v netconsole
    ;;
reboot)
    owner
    L 'sync; setsid sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &'
    echo "trial: reboot asked at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
    sleep 30
    start=$(date +%s)
    until L true 2> /dev/null; do
        [ $(($(date +%s) - start)) -lt 570 ] || fail "no answer 10 minutes after the reboot"
        sleep 10
    done
    echo "trial: answered at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
    ;;
show)
    L "cat /proc/version; uptime; loginctl list-sessions --no-legend
        tr ' ' '\n' < /proc/cmdline | grep -v -e '^netconsole=' -e '^ramoops'
        $B \$b status | grep -e saved_entry -e next_entry -e booted -e 'root image'
        pgrep -x weston || echo 'no weston'; cat /proc/swaps; grep -E '^(MemTotal|SwapTotal):' /proc/meminfo
        grep -q ' /sys/kernel/debug ' /proc/mounts && ls /sys/kernel/debug/mem_lock
        echo 1 > /sys/class/backlight/intel_backlight/brightness"
    # NixOS has no mixer(1), but python3 sets the kernel's master volume by
    # OSS's SOUND_MIXER_WRITE_VOLUME on /dev/mixer, as mixer(1) does.
    L 'if command -v mixer > /dev/null; then mixer vol 1
        elif [ -c /dev/mixer ] && command -v python3 > /dev/null; then
            python3 -c "import fcntl, struct; f = open(\"/dev/mixer\", \"rb\", buffering=0); print(\"mixer: vol\", struct.unpack(\"i\", fcntl.ioctl(f, 0xC0044D00, struct.pack(\"i\", 0x0101)))[0] & 255)"
        else echo "no mixer"; fi'
    ;;
settings)
    owner
    L "sh -s -- $D/swapfile" < "$here/settings.sh"
    ;;
run)
    owner
    out=$M/build/runs/memaccept-6628-$(date +%Y%m%dT%H%M%S)
    echo "$out" > "$T/out"
    L "grep -q ' /sys/kernel/debug ' /proc/mounts || mount -t debugfs debugfs /sys/kernel/debug
        echo 0 > /sys/kernel/debug/bkl/long && cd $D || exit 1
        setsid nohup sh -c 'echo \$\$ > long.pid; while :; do cat /sys/kernel/debug/bkl/long; echo 0 > /sys/kernel/debug/bkl/long; sleep 1; done' \
            > long.log 2>&1 < /dev/null &
        sleep 2; kill -0 \$(cat long.pid)" || fail "bkl/long's drain did not start"
    shift
    sh tools/lenovo/memaccept/accept.sh run -k "$key" -o "$out" "$@" "$RACH2_MACHINE_ADDRESS"
    rc=$?
    L "kill \$(cat $D/long.pid); cat $D/long.log" > "$out/bkl-long.log" ||
        echo "trial: bkl/long's records could not be fetched; they are in $D/long.log"
    # Each reading is a header, the holds' rows, `ticks` and the rows of
    # counts by place, whose second field is a name.
    awk '/^clock_us / { s = 1; next }
        /^(ticks|count) / { s = 0; next }
        s && $2 ~ /^[0-9]+$/ && NF >= 9 {
            if ($7 == "writeback" && $2 + 0 > wb) wb = $2 + 0
            if ($2 + 0 > m) { m = $2 + 0; c = $7 }
        }
        END {
            printf "trial: bkl/long: the writeback thread'"'"'s longest hold %s; the longest of any, %s\n",
                wb ? wb " us" : "none of 16 ms or more", m ? m " us by " c : "none of 16 ms or more"
        }' "$out/bkl-long.log" | tee -a "$out/summary.txt"
    exit $rc
    ;;
after)
    [ -s "$T/out" ] || fail "no run's records named in $T/out"
    sh tools/lenovo/memaccept/accept.sh after -k "$key" "$(cat "$T/out")" "$RACH2_MACHINE_ADDRESS"
    ;;
back)
    owner
    L "printf '# empty\n' > /dev/shm/empty.cfg && $B \$b config /dev/shm/empty.cfg &&
        sha256sum $D/release.kernel && \$b kernel $D/release.kernel &&
        \$b status | grep -e saved_entry -e next_entry -e 'root image'"
    ;;
commit)
    owner
    L 'i=0; until p=$(pgrep -x weston); do i=$((i + 1)); [ $i -ge 60 ] && exit 0; sleep 1; done; kill -TERM -- -$(ps -o pgid= -p $p | tr -d " ")'
    L "sleep 2; pgrep -x weston && echo 'trial: weston still runs'
        command -v rach2-generation > /dev/null && rach2-generation status | head -6
        $B \$b commit && \$b fallback" || exit 1
    slots
    L 'cat /etc/rach2/release; cat /proc/version'
    echo "trial: both slots hold the release's kernel"
    ;;
clean)
    L "swapoff $D/swapfile 2> /dev/null; rm -rf $D && ls -la /data/trial"
    ;;
*)
    echo "usage: trial.sh qemu|stage|reboot|show|settings|run|back|commit|after|clean" >&2
    exit 2
    ;;
esac
