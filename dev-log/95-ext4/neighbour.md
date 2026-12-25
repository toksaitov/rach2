# Two faults beside a block of the disk

Both were found in the second reading of 19de648f0d and 392952048e. Each case runs in seconds under KVM, with [`run.sh`](neighbour/run.sh).

## Swap beside a file's block

The buffer cache writes whole pages of the device, and a swap file is written past it. `swapon` took any four neighbouring blocks of 1 KiB as a page, also where they lay across a page's boundary. Since 392952048e ext2 with blocks below 4 KiB is written, so a write of the file's block beside them took the old bytes of the whole page with it, over a swapped page. Nothing reported it.

**[`swapedge.c`](neighbour/swapedge.c)** is process 1. One file has every tenth block, so that the swap file's runs end beside its blocks. A process's 10 MiB go to swap, the other file is written over and synced, and the memory is compared. On 25 December, on x86-64, pages of 2,560 that came back with other bytes:

| Volume | Before | With the repair |
|---|---|---|
| ext2, blocks of 1 KiB | 761 | 0 |
| ext2, blocks of 2 KiB | 253 | 0 |
| ext2, blocks of 4 KiB | 0 | 0 |
| ext4, blocks of 1 KiB | 0 | 0 |

With the repair each page takes blocks that begin at a page's boundary, as Linux's `generic_swapfile_activate` has it. On these volumes, whose files are in pieces of nine blocks, the area is 6,048 KiB in place of 6,128 at 1 KiB.

## A directory's new block

Behind a pointer block, the pointer to a directory's new block may be on the disk before the directory has its first name there. `map_zero` writes the block with one empty entry before that. `ext2_shared_block_new` then wrote it again in two steps, zeros and the entry, and a write of the block between the two left zeros under the pointer.

**[`grow.c`](neighbour/grow.c)** is process 1 and fills one directory with names. [`cut.patch`](neighbour/cut.patch) makes a test kernel that syncs the disk and stops at the thirteenth block of the directory: with `cut=1` between the two old steps, with `cut=2` before the single one that took their place, with `cut=3` after it. On 25 December, on x86-64, on ext2 without a journal:

| Cut | Blocks of 4 KiB | Blocks of 1 KiB |
|---|---|---|
| 1 | `e2fsck -p` stops: directory corrupted, status 4 | the same |
| 2 | mended, status 1 | mended, status 1 |
| 3 | mended, status 1 | mended, status 1 |

`e2fsck -fy` mends all six, and all 815 and 203 names that a cut must keep are there: none can be in such a block, since the directory's size on the disk does not reach it. The status 4 is the harm: recovery's check stops at it, and the kernel's check then finds the zeros inside the size, which `e2fsck -p` has raised, and mounts the volume read-only.
