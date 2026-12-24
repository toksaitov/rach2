#!/bin/sh
# case.sh disk
# case.sh NAME KDIR PCT: task 6847's run of memaccept's case 2 alone, PCT per
# cent of its load in files, in the guest of ../stall-runaway/ahci.sh, on
# KDIR's kernel, with ruleread.py beside it, from a fresh boot to `down`. KDIR
# holds kernel and kernel.debug. WRITE_BPS and WORDS are ahci.sh's: the bytes
# a second its disk writes, 60000000 unless given, but while the load writes
# its files (ruleread.py), and words for the kernel's
# line, as rach2.noncq. The guest is booked for its boot alone. The records go
# in OUT, build/runs/6847/NAME unless given; the exit status is accept.sh's.
#
# The case cuts PCT to half of what its volume has free, and ahci.sh's /data,
# 16 GiB with the system on it, has room for 16 per cent. So `disk` adds a
# third partition to the disk, 32 GiB of ext2 beside swap, as the LENOVO's
# /data is, which the run mounts at /data/trial.
#
# From a worktree on the testing host, after `ahci.sh disk` and `disk` here.
set -u
DISK=build/nix/memaccept.disk
if [ "${1:-}" = disk ]; then
    . tools/setup/e2fsprogs_path.sh
    [ "$(sfdisk -q -l "$DISK" | grep -c "^$DISK")" = 2 ] || {
        echo "case: $DISK is not ahci.sh's disk of two partitions" >&2
        exit 1
    }
    truncate -s +32G "$DISK" && sfdisk -q --relocate gpt-bak-std "$DISK" &&
        echo 'type=linux' | sfdisk -q --append "$DISK" || exit 1
    line=$(sfdisk -q -l -o Start,Sectors "$DISK" | tail -n 1)
    start=${line% *} sectors=${line##* }
    mke2fs -q -F -t ext2 -b 4096 -E "offset=$((start * 512))" "$DISK" $((sectors / 8)) || exit 1
    sfdisk -q -l "$DISK"
    exit
fi
[ $# = 3 ] || {
    echo "usage: case.sh disk | case.sh NAME KDIR PCT" >&2
    exit 2
}
here=$(cd "$(dirname "$0")" && pwd)
name=$1 kdir=$2 pct=$3
out=${OUT:-build/runs/6847/$name}
A=dev-log/92-apps/stall-runaway/ahci.sh
G=build/tmp/6634
export RACH2_DESKTOP_KERNEL="$kdir/kernel" WRITE_BPS="${WRITE_BPS:-60000000}" WORDS="${WORDS:-}"
mkdir "$out" && out=$(cd "$out" && pwd) || exit 1
: > "$out/log"
RACH2_WORKERS=1 RACH2_MEMORY_MIB=18432 RACH2_CPUS=4 /usr/local/libexec/rach2/etude-launch legacy \
    sh $A hold > "$out/hold.log" 2>&1 &
hold=$!
reader=
trap '[ -z "$reader" ] || kill "$reader" 2> /dev/null; sh $A down >> "$out/log" 2>&1; wait "$hold"' EXIT
trap 'exit 1' HUP INT TERM
until [ -s $G/ns.pid ]; do
    kill -0 "$hold" 2> /dev/null || {
        echo "case: $name: no booking: $(tail -n 1 "$out/hold.log")" >&2
        exit 1
    }
    sleep 1
done
sh $A up >> "$out/log" 2>&1 || {
    echo "case: $name: the guest did not start; see $out/log" >&2
    exit 1
}
sh $A in ssh -i krffs/rach2_demo_ed25519 -o BatchMode=yes -o LogLevel=ERROR -o UserKnownHostsFile=/dev/null \
    -o StrictHostKeyChecking=no root@10.77.0.2 'mount -t ext2 /dev/disk0p3 /data/trial && chmod 755 /data/trial &&
        df -Pk /data/trial' >> "$out/log" 2>&1 || {
    echo "case: $name: no /data/trial; see $out/log" >&2
    exit 1
}
sh $A in sh dev-log/92-apps/memaccept-trial/trial.sh settings > "$out/settings.log" 2>&1
sh $A in python3 -I "$here/ruleread.py" $G/guest/qmp 1500 "$kdir/kernel.debug" "$WRITE_BPS" \
    > "$out/rule.log" 2> "$out/rule.err" &
reader=$!
sh $A in sh tools/lenovo/memaccept/accept.sh run -x rdp -c 2 -s "$pct" -k krffs/rach2_demo_ed25519 \
    -o "$out/run" 10.77.0.2 >> "$out/log" 2>&1
rc=$?
cp $G/guest/serial.log "$out/" 2> /dev/null
echo "case: $name: $(date +%H:%M:%S): accept.sh $rc: $(grep -h -o 'case 2 stall: \(PASS\|FAIL\).*touches of a living worker in 5 s [0-9]*' "$out/run/case-2.txt" | head -n 1)"
exit $rc
