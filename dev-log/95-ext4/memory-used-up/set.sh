#!/bin/sh
# set.sh TAG LOAD: LOAD on the kernels k/TAG64 and k/TAG32 in guests of 512 MB
# with one processor and four, in two pairs of guests, or in the PAIR given, 1
# (x86_64 with 4, i686 with 1) or 2 (x86_64 with 1, i686 with 4); a verdict and
# the kernel's lines of a kill for each. The loads that must end with nothing
# killed: lenovo; with the runaway alone killed: alone, reader, readers, mix,
# swap and both. thrash and deep do not fit in memory but fit with swap, and
# FAIL there says only that nothing was killed.
cd "$(dirname "$0")" || exit 1
export TMPDIR=$PWD/d LIMIT=${LIMIT:-100}
tag=$1 load=$2 end="k.after=6 k.limit=70"
case $load in
alone) w="k.read=0" ;;
reader) w="k.read=1 k.idle=64" ;;
swap) w="k.read=0 k.swap=1 k.idle=64" ;;
both) w="k.read=1 k.swap=1 k.idle=64" ;;
readers) w="k.read=1 k.readers=4 k.idle=64" ;;
mix) w="k.read=1 k.mix=1 k.idle=64" ;;
thrash) w="k.read=1 k.swap=1 k.idle=16 k.hog=560" swap=d/swap512.img ;;
deep) w="k.read=1 k.swap=1 k.idle=16 k.hog=900" swap=d/swap512.img ;;
lenovo) w="k.read=1 k.swap=1 k.idle=200 k.every=200 k.lenovo=1 k.quiet=50" swap=d/swap512.img ;;
*) echo "set: no load $load"; exit 2 ;;
esac
one() {
    n=$tag-$load-$1-$2
    ./run.sh "$n" "k/$tag$1" "kill-$1" "$2" 512 "$w $end" d/big.img ${swap:-d/swap.img}
    echo "== $load, $1 bits, $2 processors: $(tr -d '\r' < "l/$n.log" | grep -a '^KILL' | tr '\n' ' ')"
    tr -d '\r' < "l/$n.log" | grep -aE 'oom: |panic: [^t]|lockdep|BUG' | cut -c1-230
}
# room: wait up to WAIT seconds, 100, until two guests leave 25 GB of both free.
room() {
    left=${WAIT:-100}
    while :; do
        a=$(awk '/^MemAvailable/{print int($2/1048576)}' /proc/meminfo) s=$(df --output=avail -BG /dev/shm | tail -1 | tr -dc 0-9)
        [ "$a" -ge 28 ] && [ "$s" -ge 27 ] && return
        [ "$left" -gt 0 ] || { echo "set: $tag $load: no room: memory $a GB, shm $s GB"; exit 1; }
        sleep 5; left=$((left - 5))
    done
}
case ${PAIR:-12} in *1*) room; one 64 4 & one 32 1 & wait ;; esac
case ${PAIR:-12} in *2*) room; one 64 1 & one 32 4 & wait ;; esac
