#!/bin/sh
# wset.sh TAG BITS MEM CPUS: wsetmusl in one guest of MEM MB on TAG's kernel
cd "$(dirname "$0")" || exit 1
export TMPDIR=$PWD/d LIMIT=${LIMIT:-280} SNAP=,snapshot=off
n=$1-wset$3-$2-$4 need=$((25 + ($3 * 5 / 2 + 1023) / 1024))
a=$(awk '/^MemAvailable/{print int($2/1048576)}' /proc/meminfo) s=$(df --output=avail -BG /dev/shm | tail -1 | tr -dc 0-9)
[ "$a" -ge "$need" ] && [ "$s" -ge $((25 + ($3 * 3 / 2 + 1023) / 1024)) ] || { echo "$n: no room: memory $a GB, shm $s GB"; exit 1; }
rm -f "d/$n.img"; truncate -s $(($3 * 5 / 4 + 120))M "d/$n.img"; mke2fs -q -F -t ext2 -b 4096 "d/$n.img"
trap 'rm -f "d/$n.img"' EXIT
./run.sh "$n" "k/$1$2" "wset-$2" "$4" "$3" "" "d/$n.img"
echo "== wsetmusl, $1, $2 bits, $3 MB, $4 processors (room before: memory $a GB, shm $s GB)"
tr -d '\r' < "l/$n.log" | grep -aE '^(WSET|wset|END)|oom: |panic: [^t]' | cut -c1-200
tr -d '\r' < "l/$n.log" | grep -a '^S ' | tail -n 1
