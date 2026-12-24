#!/usr/bin/env bash
# trial.sh: check KVM, vhost-net and the files of VFIO on the installed system,
# in about a minute, before that system is installed for good.
#
# Usage: trial.sh
#
# Run it as root over ssh, from the directory that mktrial.sh made. It uses the
# system's own QEMU and starts two guests at once, each of two processors, with
# a disk in memory and a card on a tap through vhost-net. The first, on the
# kernel's interrupt controllers, sums memory on both processors, writes and
# reads its disk, answers the host and is sent and sends 16 MiB, and powers
# off. The second, with QEMU's own IOAPIC and PIT, is killed under its load
# while the first works. No function of the machine is given to a guest: only
# vfiomusl looks at VFIO, which opens the container and each group and binds
# nothing.
#
# It prints `virt: ok: WHAT` or `virt: fail: WHAT` for each check, some
# `virt: note:` lines, and last `virt: result: pass`, `fail: N checks` or
# `stopped: WHY`. It ends at once when an account of a person signs in or a key
# of the machine's keyboards is pressed, and does not begin while such an
# account is signed in or another virtual machine runs. However it ends, its
# guests are killed, its disks removed, and the counts of KVM and VFIO and the
# kernel's log judged.
#
# It writes only under /run/virt-trial, in memory, where its lines, the guests'
# consoles, QEMU's messages and the kernel's new lines stay until the next run
# or boot. The taps and their addresses are in a network namespace of its own,
# which no other program sees and which ends with it.
#
# The exit status is 0 on a pass, 1 on a failure, 2 for a wrong use and 3 when
# it was stopped for a person.
set -u
export LC_ALL=C PATH=/run/current-system/sw/bin:$PATH
[ $# -eq 0 ] || { echo 'usage: trial.sh' >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo 'virt: root is needed' >&2; exit 2; }
if [ "${VIRT_TRIAL:-}" != inside ]; then
    VIRT_TRIAL=inside exec unshare -n "$BASH" "$0"
fi
cd "$(dirname "$0")" || exit 2
# The removals below name this directory in full, so that no unset name can
# lead one of them elsewhere.
out=/run/virt-trial
limit=240 # seconds, after which the check ends as failed
load=12   # seconds of the first guest's load
failed=0 stopped='' pids=''
declare -A pid status

say() { printf 'virt: %s\n' "$*" | tee -a "$out/lines" 2> /dev/null; }
ok() { say "ok: $*"; }
bad()
{
    failed=$((failed + 1))
    say "fail: $*"
}

# someone: say why a person has the machine now, or nothing. A session whose
# person has signed out is `closing` while a program of it still runs.
someone()
{
    local list id state f
    list=$(loginctl list-sessions --no-legend --no-pager) || { echo 'logind does not answer'; return; }
    for id in $(printf '%s\n' "$list" | awk '$2 >= 1000 && $2 < 60000 { print $1 }'); do
        state=$(loginctl show-session "$id" -p Class -p State 2> /dev/null)
        case $state in
            *State=closing*) ;;
            *Class=user*) echo 'somebody is signed in'; return ;;
        esac
    done
    for f in "$out"/key.*; do
        [ ! -s "$f" ] || { echo 'a key was pressed'; return; }
    done
}

# tick: half a second's wait, which ends the check for a person or at its limit.
tick()
{
    stopped=$(someone)
    [ -z "$stopped" ] || exit 3
    [ "$SECONDS" -lt "$limit" ] || { bad "not done after $limit s"; exit 1; }
    sleep 0.5
}

# counts: what lives of KVM and VFIO, and the free interrupt vectors, on a line.
counts()
{
    awk '$1 ~ /^(kvm_(vms|vcpus|slots|tdp_pages|run_mappings|gpa_maps|gpa_map_pages)|vfio_[a-z_]+|msi_vectors_free)$/ {
        printf "%s%s %s", n++ ? ", " : "", $1, $2 }' /proc/stat
}
count() { awk -v n="$1" '$1 == n { print $2 }' /proc/stat; }
faults() { echo "$(count iommu_dma_faults) of DMA, $(count iommu_irq_faults) of interrupts"; }

# told NAME WHAT: the values of its last whole line `guest: WHAT: VALUES`.
told() { tr -d '\r' < "$out/$1.console" 2> /dev/null | sed -n "s/^guest: $2: \(.*\)/\1/p" | tail -n 1; }

# runs NAME: whether the guest's QEMU lives.
runs()
{
    [ -n "${pid[$1]:-}" ] && [ -d "/proc/${pid[$1]}" ] &&
        ! grep -q '^State:.Z' "/proc/${pid[$1]}/status" 2> /dev/null
}

# reap NAME: wait 10 s at most for the guest's QEMU, which has ended or was
# killed, and keep its exit status. One stuck in the kernel is named and left.
reap()
{
    local n=0
    while runs "$1"; do
        n=$((n + 1))
        if [ $n -gt 100 ]; then
            bad "$1: QEMU has not ended in 10 s, in $(cat "/proc/${pid[$1]}/wchan")"
            return 1
        fi
        sleep 0.1
    done
    wait "${pid[$1]}" 2> /dev/null
    status[$1]=$?
    unset "pid[$1]"
}

# guest NAME NET CHIP LOAD: start one; its card is NET.2, on the tap NAME of the
# address NET.1.
guest()
{
    truncate -s 64M "$out/$1.disk"
    : > "$out/$1.console"
    qemu-system-x86_64 -name "$1" -nodefaults -no-reboot -display none -machine q35 \
        -accel "kvm,kernel-irqchip=$3" -cpu host -smp 2 -m 384 -kernel vmlinuz -initrd initrd \
        -append "console=ttyS0 loglevel=5 panic=-1 trial.net=$2.2:$2.1 trial.mib=48 trial.load=$4" \
        -serial "file:$out/$1.console" -drive "file=$out/$1.disk,format=raw,if=virtio" \
        -netdev "tap,id=n,ifname=$1,script=no,downscript=no,vhost=on" \
        -device virtio-net-pci,netdev=n,romfile= > "$out/$1.qemu" 2>&1 < /dev/null &
    pid[$1]=$!
    until ip link show "$1" > /dev/null 2>&1; do
        runs "$1" || { bad "$1: QEMU ended at its start: $(tail -n 1 "$out/$1.qemu")"; exit 1; }
        tick
    done
    if ! ip addr add "$2.1/24" dev "$1" || ! ip link set "$1" up; then
        bad "$1: the tap took no address"
        exit 1
    fi
}

# until_told NAME WHAT: wait until the guest has printed WHAT.
until_told()
{
    while [ -z "$(told "$1" "$2")" ]; do
        runs "$1" || { bad "$1: QEMU ended before the guest told '$2': $(tail -n 1 "$out/$1.qemu")"; exit 1; }
        tick
    done
}

# leave: end the guests and what else runs, remove the disks, and judge what is
# left of KVM and of VFIO and what the kernel's log gained.
# shellcheck disable=SC2329 # the trap runs it
leave()
{
    local name n=0 after
    trap '' HUP INT TERM
    trap - EXIT
    for name in "${!pid[@]}"; do
        kill -KILL "${pid[$name]}" 2> /dev/null
        reap "$name"
    done
    # shellcheck disable=SC2086 # a list of words
    [ -z "$pids" ] || kill $pids 2> /dev/null
    rm -f /run/virt-trial/virt0.disk /run/virt-trial/virt1.disk /run/virt-trial/sent /run/virt-trial/got \
        /run/virt-trial/key.*
    while after=$(counts) && [ "$after" != "$before" ] && [ $n -lt 20 ]; do
        n=$((n + 1))
        sleep 0.5
    done
    if [ "$after" = "$before" ]; then
        ok "counts: as before: $after"
    else
        bad "counts: now $after; before $before"
    fi
    if [ "$(faults)" = "$faulted" ]; then
        ok "iommu: no new fault: $faulted"
    else
        bad "iommu: faults now $(faults); before $faulted"
    fi
    dmesg -x > "$out/dmesg.after"
    awk 'NR == FNR { had[$0]; next } !($0 in had)' "$out/dmesg.before" "$out/dmesg.after" > "$out/dmesg.new"
    head -n 1 "$out/dmesg.after" | grep -q -x -F -f - "$out/dmesg.before" ||
        say "note: the kernel's log has dropped lines, so it may lack some of this check's"
    # The second guest's kill ends its memory under vhost-net, which says so.
    grep -E '^[a-z]+ *:(emerg|alert|crit|err) |^[a-z]+ *:warn .*(kvm|vfio|vtd|vhost|tap|watchdog)|lockdep|BUG|blocked for more' \
        "$out/dmesg.new" | grep -v "vhost-net: stopped: the owner's address space ended" > "$out/dmesg.bad"
    if [ -s "$out/dmesg.bad" ]; then
        bad "log: $(wc -l < "$out/dmesg.bad") of $(wc -l < "$out/dmesg.new") new lines tell of a fault"
        sed 's/^/virt: log: /' "$out/dmesg.bad"
    else
        ok "log: $(wc -l < "$out/dmesg.new") new lines, none of a fault"
    fi
    say "note: $SECONDS s; the evidence is in $out"
    if [ -n "$stopped" ]; then
        say "result: stopped: $stopped"
        exit 3
    fi
    [ "$failed" = 0 ] || { say "result: fail: $failed checks"; exit 1; }
    say 'result: pass'
    exit 0
}

[ "$(stat -f -c %T /run)" = tmpfs ] || { echo 'virt: result: fail: /run is not in memory'; exit 1; }
[ "$(count kvm_vms)" = 0 ] || { echo 'virt: result: fail: a virtual machine runs, or the kernel has no KVM'; exit 1; }
rm -rf /run/virt-trial
mkdir -m 700 "$out" || exit 1
export TMPDIR=$out
stopped=$(someone)
[ -z "$stopped" ] || { say "result: stopped: $stopped"; exit 3; }
sha256sum --quiet -c SHA256SUMS || { say 'result: fail: the files are not those that mktrial.sh made'; exit 1; }
dmesg -x > "$out/dmesg.before"
before=$(counts)
faulted=$(faults)
exits=$(count kvm_exits)
trap leave EXIT
trap 'bad "ended by a signal"; exit 1' HUP INT TERM
trap : PIPE

n=0
for d in /dev/input/by-path/*-event-kbd; do
    [ -c "$d" ] || continue
    n=$((n + 1))
    dd if="$d" of="$out/key.$n" bs=4096 count=1 2> /dev/null &
    pids="$pids $!"
done
say "note: kernel $(uname -r), $(qemu-system-x86_64 --version | head -n 1), $n keyboards watched"
if [ -d /sys/module/kvm_intel ]; then
    ok 'backend: VMX'
elif [ -d /sys/module/kvm_amd ]; then
    ok 'backend: SVM'
else
    bad 'backend: neither kvm_intel nor kvm_amd is there'
fi
line=$(./vfiomusl 2>&1)
case $line in
    'VFIOMUSL OK'*) ok "vfio: $line, and nothing given to a guest" ;;
    *) bad "vfio: $line" ;;
esac

guest virt0 10.69.57 on "$load"
guest virt1 10.69.58 split 0
until_told virt0 ports
dd if=/dev/urandom of="$out/sent" bs=1M count=16 2> /dev/null
# Each stream is tried again until the guest listens.
{
    until exec 4<> /dev/tcp/10.69.57.2/5001; do sleep 0.2; done
    cat "$out/sent" >&4
} 2> /dev/null &
pids="$pids $!"
{
    until exec 5<> /dev/tcp/10.69.57.2/5002; do sleep 0.2; done
    cat <&5 > "$out/got"
} 2> /dev/null &
pids="$pids $!"

until_told virt1 held
until [ "$(told virt1 held)" -ge 5 ]; do
    runs virt1 || { bad "virt1: QEMU ended by itself: $(tail -n 1 "$out/virt1.qemu")"; exit 1; }
    tick
done
live="$(count kvm_vms) machines and $(count kvm_vcpus) processors"
if runs virt0 && [ "$live" = '2 machines and 4 processors' ]; then
    ok "two guests: $live at once"
else
    bad "two guests: $live"
fi
kill -KILL "${pid[virt1]}"
reap virt1 || exit 1
n=0
until [ "$(count kvm_vms) $(count kvm_vcpus)" = '1 2' ] || [ $n -ge 20 ]; do
    n=$((n + 1))
    tick
done
live="$(count kvm_vms) machines and $(count kvm_vcpus) processors"
if runs virt0 && [ "$live" = '1 machines and 2 processors' ]; then
    ok "killed guest: gone after $(told virt1 held) rounds on its disk, and the other goes on"
else
    bad "killed guest: $live are left"
fi

while runs virt0; do tick; done
reap virt0
if [ "${status[virt0]}" = 0 ]; then
    ok 'first guest: powered off, and QEMU ended with 0'
else
    bad "first guest: QEMU ended with ${status[virt0]}: $(tail -n 1 "$out/virt0.qemu")"
fi
line=$(told virt0 processors)
case $line in '2, clock kvm-clock') ok "processors: $line" ;; *) bad "processors: ${line:-not told}" ;; esac
line=$(told virt0 rounds)
case $line in
    [1-9]*' and '[1-9]*) ok "load: $line rounds of 8 MiB on the two processors" ;;
    *) bad "load: ${line:-not told}" ;;
esac
line=$(told virt0 disk)
read -r wrote _ got _ <<< "$line"
if [ ${#wrote} = 64 ] && [ "$wrote" = "$got" ]; then
    ok 'disk: 48 MiB read back as written'
else
    bad "disk: ${line:-not told}"
fi
line=$(told virt0 ping)
case $line in
    "$((load * 20)) sent, $((load * 20)) answered") ok "ping: $line" ;;
    *) bad "ping: ${line:-not told}" ;;
esac
sum() { sha256sum < "$1" | cut -c 1-64; }
if [ "$(told virt0 came)" = "$(sum "$out/sent")" ] && [ "$(told virt0 goes)" = "$(sum "$out/got")" ]; then
    ok 'network: 16 MiB came whole each way through vhost-net'
else
    bad "network: to the guest $(sum "$out/sent"), there $(told virt0 came); from it $(told virt0 goes), here $(sum "$out/got")"
fi
line=$(told virt0 end)
case $line in 0\ *) ok "guest's log: $line" ;; *) bad "guest's log: ${line:-not told}" ;; esac
ok "exits: $(($(count kvm_exits) - exits)) from the guests to the kernel"
