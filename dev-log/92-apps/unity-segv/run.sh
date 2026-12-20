#!/bin/sh
# run.sh: issue 6643's load, from the repository's root on the testing host:
# gcstorm.c, which asks of the kernel what Unity's editor asks, beside the
# loads of memaccept's case 1, on an x86-64 guest with the Lenovo's
# floating-point state.
#
#   sh run.sh build
#   [MEM=MiB] [SWAP=MiB] [ANON=MiB] [FILE=MiB] [WORKERS=N] \
#       sh run.sh run TAG KERNEL PORT [SECONDS]
#
# build compiles gcstorm.c with the tree's musl into build/tmp/unity-segv,
# after `make ARCH=x86_64 os-real-image`. run boots KERNEL on os-real with
# memaccept's guest.sh under KVM, four processors with AVX and without
# AVX-512, as the Lenovo's Haswell has, MEM MiB of memory (6144 unless
# given) and SWAP MiB of swap (8192), SSH on 127.0.0.1:PORT, zswap on and the
# memory list's settings where the guest takes them; starts gcstorm as the
# unprivileged account test with WORKERS workers (24), ANON MiB of anonymous
# memory (1024) and a file of FILE MiB (512) on /data, a volume of 1 GiB;
# runs memaccept's case 1 with its loads alone, the 2 GiB tmpfs and the 4 GiB
# cycler, for SECONDS (1200 unless given) beside it; and prints gcstorm's
# output and status, the kernel's counts and its lines on memory and faults.
# The guest's directory is build/tmp/unity-segv/g-TAG, removed on every exit
# path; the case's records stay in build/tmp/unity-segv/ma-TAG.

set -u
S=build/tmp/unity-segv
here=$(cd "$(dirname "$0")" && pwd)

case ${1:-} in
    build)
        mkdir -p "$S"
        cc="x86_64-elf-gcc -m64" musl=build/x86_64/vendor-work/musl/install
        # shellcheck disable=SC2086 # cc is words
        exec $cc -static -nostdlib -nostartfiles -isystem $musl/include -O2 -o "$S/gcstorm" \
            $musl/lib/crt1.o $musl/lib/crti.o "$here/gcstorm.c" $musl/lib/libc.a \
            "$($cc -print-libgcc-file-name)" $musl/lib/crtn.o
        ;;
    run) shift ;;
    *) echo "usage: run.sh build | run TAG KERNEL PORT [SECONDS]" >&2; exit 2 ;;
esac

[ $# -ge 3 ] || { echo "usage: run.sh run TAG KERNEL PORT [SECONDS]" >&2; exit 2; }
TAG=$1 K=$2 PORT=$3 SECONDS_=${4:-1200}
G=$PWD/$S/g-$TAG
O=$PWD/$S/ma-$TAG
KEY=krffs/rach2_demo_ed25519
g() { ssh -i "$KEY" -p "$PORT" -o BatchMode=yes -o ConnectTimeout=10 -o LogLevel=ERROR \
    -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null root@127.0.0.1 "$@"; }
cleanup() { ARCH=x86_64 sh tools/lenovo/memaccept/guest.sh down "$G" > /dev/null 2>&1; }
trap cleanup EXIT
trap 'exit 1' INT TERM
rm -rf "$G" "$O"
ARCH=x86_64 KERNEL=$K CPU=host,invtsc=on,avx512f=off,pku=off \
    sh tools/lenovo/memaccept/guest.sh up "$G" "${MEM:-6144}" "${SWAP:-8192}" "$PORT" 4 || exit 1
g 'uname -a; head -n 3 /proc/meminfo; dmesg | grep -m 1 "fpu: "
   z=/sys/module/zswap/parameters
   [ -w $z/enabled ] && echo 1 > $z/enabled && echo lz4 > $z/compressor && echo 20 > $z/max_pool_percent
   echo "zswap: enabled $(cat $z/enabled 2> /dev/null || echo none)"
   for s in swappiness=100 page-cluster=0 watermark_scale_factor=125 overcommit_memory=0; do
       f=/proc/sys/vm/${s%%=*}
       [ -w $f ] && echo ${s#*=} > $f
       echo "vm.${s%%=*} $(cat $f 2> /dev/null || echo none)"
   done
   mkdir -p /data/t && chown test:test /data/t'
g 'cat > /data/t/gcstorm && chmod 755 /data/t/gcstorm' < "$S/gcstorm"
g "setsid sh -c 'cd /data/t; busybox chpst -u test:test /data/t/gcstorm /data/t $((SECONDS_ + 120)) ${WORKERS:-24} ${ANON:-1024} ${FILE:-512} > out 2> err; echo \$? > status' > /dev/null 2>&1 < /dev/null &"
i=0
until g 'grep -q "begin:" /data/t/out' 2> /dev/null; do
    i=$((i + 1))
    [ $i -lt 300 ] || { echo "run: gcstorm did not start"; g 'cat /data/t/err /data/t/status'; exit 1; }
    sleep 1
done
g 'cat /data/t/out'
echo "run: case 1's loads for $SECONDS_ s from $(date +%T)"
sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -u - -c 1 -w "$SECONDS_" -k "$KEY" -p "$PORT" \
    -o "$O" 127.0.0.1
echo "run: case 1 ended at $(date +%T); gcstorm runs to its end"
i=0
until g 'test -s /data/t/status' 2> /dev/null; do
    i=$((i + 1))
    [ $i -lt 600 ] || { echo "run: gcstorm did not end"; break; }
    sleep 2
done
g 'cd /data/t
   echo "gcstorm: status $(cat status 2> /dev/null || echo running)"
   cat out; head -n 40 err
   grep -E "^(pswpin|pswpout|zswpin|zswpout|pgmajfault|oom_kill|workingset_refault_file|pgsteal_kswapd|pgsteal_direct) " /proc/vmstat
   echo "kernel: heap refusals $(dmesg | grep -c "no room or no frame"), user page refusals $(dmesg | grep -c "user page: refused")"
   dmesg | grep -E "oom: |user exception|vm: fault: killing|fpu:|kheap: [0-9]+ pages" | tail -n 40'
