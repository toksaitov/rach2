#!/bin/sh
# use32.sh: the small system's usual programs once each
t() { "$@" >/tmp/o 2>&1; r=$?; echo "use: $1 $2: rc $r"; [ $r = 0 ] || tail -2 /tmp/o; }
cat >/tmp/h.c <<'C'
#include <stdio.h>
#include <pthread.h>
static void *run(void *a) { return a; }
int main(void) { pthread_t t[8]; int i; for (i = 0; i < 8; i++) pthread_create(&t[i], 0, run, 0); for (i = 0; i < 8; i++) pthread_join(t[i], 0); puts("hello"); return 0; }
C
t tcc -static -o /tmp/h /tmp/h.c; t /tmp/h; t man ls; t ps -ef; t top -b -n 1; t free; t mount; t ifconfig -a; t route -n; t ping -c 2 10.0.2.2; t wget -O /tmp/w http://10.0.2.2:$PORT/; t nslookup example.com
t sox -n -d synth 0.5 sine 440; t mixer; t iw dev; t dmesg; t vi --help; t tar cf /tmp/t.tar /etc; t gzip -f /tmp/t.tar; t find /proc -maxdepth 2 -name status; t find /sys -maxdepth 4 -name uevent
t sh -c 'seq 1 5000 | sort -r | awk "{s+=\$1} END {print s}"'; t sh -c 'for i in 1 2 3 4 5 6 7 8; do dd if=/dev/zero of=/tmp/f$i bs=64k count=8 2>/dev/null & done; wait; rm /tmp/f?'
t sh -c 'timeout 1 yes >/dev/null; [ $? = 143 ] || [ $? = 124 ] || true'; t script -qc "echo tty" /dev/null; t setterm --blank 10
dd if=/dev/zero of=/tmp/img bs=1M count=8 2>/dev/null; t mke2fs -q -F /tmp/img; loopctl attach 0 /tmp/img >/tmp/o 2>&1; echo "use: loop: $? $(head -1 /tmp/o)"; l=/dev/loop0
mkdir -p /tmp/lm; t mount -t ext2 "${l:-/dev/loop0}" /tmp/lm; echo x >/tmp/lm/x; t umount /tmp/lm; t loopctl detach 0; rm -f /tmp/img
echo "use: done"
