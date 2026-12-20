#!/bin/sh
# desk-loops.sh start|stop: loops.sh's loops on the installed system, as root:
# the account test's bash loop of task 6641's trace, a bash loop that execs
# python3 and reads a 64 MiB file, and forker, built with the system's gcc,
# each keeping its errors, rounds and status in /var/tmp/loops.
L=/var/tmp/loops
B=/run/current-system/sw/bin
case $1 in
    start)
        mkdir -p $L && chown test $L || exit 1
        dd if=/dev/urandom of=$L/big bs=1048576 count=64 2> /dev/null && chmod 0644 $L/big || exit 1
        gcc -O -o $L/forker /var/tmp/forker.c && chmod 0755 $L/forker || exit 1
        (
            runuser -u test -- $B/bash -c 'n=0; while :; do x=$(date +%T) || echo "date status $?"; n=$((n + 1)); echo $n > /var/tmp/loops/1.n; sleep 1; done' >> $L/1.err 2>&1
            echo "loop 1 status $?" >> $L/1.err
        ) < /dev/null > /dev/null 2>&1 &
        (
            runuser -u test -- $B/bash -c 'n=0; while :; do x=$(python3 -c "print(1)" 2>&1) || echo "python3 status $? $x"; cat /var/tmp/loops/big > /dev/null || echo "cat status $?"; n=$((n + 1)); echo $n > /var/tmp/loops/2.n; sleep 1; done' >> $L/2.err 2>&1
            echo "loop 2 status $?" >> $L/2.err
        ) < /dev/null > /dev/null 2>&1 &
        (
            runuser -u test -- $L/forker 64 $B/true $L/big $L/3.n >> $L/3.err 2>&1
            echo "loop 3 status $?" >> $L/3.err
        ) < /dev/null > /dev/null 2>&1 &
        ;;
    stop)
        echo "test's processes at the end:"
        ps -u test -o pid,args
        for i in 1 2 3; do
            echo "loop $i: rounds $(cat $L/$i.n 2> /dev/null); its errors and status:"
            cat $L/$i.err
        done
        pkill -u test
        ;;
esac
