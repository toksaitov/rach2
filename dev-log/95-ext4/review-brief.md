# 95 ext4: the brief of the review

What the one review of `milestone/95-ext4` has to read, with the rules that must hold in each part. It says where to look and not what to find. Written on 25 December 2026 at da2c4f8866 (#7021).

## The goal

The installed system, its root image and `/data` run on ext4. A power cut leaves a volume whole, a few seconds old at most and with everything that `fsync` promised. Disks go both ways between Rach2 and Linux. A machine starts from each of ext2, ext3 and ext4, and falls back and recovers without a person. [The plan](plan.md) has the goal in figures, and [proof.md](proof.md) the run behind each.

## How to read the diff

* `git diff origin/master...HEAD` is 642 files, 98,480 lines in and 14,097 out, in 365 commits. A third of the lines in are the kernel's, and half are tests.
* **`ext2.c`, `ext2_dir.c` and `ext2_file.c` were split into a file for each part,** by one commit that changes no line, bf4907495c, "Move the functions of ext2.c, ext2_dir.c and ext2_file.c". Read the driver from there: `git diff bf4907495c HEAD -- rach2/sys/fs`. That is 10,887 lines in and 2,178 out for `ext2*`, where the diff from master shows the old files whole. After a rebase the commit is found by its subject.
* The contracts are in [ext2.Readme.md](../../rach2/sys/fs/ext2.Readme.md), [jbd2.Readme.md](../../rach2/sys/fs/jbd2.Readme.md) and [vfs.Readme.md](../../rach2/sys/fs/vfs.Readme.md#a-device-with-a-journal). Each names the places where Rach2 differs from Linux on purpose.
* Two changes came last. Files that grow by small writes have blocks taken ahead of them (`ext2_ahead_*` in `ext2_fresh.c`), and [new-data.md](new-data.md) has their proof. Several writes on the disk at once in the cache (#7018) are in, from the block layer (`block/writes.h`, `request.c`) to the checkpoint and the replay, and [several-writes.md](several-writes.md) has their proof.

## The parts and their rules

The sizes are from bf4907495c on. Four commits before it gave the cache its queue of turns, which the table leaves out.

| Part | Files in `rach2/sys/fs` | In | Out |
|---|---|---:|---:|
| The journal and its replay | `jbd2*` | 4,394 | 0 |
| Extent trees and the map | `ext4_extents.*`, `ext2_map.c` | 2,430 | 177 |
| The mount, handles and admission | `ext2_super.c`, `ext2_journal.*`, `ext2_tx.c`, `ext2_admit.c` | 2,189 | 302 |
| Hashed directories | `ext4_htree.*`, `ext4_hash.c`, `ext2_dir.c` | 1,966 | 110 |
| Data: writes, fresh blocks, `fsync` | `ext2_file.c`, `ext2_fresh.c`, `ext2_batch.c`, `ext2_sync.c` | 1,744 | 324 |
| Groups and the allocator | `ext2_alloc.c` | 1,134 | 255 |
| Names | `ext2_names.c`, `ext2_order.c`, `ext2_path.c` | 1,118 | 443 |
| Orphans | `ext2_orphan.*` | 1,029 | 0 |
| Blocks of metadata and inodes | `ext2_meta.c`, `ext2_inode.c` | 981 | 201 |
| The buffer cache | `bcache.*`, `writeback.c` | 1,323 | 160 |
| Attributes | `ext2_xattr_ops.c`, `ext2xattr.c`, `ext2_acl.c` | 764 | 241 |
| Checksums | `ext4_csum.*`, `crc32c.*` | 380 | 0 |

### The journal

* The data of a transaction's files is on the disk before its commit block. So are its copies and revokes, by a flush before the block. A second flush follows it before anybody is answered.
* A block goes to its place only after the commit that has it, by whichever path of the cache. Its room in the log is free only after the block is in place, a flush, the superblock and another flush.
* The disk has several of the cache's writes at once on a volume with a journal and in a replay, and ends them in any order. Whatever must follow a write, a flush, a commit block, an ordered block, begins only once the disk has answered all that were out, and so does the return of the call. Nobody waits for a buffer with a write of its own out. On a volume without a journal a `sync` has several out as well, but never a block together with one that it must follow.
* A freed block of metadata is revoked, and is given out again only after the commit of its free.
* A handle asks for all its room before the first byte changes. It waits for no commit, no node's lock and no page of a caller's buffer. A step after the first change cannot fail, or it stops the journal.
* A release in several handles leaves the volume whole between any two, with the file noted as an orphan.
* The replay trusts nothing in the log: every target is on the volume and outside the journal, and nothing is written before all of them are judged. Cut at any write, it can be made again.
* After an abort nothing more is written to its place, and the marks stay for the next mount.

### New data and `fsync`

* A new block of a file with a tree stays unwritten until its data is on the disk, and nobody reads what was there before: not by a read, a mapping, a direct read or a longer size.
* A file that grows by small writes has up to 256 unwritten blocks behind its end, which its appends fill with no handle. They go back before the file is told with its data named to the commit, with a cut, when it stands idle, and when anybody finds no block. After a stop they stay behind the size, as `fallocate` leaves them.
* `fsync` returns after a commit that has the inode, and `fdatasync` after one that has the size and the map. With no such commit it flushes the disk itself. An error is told once to each description.
* A rename over a file puts the new file's bytes under the same commit as the name.

### Trees, directories, groups and attributes

* The numbers on a volume come from anybody. Each is judged before its use: a block against the map of the volume's own blocks, a count against its limit, a depth, an order, a checksum. A walk ends on every input.
* A split has its blocks and its leave before the first change.
* The free counts, the bitmap and the descriptor change under the group's lock, with both checksums. A group nobody has used gets its bitmaps and its inode table before its first bit.
* An inode number or a block is never given out while the volume may still name it. The one exception is a block that was taken ahead and that nothing was put into (`EXT2_FREE_UNUSED`): the volume names it as unwritten.

### The mount

* `needs_recovery` is on the medium before the first handle, and is cleared last. An orphan file has `orphan_present` beside it.
* A refused mount leaves nothing behind: no journal thread, no dirty buffer, no claim on the device, no node, and the volume as it was but for a replay that ended. `ro,noload` writes nothing at all.
* A mount to read writes the replay and the marks, and no more. A feature that is read and not written makes the mount read-only, and one that is not known refuses it, by name.
* A remount and an unmount shut the gate, wait for the writers and those who wait for a commit, and only then end the journal.

### The locks

The order is a node's lock, the handle, the attributes' lock, a group's or the orphans', the superblock's, a buffer, the cache's locks, `j->lock`. [The table](../../rach2/sys/fs/ext2.Readme.md#locks) has each with what it covers. A volume on a loop device has a class of its own depth, since its writes open handles on the volume below. [lock-order.md](lock-order.md) proves by a kernel that is wrong on purpose that the lock checker sees each way in.

### Volumes without a journal

ext2 keeps its order of writes: which block must be on the disk before which. Since 26 December the blocks that wait for nothing go several at once. The driver now has both ways in one function in many places (`em->journal`, `ext2_em_strict`), and a change for the journal must leave the other as it was. The cache has such a volume in its own blocks of 1, 2 or 4 KiB (`bcache_set_block`, `em->cache_bytes`), so that a buffer is never two blocks of it, and has one with a journal in 4 KiB.

### Both architectures

Block numbers have 64 bits (`ext2_blk_t`), and an i686 `long`, `size_t` and `%lu` have 32. The kernel has no 64-bit division on i686. A block in a file has 32 bits, and a file with a tree may have 2^32 - 1 of them, so the block behind the last one wraps. The journal and the group descriptors store a number in two halves only on a volume with `64bit`.

## Outside the file system

| Part | Files | In | Out |
|---|---|---:|---:|
| The change of an installed volume | `tools/lenovo/ext4move` | 6,929 | 0 |
| The start, the check in recovery, the installer | `utils/init.c`, `bootctl.c`, `rach2-install`, `rach2/kernel.c` | 520 | 335 |
| `e2fsck`'s own faults | `vendor/e2fsprogs/patches/orphan-truncate.patch` | 198 | 0 |
| NixOS's modules and their checks | `nix` | 1,211 | 99 |
| TCP's urgent data and `SIGURG`; sockets and ping by namespace | `rach2/sys/network`, `syscall_net.c`, `fs/fowner.*` | 1,248 | 353 |
| Swap files, core dumps, page directories | `rach2/sys/mm`, `rach2/sys/proc` | 252 | 110 |
| io_uring's poll, USB, the i915, a loop device's writes | `rach2/sys/io`, `usb`, `drm`, `block` | 318 | 143 |
| Tests | `tests` | 50,382 | 1,141 |

* `volmove` and `volmake` write a partition of a real machine. Each piece is recorded only once it is on its disk and read back, the old volume's image leads back at any moment, and no other disk or partition can be meant.
* `init` and `bootctl` send a volume to recovery's check at most once an hour, and return to a root image that did not come up a bounded number of times, so that a fault that the check does not mend never restarts a machine for ever.

## Where a fault costs the most

1. **A commit answered for that is not whole on the disk,** or a block in its place before its commit. A cut then loses what `fsync` promised or mixes two states, and nothing checks the volume afterwards. `jbd2_commit.c`, `jbd2_checkpoint.c`, and in `bcache.c` every path that writes.
2. **A block with two owners:** a free without its revoke, or a block given out before the free is committed. `ext2_tx_forget`, `jbd2_revoke.c`, `ext2_alloc.c`, `ext2_punch`.
3. **The change of the installed volumes,** which happens once, on the only machine. `tools/lenovo/ext4move/movelib`.
4. **Old bytes shown to another user.** `ext2_fresh.c`, `ext2_refused.c` with `extent_hide` in `ext4_extents.c`, the direct read in `ext2_file.c`.
5. **A volume made to hurt:** a stick that anybody may plug in. `jbd2_recover.c`, `ext2_super.c`, `ext4_extents.c`, `ext4_htree.c`, `ext2_orphan.c`, `ext2xattr.c`.
6. **A wait in a circle** between a file's lock, a commit and a full cache, above all with a volume on a loop device on a volume with a journal, which is what an installed system is.

## What is known and stays

* The data is `ordered` alone. A volume that asks for another way is mounted so, with a line in the log.
* `meta_bg`, `mmp`, `ea_inode`, `inline_data`, `large_dir`, `casefold` and `encrypt` are refused. `bigalloc`, `quota`, `project`, `verity`, `uninit_bg` beside `metadata_csum` and ext4 without a journal are read and not written. `uninit_bg` alone is written, with its CRC-16 in each group's descriptor (`desc_sum` in `ext4_csum.c`). More than 524,288 groups, 64 TiB with blocks of 4 KiB, are refused, since all descriptors are in memory.
* A file that was being written at a cut has what the flusher had told by the last commit.
* A failed write of a file's data costs that file those bytes and nothing else, as on Linux, and never shows it another file's, which Linux's ext2, ext3, FAT and exFAT do ([refused-data.md](refused-data.md)). On KRFFS a sector that also has a header still stops the volume. On ext3 a stop between the commit that names the block and the next one still can, since a pointer has no unwritten state. A failed write or flush of the log, of metadata or of a checkpoint aborts the journal.
* There is no `FIEMAP`.
* On ext2 without a journal, a rename within a directory block, a new entry with the record it shortens, and a copy with the removal of its original each go in one write of the block, which a disk may write in part at a loss of power. Linux 6.18's ext2 does the same. Two writes would cost each such call a write and a flush ([plan.md](plan.md#what-stays)).
* On ext3 an `fsync` beside a large copy waits for the copy's blocks, some 98 ms ([write-cost.md](write-cost.md)).
* The faults of e2fsprogs, Linux, QEMU, GLib and Thunar that were met are in [upstream.md](upstream.md), none reported yet.
* The list on #7007 has the rest, each with its place and what a repair takes.
