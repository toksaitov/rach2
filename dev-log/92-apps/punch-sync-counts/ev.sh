#!/bin/sh
# ev.sh NAME KERNEL MS: the everyday load on KERNEL, each flush held MS ms.
name=$1 kernel=$2 ms=$3; w=$(cd "$(dirname "$0")" && pwd); out=$PWD/build/tmp/punch-sync-counts; d=/dev/shm/punch-sync-$name
rm -rf "$d"; mkdir -p "$d"; nbd=
trap 'test -z "$nbd" || kill $nbd; rm -rf "$d"' EXIT
cp /dev/shm/punch-sync-evbase.disk "$d/disk" --sparse=always
python3 -I $w/slownbd.py "$d/disk" "$d/nbd.sock" "$ms" & nbd=$!
sleep 1
python3 -I $w/count2.py "$kernel" "nbd:unix:$d/nbd.sock" "$d/out"
mkdir -p "$out"; cp "$d/out" "$out/$name.out"
e2fsck -fn "$d/disk?offset=1048576" > "$out/$name.fsck" 2>&1; echo "fsck $?" >> "$out/$name.fsck"
