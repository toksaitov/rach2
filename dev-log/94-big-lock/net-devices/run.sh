#!/bin/sh
# run.sh KERNEL PROGRAM MS [-w WORDS] PART...: each part of netdevs.c in a guest
# of its own, at once. Run it in a directory that has PROGRAM and guest.py of
# ../sockets, KRFFS naming the host's krffs; the guests' text is left in o/. For
# the races, KERNEL has the windows of devices.py and WORDS opens one.
kernel=$1 program=$2 ms=$3 words=
shift 3
if [ "$1" = -w ]; then
    words=$2
    shift 2
fi
mkdir -p o t
for part in "$@"; do
    TMPDIR=$PWD/t LIMIT=${LIMIT:-50} python3 guest.py "$kernel" "$program" "o/$part.txt" \
        "nd.cases=$part nd.ms=$ms $words" &
done
wait
for part in "$@"; do
    echo "== $part"
    grep -aE 'netdevs: |race: |panic: [^t]|lockdep: ' "o/$part.txt"
done
