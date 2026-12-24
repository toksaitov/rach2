#!/bin/sh
# record.sh NAME: in the guest, one start of Steam with the disk's requests
# recorded: to its window, 40 s more, a `sync`, and a minute after it.
#
# The directory holds start.py of ../../92-apps/start-profile, whose desktop
# must be up, and an `out` for the records. A Rach2 kernel has iolog.py's log;
# Linux gives its trace of the requests, the syncs and the inodes. The marks
# 0 to 3 stand for the start, the `sync`, its end and the minute's; each is
# printed with the uptime, the dirty memory and the volume's diskstats.
# record.py reads out/NAME.rows, out/NAME.json and what this prints.
cd "$(dirname "$0")" || exit 1
name=${1:?usage: record.sh NAME}
ours=/sys/kernel/debug/bkl/iolog linux=/sys/kernel/tracing
mark()
{
    if [ -e $ours ]; then echo "$1" >$ours; else echo "mark $1" >$linux/trace_marker; fi
    echo "$1 $(cut -d' ' -f1 /proc/uptime) $(grep -E '^(Dirty|Writeback):' /proc/meminfo | tr -s ' \n' ' ') $(grep -E ' (vda1|disk0p1) ' /proc/diskstats | tr -s ' ')"
}
sync
sleep 1
if [ ! -e $ours ]; then
    [ -d $linux/events ] || mount -t tracefs t $linux || exit 1
    echo 0 >$linux/tracing_on
    echo >$linux/trace
    echo 65536 >$linux/buffer_size_kb
    echo mono >$linux/trace_clock
    for event in ext4/ext4_sync_file_enter ext4/ext4_sync_file_exit block/block_rq_issue block/block_rq_complete \
        ext4/ext4_free_inode ext4/ext4_unlink_enter ext4/ext4_allocate_inode; do
        echo 1 >$linux/events/$event/enable
    done
    echo 1 >$linux/tracing_on
fi
mark 0
python3 start.py -n -w 100 -s 40 -m 45 -t 'Sign in' "$name" steam
mark 1
sync
mark 2
sleep 60
mark 3
if [ -e $ours ]; then
    cat $ours >"out/$name.rows"
else
    echo 0 >$linux/tracing_on
    cat $linux/trace >"out/$name.rows"
fi
