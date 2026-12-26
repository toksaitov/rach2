#!/bin/sh
# disks.sh: make the disks of set.sh in d/: big.img, an ext2 volume whose file
# big has 163840 pages, each beginning with its own number, and two swap areas.
# It takes 640 MB of memory when the directory is in memory.
set -eu
cd "$(dirname "$0")"; mkdir -p d/src
python3 -I -c 'import struct,sys; [sys.stdout.buffer.write(struct.pack("<I", i) + b"\5" * 4092) for i in range(163840)]' > d/src/big
rm -f d/big.img d/swap.img d/swap512.img
truncate -s 700M d/big.img; mke2fs -q -F -t ext2 -b 4096 -d d/src d/big.img; rm -r d/src
truncate -s 128M d/swap.img; truncate -s 1G d/swap512.img; chmod 600 d/swap*.img
mkswap d/swap.img > /dev/null; mkswap d/swap512.img > /dev/null
