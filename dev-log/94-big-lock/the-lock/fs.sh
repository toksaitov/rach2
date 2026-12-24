#!/bin/sh
# fs.sh: mount, write, read back and unmount each file system type once. DISKS
# names the disks of ext2, vfat, exfat and krffs, in that order.
m=/tmp/fsm; mkdir -p $m
work() # NAME: the usual calls on a writable directory
{
    d=$m/dir; mkdir $d && echo hello >$d/a && dd if=/dev/zero of=$d/big bs=64k count=48 2>/dev/null &&
        mv $d/a $d/b && cat $d/b >/dev/null && ls -la $d >/dev/null && { chmod 600 $d/b 2>/dev/null; ln $d/b $d/c 2>/dev/null
        ln -s b $d/l 2>/dev/null; truncate -s 100 $d/big 2>/dev/null; :; } && sync && rm -r $d
}
one() # TYPE SOURCE OPTIONS w|r
{
    if mount -t "$1" $3 "$2" $m; then
        if [ "$4" = w ]; then work; else find $m -maxdepth 2 >/dev/null 2>&1; fi
        r=$?; df $m >/dev/null 2>&1; umount $m; echo "fs: $1: work $r umount $?"
    else echo "fs: $1: mount failed"; fi
}
set -- $DISKS
one ext2 "$1" "" w; one vfat "$2" "" w; one exfat "$3" "" w; one krffs "$4" "" w
one tmpfs none "-o size=16m" w; one proc proc "" r; one sysfs sysfs "" r; one debugfs none "" r
one devtmpfs none "" r; one devpts devpts "" r; one mqueue none "" r; one pstore none "" r
one cgroup2 none "" r; one fusectl none "" r
mkdir -p /tmp/ov && mount -t tmpfs none /tmp/ov && mkdir /tmp/ov/l /tmp/ov/u /tmp/ov/w && echo x >/tmp/ov/l/f &&
    one overlay none "-o lowerdir=/tmp/ov/l,upperdir=/tmp/ov/u,workdir=/tmp/ov/w" w; umount /tmp/ov
rmdir $m /tmp/ov; echo "fs: done"
