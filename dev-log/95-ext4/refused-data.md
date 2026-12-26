# One write of data that the disk refuses

The disk refused one write of a file's data, and the whole volume was read-only until it was unmounted, on ext2, ext3 and ext4. What every other program had written and not synced was lost with it. Linux loses the one write, tells the file's next `fsync` and goes on. Since #7207 so do we, and no block of the file shows what another file left in it, as one on Linux's ext2 or ext3 does. FAT32, exFAT and KRFFS do the same since #7227 ([below](#fat32-exfat-and-krffs)). How it works is in [ext2.Readme.md](../../rach2/sys/fs/ext2.Readme.md#data-the-disk-refuses) and [jbd2.Readme.md](../../rach2/sys/fs/jbd2.Readme.md#data-the-disk-refuses).

## What a program sees

[`refused-data/run.py`](refused-data/run.py) starts guests with [`refused.c`](refused-data/refused.c) as process 1. [`refuse.c`](refused-data/refuse.c) is loaded into QEMU and refuses each write that has a marked block in it, or one of the log, of a place or a flush. The volumes of 48 MiB first had a removed file's bytes in every free block. A file of 16 blocks loses its sixth: `n` is a block with the new bytes, `w` one with the file's older bytes, `O` one with the removed file's, and `.` one of zeros. On 26 December 2026, with the kernel before (19e9feb962), after (3ddaa7339c) and Linux 6.12.107, on x86-64; i686 gave the same before and after:

| | Before | After | Linux |
|---|---|---|---|
| `fsync`, and the first by another descriptor | `EIO` | `EIO` | `EIO` |
| The next `fsync` of each | `EIO` | 0 | 0 |
| `syncfs`, then the next | `EIO`, `EIO` | `EIO`, 0 | `EIO`, 0 |
| `fsync` after the flusher met the refusal | not reached | `EIO`, then 0 | `EIO`, then 0 |
| `fsync` of a file closed before it, opened again | not reached | `EIO`, then 0 | `EIO`, then 0 |
| `msync` of a mapping, then `fsync` by another descriptor | not reached | `EIO`, `EIO`, then 0 | `EIO`, `EIO`, then 0 |
| `O_DIRECT` write | not reached | `EIO` | `EIO` |
| A new file afterwards | `EROFS` | written | written |

After an unmount and a new mount, and the same after a guest that was killed in place of the unmount:

| | Before | After | Linux |
|---|---|---|---|
| Written over old bytes, ext2 and ext3 | `wwwwwwwwwwwwnnnn` | `nnnnnwnnnnnnnnnn` | `wwwwwwwwwwwwnwww` |
| The same, ext4 | `wwwwwwwwwwwwwwww` | `nnnnnwnnnnnnnnnn` | `wwwwwwwwwwwwnwww` |
| In new blocks, closed before, or through a mapping, ext2 and ext3 | no such file | `nnnnn.nnnnnnnnnn` | `OOOOOOOOOOOOOOOO` |
| The same, ext4 | no such file | `nnnnn.nnnnnnnnnn` | `................` |
| Another program's file, not synced | no such file | whole | whole |
| `e2fsck -fn` | 4 on ext2, else 0 | 0 | 0 |

* Linux gives up the whole request, where the cache here sends each of its buffers again alone. The `n` that Linux has in the first two rows is of a later `O_DIRECT` write.
* **What must stop still stops**, on every type, before and after: a refused write of the log or of a block in its place, and a failed flush. The `fsync` that waits for it is `EIO`, and the next new file `EROFS`. On ext3 and ext4 a refused block in its place stops the volume when the log goes round, since the `fsync` before it needed the log alone. Linux's ext2 goes on in both of its cases.

## FAT32, exFAT and KRFFS

These three had the same fault, and what #7207 made for the other three was there for them to ask for. They need less of it. Each of their writes waits for the file's data before a cluster, a size or a length counts it, so a refused write fails, its clusters are free again, and nothing on the volume leads to bytes that did not arrive. How it works is in [vfs.Readme.md](../../rach2/sys/fs/vfs.Readme.md#failures) and the Readme of each type.

The same guests, with `--waits`, on 27 December 2026: volumes of 24 MiB, FAT32 with clusters of 512 bytes and 4 KiB, exFAT with 1 and 4 KiB, and KRFFS, whose files begin anywhere in a block. `refused.c` writes a file block by block here and goes on after an error. The kernel before is f908407166, and Linux is Alpine's 6.18.68, which has no KRFFS. Both architectures gave the same.

| | Before | After | Linux |
|---|---|---|---|
| `write` of the refused block | `EIO` | `EIO` | 0 |
| `fsync`, and the first by another descriptor | `EIO` | `EIO` | `EIO` |
| The next `fsync` of each | `EIO` | 0 | 0 |
| `syncfs`, then the next | `EIO`, `EIO` | `EIO`, 0 | `EIO`, 0 |
| `fsync` of a file closed before it, opened again | not reached | `EIO`, then 0 | `EIO`, then 0 |
| `O_DIRECT` or `O_SYNC` write, then a good one | not reached | `EIO`, 0 | `EIO`, 0 |
| A new file afterwards | `EROFS` | written | written |

After an unmount and a new mount, and the same after a guest that was killed:

| | Before | After | Linux |
|---|---|---|---|
| Written over old bytes, FAT32 and exFAT | `nnnnnwwwwwwwwwww` | `nnnnnwnnnnnnnnnn` | `wwwwwwwwwwwwnwww` |
| The same, KRFFS | `nnnnnwwwwwwwwwww` | `nnnnnw?nnnnnnnnn` | |
| In new blocks, and closed before | no such file | `nnnnn.nnnnnnnnnn` | `OOOOOOOOOOOOOOOO` |
| A file written later | no such file | whole | whole |
| The type's `fsck` | 0 | 0 | 1 on FAT32 after the kill, else 0 |

* **On Linux** `write` answers before the disk does, so only the `fsync` can tell, and a program that asks for none is not told. The clusters of the refused request stay in the file with what a removed file left in them, all 16 blocks of it. On exFAT with clusters of 1 KiB one block of the first row has bytes of two kinds.
* **On KRFFS** the cache's block with the refused bytes has the end of the next one of the file too, `?`, which is lost with them. A good `O_DIRECT` or `O_SYNC` write beside them in that block is `EIO` for the same reason.
* **What must stop still stops**, before and after, on all three: a refused write of a directory's entry or a node's header, and a failed flush. The next new file is `EROFS`. Linux goes on after both.
* **A mapping** that shares its writes is `ENODEV` on these types, so its rows are empty.

Three faults came up on the way and are repaired with it:

* **The error of a file** was kept by its number, which on these types is its place. A rename gave the error to whichever file came to the place next.
* **A loop device** over a file on one of the three answered the flush after a refused write with the error that the write had given already, so the volume in the file stopped at its next flush.
* **Two cases of the suites** counted on the fault. `machine.mount.latefail` failed the twelfth write, which was a file's data, and `machine.exfat.latefail` the 32nd, which happened to be a directory's. `lagprobe` now makes files until a write fails, and holds at each number from 8 to 17 and from 27 to 36.

## What stays

* **On KRFFS** a file's bytes in one sector with a header still go with the volume, which are the first ones of each file and all of a small one: the header is refused with them.

* **On ext3** a pointer cannot say that its block is unwritten. A stop between the commit that logs the pointer and the next, which the work asks for at once, leaves the block's older bytes in the file. Linux leaves them there for good.
* **With a journal** a rename over a file does not wait for the bytes of the new one, so a program that renames without an `fsync` hears of the loss after the older file is gone, as on Linux.

## A work that came too early

The guests found a fault that the host's rows had not. The cache called the file system, which starts the work that tells the file, before it had set the refused data aside. A work that ran in between found none, and nothing started another: on i686 a file on ext4 had its error from an `fsync` 3.6 s later in place of the work, and its bytes could be read until then. The rows had refused several buffers at a time, whose later ones started the work again. The cache now calls once more when the data is set aside (`data_refused`), and the rows refuse one buffer and run every second work too early.

## A block that two files share

With blocks of 1 or 2 KiB and no journal, a buffer of the cache can have blocks of two files, and the disk may take one and refuse the other. The one it took was then not counted among the writes that a flush has yet to cover, so an inode could go before it, and when the disk had refused it once before, the volume left its name out though its bytes were there. Found by reading, and forced by `lost_halves` in the group `lost-other`, which fails in both ways without the repair (`rest_written`).

## A disk that refuses everything for a while

A stick that is loose for a moment refuses data first and an inode after it, which fails the volume. Without a journal each later sync tries again what is dirty, so nothing was lost once the disk worked again. The data set aside was left out of that, and the unmount left files without it. Now it goes again as soon as the volume has failed (`refused_dirty`), and all of it is there. `ext2_hosttest` found this, in rows that only its run without a group has.

## Proof

On ext2, ext3 and ext4:

* **On the host** `ext2_journal_hosttest` has the groups `lost-*` ([`ext2_lost_rows.h`](../../tests/host/ext2_lost_rows.h)): bytes over old ones, in new blocks, after a close, between holes and in a full root, sent by an `fsync`, a `sync`, the write-back and a removal on another volume, on ext2, ext3 and ext4, beside a second file nobody syncs. Each write of a row is also a loss of power, after which the volume is judged. With any one of fourteen parts of the repair undone alone, a group fails: old bytes in the file, a wrong checksum, an error not told or told twice, or a volume that has stopped.
* **In guests**, on both architectures: `ext4`'s cases `rach2-ext3-fails-data` and `rach2-ext4-fails-data`, and `ahcisafe`'s `abort` for ext2 with seven other writers. All fail on the kernel before. The cases that refuse the log, its head, a place or a flush, or take the disk away, pass as before. The bytes lost are zeros after the next mount, and written again they stay.
* **Cuts** through the changed lines, 26 December: `ext2cut`'s `closed`, `closed-1k`, `saves`, `truncs-1k`, `ops-1k` and `again-1k` on both architectures, and `ext4`'s `rach2-ext3-closed`, `rach2-ext4-closed`, `rach2-ext3-saves`, `rach2-ext4-writing`, `rach2-ext4-growing`, `rach2-ext3-full-1k`, `rach2-ext4-full-1k` and `rach2-ext4-upon` on x86-64. All pass.

On FAT32, exFAT and KRFFS:

* **On the host** `fat32_hosttest --refused-only`, `exfat_hosttest --refused-only` ([`fat_refused_rows.h`](../../tests/host/fat_refused_rows.h)) and `krffsmount_hosttest refused` refuse one write in turn: over old bytes, in new clusters, in a growing truncation, with two files' data in one block of the cache, beside a directory, across a rename, and each of the volume's own. Of 31 parts of the repair undone alone, 28 fail a row. The other three do again what was done: FAT32 and exFAT mark a new directory's cluster as the volume's when its entries go into it, though its zeros were marked so, and a truncation on KRFFS answers `EIO`, though the core has.
* **In guests**, on both architectures: the table above, and the four cases that fail a write on the kernel's boot line, `machine.mount.blockfail`, `machine.mount.latefail`, `machine.exfat.latefail` and `machine.krffsmount.failed`, started by hand.
* **A loop device** over a file on such a type is a row of `loop_attach_hosttest`.

The table of ext2, ext3 and ext4 again, in 20 s, where DIR has what `tests/system/ext4/mklinux.sh` makes and a name that begins with `after` is judged:

```
python3 -I dev-log/95-ext4/refused-data/run.py before-64=x86_64:KERNEL after-64=x86_64:KERNEL linux=linux:DIR
```

That of FAT32, exFAT and KRFFS, in 45 s, where DIR is Alpine's package `linux-lts` 6.18.68 unpacked:

```
python3 -I dev-log/95-ext4/refused-data/run.py --waits before-64=x86_64:KERNEL after-64=x86_64:KERNEL linux=linux:DIR
```
