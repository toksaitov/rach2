# A start that waited for a large file's write-back

[Issue #6787](https://github.com/toksaitov/rach2/issues/6787) asked what a small program's start waited for on the LENOVO on 22 December 2026 at 08:38:12 (UTC+6), when pid 1 stood 2.2 s in `wait_for_vfork_done`, 14 s after a core file of 388 MB was written. The helper it started waited neither for memory, nor for the processor, nor for the big lock.

## Result

* In QEMU a start waits up to 1.96 s when its path walk looks up a name in the directory that holds a new large file. The block of the directory that names the file may reach the disk only after the file's inode, and the inode only after the file's data. Write-back takes hold of the directory's block first and then writes all of that (`write_follower`, `rach2/sys/fs/bcache.c`), with the disk's flushes. The walk (`exec_open`, `ext2_lookup`, `dir_header`, `ext2_read_bytes`) asked the cache for the same block and slept until the hold ended.
* The hold guards the order of the writes. The writer stores nothing in the block, so a reader need not wait. Linux's `sb_bread` returns such a buffer at once when it is up to date.
* The repair marks a buffer that its holder only writes out, and ext2's read function, `ext2_read_bytes`, copies the bytes from it under the cache's spinlock (`bcache_copy_written`). The order of the writes and the flushes are as before. The longest start under the same load is then 0.11 s, and 0.29 s on a disk with costly flushes.
* It is not shown that the LENOVO's start met this block. The signs agree: a large new file, a wait of about two seconds, no memory, processor or big lock in it. A core file goes to the working directory of its process, so the wait needs a lookup in that directory. The same load on the LENOVO, or the place of the core file, settles it.

## The load

[`slow-start/run.sh`](slow-start/run.sh) boots [`slow-start/ssinit.c`](slow-start/ssinit.c) as process 1 under KVM with 2 processors: a data partition on AHCI with its writes held to 58 MB/s, the root an ext2 image on a loop device over it, swap on the same disk, and the memory settings of `nix/memory`. A process holds and touches 7,000 of 8,192 MiB, another appends and fsyncs 4 KiB on the root each second, and a third dumps a core of 400 MB every 9 s or more. Beside them a program is started by vfork and execve four times a second. When a start is 300 ms late, [`slow-start/catch.py`](slow-start/catch.py) stops the guest with gdb and keeps every thread's kernel calls. The rows with costly flushes serve the disk by [`punch-sync-counts/slownbd.py`](punch-sync-counts/slownbd.py), 5 ms for a flush and 5 ms more for each MiB written since the one before.

## The starts

Each row is one run of 45 to 60 s. Every program started had not been read before, but for the first row's, of which half had. "Trial" is 50d121037, the LENOVO's kernel; "before" is the milestone at 8eae1a4ff; "after" is that with the repair.

| Load | Kernel | Starts | Longest, s | Over 0.5 s |
| --- | --- | ---: | ---: | ---: |
| Core in another directory | trial | 177 | 0.025 | 0 |
| Core among the programs | trial | 160 | 1.775 | 4 |
| Core among the programs | before | 222 | 0.884 | 3 |
| Core among the programs, again | before | 168 | 0.740 | 3 |
| Core among the programs | after | 231 | 0.114 | 0 |
| Core among the programs, costly flushes | before | 211 | 1.955 | 2 |
| Core among the programs, costly flushes | after | 213 | 0.291 | 0 |
| Core in the directory above the programs | before | 177 | 0.039 | 0 |
| Core in the directory above the programs | after | 177 | 0.130 | 0 |
| File written with fsync among the programs | before | 238 | 0.028 | 0 |
| File written with fsync among the programs | after | 238 | 0.021 | 0 |

* Nothing else passed 0.5 s: a file with and without fsync, on `/data` and on the root, a `sync` after it, 4 and 8 GiB of memory, and memory held past its size into swap. With the file in another directory and costly flushes the longest was 0.155 s: each block that a walk reads waits behind a flush of the disk, which runs alone on it. A run on a disk that held every flush 2 s was cut off by its time limit after one caught start, whose stack was not read; it is not counted.
* These were runs of a minute, not the 20 minutes that the issue asks of a load that shows nothing, since one form showed the wait in its first round.

## Flushes and the reads beside them

* A flush holds up every read of the disk. FLUSH CACHE EXT is not a queued command, so the AHCI driver starts it once the queued commands have ended and starts nothing beside it (`ahci_may_queue`). Linux does the same: `ata_std_qc_defer` (drivers/ata/libata-core.c:4570, 6.12) keeps a command that is not queued and the queued ones apart, and `libata_fua` is 0 (line 122), so that a write with FUA is a write and a flush there. This driver uses no FUA.
* Write-back makes flushes of its own to keep the order of ext2's blocks: 15 to 26 for each file of 400 MB, a core or a plain write, with no fsync in the guest (`disk-flushes` of `/proc/disk`). A read that comes in one waits for its end, and a walk that reads several blocks may meet several.
* A root image on a loop device adds the flushes of its own syncs to the same port.

## The checks

* `bcache_hosttest` reads a pointer block while the data it waits for is in the disk's write. The row fails when the mark is taken out.
* Both kernels link.
* The copy also served the bitmap that an allocation searches under its group's lock, and the change of the bit then waited the write out with the lock held. A plan's read of a bitmap now waits with the lock let go, as before (0f110fc07). Two rows of `ext2_reserve_hosttest`, whose model had said that no block is held by a write-out, fail without it.
* With both, `ext2_hosttest` passes, and so do the suites `ext2`, `ext2stop`, `selfbuild-ext2` and `ext2cut` on i686 and x86-64 (issue #6790). The load above, a core among the programs, gave 237 starts with the longest 0.031 s, and with costly flushes 215 starts with the longest 0.361 s, which waited in the read of its own file.

## What is left

A change of a block that a write-out holds still waits for it: a create, a rename or an unlink in the directory of a new large file. Linux waits there for no write. A change must not reach the disk with the block's older bytes, so it needs an image of the block (`version_keep`) in place of the wait.
