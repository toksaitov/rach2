#!/bin/sh
# run.sh: issue 6640's load, from the repository's root on the testing host.
#
#   sh run.sh build ARCH
#   [MEM=MiB] [SWAP=MiB] sh run.sh run ARCH TAG KERNEL PORT
#
# build compiles sigloop.c and sigswap.c with the tree's musl and the tree's
# fpuprobe into build/tmp/sigreturn-heap, after `make ARCH=ARCH os-real-image`.
# run boots KERNEL on os-real with memaccept's guest.sh, MEM MiB of memory and
# SWAP MiB of swap (4096 each unless given), SSH on 127.0.0.1:PORT and zswap
# on, starts as the unprivileged account test five sigloops, three loops of
# fpuprobe and one sigswap, runs memaccept's case 3 beside them, lets sigswap
# go on for 100 s more, and prints how each loop ended, the probes' counts
# and the kernel's lines. The guest's directory is build/tmp/sigreturn-heap/
# g-ARCH-TAG, removed on every exit path.

set -u
S=build/tmp/sigreturn-heap
here=$(cd "$(dirname "$0")" && pwd)

case ${1:-} in
    build)
        A=${2:?ARCH}
        mkdir -p "$S"
        case $A in
            x86_64) cc="x86_64-elf-gcc -m64" musl=build/x86_64/vendor-work/musl/install probe=build/x86_64/tests/fpuprobe flags= ;;
            i686) cc="i686-elf-gcc -m32" musl=vendor/musl/install probe=build/tests/fpuprobe flags=-msse2 ;;
            *) echo "run: no architecture $A" >&2; exit 2 ;;
        esac
        for p in sigloop sigswap; do
            # shellcheck disable=SC2086 # cc and flags are words
            $cc $flags -static -nostdlib -nostartfiles -isystem $musl/include -O2 -o "$S/$p-$A" \
                $musl/lib/crt1.o $musl/lib/crti.o "$here/$p.c" $musl/lib/libc.a \
                "$($cc -print-libgcc-file-name)" $musl/lib/crtn.o || exit 1
        done
        make -C tests ARCH="$A" "../$probe" > /dev/null && cp "$probe" "$S/fpuprobe-$A"
        exit
        ;;
    run) shift ;;
    *) echo "usage: run.sh build ARCH | run ARCH TAG KERNEL PORT" >&2; exit 2 ;;
esac

A=$1 TAG=$2 K=$3 PORT=$4
G=$PWD/$S/g-$A-$TAG
O=$PWD/$S/ma-$A-$TAG
KEY=krffs/rach2_demo_ed25519
g() { ssh -i "$KEY" -p "$PORT" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"; }
cleanup() { ARCH=$A sh tools/lenovo/memaccept/guest.sh down "$G" > /dev/null 2>&1; }
trap cleanup EXIT
rm -rf "$G" "$O"
ARCH=$A KERNEL=$K sh tools/lenovo/memaccept/guest.sh up "$G" "${MEM:-4096}" "${SWAP:-4096}" "$PORT" 4 || exit 1
g 'uname -a; head -n 3 /proc/meminfo; z=/sys/module/zswap/parameters/enabled;
   [ -w $z ] && echo 1 > $z && echo "zswap: enabled $(cat $z)" || echo "zswap: none"'
g 'mkdir -p /data/t && chown 1000:1000 /data/t'
for p in fpuprobe sigloop sigswap; do
    g "cat > /data/t/$p && chmod 755 /data/t/$p" < "$S/$p-$A"
done
for i in 1 2 3 4 5; do
    g "setsid sh -c 'busybox chpst -u test:test /data/t/sigloop /data/t/loop$i.count; echo \$? > /data/t/loop$i.status' > /dev/null 2>&1 < /dev/null &"
done
for j in 1 2 3; do
    g "setsid busybox chpst -u test:test sh -c 'cd /data/t; n=0 f=0; while [ ! -e stop ]; do /data/t/fpuprobe > last$j.out 2>&1; rc=\$?; if [ \$rc = 0 ]; then n=\$((n + 1)); else f=\$((f + 1)); { cat last$j.out; echo \"status \$rc at \$(cut -d\" \" -f1 /proc/uptime) s\"; } > fail$j.\$f.out; fi; echo \"\$n \$f\" > count$j; done' > /dev/null 2>&1 < /dev/null &"
done
g "setsid sh -c 'busybox chpst -u test:test /data/t/sigswap /data/t/swap.count > /data/t/swap.out 2>&1; echo \$? > /data/t/swap.status' > /dev/null 2>&1 < /dev/null &"
i=0
until g 'grep -q "frame state" /data/t/swap.out' 2> /dev/null; do
    i=$((i + 1))
    [ $i -lt 60 ] || { echo "run: sigswap did not start"; break; }
    sleep 1
done
g 'cat /data/t/swap.out'
sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -c 3 -k "$KEY" -p "$PORT" -o "$O" 127.0.0.1
echo "run: case 3 ended at $(date +%T); sigswap goes on for 100 s"
sleep 100
g 'touch /data/t/stop; sleep 3; cd /data/t
   for i in 1 2 3 4 5; do
       echo "loop $i: $(cat loop$i.status 2> /dev/null || echo alive), rounds and SIGCHLDs $(cat loop$i.count)"
   done
   echo "fpuprobe: passes and failures: $(cat count1) / $(cat count2) / $(cat count3)"
   for f in fail*.out; do [ -f "$f" ] && { echo "== $f"; cat "$f"; }; done
   echo "sigswap: rounds, faulted, major, wrong: $(cat swap.count), $(cat swap.status 2> /dev/null || echo running)"
   grep -E "^(pswpin|pswpout|zswpin|zswpout)" /proc/vmstat
   echo "kernel: heap refusals: $(dmesg | grep -c "no room or no frame")"
   dmesg | grep -E "kheap: [0-9]+ pages|oom: killed|fpu:"'
