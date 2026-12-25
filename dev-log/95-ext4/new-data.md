# Writing new data into files

A `write` of new data into a file on ext4 took about four times as long as on Linux. For small calls most of that was one change of the volume for each call. A file that grows by small writes now gets blocks ahead of them, and most calls change nothing on the volume ([ext2.Readme.md](../../rach2/sys/fs/ext2.Readme.md#blocks-taken-ahead)).

## Where the time went

Found with `new-data/newdata.c`, which times the `write` calls and, apart from them, the `sync` behind them, and has the kernel sample itself; `new-data/run.sh` starts it on one of our kernels or on Linux 6.12.107. The kernel was 7ae9a5119d, before the cache had several writes on the disk at once ([several-writes.md](several-writes.md)).

* **Calls of 4 KiB.** Each took its block on its own: a handle, the bitmap with its checksum, the group's descriptor, the tree and the inode. With one writer that was two fifths of the time. Four writers slept 16,000 times in 256 MiB and spent 1.2 s of processor time where Linux spends 0.07, since each call takes the same group's lock.
* **The writer writes to the disk itself** once a fifth of the cache is unwritten: 208 of 240 writes of a round were the writer's own. That is all of the difference that calls of 64 KiB and 1 MiB have left, for under that limit they are as fast as Linux's.
* ext4 made only the small calls of several writers slower than ext2 had been before the milestone, 562 ms against 345.

## Two repairs that were tried and dropped

* **No zeros in a new buffer.** They were 57% of the samples of a large call, but without them the copy that follows took as much longer: what costs is to bring the memory into the processor's cache, whoever does it first.
* **A writer that waits for the flusher** instead of writing back beside it. With several writes on the disk at once below it, the calls of 256 MiB get 8 to 22% shorter and the `sync` behind them some 11 ms longer, together less than a fifth. The limit is how fast the cache writes back. The figures are on #7018.

## What it gains

Medians on 25 December 2026 on the testing PC, in QEMU with KVM, one guest at a time with 4 processors, the disk a file in memory. "Before" is the milestone's branch at 556309dde6, with the cache's several writes, and "after" the same with this change. Each case ran alone, in three guests for each kernel in turn, 45 rounds of 40 MiB or 24 of 256 MiB, with the host's load between 6 and 11. Milliseconds of the `write` calls, and in brackets of the `sync` behind them:

| | Before | After | Linux |
|---|---:|---:|---:|
| 40 MiB, calls of 4 KiB, one writer | 27 (8) | 13 (14) | 8 (11) |
| the same, four writers | 44 (13) | 10 (26) | 3 (11) |
| 256 MiB, calls of 4 KiB, one writer | 179 (12) | 104 (16) | 49 (85) |
| the same, four writers | 273 (38) | 187 (13) | 17 (86) |
| 256 MiB, calls of 64 KiB, one writer | 128 (16) | 117 (15) | 41 (86) |
| 256 MiB, calls of 1 MiB, one writer | 116 (15) | 121 (13) | 38 (76) |
| the same, four writers | 148 (14) | 153 (14) | 15 (76) |
| 256 MiB, calls of 4 KiB, one writer, each answer 100 us later | 198 (18) | 186 (24) | 57 (92) |
| the same, four writers | 253 (31) | 202 (16) | 19 (89) |

Linux's `write` puts nothing on the disk here, since it may leave a fifth of the free memory unwritten and not of the cache; its `sync` has all of it to write. With memory for that, 32 GiB, the calls of 4 KiB take 90 ms where they took 177 for one writer, and 63 where they took 258 for four, beside Linux's 60 and 35.

**Files of a given size,** 40 MiB in all by calls of 4 KiB, with their making and close:

| | Before | After |
|---|---:|---:|
| 40 KiB, one writer | 37 (10) | 38 (11) |
| 100 KiB, one writer | 32 (10) | 28 (9) |
| 400 KiB, one writer | 27 (10) | 16 (15) |
| 40 KiB, four writers | 47 (45) | 47 (43) |
| 100 KiB, four writers | 43 (22) | 33 (27) |
| 400 KiB, four writers | 40 (16) | 13 (23) |

* The first form took blocks ahead from the eighth block of a file on and held those that it gave back until the commit, as it does with any freed block. That left a gap behind each small file, so that the `sync` after 40 MiB of files of 40 KiB wrote each by itself and took 187 ms for 21. Blocks that nothing was put into go to the next file at once now, and a file gets none before it has 16.
* ext2 is as it was: 40 MiB by calls of 4 KiB take 19 ms with either kernel.
* `e2fsck -fn` found every volume clean.

## The proof

* **Host tests:** `ext2_write` has the group `ahead`, on blocks of 4 and 1 KiB; the others of its groups on ext4 pass, and so do `ext2_names`, `ext2_journal`, `ext2_orphan`, `ext2_attrs`, `ext4_extents`, `ext4_groups`, `ext4_htree` and `ext4_csum`. `ext2_hosttest`, which is about volumes without a journal, did not run.
* **Each protection forced:** the group passes with all of them, and fails with any one taken out: the give-back before the file is told, at an idle turn, with a cut and before a write over the end; the hole that must lie behind the end; the strict mount; the share of what the writer may take; the room in the file's note; the call-back at `ENOSPC`, and its look at a lock that another holds; the reuse at once, and the wait of blocks that had data.
* **Power cuts:** the new load `growing` of the ext4 suite has four files grow side by side and be closed, left idle, cut or synced, and at last fills the volume while they have blocks ahead. It passed with 250 and 400 cuts on blocks of 4 and 1 KiB, and fails on kernels without the give-back at a close, without that of an idle file, without the call-back, and with the size told too early. With 200 to 250 cuts each passed 24 more loads of the suite, `ext4-turns` and `ext4-pulled` with Linux, and `rach2-ext4-fails`; and, with the cache's several writes below, 12 of these again.
* **The lock checker's kernel** ran eight of the loads, `growing` and `full` among them, and reported nothing.
* **The second reader** (#7019) found two faults in the first form: an append could write past the 32 runs of a file's note, and an ordinary user's last blocks went ahead at the edge of root's reserve. Both have a row.

## What is left

* 256 MiB of new data take two to three times Linux's time with large calls too. That is the writer's own write-back at a limit of a fifth of the cache.
* Of two callers that find no block at the same moment, the second may pass over a file that the first is just taking blocks back from, and answer `ENOSPC` though some come free a moment later.
