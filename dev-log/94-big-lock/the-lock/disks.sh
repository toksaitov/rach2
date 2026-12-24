#!/bin/sh
# disks.sh TREE DIR: the four volumes fs.sh mounts, one file each, in DIR
k=$(readlink -f "$1/build/krffs"); mkdir -p "$2" && cd "$2" || exit 1
for f in ext2 vfat exfat krffs; do rm -f $f; truncate -s 64M $f; done
mkfs.ext4 -q -t ext2 -F ext2 && mkfs.vfat -F 32 vfat >/dev/null && mkfs.exfat exfat >/dev/null && "$k/mkfs.krffs" krffs >/dev/null
