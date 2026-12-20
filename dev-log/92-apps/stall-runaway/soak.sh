#!/bin/sh
# soak.sh NAME:CASES...: task 6673's runs of task 6658's guest (ahci.sh), its
# disk's writes held to 60 MB/s, one fresh boot for each NAME:CASES, as
# `soak.sh c23-1:2,3 c3-2:3 c3-3:3`: the boot under etude-launch, the trial's
# settings, the run of CASES with ping, SSH and bkl/long's drain
# (../memaccept-trial/trial.sh run), with RUNARGS added to its options when
# given, the rule's reader beside it, the program READER names or
# ../stall-hang/qmpread.py, and the guest's mem_lock after it. PREP, when
# given, is a file this script sources for each boot, whose `prep` runs after
# the settings and `post` after the run, with `g` for the guest's root
# shell and R for the boot's records. From a worktree on the testing host,
# after ahci.sh's `disk`. Records go to $V/NAME, /var/tmp/6673 unless V is
# given: the run's files, clock.txt for count.sh, rule.log and mem_lock.txt.
# The exit status is 0 when every boot ran and 1 when one did not come up.

set -u
W=$(pwd)
export WRITE_BPS="${WRITE_BPS:-60000000}"
A=dev-log/92-apps/stall-runaway/ahci.sh
T=dev-log/92-apps/memaccept-trial/trial.sh
V=${V:-/var/tmp/6673}
S=build/tmp/6634
READER=${READER:-dev-log/92-apps/stall-hang/qmpread.py}
PREP=${PREP:-}
RUNARGS=${RUNARGS:-}
mkdir -p "$V"
if [ -n "$PREP" ]; then
    . "$PREP"
fi

log()
{
    echo "soak: $(TZ=UTC-6 date +%H:%M:%S): $*"
}

# g CMD: CMD as root in the guest.
g()
{
    # shellcheck disable=SC2016 # the namespace's shell expands them
    sh "$A" in sh -c 'ssh -i "$RACH2_MACHINE_KEY" -o BatchMode=yes -o LogLevel=ERROR -o ConnectTimeout=20 \
        -o UserKnownHostsFile=/dev/null -o StrictHostKeyChecking=no "root@$RACH2_MACHINE_ADDRESS" "$1"' sh "$1"
}

# one NAME CASES: one boot and its run.
one()
{
    name=$1 cases=$2 R=$V/$1
    mkdir -p "$R"
    rm -f "$S/ns.pid"
    RACH2_WORKERS=1 RACH2_MEMORY_MIB=18432 /usr/local/libexec/rach2/etude-launch legacy \
        sh "$A" hold > "$R.hold" 2>&1 &
    hp=$!
    i=0
    while ! { [ -s "$S/ns.pid" ] && kill -0 "$(cat "$S/ns.pid")" 2> /dev/null; }; do
        kill -0 "$hp" 2> /dev/null || {
            log "$name: the holder ended before its namespace was up"
            return 1
        }
        i=$((i + 1))
        [ $i -lt 1800 ] || {
            log "$name: no namespace after 30 minutes"
            kill "$hp"
            return 1
        }
        sleep 1
    done
    log "$name: held"
    sh "$A" up > "$R.boot" 2>&1 || {
        log "$name: up failed"
        sh "$A" down
        wait "$hp"
        return 1
    }
    log "$name: up"
    sh "$A" in sh "$T" settings > "$R/settings.log" 2>&1
    log "$name: settings $?"
    if [ -n "$PREP" ]; then
        prep
        log "$name: prep $?"
    fi
    echo "host $(date +%s.%N | cut -c1-14) uptime $(g 'cut -d" " -f1 /proc/uptime')" > "$R/clock.txt"
    sh "$A" in python3 -I "$READER" "$W/$S/guest/qmp" 3600 \
        build/x86_64/rach2/kernel.debug > "$R/rule.log" 2>&1 &
    log "$name: run -c $cases"
    # shellcheck disable=SC2086 # RUNARGS is words
    sh "$A" in sh "$T" run -x rdp -c "$cases" -s 6 $RUNARGS > "$R/run.log" 2>&1
    rc=$?
    log "$name: run ended with $rc"
    if [ -n "$PREP" ]; then
        post
    fi
    g 'cat /proc/uptime; cat /sys/kernel/debug/mem_lock' > "$R/mem_lock.txt" 2>&1
    pkill -f "$W/$S/guest/qmp"
    out=$(cat build/tmp/6628/out)
    cp -r "$out/." "$R/"
    cp "$S/guest/serial.log" "$R/serial.log" 2> /dev/null
    sh "$A" down
    wait "$hp"
    log "$name: down; records in $R"
}

for w in "$@"; do
    one "${w%%:*}" "${w#*:}" || exit 1
done
log "done"
