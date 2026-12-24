#!/bin/sh
# start.sh NAME SECONDS WINDOW COMMAND...: in the guest, one start of a program
# with what it writes to the disk recorded, SECONDS past its drawn window.
#
# The directory holds start.py of ../../92-apps/start-profile, whose desktop
# must be up (desk.sh), and an `out` for the records. A Rach2 kernel has
# trace.patch: NAME.wt is its `wtrace`, which requests.py reads. Linux gives
# NAME.trace, the disk's requests, the syncs and the passes of the write-back
# threads, which lintrace.py reads. NAME.disk has /proc/diskstats and the
# dirty memory every 0.1 s on both, and NAME.json what start.py found.
name=${1:?usage: start.sh NAME SECONDS WINDOW COMMAND...} seconds=$2 window=$3
shift 3
cd "$(dirname "$0")" || exit 1
ours=/sys/kernel/debug/wtrace linux=/sys/kernel/tracing
sync
sleep 1
if [ -e $ours ]; then
    echo 1 >$ours
else
    [ -d $linux/events ] || mount -t tracefs t $linux || exit 1
    echo 0 >$linux/tracing_on
    echo >$linux/trace
    echo 32768 >$linux/buffer_size_kb
    echo mono >$linux/trace_clock
    for e in ext4/ext4_sync_file_enter ext4/ext4_sync_file_exit ext4/ext4_unlink_enter block/block_rq_issue \
        block/block_rq_complete writeback/writeback_start writeback/writeback_written; do
        echo 1 >$linux/events/$e/enable
    done
    echo 1 >$linux/tracing_on
fi
while :; do
    cut -d' ' -f1 /proc/uptime
    grep -E ' (vda|disk0) ' /proc/diskstats
    grep -E '^(Dirty|Writeback):' /proc/meminfo
    sleep 0.1
done >"out/$name.disk" 2>&1 &
watch=$!
python3 start.py -w 90 -s "$seconds" -t "$window" "$name" "$@"
kill $watch
if [ -e $ours ]; then
    echo 0 >$ours
    cat $ours >"out/$name.wt"
else
    echo 0 >$linux/tracing_on
    cat $linux/trace >"out/$name.trace"
fi
