# Three needless waits for the disk

[Issue #6873](https://github.com/toksaitov/rach2/issues/6873) asks for steps 1 to 3 of the plan in `dev-log/92-apps/rename-wait.md` (5cc9f5fcc on `later/volume-study`), written and proved in the guest while the owner decides. They are on the branch `later/needless-waits`, one commit each, and any of them can be left out alone. None of them changes the order in which blocks reach the disk.

This part was written before the code. It says for each step what must be on the disk before what, and why the change keeps it. "On the disk" means on the medium: a write that the disk has answered may still be in its own cache, and a loss of power takes it from there until a flush.

## 1. The root's flush made twice

The installed root is a file system in the file `/nixos/root.ext2` on the data volume. `loop_flush` makes the root's flush: it syncs that file with `vfs_fsync`. The sync writes the file's dirty blocks and flushes, then writes the block of the inode table, which the writes changed in its times alone, and flushes again.

What must be on the disk when the flush returns:

* Every block of the image that the loop device answered before the flush began.
* What leads to those blocks in the data volume: the inode's size and block pointers, the pointer blocks, and the bitmaps that mark the blocks used. The data and the bitmaps come before the inode that names them.

The change: `loop_flush` calls `vfs_fdatasync`. For ext2 both calls run `node_write_out`, and they differ in one test. `fdatasync` leaves the inode's block out when no byte of the inode but its times has changed since it was last written (`dirty_meta`). A write into a hole stores a pointer in the inode or raises its count of blocks, and a write past the end changes the size. Each sets `dirty_meta`, and the inode then goes out after the data and the flush, as before. Pointer blocks and bitmaps belong to the file's own dirty blocks and go out in either case. So everything in the list above is on the disk as before, in the same order.

What is lost is the time of the image file: after a loss of power it can be older than the last write. The write-back still writes it within its 30 s.

An error of either flush still reaches the caller:

* The flush after the data is the one that stays. `node_write_out` returns its error, `file_sync` passes it on, and `loop_flush` answers `EIO`.
* The flush after the inode, when there is one, is the same call with the same return.
* When the inode is left out, its later write by the write-back can fail. That failure is recorded in the data volume's `wb_err`, as every failed write-back is, and the next `loop_flush` reports it, since `vfs_fdatasync` moves the same cursor (`wb_seen`) as `vfs_fsync` does.

No caller counts on the second flush:

* `loop_flush` is reached only through `block_flush` of a loop device: from the buffer cache's own flushes, from ext2 on the device, and from a sync of `/dev/loopN`. Each asks that the device's earlier writes be on the disk. None can see the image file's times through the device.
* The flush after the data covers every write of the image that was answered before it, whichever process made it. A second flush adds only what was written after the first one, which is the inode's block.
* No tool of the tree compares the times of `root.ext2`. Those that read them with `stat` get them from memory.
* The attachment itself (`loop_prepare`) keeps `vfs_fsync`.

A file system under the image with no `fdatasync` of its own, such as tmpfs, exFAT or KRFFS, gets the `fsync` it had.

## 2. The names an `unlink` settles one block at a time

Two callers put directory blocks on the disk before they go on:

* `links_commit`, before one of several names of a file is removed: every directory block that went dirty at or before the mount's last `link`.
* `ext2_moved_settle`, before the count of a moved file is lowered: every directory block that went dirty at or before the removal of the file's old name.

What must be on the disk before what:

* Each of those blocks before the caller's next change, so that the file keeps a name that leads to it, and its count is no lower than its names.
* Before each block, what it waits for by the cache's orders: the inodes its names lead to, with what those name; the new name of a file before the removal of the old one; an older image of a block before a newer one.

Nothing says in which order the blocks go among themselves, but for the orders between them. Today the caller takes the oldest, writes all it waits for with a flush for each level of that, and then takes the next, which begins again at the lowest level. So a hundred blocks cost a hundred times the flushes of one.

The change: the cache takes all of them together. It writes every block that waits for nothing, over all the blocks asked for, flushes once, and goes on with what that flush has made ready. The order holds for the reasons it holds today, since the code that decides is the same:

* A block is written only by the functions that write it now. Each holds the block, asks again whether something it waits for is unwritten (`way_to`), and flushes the disk itself when something it waits for is written and not flushed (`flush_due`). The new code only chooses which block to offer them next. A wrong choice costs a flush and cannot break the order.
* The levels are a first pass (`bcache_sync_entries`). The loop that both callers had stays behind it, in one place (`entries_commit`). It ends only when the cache says that the disk has every block up to the mark, and it writes what the pass left one block at a time, as before.
* The set is fixed by the mark. A block that goes dirty while the pass runs is not taken, and the number of rounds is bounded, so a busy volume cannot keep the caller.
* An error of a write or a flush ends the pass and reaches the caller, which then makes no change, as today.

## 3. The orders kept after names that the disk already has

A rename to another directory removes the old name only after the whole path to the new one is on the disk. `path_commit` keeps an order after the name of each directory of that path that was made since the mount and still has a record. An operation can keep six orders. When they run out, the rename writes the block and flushes, though the disk may have had the name for minutes.

What must be on the disk before the removal: the file's new name, and a name for each directory above it up to the root.

The change: on a path with more such directories than the orders have room for, which is more than three, a directory whose name is on the disk already gets no order, and neither do those above it (`path_pending`). A shorter path keeps its orders as before and is not looked at, since the look reads the cache's list of dirty blocks up to the first directory block.

* A name is on the disk when the oldest directory block that the disk lacks went dirty after the name was written (`bcache_entry_pending`). This is the test by which `newdirs_sweep` drops the same records today.
* A name on the disk stays there. Only a removal takes it away, and that is an operation with an order of its own: a directory that is renamed keeps its old name on the disk until the new one is there, and one that is removed is empty, on the disk too (section 4).
* The path above such a directory needs no look. A directory is made in one whose path was ordered before it, so a path to the root was on the disk before the name was. If a directory above has been renamed since, its old name stays on the disk until the new one is there. The sweep drops records on the same ground, and `path_commit` already ends at the first directory without a record.
* The answer can only be late, never early: a block may reach the disk just after the look, and then the rename keeps an order it did not need, as today.

## 4. A fault found on the way: the name of a directory that a move emptied

The power cuts of this work found a loss of data that is older than it. A move of a file to another directory leaves the removal of the old name in the cache, behind the new name (2a42f0d43). `rmdir` of the directory the file came from, and a rename of a directory over it, wrote the removal of that directory's own name at once and waited for neither. A loss of power between the two left the file with no name that leads to it, also when it had been synced before the move.

What must be on the disk before the removal of the directory's name: the directory without the names of the moved files, and so, by the order the move gave it, the new name of each.

The repair (5a228c87f) orders the removal after the directory's own blocks when one of them is dirty and the mount still has a move that is not settled (`emptied_order`). A clean block was written after the names it waited for. The repair uses nothing of the three steps and can be taken alone.

## 5. A second fault with the same cause: two entries of one name

A file is renamed away and its old name goes to another file at once: an editor's save that keeps a backup, or a log's rotation. When the new entry lands in another block of the directory than the old one, the removal of the old entry still waits in the cache (2a42f0d43), and an `fsync` of the new file wrote the new entry alone. After a loss of power the directory had two entries of the name. A lookup takes the first, which led to the old file, so a save that had been synced was hidden. `e2fsck` looks for such a pair in one block at a time and finds none in two.

What must be on the disk before the new entry: the block of the old one, without it.

The repair (57bd484f2) orders the new entry after that block when the removal still waits there. No call writes or flushes for it by itself; the `fsync` that writes the new entry writes the removal first, with a flush between. The case `backups` of `ext2cut` cuts the power at each write of such saves, and every case now refuses two entries of one name in a directory.

| `backups`, seed 6315 | Cuts | Two entries of one name |
| --- | ---: | ---: |
| The released kernel (7c9b91bc9), x86-64 and i686 | 922 | 23 |
| With the repair of section 4 alone, x86-64 | 922 | 23 |
| With both repairs on 7c9b91bc9 (a581d2fa8), x86-64 and i686 | 958 | 0 |
| With 2a42f0d43 taken back (1c74d2048), x86-64 and i686 | 1,720 | 0 |

Neither fault is in the kernel before 2a42f0d43: the host test's rows of both pass on its parent.

A directory's rename to a freed name had the same fault without 2a42f0d43, since it changed nothing in the table block its new name waits for. It stores the directory's change time first now (77e5e0e7b). Without that, neither order of 2a42f0d43 with the two repairs passes the random operations of `ext2_random_rows.h`; with it, eight runs of sixty sequences find nothing.

## 6. What the moves cost with 2a42f0d43 taken back

The second update of Steam's client in the guest of [rename-wait.md](rename-wait.md), x86-64, with flushes set to 1.35 ms, one run each on a host with a load of 24 to 28, 23 December. The flushes are those the calls waited for.

| | 7c9b91bc9 | 2a42f0d43 taken back (1c74d2048) | And a directory's change time stored first (4df9f3b51) |
| --- | ---: | ---: | ---: |
| The update | 44 s | 135 s | 150 s |
| All flushes in calls | 11,777 | 49,088 | 49,134 |
| The new file to `NAME`, 13,768 | 0.9 s, 0 | 68 s, 27,544 | 77 s, 27,547 |
| `NAME` to `NAME.old`, 13,768 | 33 s, 11,640 | 55 s, 21,461 | 61 s, 21,460 |

A second run on 7c9b91bc9 took 45 s. The two other systems make the same flushes within 46, so the 15 s between them are most likely noise.

A move between directories takes 2.94 flushes with 2a42f0d43 taken back and none without; a rename of a directory takes one more with 4df9f3b51. A save, with a backup or without, takes 4 on all three.

Before 2a42f0d43 returns with the two repairs, `backups`, `ops-deep`, `places` and `swaps` of `ext2cut` have to pass on both architectures with this branch's kernel. No guest has run it with the repair of section 5.
