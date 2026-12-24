# What the 68 MiB of a start of Steam are, and what holds them back on Linux

[steam-writes.md](steam-writes.md) counted what a start of Steam writes up to its window: 68 MiB on ours and 0.45 on Linux. This page follows both to a minute after a `sync`, names every block, and adds an ext4 with its journal, for [issue #6897](https://github.com/toksaitov/rach2/issues/6897). Counted on 24 December 2026 on the thirteenth system's ext2, `later/sysfs-lists` d7bbb3b78, and on 77bdb7874, the same with the removed names kept in memory. The count changed no code; rule 1, which came of it, is measured below on `later/newest-image` f4e7fc2ba.

* **The two counts had different ends.** Linux writes nearly all of it too, 30 to 36 s later: 16.4 MiB in all without a journal and 25.3 with one, where ours writes 80.1.
* **Ours sends the same blocks again and again:** 4,793 different blocks in 17,523 writes of a block up to the window. Linux sends each once.
* **With the removed names in memory 37 MiB are left, and 27 of them go in four calls** that wait for them. One `unlink` of Steam's own writes 16.4 MiB in half a second.
* **11 of the 37 MiB are one block written many times in a row with nothing between.** They went without a change of when anything is written, or in what order: 26 MiB are left, and the start waits 430 ms for the disk in place of 1,050.
* **Of the 26 some 2.6 are needed** for every file that was closed. The rest may wait for the write-back, by a sync that writes less than the whole device and three more rules.
* **A journal does not cost the wait.** ext4 with its journal writes 11.6 MiB up to the window in 123 requests, and the start waits 3 ms for them.

## The count

The second of two starts in one guest of 6 GiB and 4 processors, the disk in the host's memory, flushes free. Each start ran 40 s past its window; then came a `sync` and a minute of rest. The volume is the installed system's, in ext2's format. Linux 6.18.67 mounts it with its ext4 driver, as NixOS does, without a journal; for the last column `tune2fs` gave it a journal and extents.

| | Ours | Removals in memory | Linux, no journal | Linux, journal |
|---|---:|---:|---:|---:|
| to the window: writes | 14,550 | 6,524 | 102 | 123 |
| MiB | 68.5 | 37.1 | 0.4 | 11.6 |
| different blocks | 4,793 | 4,790 | 47 | 2,966 |
| then to the last sync of Steam's own, MiB | 11.1 | 11.0 | 15.5 | 13.1 |
| the `sync`, MiB | 0.5 | 0.5 | 0.4 | 0.4 |
| the minute after, MiB | 0.0 | 0.0 | 0.1 | 0.1 |
| **all, MiB** | **80.1** | **48.7** | **16.4** | **25.3** |
| different blocks | 7,171 | 7,159 | 3,982 | 6,361 |
| some program waits for the disk up to the window, ms | 1,640 | 1,050 | 13 | 3 |
| all wait for it, ms | 971 | 639 | 6 | 2 |

Steam's last sync of its own came 47 to 49 s after the start. Without a journal Linux wrote 10.3 MiB at 30 s and 4.5 at 36, when the write-back found them half a minute old.

**On the LENOVO** the seventh system waited 620 ms for the same writes, 340 for the removed names, 173 for the one call of 16.6 MiB and 54 for the bitmaps ([steam-writes.md](steam-writes.md)). What an ext4 on its disk would wait is still not measured; the 3 ms are of a disk in memory.

## Of what kind they are

Blocks of 4 KiB up to the window, and how often each goes out in the whole record.

| | Ours | each | Removals in memory | each | Linux, no journal, in all | each |
|---|---:|---:|---:|---:|---:|---:|
| gone at the end: old directories, files removed | 10,043 | 3.0 | 2,025 | 1.0 | 1,104 | 1.0 |
| inode tables | 4,317 | 5.4 | 4,313 | 5.4 | 857 | 1.2 |
| directories | 2,389 | 1.8 | 2,389 | 1.8 | 1,397 | 1.0 |
| long symbolic links | 493 | 1.0 | 493 | 1.0 | 493 | 1.0 |
| files | 169 | 1.4 | 161 | 1.4 | 288 | 1.1 |
| bitmaps, descriptors, superblock | 112 | 25 | 111 | 25 | 59 | 1.3 |

* **The start removes a container and makes it anew.** 1,635 symbolic links, 1,307 directories and 91 files from before the start go, and as many come.
* **Files made and removed within the start are not the cause.** Up to the window there are 157 such inodes: 127 symbolic links, 9 directories and 21 files, of which the 8 that an `unlink` removed had 16 bytes together. After it there are 12 MiB: the drivers' queries make four files of 2 MiB that live 0.2 s, and the web helper one of 4 MiB. Linux never writes the first; ours writes some 8 MiB there, by the second rule below.

## Which rule sends them, and when

With the removals in memory, up to the window. Without that change 7,673 writes of 30.0 MiB for `unlink` and 1,307 of 5.1 for `rmdir` come on top, and the fourth row falls away.

| Rule | Place | Writes | MiB | ms | In a row |
|---|---|---:|---:|---:|---:|
| the removal of a file's last name writes the files closed before it, and the whole device when there are more than eight | `closed_commit`, `ext2_dir.c` | 3,155 | 16.5 | 513 | 1,996 |
| a bitmap with a freed number goes out before a number of it is used again, with all that the frees wait for | `bit_turn`, `ext2_alloc.c` | 1,920 | 10.7 | 398 | 829 |
| an `fdatasync` writes the whole device after a file was closed without a sync | `node_wants_device`, `ext2_file.c` | 168 | 4.8 | 52 | 0 |
| the names removed from a directory go out before the directory goes | `removal_settle`, `ext2_dir.c` | 938 | 3.7 | 246 | 0 |
| syncs of a file alone, renames, the rest | | 343 | 1.4 | 97 | 42 |

*In a row* counts writes of a block whose next write by the same task is that block again.

* **The first row is one call.** 1.9 s after the start Steam removes a file, and the call writes the container that was just set up: 3,148 writes, 157 flushes, 0.37 to 0.53 s in three records. It is the pause that steam-writes.md found in an `fdatasync`. 8afabb1be, in the twelfth, made the removal wait for the files closed before it, so that `cp` and `rm` cannot lose both, and the first such removal comes before the first such sync.
* **The second is three calls:** a `symlink` of 1,315 writes and 0.14 to 0.28 s, another of 246, a `mkdir` of 303.
* **The blocks in a row are the images of a block** (`version`, `bcache.c`). When a change must wait for something, the cache keeps the bytes the block had before it. A directory that takes a thousand names leaves an image of its inode's block for nearly each. A write of the block sends all of them, the oldest first, also when the newest could go at once. In the one `unlink` 731 blocks of the inode tables go out 2,819 times, one of them 314 times, 311 of these with no other write or flush between.

## What lets Linux keep them back

* **Without a journal: it keeps no order.** No call of `unlink`, `symlink` or `mkdir` writes anything or waits. The blocks lie in memory until they are half a minute old. After a power cut the volume is what `e2fsck` makes of it.
* **With a journal: one order for all.** Every 5 s, or at an `fsync`, all blocks changed since go one after the other into the journal, each once, and then a record that they are whole. Nobody but the caller of the `fsync` waits. The blocks go to their own places half a minute later, again each once.
* **Delayed allocation has no part in it.** It concerns the data of files, of which the start has little.

## What could be kept back without a journal

| | Rule | Changes when | What a power cut could do then and cannot now |
|---|---|---|---|
| 1 | of a block's images only the newest that may go is written; the older ones are settled by it | no | nothing |
| 2 | the removed names stay in memory (`later/removals-alone`) | yes | bring a removed file or empty directory back, whole |
| 3 | a removal writes the closed files and nothing else, and waits in memory behind the names given before it, where it now writes the whole device | yes | bring the removed file or link back, while the name of the link's copy is missing; never lose both |
| 4 | a freed number is given out again only once its free is on the disk; until then another is taken | yes | nothing new; the number stays marked as used until `e2fsck` frees it, as it can now |
| 5 | a directory that goes takes its block along unwritten; what its names held is freed after the directory's own name is gone | yes | bring the directory back with some of its files, each whole |
| 6 | a sync writes its own file only (`later/sync-set`) | yes | lose a file nobody synced, though another program has synced since |

### Rule 1, measured

One start each, up to the window:

| | With 2 | With 2 and 1 |
|---|---:|---:|
| writes | 6,524 | 3,593 |
| MiB | 37.1 | 26.0 |
| the disk's own time, ms | 1,269 | 626 |
| some program waits for the disk, ms | 1,050 | 428 |
| all wait for it, ms | 639 | 295 |
| the long `unlink`: writes, MiB | 3,155, 16.5 | 1,063, 8.4 |

A wait on an image is met by any later state of the block on the disk, so the write of the newest image that waits for nothing takes the place of the older ones, which are let go only when it has ended. The images are written as before when a wait between them is not met, or its block still owes a flush. The power-cut cases `tree`, `names` and `again` pass, 5,480 cuts. A cut in the middle of one block's write can now mix sectors of states further apart; a disk that keeps a cache could do that before.

### The others over rules 1 and 2

Worked out from that record by `left.py`, and for rules 4 and 5 measured since, below: a write of a rule that waits is taken out and goes with the next write of the whole device. The *narrower sync* writes its own file, every file closed before it and what those wait for, in place of the whole device; the removal of a last name and a rename use the same list.

| Rules that wait | With today's sync, MiB | With the narrower sync, MiB |
|---|---:|---:|
| none | 26.0 | 13.3 |
| 3 | 24.4 | 13.3 |
| 4 | 22.1 | 5.8 |
| 5 | 22.4 | 9.6 |
| 3, 4 and 5 | 16.9 | 2.1 |

* **Rule 5 pays also without the narrower sync,** by 3.5 MiB: the block of a directory that has gone is never written. Rule 4 hardly does: the 3.9 MiB of the table are 1.2.
* **Rule 3 needs it.** Steam's next `fdatasync` comes right after the `unlink` and would write what it kept.
* **Rule 6 is not needed.** Over the narrower sync it would save half a MiB more, and lose a closed file that another program's sync saves now.
* **What the narrower sync leaves for the write-back** is no regular file that was closed, but a new symbolic link, an empty directory, and the last bytes of a file still open. ext2, and ext4 without a journal, leave the same (`ext4_fsync_nojournal`, fs/ext4/fsync.c:82); a journal's commit takes the first two along.
* **Rule 4 is Linux's too.** Without a journal ext4 passes over an inode freed in the last minute, or in the last six while its block is dirty (`recently_deleted`, fs/ext4/ialloc.c:672-733), and so is rule 5: `ext4_forget` drops the dirty mark of a block that is freed (fs/ext4/ext4_jbd2.c:268-294).

**Rules 4 and 5, each built over rule 1 and measured,** one start each, up to the window:

| | Rule 1 | 4 too | 5 too |
|---|---:|---:|---:|
| writes | 3,593 | 3,250 | 2,700 |
| MiB | 26.0 | 24.9 | 22.5 |
| flushes | 317 | 339 | 345 |
| different blocks | 4,797 | 4,966 | 3,881 |
| the `symlink` and the `mkdir` that wait for a bitmap: writes | 1,090 | 0 | 1,048 |
| the long `unlink`: writes, MiB | 1,063, 8.4 | 1,827, 15.1 | 1,108, 8.6 |

Three starts with rule 1, two of them with the throwaway changes to the `unlink` below, lie within 101 writes and 0.2 MiB of each other, so the differences in writes and MiB are the rules'. The flushes of the three are 272 to 319, so those say nothing.

* **Rule 4 moves the writes more than it saves them.** The two calls wait for nothing, but the `unlink`, which writes the whole device, finds what they left and makes 764 writes more. The longest pause so grows, in writes, by seven tenths.
* **The estimate missed two things.** 1,320 blocks of directories go out 2,251 times in that `unlink`, since the older state of a block is written too when the newest must still wait for another block. And a number that is not given out again at once means a new place: 169 blocks more, most of them of the inode tables.
* **A directory removed and made again, 64 times in turn, gains nothing** in the host test's disk: 238 flushes with rule 4 and without, 681 writes against 555. The wait there is rule 3's, for the names given before a removal. Removed all together and then made again, the 64 send no flush in place of 3, and 65 writes in place of 77; with the sync after it both are alike.
* **So rule 4 belongs to the narrower sync and rule 3,** which take away the write of the whole device that now gathers what it kept back. It needs nothing of rule 5. It is on `later/numbers-in-order`, rule 5 on `later/directories-unwritten`; neither is in a version. Rule 5 waits since two blocks can then wait for each other, and since a cut can leave a removed directory with its entries for `/lost+found`.

**What the long `unlink` must write,** recorded with two throwaway kernels over rule 1:

| | Writes | MiB |
|---|---:|---:|
| rule 1 | 1,063 | 8.4 |
| and a list of 256 closed files in place of 8 | 1,056 | 8.4 |
| the closed files, and the names given before | 880 | 6.1 |
| of these, the closed files | 150 | 0.8 |

* **The length of the list is not the cause.** `closed_write` writes a closed file's part of its block of inodes alone, and gives up when the block has an older image; then the whole device goes. In a new container each such block has one. It is enough to write that block with what it waits for (`bcache_sync_block_ordered`), as the third row does.
* **The names are the container's symbolic links.** They must be on the disk before the removal, so that a link copied and its source removed are not both lost, but not before the call returns. So the removal may wait in memory behind them, when the closed files go at once: a removal that wrote nothing would take from a new file the save it has now.
* **The estimate counts 85 blocks for these files, and 150 went.** So it is the least: with the measured figure the last column's 13.3, 5.8 and 2.1 are 13.7, 6.2 and 2.6.

**All over the disk the floor is some 16 to 20 MiB a start,** Linux's own figure, since the new container has to be written once. So a start would wear the disk by a quarter of the thirteenth's 80 MiB, not by a hundredth.

**Settled on 2026-12-24.** Rules 1 and 2 are in the installed system, whose whole start of Steam writes 35.0 MiB in 3,873 writes, where it wrote 80.1 MiB before. The others are in no version:

* **Rule 3 and the narrower sync:** a file that another program's sync saves today could be lost by them.
* **Rule 4** saves too little without them.
* **Rule 5** can come back in a form in which no two blocks wait for each other, once it is known whether `e2fsck -p` repairs by itself a directory that a cut leaves without a name.

## How it was counted

`iolog.py` gives a kernel a log of its requests with their callers, `record.sh` records the start in the guest on either kernel, `names.sh` asks `debugfs` afterwards which inode has each written block, `record.py` makes the tables, and `left.py` the estimate. They are in `steam-writes/`.

## Not known

* One record of each, but for Linux without a journal, which has two, 16.4 MiB both. Times are a disk's in memory beside other work on the host; only counts carry over.
* The record of rules 2 and 6 together, `later/sync-set` 6063e3b7f, has no window: the desktop lost it, a known fault that has nothing to do with the disk (#6881). So it is not in the first table. In its first 5.4 s it wrote 43 MiB, some 6 of them of files gone at the end, which the others wrote after the window.
* What rule 1 saves on the LENOVO.
* Whether the web helper's file of 4 MiB was closed when a sync wrote it. If so the 2.6 MiB are 6.6.
* The window with rule 1 came at 5.7 s against 5.3, one start each on a busy host, which says nothing of either.
