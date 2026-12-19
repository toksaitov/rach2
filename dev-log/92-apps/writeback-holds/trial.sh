#!/bin/sh
# trial.sh STEP: the steps of 6626's trial boot on the Lenovo, run from the
# worktree's root.
#   stage    copy the trial kernel and save the release's from the candidate
#            slot, check both slots, arm one boot of the trial kernel with a
#            block that keeps this boot's line, its netconsole word among it
#   reboot   reboot and wait up to 10 minutes for ssh
#   show     the running kernel, its line, its sessions and its slots
#   back     empty the menu and put the release's kernel in the candidate
#   commit   on the release booted as the candidate: end Weston, commit, copy
#            to the fallback, check both slots
#   clean    remove /data/trial/6626

set -u
T=build/tmp/6626/lenovo
L=$T/L
K=build/x86_64/rach2/kernel
D=/data/trial/6626
RELEASE=b3f35e973a6084b049388a693b9a5320b2851fe15bff7fb8484c56e54dc8e126

owner()
{
    s=$(timeout 30 "$L" "loginctl list-sessions --no-legend | awk '\$2 >= 1000 && \$2 < 65534'")
    [ -z "$s" ] || { echo "trial: owner session: $s"; exit 1; }
}

slots()
{
    out=$(timeout 120 "$L" "sh -s $*" < "$T/slots.sh") || exit 1
    echo "$out"
    [ "$(echo "$out" | awk '$1 == "candidate" { print $3 }')" = "$RELEASE" ] &&
        [ "$(echo "$out" | awk '$1 == "fallback" { print $3 }')" = "$RELEASE" ] ||
        { echo "trial: the slots do not both hold the release's kernel"; exit 1; }
}

case ${1:-} in
stage)
    owner
    timeout 30 "$L" "cat /etc/rach2/release; mkdir -p $D" || exit 1
    slots candidate $D/release.kernel
    have=$(timeout 30 "$L" "sha256sum $D/release.kernel" | cut -c 1-64)
    [ "$have" = "$RELEASE" ] || { echo "trial: saved release kernel $have"; exit 1; }
    size=$(timeout 30 "$L" "rach2-bootctl status" | awk '$2 == "slot" && $3 == "size:" { print $4 }')
    echo "trial: slot $size bytes; trial kernel $(wc -c < "$K") bytes"
    want=$(sha256sum "$K" | cut -c 1-64)
    timeout 60 "$L" "cat > $D/trial.kernel" < "$K" || exit 1
    have=$(timeout 30 "$L" "sha256sum $D/trial.kernel" | cut -c 1-64)
    [ "$have" = "$want" ] || { echo "trial: staged kernel $have, not $want"; exit 1; }
    echo "trial: trial kernel $want"
    timeout 60 "$L" "rach2-bootctl kernel $D/trial.kernel &&
        rach2-bootctl status | grep -e saved_entry -e next_entry -e 'root image'" || exit 1
    timeout 60 "$L" 'w=$(tr " " "\n" < /proc/cmdline | grep "^netconsole=" | tail -1); sh -s -- "$w"' \
        < dev-log/78-intel/78-20/candidate.sh | grep -v netconsole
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
show)
    timeout 60 "$L" 'cat /proc/version; uptime; loginctl list-sessions --no-legend
        tr " " "\n" < /proc/cmdline | grep -v -e "^netconsole=" -e "^ramoops"
        rach2-bootctl status | grep -e saved_entry -e next_entry -e booted -e "root image"
        pgrep -x weston || echo "no weston"; ls /sys/kernel/debug/bkl'
    ;;
back)
    owner
    timeout 60 "$L" "printf '# empty\n' > /dev/shm/empty.cfg && rach2-bootctl config /dev/shm/empty.cfg &&
        sha256sum $D/release.kernel && rach2-bootctl kernel $D/release.kernel &&
        rach2-bootctl status | grep -e saved_entry -e next_entry -e 'root image'"
    ;;
commit)
    owner
    timeout 90 "$L" 'i=0; until p=$(pgrep -x weston); do i=$((i + 1)); [ $i -ge 60 ] && exit 0; sleep 1; done; kill -TERM -- -$(ps -o pgid= -p $p | tr -d " ")'
    timeout 60 "$L" 'sleep 2; pgrep -x weston && echo "trial: weston still runs"; rach2-generation status | head -6
        rach2-bootctl commit && rach2-bootctl fallback' || exit 1
    slots
    timeout 30 "$L" 'cat /etc/rach2/release; cat /proc/version'
    echo "trial: both slots hold the release's kernel"
    ;;
clean)
    timeout 30 "$L" "rm -rf $D && ls /data/trial"
    ;;
*)
    echo "usage: trial.sh stage|reboot|show|back|commit|clean" >&2
    exit 2
    ;;
esac
