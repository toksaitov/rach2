#!/bin/sh
# trial.sh STEP: the steps of 6724's two trial boots on the Lenovo, run from
# the tree's root with the kernel of task/6724 at build/x86_64/rach2/kernel,
# RACH2_MACHINE_ADDRESS and RACH2_MACHINE_KEY set as for the team's loops.
#   stage    on the release: check both slots hold one kernel and save it,
#            copy the trial kernel, and arm one boot of it with a block that
#            keeps this boot's line, its netconsole word among it
#   again    on the trial boot: arm one more boot of the trial kernel, with
#            rach2.loglevel=6 added to the line
#   reboot   reboot and wait up to 10 minutes for ssh
#   quiet    judge the first trial boot: one quiet boot, ended by the
#            compositor, with its warnings in the kernel's log and the journal
#   loud     judge the second: no quiet boot, rach2.loglevel=6 on its line
#   back     empty the menu and put the release's kernel in the candidate
#   commit   on the release booted as the candidate: commit, copy it to the
#            fallback, check both slots
#   clean    remove /data/trial/6724
# Each step that changes the machine first checks that none of the owner's
# sessions is open, and stops if one is.

set -u
T=build/tmp/quiet-boot/lenovo
L=dev-log/92-apps/rtl8168-poll/L
SLOTS=dev-log/92-apps/rtl8168-poll/slots.sh
CANDIDATE=dev-log/78-intel/78-20/candidate.sh
K=build/x86_64/rach2/kernel
D=/data/trial/6724
mkdir -p "$T"

owner()
{
    s=$(timeout 30 "$L" "loginctl list-sessions --no-legend | awk '\$2 >= 1000 && \$2 < 65534'")
    [ -z "$s" ] || { echo "trial: owner session: $s"; exit 1; }
}

# slots [SAVE OUT]: print both slots and check that each holds the kernel
# whose digest $T/release holds.
slots()
{
    out=$(timeout 120 "$L" "sh -s $*" < "$SLOTS") || exit 1
    echo "$out"
    release=$(cat "$T/release")
    [ "$(echo "$out" | awk '$1 == "candidate" { print $3 }')" = "$release" ] &&
        [ "$(echo "$out" | awk '$1 == "fallback" { print $3 }')" = "$release" ] ||
        { echo "trial: the slots do not both hold the release's kernel $release"; exit 1; }
}

# arm [WORD...]: arm one boot of the trial kernel with this boot's line and
# the WORDs.
arm()
{
    timeout 60 "$L" "rach2-bootctl kernel $D/trial.kernel &&
        rach2-bootctl status | grep -e saved_entry -e next_entry -e 'root image'" || exit 1
    timeout 60 "$L" 'w=$(tr " " "\n" < /proc/cmdline | grep "^netconsole=" | tail -1); sh -s -- "$w" '"$*" \
        < "$CANDIDATE" | grep -v netconsole
}

case ${1:-} in
stage)
    owner
    timeout 30 "$L" "cat /etc/rach2/release; mkdir -p $D" || exit 1
    out=$(timeout 120 "$L" "sh -s" < "$SLOTS") || exit 1
    echo "$out"
    echo "$out" | awk '$1 == "fallback" { print $3 }' > "$T/release"
    slots candidate $D/release.kernel
    have=$(timeout 30 "$L" "sha256sum $D/release.kernel" | cut -c 1-64)
    [ "$have" = "$(cat "$T/release")" ] || { echo "trial: saved release kernel $have"; exit 1; }
    size=$(timeout 30 "$L" "rach2-bootctl status" | awk '$2 == "slot" && $3 == "size:" { print $4 }')
    echo "trial: slot $size bytes; trial kernel $(wc -c < "$K") bytes"
    want=$(sha256sum "$K" | cut -c 1-64)
    timeout 60 "$L" "cat > $D/trial.kernel" < "$K" || exit 1
    have=$(timeout 30 "$L" "sha256sum $D/trial.kernel" | cut -c 1-64)
    [ "$have" = "$want" ] || { echo "trial: staged kernel $have, not $want"; exit 1; }
    echo "trial: trial kernel $want"
    arm
    ;;
again)
    owner
    have=$(timeout 30 "$L" "sha256sum $D/trial.kernel" | cut -c 1-64)
    [ "$have" = "$(sha256sum "$K" | cut -c 1-64)" ] || { echo "trial: staged kernel $have"; exit 1; }
    arm rach2.loglevel=6
    ;;
reboot)
    owner
    timeout 30 "$L" 'sync; setsid sh -c "sleep 2; reboot" > /dev/null 2>&1 < /dev/null &'
    echo "trial: reboot asked at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
    sleep 30
    start=$(date +%s)
    until timeout 15 "$L" true 2> /dev/null; do
        [ $(($(date +%s) - start)) -lt 570 ] || { echo "trial: no answer 10 minutes after the reboot"; exit 1; }
        sleep 10
    done
    echo "trial: answered at $(TZ=UTC-6 date +%H:%M:%S) UTC+6"
    ;;
quiet | loud)
    sleep 60
    timeout 120 "$L" 'cat /proc/version; uptime; loginctl list-sessions --no-legend
        tr " " "\n" < /proc/cmdline | grep -v -e "^netconsole=" -e "^ramoops"
        echo "== the quiet boot"; dmesg | grep "quiet boot"
        echo "== warnings and errors"; dmesg -l warn,err | head -20
        echo "== in the journal"; journalctl -k -b --no-pager -p warning | head -20
        echo "journal: $(journalctl -k -b --no-pager | grep -c "quiet boot")"
        echo "== the screen"; systemctl is-active desktop-greeter desktop-seat
        loginctl show-seat seat0 -p ActiveSession' > "$T/$1.txt" 2>&1
    cat "$T/$1.txt"
    n=$(grep -c "console: quiet boot: ended:" "$T/$1.txt")
    if [ "$1" = quiet ]; then
        [ "$n" -eq 1 ] && grep -qx "journal: 1" "$T/$1.txt" &&
            grep -q "quiet boot: ended: a DRM master took the screen, at step" "$T/$1.txt" ||
            { echo "trial: quiet: FAIL: the quiet boot did not end at the compositor alone"; exit 1; }
    else
        [ "$n" -eq 0 ] && grep -qx "journal: 0" "$T/$1.txt" && grep -qx "rach2.loglevel=6" "$T/$1.txt" ||
            { echo "trial: loud: FAIL: a boot with rach2.loglevel=6 held its screen"; exit 1; }
    fi
    echo "trial: $1: pass"
    ;;
back)
    owner
    timeout 60 "$L" "printf '# empty\n' > /dev/shm/empty.cfg && rach2-bootctl config /dev/shm/empty.cfg &&
        sha256sum $D/release.kernel && rach2-bootctl kernel $D/release.kernel &&
        rach2-bootctl status | grep -e saved_entry -e next_entry -e 'root image'"
    ;;
commit)
    owner
    timeout 60 "$L" 'rach2-generation status | head -6
        rach2-bootctl commit && rach2-bootctl fallback' || exit 1
    slots
    timeout 30 "$L" 'cat /etc/rach2/release; cat /proc/version'
    echo "trial: both slots hold the release's kernel"
    ;;
clean)
    timeout 30 "$L" "rm -rf $D && ls /data/trial"
    ;;
*)
    echo "usage: trial.sh stage|again|reboot|quiet|loud|back|commit|clean" >&2
    exit 2
    ;;
esac
