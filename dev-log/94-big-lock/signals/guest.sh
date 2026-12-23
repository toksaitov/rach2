#!/bin/bash
# guest.sh NAME KERNEL LIMIT RUN [WORD...]: a guest of KERNEL (x64, i686, dep or
# dep32) that runs the lines of RUN ("prog args;prog args") and powers off, its
# console in l/NAME.log. PARCH=i686 gives the 64-bit kernel i386 programs. SHOW
# is a list of files to copy to the console at the end; CPUS and MEM are QEMU's.
# SETID=1 stages the set-id copies that suidmusl, prctlmusl and nsmusl exec.
cd /tmp/6922 || exit 1
P=/home/testing/rach2/build/worktrees/prepare/build
n=$1 k=$2 l=$3 r=$4; shift 4
K=${KDIR:-/tmp/6922/src}
case $k in
x64) f=$K/build/x86_64/rach2/kernel a=x86_64 ;;
b64) f=/tmp/6922/base/build/x86_64/rach2/kernel a=x86_64 ;;
b32) f=/tmp/6922/base/build/rach2/kernel a=i686 ;;
i686) f=$K/build/rach2/kernel a=i686 ;;
dep) f=$K/build/x86_64/rach2-lockdep/kernel a=x86_64 ;;
dep32) f=$K/build/rach2-lockdep/kernel a=i686 ;;
*) f=$k a=${PARCH:-x86_64} ;;
esac
a=${PARCH:-$a}
mkdir -p l
t=$(mktemp -d /tmp/6922/t.XXXXXX) || exit 1
trap 'rm -rf "$t"' EXIT
echo "$r" | tr ';' '\n' | sed 's/^ *//' > $t/run
echo "${SHOW:-}" | tr ' ' '\n' | sed '/^$/d' > $t/show
{
    printf 'dir 0755 /sbin\ndir 0755 /bin\ndir 0755 /etc\ndir 0755 /musl\ndir 1777 /tmp\ndir 0755 /mnt\n'
    printf 'file 0755 /sbin/init %s\nfile 0755 /bin/sh %s\n' /tmp/6922/p/$a/init /tmp/6922/p/$a/sh
    printf 'file 0644 /etc/run %s\nfile 0644 /etc/show %s\n' $t/run $t/show
    for p in $(sed 's/ .*//' $t/run | sort -u) ${ALSO:-}; do
        printf 'file 0755 %s %s\n' $p /tmp/6922/p/$a/$(basename $p)
    done
    if [ -n "${SETID:-}" ]; then
        printf 'file 04755:0:0 /suidhelper.suid /tmp/6922/p/%s/suidhelper\n' $a
        printf 'file 04755:0:0 /musl/suidmusl.suid /tmp/6922/p/%s/suidmusl\n' $a
        printf 'file 0111:0:0 /musl/suidmusl.xonly /tmp/6922/p/%s/suidmusl\n' $a
    fi
} > $t/list
truncate -s ${ROOT:-16M} $t/root && $P/krffs/mkfs.krffs $t/root > /dev/null &&
    STAGEIMAGE_DEPS=/dev/null $P/krffs/stageimage.krffs $t/list $t/root > $t/st 2>&1 || { cat $t/st; exit 1; }
s=$(date +%s)
timeout $l qemu-system-x86_64 -nodefaults -display none -machine q35 -accel kvm -cpu host -m ${MEM:-512M} -smp ${CPUS:-4} \
    -no-reboot -kernel $f -initrd $t/root -append "$*" -serial file:$t/log -monitor none < /dev/null > $t/err 2>&1
q=$?
tr -d '\r\000' < $t/log > l/$n.log
echo "== $n: qemu status $q after $(($(date +%s) - s)) s"
head -5 $t/err
grep -n "^run: .* in .* ms\|FAIL\|panic\|lockdep: \|possible\|BUG\|stuck\|lost:" l/$n.log | cut -c1-220 | head -${LINES_:-60}
