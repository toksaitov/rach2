# The syncs and the flusher without the big lock

Task #6947, of step 94-9 of [plan.md](plan.md). Written on 24 December 2026. `sync`, `syncfs`, `sync_file_range`, a removal's write of another volume, the flusher and the record of a failed write no longer take the big lock, but for a KRFFS. The code is in `later/lock-out`, fcd68afc9e. Nothing of it is installed, nothing has run on the LENOVO, and no suite has run.

* **What a disk is sent, and in which order, has not changed**, on ext2, FAT32 and KRFFS, on x86-64 and i686 ([below](#the-disk)).
* **On ext2, FAT32, tmpfs and an overlay these calls take the lock 0 times.** `sync` took it 5 to 7 times, `sync_file_range` 1 to 3.
* **Nine protections were forced**, each with it and without it, on x86-64, i686, i386 programs on x86-64 and the lock checker's kernel. With all of them nothing went wrong. Without any one, the program goes wrong on all four.
* **A sync now waits for the end of an unmount under way** and does not enter that mount. Three threads that call `sync` without pause would otherwise hold the unmount up for seconds.
* **No answer of the calls has changed.** 420 lines of them are the same on the old kernel and the new.

## The counts

[holds.c](syncs/holds.c) makes each call 100 times and reads `bkl/calls`. The counts are the same for x86-64, i686 and i386 programs on x86-64. Holds for 100 calls, before and now:

| Call | ext2 | FAT32 | tmpfs, an overlay | KRFFS on a disk |
|---|---:|---:|---:|---:|
| `sync`, `syncfs` | 600, 0 | 700, 0 | 500, 0 | 700, 200 |
| `sync_file_range` | 300, 0 | 300, 0 | 100, 0 | 200, 300 |
| `fsync`, `fdatasync` | 0, 0 | 0, 0 | 0, 0 | 200, 200 |
| `fsync` of a directory | 200, 0 | 300, 0 | 100, 0 | 200, 200 |
| `unlink` with a write of another volume | 300, 0 | | | |

`sync_file_range` of a KRFFS takes one more hold than before, two short ones in place of a long one. A KRFFS in memory, the root of a guest or of the recovery system, takes one hold fewer than one on a disk for each of the last three rows, and none for `sync`, which writes nothing there. The flusher took none in 2 seconds, before and now.

## What the lock guarded

| Data | Who counts on it | Now | Linux 6.18 |
|---|---|---|---|
| a mount between the look at its slot and its visit | `vfs_sync_all`, `vfs_given_write` | one RCU read section | `s_count` under `sb_lock`, then `s_umount` (`__iterate_supers`, fs/super.c:908) |
| the mark `giving`: one writer of a volume's given files | `vfs_given_write` | `given_lock` | none: no such write |
| `write_error` and the read-only flag of a mount whose device failed | the cache's failed write, ext2's error, a remount | one hold of `mount_table_lock` | `s_wb_err` by `errseq_set` (include/linux/pagemap.h:251); `ext2_error` sets `SB_RDONLY` by itself (fs/ext2/super.c:80) |
| a mount in the walk of a failed device | `vfs_device_failed` | an RCU read section | no walk: the error goes to the buffer's mapping (`mark_buffer_write_io_error`, fs/buffer.c:1185) |
| the pages and the volume of a KRFFS | its syncs | the big lock, in `mount_write`, `sync_entry` and `pc_sync_wait` | |
| gaps between overlapping syncs, by accident | an unmount, which waits until nobody is on the mount | a sync does not enter a mount whose unmount is under way, and waits for its end | `s_umount`, which a sync takes to read and an unmount to write |

* **FAT and exFAT** sync under the lock of the volume's names, FUSE under its connection's, ext2 under its own, and tmpfs has nothing to write.
* **A removal's write** still enters a mount whose unmount waits, as before: the unmount cannot end while the volume's given files are unwritten.
* **A bind made while a failure is being recorded** is passed over. The error is recorded for the base, which every bind of the volume asks.

## The disk

[writes.c](syncs/writes.c) changes a volume and has it written by each call in turn, twice over. [order.sh](syncs/order.sh) runs it under QEMU's `blklogwrites`, and [order.py](syncs/order.py) compares the kind, the place and the length of every request in order. The bytes are not compared, since they hold times. Writes + flushes of the first pass:

| Phase | ext2 | FAT32 | KRFFS |
|---|---:|---:|---:|
| start | 37+17 | 148+148 | 275+236 |
| `sync` | 451+160 | 1049+884 | 1072+750 |
| `syncfs` | 541+210 | 1405+1103 | 1088+743 |
| `sync_file_range` | 739+321 | 2168+1702 | 1499+1022 |
| `fsync`, `fdatasync` | 28+12 | 41+16 | 15+8 |
| a removal on another volume | 1163+589 | 4314+3144 | 2160+1451 |
| the flusher | 556+256 | 2516+1727 | 1076+725 |
| `sync` with mapped pages | 137+13 | | |
| unmount | 92+43 | 390+265 | 176+120 |

* **Every phase but the flusher's was the same in every run**, 74 guests on ext2, 4 on FAT32 and 8 on KRFFS, old and new, x86-64 and i686. FAT32 and KRFFS map no file shared.
* **The flusher's phase on ext2 has more than one order**, by when its turns fall. In one run with twelve guests at once the old x86-64 kernel and the new i686 kernel gave the same second order, and the other two the usual one. With QEMU stopped at random moments ([stall.py](syncs/stall.py)) the old kernel left the usual order in 2 of 30 passes and the new one in 0 of 30.
* **The checks of the disk found nothing**: e2fsck, fsck.fat and fsck.krffs.

exFAT was not measured.

## The races

[race.c](syncs/race.c) is the init of a guest of [guest.sh](last-reads/guest.sh), with [vol.h](syncs/vol.h), a volume that fails when it is told to. The kernel that [raceoff.py](syncs/raceoff.py) makes leaves out one protection by `off=BITS` on its line, holds the windows open and fills a freed mount with a pattern. With `off=8192`, which leaves nothing out, all ten rows had 0 wrong in 60 rounds on the four kinds of guest, and so had the merged kernel with no window held open.

| `off` | Left out | Row | What happens |
|---:|---|---|---|
| 1 | the read section of sync's walk | sync | a CPU exception, on i686 a page fault |
| 2 | the same in `vfs_given_write` | leaving | the same; the checker reports a sleep in a read section |
| 4 | the same in `vfs_device_failed` | record | the same; the checker reports it |
| 8 | `given_lock` over the mark | given | two writers of one volume at once, which the test's own check stops |
| 16 | the look at `write_error` in a remount's last store | remount | 32 or 33 times a failed volume is writable, in 60 rounds |
| 32 | the lock over the flags for a failed write | word | 1 to 7 times a mount's flag is lost, in 60 rounds |
| 64 | the record of the error by the base alone | bind | a failure recorded for no sync, which the test's own check stops |
| 128 | the big lock for a KRFFS volume's sync | krffs | the test's own check stops the kernel |
| 256 | the big lock for a KRFFS file's sync | krffs | the same |

Rows 4 and 64 are narrow. On i686 and the checker's kernel four runs of 60 or 400 rounds passed without the protection, and all of six longer or quieter ones went wrong. With it, 1,500 rounds of `bind` and of `record` had 0 wrong.

The two rows left force no protection. `mapped` has syncs meet pages that are being stored to. `end` counts an unmount beside three threads that call `sync` without pause: 222 unmounts take 8 ms at the median now and 28 ms on the old kernel. Before 16fd243a64 the new kernel took 0.9 to 18 s at the median, and the old one 0.1 to 0.2 in the same runs.

## What two commit messages say wrongly

* **0488b8e672 names a KRFFS below an overlay** whose `fsync` came without the big lock. There is none: an overlay takes only ext2 and tmpfs as layers. b3ec3adad5 takes the needless code out.
* **918797a6c3 says that a bind made during the record hid the failure from the next sync.** The record of the base was lost, as the row `bind` shows, but no call missed the error: the block stays dirty, and the next `fsync` tries it again and records the failure.

## The checks

* **The kernels.** x86-64, i686 and the lock checker's link after the merge with 605e8b6dbd. On these the races, the counts, the answers and the disk's requests were run again.
* **The host tests.** The 31 that name a changed file link, and so do the fuzzers of ext2, FAT32, exFAT and KRFFS. None was run. The test of `open` had not linked on `later/lock-out` since 4df834386a. fcd68afc9e repairs it.
* **An installed system** was not started on this kernel.

## What is left

* **A KRFFS**, with #6945.
* **The making and the end of a mount and the remounts** left the lock with #6954 ([volumes.md](volumes.md)), and with them the write-back of a volume's mapped pages at its unmount.

## Running the programs

`W` is a scratch directory, `TREE` a built tree, `SRC` the kernel's tree and `PROGS` [this page's programs](syncs). `DEVICES` gives the guest a FAT32 as its second disk and a KRFFS as its third.

    sh last-reads/build.sh SRC new
    sh last-reads/build.sh SRC race $PROGS/raceoff.py
    WORDS="rounds=60 off=8192 panic=-1" sh last-reads/guest.sh race race 64 32 mix dep
    MORE=panic=-1 BITS="1:sync 2:leaving 4:record" sh last-reads/offs.sh race race 64 32 mix dep
    CPUS=2 sh last-reads/guest.sh holds new 64
    FS=vfat RUNS=1 sh syncs/order.sh old64 new64 old32 new32
