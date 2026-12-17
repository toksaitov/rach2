#!/bin/bash
#
# guestgap.sh: write each wait of 20 ms in the guest that took over 200 ms to
# /root/gaps, as its end in wall-clock microseconds and its length.
rm -f /tmp/guestgap.fifo
mkfifo /tmp/guestgap.fifo
exec 3<> /tmp/guestgap.fifo
p=${EPOCHREALTIME//[!0-9]/}
while :; do
    read -r -t 0.02 -u 3 _
    t=${EPOCHREALTIME//[!0-9]/}
    [ $((t - p)) -gt 200000 ] && echo "$t $((t - p))" >> /root/gaps
    p=$t
done
