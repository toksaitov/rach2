# What the 68 MiB of a start of Steam are, and what holds them back on Linux

[steam-writes.md](steam-writes.md) counted what a start of Steam writes up to its window: 68 MiB on ours and 0.45 on Linux. This page follows both to a minute after a `sync`, names every block, and adds an ext4 with its journal, for [issue #6897](https://github.com/toksaitov/rach2/issues/6897). Counted on 24 December 2026 on the thirteenth system's ext2, `later/sysfs-lists` d7bbb3b78, and on 77bdb7874, the same with the removed names kept in memory. No code was changed.

* **The two counts had different ends.** Linux writes nearly all of it too, 30 to 36 s later: 16.4 MiB in all without a journal and 25.3 with one, where ours writes 80.1.
* **Ours sends the same blocks again and again:** 4,793 different blocks in 17,523 writes of a block up to the window. Linux sends each once.
* **With the removed names in memory 37 MiB are left, and 27 of them go in four calls** that wait for them. One `unlink` of Steam's own writes 16.4 MiB in half a second.
* **11 of the 37 MiB are one block written many times in a row with nothing between.** They can go without a change of when anything is written, or in what order.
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
| 3 | a removal waits in memory behind the closed files, where it now writes them | yes | bring the removed file back, while the copy made before it is short or missing; never lose both |
| 4 | a freed number is given out again only once its free is on the disk; until then another is taken | yes | nothing new; the number stays marked as used until `e2fsck` frees it, as it can now |
| 5 | a directory that goes takes its block along unwritten; what its names held is freed after the directory's own name is gone | yes | bring the directory back with some of its files, each whole |
| 6 | a sync writes its own file only (`later/sync-set`) | yes | lose a file nobody synced, though another program has synced since |

**What each is worth up to the window,** worked out from the record and not measured; the ms are the guest's:

| | Writes | MiB | ms |
|---|---:|---:|---:|
| with 2, as counted | 6,524 | 37.1 | 1,300 |
| and 1 | 3,657 | 25.9 | 860 |
| and 3 to 6 | some 400 | some 1.5 | some 100 |

* **Rule 1 stands alone.** A wait on an image is met by any later state of the block on the disk, so the write of the newest image that waits for nothing may take the place of the older ones, if these are let go only when it has ended. What a cut can leave is then a part of what it can leave now.
* **Rules 3 to 5 are worth nothing without 6.** What they keep back goes with the next write of the whole device, and Steam's next `fdatasync` comes right after the `unlink`. The pause would only move back to where the tenth had it.
* **The set of 2 and 6 alone does not end the pause.** Its record has the same `unlink`, 3,150 writes and 0.37 s, and the same bitmaps.
* **All over the disk the floor is some 16 to 20 MiB a start,** Linux's own figure, since the new container has to be written once. So a start would wear the disk by a quarter of today's 80 MiB, not by a hundredth.

**Advice.** Rule 1 first; it needs no choice between speed and safety. Rule 2 as proposed. For the rest a journal instead of rules 3 to 6: each of these is one more order between single blocks, of which [writes.md](writes.md) counts eight sets already, and ext4 shows that a journal gives a stricter promise for 123 requests and no wait.

## How it was counted

`iolog.py` gives a kernel a log of its requests with their callers, `record.sh` records the start in the guest on either kernel, `names.sh` asks `debugfs` afterwards which inode has each written block, and `record.py` makes the tables. They are in `steam-writes/`.

## Not known

* One record of each, but for Linux without a journal, which has two, 16.4 MiB both. Times are a disk's in memory beside other work on the host; only counts carry over.
* The record of rules 2 and 6 together, `later/sync-set` 6063e3b7f, has no window: the desktop lost it, a known fault that has nothing to do with the disk (#6881). So it is not in the first table. In its first 5.4 s it wrote 43 MiB, some 6 of them of files gone at the end, which the others wrote after the window.
* What rule 1 saves on the LENOVO.
