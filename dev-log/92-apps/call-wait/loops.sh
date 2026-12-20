#!/bin/sh
# loops.sh start|stop: in the guest, as root, three loops of the
# unprivileged account test: two shells that fork, exec and read files on
# /data each second, as task 6641's trace had them, and forker, which forks
# with 64 MiB held, execs and reads five times a second; each keeps its
# errors, its rounds and, when it ends, its status in /data/loops.
L=/data/loops
case $1 in
    start)
        mkdir -p $L && chown 1000:1000 $L || exit 1
        # Files on /data, whose reads and execs take the file cache's frames.
        cp /bin/tcc /data/tcc && dd if=/dev/urandom of=/data/big bs=1048576 count=64 2> /dev/null &&
            chmod 0755 /data/tcc && chmod 0644 /data/big || exit 1
        cc -static -o /data/forker /data/forker.c && chmod 0755 /data/forker || exit 1
        (
            busybox setuidgid test sh -c 'n=0; while :; do x=$(date +%T) || echo "date status $?"; n=$((n + 1)); echo $n > /data/loops/1.n; sleep 1; done' >> $L/1.err 2>&1
            echo "loop 1 status $?" >> $L/1.err
        ) < /dev/null > /dev/null 2>&1 &
        echo $! > $L/1.pid
        (
            busybox setuidgid test sh -c 'n=0; while :; do x=$(/data/tcc -v 2>&1) || echo "tcc status $?"; cat /data/big > /dev/null || echo "cat status $?"; n=$((n + 1)); echo $n > /data/loops/2.n; sleep 1; done' >> $L/2.err 2>&1
            echo "loop 2 status $?" >> $L/2.err
        ) < /dev/null > /dev/null 2>&1 &
        echo $! > $L/2.pid
        (
            busybox setuidgid test /data/forker 64 /data/tcc /data/big /data/loops/3.n >> $L/3.err 2>&1
            echo "loop 3 status $?" >> $L/3.err
        ) < /dev/null > /dev/null 2>&1 &
        ;;
    stop)
        echo "test's processes at the end:"
        ps -o pid,user,args | awk '$2 == "test" || $2 == "1000"'
        for i in 1 2 3; do
            echo "loop $i: rounds $(cat $L/$i.n 2> /dev/null); its errors and status:"
            cat $L/$i.err
        done
        for p in $(ps -o pid,user | awk '$2 == "test" || $2 == "1000" { print $1 }'); do
            kill "$p" 2> /dev/null
        done
        ;;
esac
