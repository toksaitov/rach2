#!/bin/sh
# step.sh VERB: task 6703's trial of the AHCI driver's queued commands (task
# 6663) on the Lenovo, in the window of the owner's update, which installs the
# milestone head and boots it with rach2.noncq. The manager runs it on MAC,
# from a worktree of the milestone head, with the Lenovo's lock taken, in
# this order; ../ncq-trial.md gives what each must show and how long it takes.
#
#   show      the lock held, and the committed system as the update left it:
#             its line has rach2.noncq and the driver used no NCQ, the
#             candidate is the saved default with no trial or check armed,
#             both slots hold one kernel, /data is entry DATA with room for
#             the soak; what later verbs compare is kept in build/tmp/6703-step
#   arm       stage a block in the menu that boots the same kernel and root
#             once with this boot's line less rach2.noncq, and arm one trial
#             of the candidate (machine.sh arm); words after `arm` go on the
#             trial's line, for a dry run's failure on purpose
#   reboot [WORD]
#             reboot, wait up to 10 minutes for ssh, and fail unless the new
#             boot's line has WORD; on the installed system, wait for its
#             boot to end
#   ncq       on the trial boot: no rach2.noncq, the trial consumed, the
#             driver's `NCQ, D commands at once`, queued commands taken with
#             no error or quarantine, and no fault in the kernel's log
#   safe      ahcisafe's writers with no fault, then every block read back
#             twice (ncqcheck.py write, verify), and the log again
#   soak      4 GiB written, fdatasync'd and read back twice with O_DIRECT,
#             removed on every exit path (ncqcheck.py soak), and the log again
#   back      take the trial's block out of the menu (machine.sh disarm);
#             then `reboot rach2.noncq`
#   after     on the committed system again: rach2.noncq, no NCQ, the boot
#             passed its checks, and the writers' blocks read back once more,
#             one command at a time
#   fsck      boot recovery once, find the disk by its serial with nothing of
#             it mounted, run `e2fsck -fn` on entries DATA and ROOT, both
#             status 0, and boot back to the committed system; any other
#             status leaves the machine in recovery for the owner's decision
#   final     both slots as before, nothing armed, the menu as before the
#             arm, the same generation running, and /data/trial/6703 removed,
#             and /data/trial when the step made it
#   clean     remove /data/trial/6703, on any boot of the installed system
#
# RACH2_MACHINE_ADDRESS, RACH2_MACHINE_PORT and RACH2_MACHINE_KEY name the
# machine, 192.168.0.106 and 22 unless given, and root's key there,
# ~/.ssh/rach2-machine unless given. DATA and ROOT, 6 and 3 unless given, are
# the entries of the data partition and of the GNU root. Every verb that
# touches the machine first ends with status 3 when a session of the owner's
# is open, and ncqcheck.py looks for one every 5 s through `safe` and `soak`.
# The exit status is 0 when the verb passed, 1 when it did not, 2 for a wrong
# use and 3 when the owner signed in.

set -u
here=$(cd "$(dirname "$0")" && pwd)
S=build/tmp/6703-step
D=/data/trial/6703
DATA=${DATA:-6}
ROOT=${ROOT:-3}
ADDRESS=${RACH2_MACHINE_ADDRESS:-192.168.0.106}
PORT=${RACH2_MACHINE_PORT:-22}
key=${RACH2_MACHINE_KEY:-$HOME/.ssh/rach2-machine}
# shellcheck disable=SC2016 # the machine's shell expands it
B='b=$(command -v rach2-bootctl || echo bootctl);'
# The kernel's log of this boot, from its ring or else from the journal.
KLOG='{ dmesg 2> /dev/null || journalctl -k -b -o cat --no-pager; }'
# The lines of the driver and the request pool that tell of a fault, and the
# lockup detectors' and the hung task check's.
FAULTS='ahci: (port [0-9]+: (a command failed|command 0x|queued command|limiting the link)|refused|unusable)|block: (request overdue|request deadline: [0-9]+ slots|device stalled|request pool stalled|completion dropped|late answer|late completion)|BUG: soft lockup|hard LOCKUP|blocked for more than [0-9]+ seconds|kernel exception'
mkdir -p "$S"
started=$(date +%s)

fail()
{
    echo "step: $*" >&2
    exit 1
}

say()
{
    echo "step: $*"
}

# L CMD: run CMD as root on the machine, bounded by ssh's keep-alive. Each
# boot, recovery's among them, makes new host keys, so none is kept.
L()
{
    ssh -i "$key" -p "$PORT" -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=5 \
        -o ServerAliveCountMax=12 -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
        -o StrictHostKeyChecking=no "root@$ADDRESS" "$@"
}

# owner: stop with status 3 while a session of the owner's account, 1000,
# other than its user manager's, is open; `who` in recovery.
owner()
{
    s=$(L "if command -v loginctl > /dev/null; then
            loginctl list-sessions --no-legend | awk '\$2 == 1000 && \$6 !~ /manager/'
        else who; fi") || fail "the machine did not answer"
    [ -z "$s" ] || {
        say "a session of the owner's is open, so the step stops here: $s"
        exit 3
    }
}

# has WORD: whether this boot's line has WORD.
has()
{
    L "tr ' ' '\n' < /proc/cmdline | grep -Fqx -e '$1'"
}

# status: `bootctl status` and the lines judged of it.
status()
{
    L "$B \$b status" > "$S/status" || fail "bootctl status failed"
    grep -e saved_entry -e next_entry -e booted -e recordfail -e 'root image' -e "recovery's check" \
        -e 'trial root' -e rach2_fsck "$S/status"
}

# committed: fail unless the status is that of the committed candidate with
# nothing armed.
committed()
{
    status
    grep -qx 'bootctl: saved_entry: candidate' "$S/status" || fail "the saved default is not the candidate"
    grep -Eq '^bootctl: next_entry: (empty|absent)' "$S/status" || fail "a trial is armed"
    grep -q '^bootctl: booted: candidate' "$S/status" || fail "the machine did not boot the candidate"
    ! grep -q -e "^bootctl: recovery's check" -e '^bootctl: trial root' -e '^bootctl: rach2_fsck' "$S/status" ||
        fail "a check or a trial root is armed"
}

# passed SECONDS: wait up to SECONDS for this boot to pass its checks, which
# clears the mark its menu entry set (`recordfail`).
passed()
{
    i=0
    until status > /dev/null && grep -qx 'bootctl: recordfail: absent' "$S/status"; do
        i=$((i + 5))
        [ $i -lt "$1" ] || fail "the boot did not pass its checks in $1 s: $(cat "$S/status")"
        sleep 5
    done
}

# slots: print both slots' NAME SIZE SHA256 and fail unless they hold one
# kernel, the one `show` read when `before` is there.
slots()
{
    out=$(L 'sh -s' < "$here/../rtl8168-poll/slots.sh") || fail "the slots did not read"
    echo "$out"
    c=$(echo "$out" | awk '$1 == "candidate" { print $3 }')
    f=$(echo "$out" | awk '$1 == "fallback" { print $3 }')
    [ -n "$c" ] && [ "$c" = "$f" ] || fail "the slots do not hold one kernel"
    [ ! -s "$S/kernel" ] || [ "$(cat "$S/kernel")" = "$c" ] || fail "the slots no longer hold $(cat "$S/kernel")"
}

# driver WANT: the driver's line of each port, which must match WANT.
driver()
{
    L "$KLOG | grep -E 'ahci: (port [0-9]+: (NCQ|[0-9]+ sectors)|interrupts)'" | tee "$S/driver" ||
        fail "the kernel's log has no line of the driver"
    grep -Eq "$1" "$S/driver" || fail "the driver's lines do not say: $1"
}

# counters: /proc/disk's counters.
counters()
{
    L 'grep -E "^disk-(commands|flushes|queued|quarantines|overlaps|drains)" /proc/disk' | tee "$S/counters" ||
        fail "/proc/disk did not read"
}

# faults: fail when the kernel's log of this boot tells of a fault of the
# disk, which the line names.
faults()
{
    L "$KLOG | grep -E '$FAULTS'" > "$S/faults"
    [ ! -s "$S/faults" ] || {
        cat "$S/faults"
        fail "the kernel's log tells of a fault"
    }
    say "no fault of the disk in the kernel's log"
}

# check VERB: ncqcheck.py VERB on the machine.
check()
{
    L "python3 - $1 $D ${2:-}" < "$here/ncqcheck.py"
}

took()
{
    say "$1 took $(($(date +%s) - started)) s"
}

case ${1:-} in
show)
    owner
    L 'cat /data/rach2-lock/holder' || fail "the Lenovo's lock is not held; take it first"
    L 'cat /etc/rach2/release; uptime; tr " " "\n" < /proc/cmdline | grep -v -e ^ramoops -e ^netconsole'
    has rach2.noncq || fail "the line has no rach2.noncq"
    has rach2.slot=candidate || fail "the machine did not boot the candidate"
    committed
    grep -qx 'bootctl: recordfail: absent' "$S/status" || fail "this boot has not passed its checks"
    rm -f "$S/kernel"
    slots > "$S/slots" || exit 1
    cat "$S/slots"
    awk '$1 == "candidate" { print $3 }' "$S/slots" > "$S/kernel"
    driver 'NCQ not used: rach2.noncq'
    counters
    L 'grep -E "^(identity|part) " /proc/disk; grep " /data " /proc/mounts; df -Pk /data | tail -n 1' > "$S/disk" ||
        fail "the disk did not read"
    cat "$S/disk"
    disk=$(awk '$2 == "/data" { print $1 }' "$S/disk")
    case $disk in
        /dev/disk[0-9]p$DATA | /dev/disk[0-9][0-9]p$DATA) ;;
        *) fail "/data is $disk, not entry $DATA of a disk" ;;
    esac
    n=${disk#/dev/disk}
    n=${n%p*}
    echo "$n" > "$S/n"
    awk -v n="$n" '$1 == "identity" && $2 == n' "$S/disk" > "$S/identity"
    [ -s "$S/identity" ] || fail "/proc/disk has no identity of disk $n"
    for e in "$DATA" "$ROOT"; do
        awk -v n="$n" -v e="$e" '$1 == "part" && $2 == n && $3 == e { print $1, $2, $3, $4, $5 }' "$S/disk" > "$S/part$e"
        [ -s "$S/part$e" ] || fail "disk $n has no entry $e"
    done
    free=$(awk '$6 == "/data" { print $4 }' "$S/disk")
    [ "${free:-0}" -ge 8388608 ] || fail "/data has ${free:-no} KiB free; the soak needs 8 GiB"
    L "sh -s menu" < "$here/machine.sh" > "$S/menu" || fail "the menu slot did not read"
    ! grep -q multiboot "$S/menu" || fail "the menu slot already boots something: $(cat "$S/menu")"
    L 'rach2-generation status' > "$S/generation" || fail "rach2-generation status failed"
    sed -n 's/^running: //p' "$S/generation" > "$S/running"
    cat "$S/generation"
    [ -s "$S/running" ] || fail "rach2-generation names no running generation"
    L "test ! -e $D" || fail "$D is there from an earlier step; run clean"
    if L 'test -d /data/trial'; then echo there; else echo absent; fi > "$S/trial"
    say "the committed system is as the update left it; kernel $(cat "$S/kernel"), disk $n by serial $(awk '{ print $NF }' "$S/identity")"
    ;;
arm)
    owner
    [ -s "$S/kernel" ] || fail "no record of show; run show first"
    shift
    has rach2.noncq || fail "the line has no rach2.noncq"
    L "sh -s arm $*" < "$here/machine.sh" || fail "the trial was not armed"
    status
    grep -qx 'bootctl: next_entry: candidate' "$S/status" || fail "the trial is not armed"
    grep -qx 'bootctl: saved_entry: candidate' "$S/status" || fail "the saved default is not the candidate"
    say "armed: the next boot is the trial, and the one after it, or a reset, the committed system"
    ;;
reboot)
    owner
    want=${2:-}
    L 'sync; setsid sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &'
    say "reboot asked at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
    sleep 30
    until L true 2> /dev/null; do
        [ $(($(date +%s) - started)) -lt 600 ] || fail "no answer 10 minutes after the reboot"
        sleep 5
    done
    say "answered at $(TZ=UTC-6 date +%H:%M:%S) UTC+6, $(($(date +%s) - started)) s after the reboot"
    [ -z "$want" ] || has "$want" || fail "the new boot's line has no $want: $(L cat /proc/cmdline)"
    if L 'command -v systemctl > /dev/null'; then
        L 'timeout 300 systemctl is-system-running --wait; systemctl --failed --no-legend'
        say "the boot ended $(($(date +%s) - started)) s after the reboot"
    fi
    owner
    # The backlight and the volume to their lowest, after every boot, as
    # the machine skill asks; NixOS has no mixer(1), so python3 sets the
    # master volume by OSS's SOUND_MIXER_WRITE_VOLUME, as trial.sh does.
    L 'echo 1 > /sys/class/backlight/intel_backlight/brightness' 2> /dev/null &&
        say "the backlight is at 1"
    L 'python3 -c "import fcntl, struct; f = open(\"/dev/mixer\", \"rb\", buffering=0); fcntl.ioctl(f, 0xC0044D00, struct.pack(\"i\", 0x0101))"' 2> /dev/null &&
        say "the volume is at 1"
    took "reboot"
    ;;
ncq)
    owner
    ! has rach2.noncq || fail "this boot's line has rach2.noncq; it is not the trial"
    has rach2.slot=candidate || fail "this boot is not the candidate's"
    status
    grep -q '^bootctl: next_entry: empty' "$S/status" || fail "the trial was not consumed"
    driver 'NCQ, [0-9]+ commands at once'
    counters
    awk '$1 == "disk-queued" && $2 > 0 { q = 1 } $1 == "disk-queued-errors" && $2 == 0 { e = 1 }
        $1 == "disk-quarantines" && $2 == 0 { z = 1 } END { exit !(q && e && z) }' "$S/counters" ||
        fail "the counters do not show queued commands with no error and no quarantine"
    faults
    say "the trial queues commands"
    ;;
safe)
    owner
    has rach2.noncq && fail "this boot's line has rach2.noncq; it is not the trial"
    check write || fail "the writers did not end whole"
    check verify || fail "the writers' blocks did not read back"
    counters
    faults
    took "safe"
    ;;
soak)
    owner
    has rach2.noncq && fail "this boot's line has rach2.noncq; it is not the trial"
    check soak 4 || fail "the soak did not pass"
    counters
    faults
    took "soak"
    ;;
back)
    owner
    L "sh -s disarm" < "$here/machine.sh" || fail "the menu slot was not written"
    L "sh -s menu" < "$here/machine.sh" > "$S/menu.now" || fail "the menu slot did not read"
    cmp -s "$S/menu" "$S/menu.now" || fail "the menu slot is not as it was before the arm: $(cat "$S/menu.now")"
    status
    grep -q -e '^bootctl: next_entry: empty' -e '^bootctl: next_entry: absent' "$S/status" ||
        fail "a trial is armed"
    say "the menu is as it was; the next boot takes the committed system"
    ;;
after)
    owner
    has rach2.noncq || fail "this boot's line has no rach2.noncq"
    passed 180
    committed
    driver 'NCQ not used: rach2.noncq'
    check verify || fail "the writers' blocks did not read back on the committed system"
    faults
    say "the committed system reads back what the trial wrote"
    ;;
fsck)
    owner
    [ -s "$S/identity" ] || fail "no record of show; run show first"
    committed
    serial=$(awk '{ print $NF }' "$S/identity")
    L "$B \$b trial recovery && sync && { (sleep 1; reboot) > /dev/null 2>&1 & }" || fail "recovery was not armed"
    say "recovery armed and reboot asked at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
    sleep 30
    until L 'grep -q rach2.slot=recovery /proc/cmdline' 2> /dev/null; do
        [ $(($(date +%s) - started)) -lt 600 ] ||
            fail "recovery did not answer in 10 minutes; a power cycle starts the committed system"
        sleep 5
    done
    say "recovery answered $(($(date +%s) - started)) s after the reboot"
    owner
    L 'cat /proc/disk; echo mounts; cat /proc/mounts' > "$S/recovery" || fail "recovery did not read its disks"
    line=$(awk -v s="$serial" '$1 == "identity" && $NF == s' "$S/recovery")
    [ "$(printf '%s\n' "$line" | grep -c .)" = 1 ] || fail "recovery has no one disk with serial $serial"
    echo "$line"
    n=$(echo "$line" | awk '{ print $2 }')
    echo "$line" | grep -q ' free ' || fail "something holds disk $n in recovery: $line"
    for e in "$DATA" "$ROOT"; do
        want=$(awk -v n="$n" '{ $2 = n; print }' "$S/part$e")
        awk -v n="$n" -v e="$e" '$1 == "part" && $2 == n && $3 == e { print $1, $2, $3, $4, $5 }' "$S/recovery" |
            grep -qx "$want" || fail "disk $n's entry $e is not where it was: $want"
    done
    ! sed -n '/^mounts$/,$p' "$S/recovery" | grep -q "/dev/disk$n" || fail "recovery has disk $n mounted"
    say "disk $n by its serial, entries $DATA and $ROOT where they were, nothing of it mounted"
    out=$S/e2fsck-$(date +%Y%m%dT%H%M)
    L "for e in $DATA $ROOT; do e2fsck -fn /dev/disk${n}p\$e; echo status \$?; done" > "$out" 2>&1
    cat "$out"
    [ "$(grep -c '^status 0$' "$out")" = 2 ] ||
        fail "e2fsck -fn did not end with status 0 on both; the machine stays in recovery for the owner's decision, and $out has the output"
    say "both volumes clean, $(($(date +%s) - started)) s after the reboot; booting the committed system"
    L 'sync; { (sleep 1; reboot) > /dev/null 2>&1 & }'
    sleep 30
    until L 'grep -q rach2.slot=candidate /proc/cmdline' 2> /dev/null; do
        [ $(($(date +%s) - started)) -lt 1200 ] || fail "the committed system did not answer in 10 minutes"
        sleep 5
    done
    passed 300
    committed > /dev/null
    has rach2.noncq || fail "the committed system's line has no rach2.noncq"
    say "back on the committed system, $(($(date +%s) - started)) s after the first reboot"
    ;;
final)
    owner
    [ -s "$S/kernel" ] || fail "no record of show; run show first"
    slots
    committed
    grep -qx 'bootctl: recordfail: absent' "$S/status" || fail "this boot has not passed its checks"
    has rach2.noncq || fail "the line has no rach2.noncq"
    driver 'NCQ not used: rach2.noncq'
    L "sh -s menu" < "$here/machine.sh" > "$S/menu.now" || fail "the menu slot did not read"
    cmp -s "$S/menu" "$S/menu.now" || fail "the menu slot is not as it was: $(cat "$S/menu.now")"
    L 'rach2-generation status' > "$S/generation.now" || fail "rach2-generation status failed"
    [ "$(sed -n 's/^running: //p' "$S/generation.now")" = "$(cat "$S/running")" ] ||
        fail "another generation runs: $(cat "$S/generation.now")"
    check clean
    if [ "$(cat "$S/trial" 2> /dev/null)" = absent ]; then
        L 'rmdir /data/trial && ls -ld /data/trial' 2>&1 | grep -q 'No such file' || fail "/data/trial, which the step made, is not removed"
        say "removed /data/trial, which the step made"
    else
        L 'ls -la /data/trial'
    fi
    say "the step is over: both slots hold $(cat "$S/kernel"), the committed system runs with nothing armed"
    ;;
clean)
    check clean
    ;;
*)
    echo "usage: step.sh show|arm|reboot [WORD]|ncq|safe|soak|back|after|fsck|final|clean" >&2
    exit 2
    ;;
esac
