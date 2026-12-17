#!/bin/sh
#
# load.sh: the ordinary work of the configured system between two of its
# boots: services with private devices started and stopped, systemd executed
# again, and every process's descriptors listed beside them, each step timed.
#
# Usage: load.sh SECONDS
#
# Runs as root in the guest, as `run.sh ssh sh -s SECONDS < load.sh` gives it.
# Each turn starts a transient service with PrivateDevices=yes that stays up
# for a turn, runs a short one to its end, starts systemd-hostnamed,
# systemd-timedated and systemd-localed by their commands and stops them, and
# every fourth turn runs `systemctl daemon-reexec`; `ls -l /proc/*/fd` runs in
# a loop of its own the whole time. Twice a second a sampler notes the
# processors' time from /proc/stat, each process that runs or waits in the
# state D with its user and system ticks, and the system call and wait of
# PID 1. A step over 5 s prints `load: slow: STEP: N ms` and the samples of
# its time as `load: sample:` lines, and the run ends with
# `load: done: TURNS turns, REEXECS re-executions, LISTINGS listings, longest STEP N ms`.
# The exit status is 0, or 1 when a step failed.

set -u

seconds=${1:?usage: load.sh SECONDS}
now() { date +%s%3N; }
end=$(($(now) + seconds * 1000))
longest=0
longest_step=none
failed=0

# step NAME COMMAND...: run COMMAND, time it, and note a failure or a slow one.
step()
{
    name=$1
    shift
    t0=$(now)
    "$@" > "$said" 2>&1 || {
        echo "load: failed: $name: status $?: $(tail -n 1 "$said")"
        failed=1
    }
    took=$(($(now) - t0))
    if [ "$took" -gt 5000 ]; then
        echo "load: slow: $name: $took ms"
        awk -v from=$((t0 - 1000)) -v to=$((t0 + took + 1000)) '
            $1 == "S" { in_range = $2 >= from && $2 <= to }
            in_range { print "load: sample: " $0 }' "$samples"
    fi
    if [ "$took" -gt "$longest" ]; then
        longest=$took
        longest_step=$name
    fi
}

count=$(mktemp -p /run)
said=$(mktemp -p /run)
samples=$(mktemp -p /run)
(
    while [ "$(now)" -lt "$end" ]; do
        {
            printf 'S %s ' "$(now)"
            head -n 1 /proc/stat
            for f in /proc/[0-9]*/stat; do
                cat "$f" 2> /dev/null
                echo
            done | awk '{
                i = index($0, ") "); split(substr($0, i + 2), a, " ")
                if (a[1] == "R" || a[1] == "D")
                    printf "  %s %s user %s system %s\n", substr($0, 1, i), a[1], a[12], a[13] }'
            echo "  1 syscall $(cat /proc/1/syscall 2> /dev/null) wchan $(cat /proc/1/wchan 2> /dev/null)"
        } >> "$samples"
        sleep 0.5
    done
) &
sampler=$!
(
    n=0
    while [ "$(now)" -lt "$end" ]; do
        ls -l /proc/*/fd > /dev/null 2>&1
        n=$((n + 1))
    done
    echo "$n" > "$count"
) &
lister=$!

turn=0
reexecs=0
while [ "$(now)" -lt "$end" ]; do
    turn=$((turn + 1))
    step "start rach2-pd-$turn" systemd-run -q --unit="rach2-pd-$turn" \
        -p PrivateDevices=yes -p PrivateTmp=yes sleep 600
    step "run rach2-pdw-$turn" systemd-run -q --wait --unit="rach2-pdw-$turn" \
        -p PrivateDevices=yes stat /dev/null /dev/pts /proc/self/fd/0
    step "hostnamectl" hostnamectl status
    step "timedatectl" timedatectl status
    step "localectl" localectl status
    step "stop the named services" systemctl stop systemd-hostnamed systemd-timedated systemd-localed
    # A unit started five times in 10 s meets systemd's start limit.
    step "reset-failed" systemctl reset-failed
    [ "$turn" -eq 1 ] || step "stop rach2-pd-$((turn - 1))" systemctl stop "rach2-pd-$((turn - 1))"
    if [ $((turn % 4)) -eq 0 ]; then
        step "daemon-reexec" systemctl daemon-reexec
        reexecs=$((reexecs + 1))
    fi
done
step "stop rach2-pd-$turn" systemctl stop "rach2-pd-$turn"
wait "$lister" "$sampler"
echo "load: done: $turn turns, $reexecs re-executions, $(cat "$count") listings, longest $longest_step $longest ms"
rm -f "$count" "$said" "$samples"
exit "$failed"
