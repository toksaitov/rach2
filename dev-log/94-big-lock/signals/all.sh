#!/bin/bash
# all.sh: every program of the page once, in guests of 4 processors: on the
# kernels x64, i686, dep and dep32, and i386 programs on x64
cd /tmp/6922 || exit 1
R="/musl/nsmusl;/musl/usermap;/musl/callsmusl;/musl/pidfdmusl;/musl/waitidmusl;/musl/ptracemusl;/musl/sigmusl;/musl/sigwakemusl;/musl/capmusl;/musl/suidmusl;/musl/prctlmusl;/musl/schedmusl;/musl/unixmusl;/musl/stackmusl;/musl/tracerend;/musl/timersig;/musl/sigframemusl;/musl/timerfdmusl;/musl/seccompmusl;/musl/markmusl;/musl/coremusl;/musl/ptymusl;/musl/ptyjob 300;/musl/callholds;/musl/idrace 100000;/musl/sigrace cont 2000 3000;/musl/sigrace mark 20000 600;/musl/sigrace reset 5000;/musl/sigrace core 100 2000;/musl/cgpark 100;/musl/execfind 5000;/musl/execfind 5000 ns"
one() {
    n=$1; shift
    SETID=1 ROOT=48M MEM=1G SHOW=/proc/lockdep_stats LINES_=90 bash g/guest.sh f-$n "$@" "$R" > l/f-$n.sum
    echo "== $n: $(head -1 l/f-$n.sum) passed $(grep -c "status 0 in" l/f-$n.sum)"
    grep -v "status 0 in\|^== " l/f-$n.sum | cut -c1-200
    grep -h "reports" l/f-$n.log
}
one x64 x64 300 & one i686 i686 300 & one dep dep 300 & wait
one dep32 dep32 300 & (export PARCH=i686; one ia32 x64 300) & wait
