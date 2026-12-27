# The data of removed files

Beside programs that make, rename and remove many small files, a `syncfs` on ext4 took five times as long as on Linux. Most of what it waited for was the data of files that were gone by then. The driver now leaves that data unwritten, as Linux does (#7287); [ext2.Readme.md](../../rach2/sys/fs/ext2.Readme.md#a-write-on-a-volume-with-a-journal) has the rules.

## Where the time went

A disk in memory that writes 64 MiB a second has two programs on it. Each writes files of 64 KiB, renames each over one of 50 names and removes every fifth. Beside them a third writes 2 MiB and calls `syncfs`, or stores in 2 MiB of a mapped file and calls `msync` ([sync.sh](sync-beside-writers/sync.sh), loads `syncfs-files` and `msync-files`). A kernel with counters divided one call of some 350 ms:

* **The data of removed files**: 12 to 33 MiB, nearly all of the time. The first pass of the sync wrote it, and the writers and the flusher did beside the commit, since it filled the cache up to its limit.
* **The data of the others**: the 2 MiB of the caller and 5 MiB in 82 files, 110 ms.
* **The log, the commit block and the flushes**: 1 to 3 ms, up to 33 when others wrote. This disk answers a flush at once.

## What changed

1. The last put of a removed file drops what is dirty of it, unless the transaction under way names its data.
2. A commit writes the data that was dirty when its transaction closed. It went by the number of the inode, so it wrote the files that had got the numbers of removed ones since, as much again.
3. The pass over the device that ends a `syncfs` leaves the data of files written since the call began. It wrote them once more; Linux writes the volume's own blocks there (`sync_blockdev`).

| Median, and the longest, in ms | Before | After | Linux 6.12.107 |
|---|---:|---:|---:|
| `syncfs`, ext4, 256 MiB, x86-64 | 452, 630 | 190, 310 | 83, 109 |
| the same, i686 | 378, 704 | 190, 192 | |
| `syncfs`, ext4, 2 GiB, x86-64 | 410, 805 | 111, 113 | 130, 184 |
| `syncfs`, ext3, 256 MiB, x86-64 | 423, 757 | 114, 120 | 199, 268 |
| `msync`, ext4, 256 MiB, x86-64 | 337, 658 | 110, 119 | 62, 64 |
| the same, i686 | 344, 667 | 110, 113 | |
| `msync`, ext3, 256 MiB, x86-64 | 349, 362 | 115, 127 | 30, 49 |

One run of 4 s each on 27 December 2026, two guests at a time, on a host that others used. The writers got through some 15 times as many files as before.

## What is left of the difference

* **5 MiB of files that are still there.** Every closed file is in the next commit with its data (`ext2_fresh_close`, `ext2_fresh_end` in ext2_fresh.c), where Linux does that for a file that replaces another (`ext4_alloc_da_blocks`, fs/ext4/inode.c). It is what keeps a new file whole after a cut, and stays.
* **A second commit on a small volume.** A freed block is given out again once its removal is committed. The writers use up what is free on 256 MiB in a fifth of a second, and then ask for a commit, which the `syncfs` finds under way and waits for. On 2 GiB that does not happen.

## What must hold, by cuts of the power

[gone.py](removed-data/gone.py) logs what a guest writes while [three programs](removed-data/gone.c) make, replace and remove files beside syncs. It takes the volume as a cut would leave it at each flush, once with nothing after it and once with a part. Each sector names its file and its place, so any other byte in a file shows. The three also read files that have lost their names. A kernel without one of the rules fails each time ([broken.py](removed-data/broken.py)), on x86-64 with ext4:

| Taken out | Cuts | With a wrong file |
|---|---:|---:|
| nothing | 117 | 0 |
| `due`: a commit gets the data it names of a file removed meanwhile | 224 | 159 |
| `number`: a new file's removal leaves the data of the one that had its number | 176 | 112 |
| `close`: a commit writes all that was dirty when it closed | 423 | 412 |
| `held`: a freed block waits for the commit of its removal | 117 | 94 |
| `open`: a file without a name keeps its data while it is open | 177 | 156, and 1,156 wrong reads |
| `named`: a file that gets a name has its data in the same commit | 403 | 392 |

The whole kernel has no wrong file on ext4 with blocks of 4 and of 1 KiB and on ext3, on i686 either. [kept.py](sync-beside-writers/kept.py), which cuts at each return of a `syncfs` or an `msync`, finds all that was written before the call: on the volume, through an overlay and in an image on a loop device.

## The blocks a file gives up

A truncation and a punched hole dropped nothing of the blocks they took out of a file: what was dirty of them was written once, to blocks that were free by then. Linux drops the pages before the transaction (`truncate_pagecache` in `ext4_setattr`, `truncate_pagecache_range` in `ext4_punch_hole`, fs/ext4/inode.c). The driver now drops that data in the handle that takes the blocks out of the file (#7290), by the rule of a removed file: what the commit under way names of the file was dirty when its transaction closed and is written, and the rest is dropped. The block itself is given out only once that handle's transaction is committed, as before.

A program writes 1 MiB to a file, cuts it to 1 KiB and calls `syncfs`, eight times (`g.rounds=8`). The disk got 8,544 KiB before and gets 384 KiB.

With `g.cut=1` the three programs also cut files that have just got their names: to half, by another file written in their place, and by a hole. A cut of the power must leave each with the old length and its bytes, or with the new one. The rule `cut` of [broken.py](removed-data/broken.py) takes out the look at the commit under way, so that what it names of a cut block is dropped too:

| `g.cut=1` | Cuts | With a wrong file | Without the rule |
|---|---:|---:|---:|
| ext4, x86-64 | 139 | 0 | 144 of 250 |
| ext4, blocks of 1 KiB | 107 | 0 | 61 of 127 |
| ext3 | 118 | 0 | 149 of 217 |
| ext4, i686 | 133 | 0 | 199 of 252 |
| ext3, i686 | 125 | 0 | |

A new end inside a block is the one case with a third outcome: the zeros behind it in that block may reach the disk before the new size is committed, as on Linux (`ext4_block_truncate_page`). The programs cut at a multiple of 4 KiB for that reason.
