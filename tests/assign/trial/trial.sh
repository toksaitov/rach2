#!/usr/bin/env bash
# trial.sh: give the graphics card of an installed system to a small guest once
# and take it back, with the login window stopped meanwhile.
#
# Usage: trial.sh [-d BDF] [-r REGISTER]
#
# Run it as root over ssh, from the directory that mktrial.sh made, with nobody
# signed in, as the last step on a machine: it runs `sync` first, for a fault of
# the hand-over can stop the machine. BDF is the function, 0000:00:02.0 by
# default, and REGISTER the offset in its first BAR that the guest reads, by
# default GEN6_RP_STATE_CAP of the Lenovo's GPU, its three frequencies, which
# can be read right after a reset and are neither 0 nor all ones.
#
# It stops desktop-greeter, the login window, which draws on the card; refuses
# when another program still holds the card, since its number would then stay
# taken and the driver would come back as another card; runs gpu.sh once, with a
# guest of one processor and 512 MiB that has no driver for the card; turns the
# panel to its lowest; and starts the login window again. The screen is dark
# from the window's stop until it is back.
#
# The work runs in a unit of its own, gpu-trial.service, so that it goes on to
# its end when the ssh connection drops; SIGINT or SIGTERM here, or `systemctl
# stop gpu-trial`, stops it. It ends at once when an account of a person signs
# in or a key of the machine's keyboards is pressed. However it ends, gpu.sh
# gives the card back, and the unit's last command, `trial.sh back`, does what
# is still to do of that and starts the login window when it does not run, even
# after SIGKILL to the rest.
#
# It prints gpu.sh's lines and the guest's console, `card: ok: WHAT` or
# `card: fail: WHAT` for each check, some `card: note:` lines, and last `card:
# result: pass`, `fail: N checks` or `stopped: WHY`. It writes only under
# /run/gpu-trial, in memory, where its lines, the console, QEMU's messages and
# the kernel's new lines stay until the next run or boot.
#
# The exit status is 0 on a pass, 1 on a failure, 2 for a wrong use and 3 when
# it was stopped for a person or did not begin because of one.
set -u
export LC_ALL=C PATH=/run/current-system/sw/bin:$PATH
out=/run/gpu-trial
window=desktop-greeter
mode=start bdf=0000:00:02.0 register=0x145998
case ${1:-} in run | back) mode=$1; shift ;; esac
while getopts d:r: o; do
    case $o in
        d) bdf=$OPTARG ;;
        r) register=$OPTARG ;;
        *) echo 'usage: trial.sh [-d BDF] [-r REGISTER]' >&2; exit 2 ;;
    esac
done
[ "$OPTIND" -gt $# ] || { echo 'usage: trial.sh [-d BDF] [-r REGISTER]' >&2; exit 2; }
[ "$(id -u)" = 0 ] || { echo 'card: root is needed' >&2; exit 2; }
cd "$(dirname "$0")" || exit 2
dev=/sys/bus/pci/devices/$bdf
drivers=/sys/bus/pci/drivers
failed=0 stopped='' gpu=''

say() { printf 'card: %s\n' "$*" >> "$out/lines"; }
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

# driver: the name of the function's driver, or nothing.
driver()
{
    local link
    link=$(readlink "$dev/driver" 2> /dev/null)
    echo "${link##*/}"
}

# nodes: the names of the function's card and render node, on a line.
nodes()
{
    local n
    for n in "$dev"/drm/card[0-9]* "$dev"/drm/renderD*; do
        [ ! -d "$n" ] || echo "${n##*/}"
    done | paste -s -d ' '
}

# holders NODE...: `PID NAME` of each process that has one of them open or
# mapped, a line for each.
holders()
{
    local n pid
    for n; do
        find /proc/[0-9]*/fd -lname "/dev/dri/$n" 2> /dev/null
        grep -l -s "/dev/dri/$n\$" /proc/[0-9]*/maps
    done | cut -d / -f 3 | sort -u -n | while read -r pid; do
        echo "$pid $(cat "/proc/$pid/comm" 2> /dev/null)"
    done
}

# names: the names in the lines of `holders`, each once, on a line.
names() { cut -d ' ' -f 2- | sort -u | paste -s -d ' '; }

# screens: the state of each connector of the function's card that has a screen.
screens()
{
    local c
    for c in "$dev"/drm/card[0-9]*/card*-*; do
        [ "$(cat "$c/status" 2> /dev/null)" = connected ] || continue
        c="${c##*/} $(cat "$c/enabled") $(cat "$c/dpms")"
        echo "$c"
    done | paste -s -d ','
}

# dim: the panel at its lowest that is not dark.
dim()
{
    local light=/sys/class/backlight/intel_backlight/brightness
    [ ! -e "$light" ] || echo 1 > "$light"
}

# shown: whether the login window is in front of the screen and has drawn
# itself, by the mark that the health check of a boot reads.
shown()
{
    local s uid
    systemctl is-active -q "$window" || return 1
    s=$(loginctl show-seat seat0 -P ActiveSession 2> /dev/null)
    [ -n "$s" ] && [ "$(loginctl show-session "$s" -P Service 2> /dev/null)" = "$window" ] || return 1
    uid=$(loginctl show-session "$s" -P User)
    [ -e "/run/user/$uid/rach2-shown.$s" ]
}

# seated: whether the login window or an account's desktop runs. Each stops the
# other, so the window is started only while neither does, or it would end the
# desktop of a person who has just signed in.
seated()
{
    [ -n "$(systemctl list-units --plain --no-legend --state=active,activating,reloading \
        "$window.service" 'desktop-session@*.service')" ]
}

# restore: give the card to its driver when it is not there, and start the login
# window when the screen has none. Each step is done only where it is still to
# do.
restore()
{
    local at
    at=$(driver)
    if [ "$at" != i915 ]; then
        say "note: the card was left with ${at:-no driver}; giving it back"
        [ -z "$at" ] || echo "$bdf" > "$drivers/$at/unbind"
        echo > "$dev/driver_override"
        echo "$bdf" > "$drivers/i915/bind"
        [ "$(driver)" = i915 ] || say 'fail: i915 did not take the card back'
    fi
    dim
    seated || systemctl start "$window" || say "fail: $window did not start"
}

# --- in the unit, once the rest has ended

if [ "$mode" = back ]; then
    restore 2>> "$out/lines"
    exit 0
fi

# --- over ssh

if [ "$mode" = start ]; then
    refuse() { echo "card: result: $1: $2"; exit "$3"; }
    [ "$(stat -f -c %T /run)" = tmpfs ] || refuse fail '/run is not in memory' 1
    ! systemctl is-active -q gpu-trial || refuse fail 'it runs already' 1
    rm -rf /run/gpu-trial
    mkdir -m 700 "$out" || exit 1
    : > "$out/lines"
    [ "$(awk '$1 == "kvm_vms" { print $2 }' /proc/stat)" = 0 ] ||
        refuse fail 'a virtual machine runs, or the kernel has no KVM' 1
    [ "$(driver)" = i915 ] || refuse fail "$bdf is not with i915" 1
    stopped=$(someone)
    [ -z "$stopped" ] || refuse stopped "$stopped" 3
    shown || refuse fail 'the login window is not on the screen' 1
    sha256sum --quiet -c SHA256SUMS || refuse fail 'the files are not those that mktrial.sh made' 1
    sync
    tail -n +1 -f "$out/lines" &
    tail=$!
    trap 'systemctl stop gpu-trial' INT TERM
    trap '' HUP PIPE
    # `mixed` sends SIGTERM to the script alone, which ends gpu.sh itself.
    systemd-run -q --wait --collect --unit=gpu-trial -p KillMode=mixed ${QEMU:+-E "QEMU=$QEMU"} \
        -p "ExecStopPost=$BASH $PWD/trial.sh back -d $bdf" \
        "$BASH" "$PWD/trial.sh" run -d "$bdf" -r "$register" &
    unit=$!
    # A trapped signal ends one `wait`, and the unit goes on to its end.
    while kill -0 "$unit" 2> /dev/null; do wait "$unit"; done
    sleep 1
    kill "$tail"
    case $(grep '^card: result: ' "$out/lines") in
        'card: result: pass') exit 0 ;;
        'card: result: stopped'*) exit 3 ;;
        '') echo 'card: result: fail: the unit was killed' ;;
    esac
    exit 1
fi

# --- in the unit

# alone: kill every other process of the unit and wait 30 s at most until they
# have gone. QEMU is among them when gpu.sh was killed, and it holds the card.
alone()
{
    local all p rest n=0
    while [ $n -lt 60 ]; do
        # Bash reads the list itself, since a child would be on it.
        mapfile -t all < /sys/fs/cgroup/system.slice/gpu-trial.service/cgroup.procs
        rest=0
        for p in "${all[@]}"; do
            [ "$p" != $$ ] || continue
            rest=1
            kill -KILL "$p" 2> /dev/null
        done
        [ $rest = 1 ] || return
        n=$((n + 1))
        sleep 0.5
    done
}

# judge: end what runs, take the card and the login window back, and judge what
# the machine has now.
# shellcheck disable=SC2329 # the trap runs it
judge()
{
    local n=0 now
    trap '' HUP INT TERM
    trap - EXIT
    if [ -n "$gpu" ]; then
        kill -TERM "$gpu" 2> /dev/null
        wait "$gpu"
    fi
    alone
    restore
    until shown || [ $n -ge 60 ]; do
        n=$((n + 1))
        sleep 0.5
    done
    if shown; then ok 'login window: on the screen again'; else bad 'login window: not on the screen after 30 s'; fi
    say "note: the screen was away for $((SECONDS - dark)) s"
    dim
    now="$(driver) as $(nodes)"
    if [ "$now" = "$before" ]; then ok "card: with $now, as before"; else bad "card: with $now; before with $before"; fi
    # shellcheck disable=SC2046 # a list of words
    now=$(holders $(nodes) | names)
    if [ "$now" = "$held" ]; then ok "card: held by ${now:-nobody}, as before"; else bad "card: held by ${now:-nobody}; before by ${held:-nobody}"; fi
    now=$(screens)
    case ,$now, in
        *disabled* | *Off* | *Suspend* | *Standby*) bad "screens: $now" ;;
        *) ok "screens: ${now:-none on this card}" ;;
    esac
    [ ! -d /sys/class/backlight/intel_backlight ] ||
        say "note: the panel's light is at $(cat /sys/class/backlight/intel_backlight/brightness)"

    dmesg -x > "$out/dmesg.after"
    awk 'NR == FNR { had[$0]; next } !($0 in had)' "$out/dmesg.before" "$out/dmesg.after" > "$out/dmesg.new"
    head -n 1 "$out/dmesg.after" | grep -q -x -F -f - "$out/dmesg.before" ||
        bad "log: it has dropped lines, so some of this run's may be lost"
    grep -E '^[a-z]+ *:(emerg|alert|crit|err) |^[a-z]+ *:warn .*(i915|drm|console|backlight|pci|kvm|vfio|vtd|watchdog)|lockdep|BUG|blocked for more' \
        "$out/dmesg.new" > "$out/dmesg.bad"
    # A line that the log had before, but for its time, is the machine's own.
    awk '{ line = $0; sub(/\[[^]]*\] /, "", line) } NR == FNR { had[line]; next } !(line in had)' \
        "$out/dmesg.before" "$out/dmesg.bad" > "$out/dmesg.fault"
    if [ -s "$out/dmesg.fault" ]; then
        bad "log: $(wc -l < "$out/dmesg.fault") of $(wc -l < "$out/dmesg.new") new lines tell of a fault"
        sed 's/^/card: log: /' "$out/dmesg.fault" >> "$out/lines"
    else
        ok "log: $(wc -l < "$out/dmesg.new") new lines, none of a new fault, $(wc -l < "$out/dmesg.bad") that it had before"
    fi
    say "note: $SECONDS s in all; the evidence is in $out"
    if [ -n "$stopped" ]; then
        say "result: stopped: $stopped"
        exit 3
    fi
    [ "$failed" = 0 ] || { say "result: fail: $failed checks"; exit 1; }
    say 'result: pass'
    exit 0
}

# tick: half a second's wait, which ends the run for a person.
tick()
{
    stopped=$(someone)
    [ -z "$stopped" ] || exit 3
    sleep 0.5
}

exec 2>> "$out/lines"
export TMPDIR=$out
dmesg -x > "$out/dmesg.before"
node=$(nodes)
before="$(driver) as $node"
# shellcheck disable=SC2086 # a list of words
held=$(holders $node | names)
dark=$SECONDS
trap judge EXIT
trap 'bad "ended by a signal"; exit 1' HUP INT TERM
say "note: kernel $(uname -r), $(${QEMU:-qemu-system-x86_64} --version | head -n 1)"
say "note: $bdf with $before, held by ${held:-nobody}; screens: $(screens)"

n=0
for d in /dev/input/by-path/*-event-kbd; do
    [ -c "$d" ] || continue
    n=$((n + 1))
    dd if="$d" of="$out/key.$n" bs=4096 count=1 2> /dev/null &
done

# console: the log's newest line of the console's mode on a card.
console() { dmesg | grep -E 'console: card[0-9]+: ([0-9]+x[0-9]+,|screen not set)' | tail -n 1; }

tick
had=$(console)
dark=$SECONDS
dim
systemctl stop "$window" || { bad "$window did not stop"; exit 1; }
n=0
# shellcheck disable=SC2086 # a list of words
while now=$(holders $node) && [ -n "$now" ]; do
    n=$((n + 1))
    [ $n -lt 20 ] || { bad "the card is held by $(printf '%s' "$now" | paste -s -d ',')"; exit 1; }
    tick
done
ok 'login window: stopped, and nobody holds the card'

# The console takes the screen some two seconds later; the driver then lets go
# of a card that shows a picture, as it does for a user who ends a desktop.
n=0
while [ "$(console)" = "$had" ] && [ $n -lt 10 ]; do
    n=$((n + 1))
    tick
done
if [ "$(console)" != "$had" ]; then
    say 'note: the console has the screen'
else
    say 'note: the console did not take the screen in 5 s'
fi
bash ./gpu.sh -d "$bdf" -m 512 -s 1 -w 60 -t 'GPUTRIAL OK' -o "$out/guest" -k vmlinuz -i initrd \
    -l "loglevel=5 trial.reg=$register" >> "$out/lines" 2>&1 < /dev/null &
gpu=$!
while kill -0 "$gpu" 2> /dev/null; do tick; done
wait "$gpu"
code=$?
gpu=
if [ "$code" = 0 ] && grep -q '^gpu: result: pass' "$out/lines"; then
    ok 'hand-over: gpu.sh passed'
else
    bad "hand-over: gpu.sh ended with $code"
fi
