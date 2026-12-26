# One write of data that the disk refuses

The disk refused one write of a file's data, and the whole volume was read-only until it was unmounted, on ext2, ext3 and ext4. What every other program had written and not synced was lost with it. Linux loses the one write, tells the file's next `fsync` and goes on. Since #7207 so do we, and no block of the file shows what another file left in it, as one on Linux's ext2 or ext3 does. How it works is in [ext2.Readme.md](../../rach2/sys/fs/ext2.Readme.md#data-the-disk-refuses) and [jbd2.Readme.md](../../rach2/sys/fs/jbd2.Readme.md#data-the-disk-refuses).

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

## What stays

* **On ext3** a pointer cannot say that its block is unwritten. A stop between the commit that logs the pointer and the next, which the work asks for at once, leaves the block's older bytes in the file. Linux leaves them there for good.
* **With a journal** a rename over a file does not wait for the bytes of the new one, so a program that renames without an `fsync` hears of the loss after the older file is gone, as on Linux.

## A work that came too early

The guests found a fault that the host's rows had not. The cache called the file system, which starts the work that tells the file, before it had set the refused data aside. A work that ran in between found none, and nothing started another: on i686 a file on ext4 had its error from an `fsync` 3.6 s later in place of the work, and its bytes could be read until then. The rows had refused several buffers at a time, whose later ones started the work again. The cache now calls once more when the data is set aside (`data_refused`), and the rows refuse one buffer and run every second work too early.

## A block that two files share

With blocks of 1 or 2 KiB and no journal, a buffer of the cache can have blocks of two files, and the disk may take one and refuse the other. The one it took was then not counted among the writes that a flush has yet to cover, so an inode could go before it, and when the disk had refused it once before, the volume left its name out though its bytes were there. Found by reading, and forced by `lost_halves` in the group `lost-other`, which fails in both ways without the repair (`rest_written`).

## A disk that refuses everything for a while

A stick that is loose for a moment refuses data first and an inode after it, which fails the volume. Without a journal each later sync tries again what is dirty, so nothing was lost once the disk worked again. The data set aside was left out of that, and the unmount left files without it. Now it goes again as soon as the volume has failed (`refused_dirty`), and all of it is there. `ext2_hosttest` found this, in rows that only its run without a group has.

## Proof

* **On the host** `ext2_journal_hosttest` has the groups `lost-*` ([`ext2_lost_rows.h`](../../tests/host/ext2_lost_rows.h)): bytes over old ones, in new blocks, after a close, between holes and in a full root, sent by an `fsync`, a `sync`, the write-back and a removal on another volume, on ext2, ext3 and ext4, beside a second file nobody syncs. Each write of a row is also a loss of power, after which the volume is judged. With any one of fourteen parts of the repair undone alone, a group fails: old bytes in the file, a wrong checksum, an error not told or told twice, or a volume that has stopped.
* **In guests**, on both architectures: `ext4`'s cases `rach2-ext3-fails-data` and `rach2-ext4-fails-data`, and `ahcisafe`'s `abort` for ext2 with seven other writers. All fail on the kernel before. The cases that refuse the log, its head, a place or a flush, or take the disk away, pass as before. The bytes lost are zeros after the next mount, and written again they stay.
* **Cuts** through the changed lines, 26 December: `ext2cut`'s `closed`, `closed-1k`, `saves`, `truncs-1k`, `ops-1k` and `again-1k` on both architectures, and `ext4`'s `rach2-ext3-closed`, `rach2-ext4-closed`, `rach2-ext3-saves`, `rach2-ext4-writing`, `rach2-ext4-growing`, `rach2-ext3-full-1k`, `rach2-ext4-full-1k` and `rach2-ext4-upon` on x86-64. All pass.

The table again, in 20 s, where DIR has what `tests/system/ext4/mklinux.sh` makes and a name that begins with `after` is judged:

```
python3 -I dev-log/95-ext4/refused-data/run.py before-64=x86_64:KERNEL after-64=x86_64:KERNEL linux=linux:DIR
```
