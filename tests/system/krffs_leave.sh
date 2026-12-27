#!/bin/sh
# krffs_leave.sh: leave a KRFFS root as systemd's last stage does. BusyBox's
# init, as pid 1 of the disk of `tests/run shutdown`, runs this from its
# /etc/inittab. It makes a root in memory and has init become krffs_left.sh
# there, since what runs from the KRFFS root keeps it mounted.
set -e
b=/bin/busybox
new=/left
$b mkdir $new
$b mount -t tmpfs none $new
$b mkdir $new/bin $new/dev $new/proc $new/old
$b cp $b $new/bin/busybox
$b mount -o bind /dev $new/dev
$b mount -o bind /proc $new/proc
$b cp /root/left $new/left
$b kill -QUIT 1
