# Where a file has its holes, and when it was made

`lseek` called the whole of every file data, so a copy of a file with holes took its full size, and `statx` told no program when a file was made. Both are answered since #7189 as Linux 6.12 does. [holes/holes.c](holes/holes.c) asks for both as process 1 of a guest, and [holes/run.sh](holes/run.sh) runs it on our kernel of either architecture and on Linux.

## The holes

A file of 1 MiB with two blocks written, copied by what `SEEK_DATA` and `SEEK_HOLE` say:

| Kernel | Data of the file on ext4 | The copy |
|---|---|---|
| ours before | 0 to 1,048,676 | the file, of the full size |
| ours now, i686 and x86-64 | 65,536 to 69,632 and 696,320 to 700,416 | the file, small |
| Linux 6.12.107 | the same | the same |

The other rows ask before and after a sync, after the page cache was dropped, behind `fallocate`, a punched hole and a store into a mapping, in a file of 5 GiB, on tmpfs and on an overlay, and on ext3 and ext2. On ext4 every answer is Linux's, and on tmpfs too since #7230. Until then what `fallocate` had set aside there was data, so that a copy of it was larger and never wrong. Now a page of it is a hole until it is written, stored into or read through a mapping, or taken to swap, as on Linux. Linux calls it data also once a second `fallocate` has asked for it, and since #7235 it is so here.

**A hole that has bytes would lose them in every copy.** So two rows store into 2,048 pages, by `write` and through a mapping, and ask for each page at once whether it lies in a hole. None does. A store through a mapping takes its block only when it is written back, where Linux takes it at the fault, so the pages are written to the file before the map is asked (`vfs_seek_extent`). With that line taken out, 2,030 of the 2,048 pages lay in a hole, and the copy of a mapped file was another file.

FAT32, exFAT and the KRFFS root stay as they were, data to the end of the file, as Linux has FAT32 and exFAT. So does a FUSE mount: a server is not asked (`FUSE_LSEEK`), and a copy from there is larger and never wrong.

## The time a file was made

ext2, ext3 and ext4 with inodes of 256 bytes, tmpfs, FAT32 and exFAT have it, and an overlay passes on that of the file it shows. It stays through a write, a `chmod`, `utimensat`, a rename and, on a disk, a new mount. The driver had kept it in the inode all along.
