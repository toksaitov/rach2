#!/bin/sh
# beside.sh: see what the service reads in its two minutes beside a user's work
# at the disk. Runs as root in the guest, in /tmp/study, with cached.py there,
# after the account test has logged in.
#
# Usage: beside.sh quiet|bursts|steady
#
# The service begins from a cache without the lists' files. `quiet` has no other
# work, `bursts` reads 8 MiB that are not in the cache and writes 2 MiB every 3
# seconds, and `steady` writes 2 MiB, waits for the disk and rests half a second,
# over and over, as a download does. It prints how long the service ran, how it
# ended, and its lines of the journal. It asks the account's manager nothing
# while the service runs, since each question's session is written to the disk.
set -eu
cd /tmp/study
unit=rach2-read-ahead.service
line=$(sed -n 's/^ExecStart=//p' /etc/systemd/user/$unit)
own=/var/tmp/beside
manager()
{
    systemctl --user -M test@ "$@"
}
manager stop $unit
mkdir -p $own
load=
trap '[ -z "$load" ] || kill $load; rm -rf $own' EXIT
dd if=/dev/urandom of=$own/cold bs=1M count=512 status=none conv=fsync
./python3 -c 'import os, sys; f = os.open(sys.argv[1], 0); os.posix_fadvise(f, 0, 0, os.POSIX_FADV_DONTNEED)' $own/cold
# shellcheck disable=SC2086
./python3 cached.py drop ${line#* }
written()
{
    dd if=/dev/zero of=$own/new bs=1M count=2 conv=fsync status=none
}
case $1 in
    quiet) ;;
    bursts)
        (at=0
        while :; do
            dd if=$own/cold of=/dev/null bs=1M count=8 skip=$((at % 512)) status=none
            written
            at=$((at + 8))
            sleep 3
        done) &
        load=$!
        ;;
    steady)
        (while :; do
            written
            sleep 0.5
        done) &
        load=$!
        ;;
esac
since=$(date '+%Y-%m-%d %H:%M:%S') begin=$(date +%s)
manager start $unit
sleep 0.5
while pgrep -x rach2-read-ahea > /dev/null; do sleep 0.5; done
echo "$1: ended after $(($(date +%s) - begin)) s: $(manager show $unit -P Result)"
journalctl --sync
journalctl -q -o cat --since "$since" _SYSTEMD_USER_UNIT=$unit
