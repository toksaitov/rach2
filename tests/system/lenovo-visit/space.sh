#!/bin/sh
# Refuse a visit payload that leaves too little room on the data partition.
# Usage: space.sh REQUIRED-KIB REQUIRED-INODES
# Run before streaming anything to the machine. Required KiB include the
# container work space, and the two figures come from the verified manifest.

set -eu
[ "$#" -eq 2 ] || { echo 'usage: space.sh REQUIRED-KIB REQUIRED-INODES' >&2; exit 2; }
for count do
    case $count in ''|*[!0-9]*) exit 2 ;; esac
done
required=$1 inodes=$2
grep -q ' /data ext[234] ' /proc/mounts
LC_ALL=C df -Pk /data
LC_ALL=C df -Pi /data
blocks=$(LC_ALL=C df -Pk /data | awk 'NR == 2 {print $2, $4}')
IFS=' ' read -r size available <<EOF_BLOCKS
$blocks
EOF_BLOCKS
free_inodes=$(LC_ALL=C df -Pi /data | awk 'NR == 2 {print $4}')
reserve=$((size / 20))
[ "$reserve" -ge 1048576 ] || reserve=1048576
needed=$((required + reserve + 1048576))
printf 'visit: /data: %s KiB and %s inodes available; %s KiB and %s inodes needed\n' \
    "$available" "$free_inodes" "$needed" "$inodes"
if [ "$available" -lt "$needed" ] || [ "$free_inodes" -lt "$inodes" ]; then
    echo 'visit: space: refused' >&2
    exit 1
fi
