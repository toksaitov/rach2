# When the volume learns the size of a growing file

After a power cut under a program that writes a large file in many pieces, an `e2fsck` without our patch called the volume damaged and with `-y` took blocks from the file ([upstream.md](upstream.md#e2fsck-clears-a-leaf-of-an-extent-tree-that-lies-behind-the-size)). There were two ways out in the plan: our `e2fsck` in NixOS, or Linux's order in the driver. Reading both drivers gave a third, smaller than either, which is in the driver since #7177.

**Taken:** the third way. A file's tree gets no new leaf while the volume lacks a part of the file. Then every `e2fsck` takes the volume, a cut still leaves a growing file shorter and whole, and no promise changes. Linux's order would put zeros at the end of such a file and would need half of the same rule besides.

Linux is 6.12.115 here, e2fsprogs 1.47.4. What is said of the two drivers is from their sources; what ran is [at the end](#what-ran).

## What e2fsck refuses

* It takes the end of a node's last index entry from the file's size (`lib/ext2fs/extent.c:566`), and holds the entries below against it (`e2fsck/pass1.c:2993`, called for the next level at 3162). The entries in the inode are held against nothing (3393).
* So three things must meet: two levels of index blocks, which a file has from 1,361 extents on with blocks of 4 KiB and from 337 on with 1 KiB; a leaf that begins behind the size; and at least one block between the two. A leaf that begins right at the size passes. An extent in a leaf may lie behind the size when it is unwritten.

## Linux's order

* **The size goes with the mapping.** A write takes no block. When the data goes out, one handle maps it and then stores the size that covers it, "after IO is submitted" (`mpage_map_and_submit_extent`, `fs/ext4/inode.c:2259`, 2325-2334). The inode's encoder stores that size, `i_disksize`, and not the one in memory (4387).
* **With extents** the new blocks are unwritten (`mpage_map_one_extent`, 2219-2230, by `ext4_should_dioread_nolock`, `ext4_jbd2.h:500`) and are marked written once the data is there (`page-io.c`, `ext4_convert_unwritten_io_end_vec`). No commit waits for the data: only blocks that are new and not unwritten are named to it (`ext4_map_blocks`, 718-735).
* **Without extents** the blocks are mapped as written ones, and the commit that has them and the size waits for the data (`jbd2/commit.c:742`).
* **An append inside a block that has data** stores the size at once and names nothing (`ext4_da_do_write_end`, 3051-3053).
* **`O_DIRECT`** stores the size after the data, with the file on the orphan list meanwhile (`file.c:666`, `ext4_handle_inode_extension`, 315).
* **`fallocate`** stores the size with each step, in the step's handle (`ext4_alloc_file_blocks`, `extents.c:4536`, 4603). With `FALLOC_FL_KEEP_SIZE` it leaves whole leaves behind the size.
* **Blocks ahead** are in memory alone. The tree gets those that were asked for.

## What a cut leaves at the end of a growing file

| Volume | Linux's order | Ours, before and after this change |
|---|---|---|
| ext4 with extents | the new size, with zeros where the data had not arrived | the older size, each byte below it the file's own |
| ext3, and files without extents | the size of the last commit, whose data is there | the same |
| ext2, without a journal | no order between the two | [the order of writing back](../../rach2/sys/fs/ext2.Readme.md#the-order-of-writing-back) |

On the first two nobody reads anything but the file's bytes or zeros, with either order. On ext4 they differ in how much is zeros. Linux takes the blocks when it writes the data, so only a write that is under way at a commit can leave some. Our driver takes them at the `write` call, and the flusher writes the data up to 5 seconds later (`writeback.c:22`). With the size told at the mapping, each commit in between, by the clock or by anyone's `fsync`, would have a size over blocks without data: up to some 5 seconds of a log would be zeros.

## What Linux's order would take here

* The note of a file's fresh blocks loses its size, `inode_encode` stores the one in memory, and the marks need no order (`fresh_reach`, `fresh_size` and the walk from the first block on go).
* Nothing changes for `fsync`, for `O_DIRECT` and mapped writes, which take the way of any write, for a write behind a hole, whose last block is cleared first (`ext2_tail_clear`), and for ext3.
* The blocks taken ahead stay behind the size. They may not begin a leaf, so the flusher's half of our rule is needed all the same, or they would have to be kept in memory alone, with a second map of what is free.
* In `ext2.Readme.md` the promise goes that a stop "leaves the file shorter, never with zeros in place of its data". In `ext4cut` the rule goes with it that `writing`, `growing`, `naming` and `runs` share, that a file below its size lacks nothing. That of `naming`, that a name leads to all that was written before it, stays.
* It saves nothing that counts: the handles, commits and flushes are the same, since the size goes into an inode that the handle stores anyway.

## The third way

A write whose leaf has no room for its extent does not open one while the volume lacks a part of the file. The file is told first, all of it, as at a close, and the write then goes with its data, the leaf and the size into one commit, as it does when the note is full (`fresh_fits`, `ext2_fresh_ready`).

**The cost** is one commit that waits for the file's data for each leaf, 340 extents with blocks of 4 KiB. The note of 32 runs already asks for one every 32 pieces of a file written in single ones, so little is added there. A file whose last leaf is exactly full goes on in this way while its last extent grows, up to 128 MiB: each `write` then has a handle, and another program's `fsync` waits for that file's data meanwhile. Each `write` that takes a block looks at the leaf once more, in the cache.

### Where a tree gets a node

A node is made in two places (`tree_node_new`, called by `tree_node_change` for a split and by `tree_root_change` for a root that moves into a block). A root's move makes a first leaf, which begins where the file does; nothing is held against it. A split comes by `tree_take`, `tree_mark`, `tree_cut` and `tree_part` alone, and all their callers for regular files are these:

* **A write.** `piece_write` asks `ext2_fresh_ready` before it opens its handle. That looks at the leaf of each hole the piece fills; if one is full, or cannot be read, the volume is told the file and the piece is no late one. A hole that takes several extents is asked for again at each, and the piece ends early where the leaf is full (`piece_map`); its rest is the next piece, which finds the same. What is not late stores the size in the handle that takes the block (`piece_store`).
* **A write behind a hole** and **the split in the middle of the tree**, for a hole in a full leaf, are the same call. The split halves the leaf when all of the file is told, so its second half begins below the size.
* **A direct write** goes the way of any other and is synced at its end (`write_synced`), so the file is told before the call returns.
* **A write through a mapping** reaches the driver as a `write` when the page is written to the file (`dshare_write_bytes`, `vfs_write`).
* **An append into blocks taken ahead** changes no tree (`piece_append`).
* **The flusher's marking of a part.** What is left of the extent needs up to two entries more. `fresh_splits` asks for that room before each mark, and without it the whole file is told. The leaf made here before began right at the size, which `e2fsck` takes; the rule does not lean on that.
* **The marks of a whole file** (`ext2_fresh_end`) need no entry: the blocks ahead are given back first, and each extent is marked whole.
* **A cut** takes blocks from the end, and what it leaves of an extent takes that one's entry. **A punched hole, a range zeroed, collapsed or inserted** and **a write into blocks that `fallocate` left** have the file told before they begin (`fallocate_tree`, `fresh_fits`).
* **`fallocate`** was a second way to the same fault, which the card did not have: it took each run in a handle and stored the size in one more, the last. A cut between them left the blocks, and a leaf, behind the size. This is what the load of `rach2-half-1k` does thousands of times. `range_take` now stores the size with each run, as Linux does.

### What stays

* **`fallocate` with `FALLOC_FL_KEEP_SIZE`** leaves whole leaves behind the size, as on Linux.
* **What a cut left** behind the size are unwritten blocks, as `fallocate` leaves them, and nobody can tell the two apart. If they fill more than half of a leaf that is full, a write among them after the next start halves it, and the second half begins behind the size until the file has grown over it. With blocks of 4 KiB that takes a cut in a file of more than 1,360 extents whose last seconds lie in more than 170 of them, and a second cut, or a check, just then. A cut point chosen by the size, in `tree_node_change`, would end this too.
* **A cut that takes several transactions,** and a copy that ends at a page that is not there, have blocks behind the size for a while. The file is on the orphan list from the same handle on, as on Linux, and `e2fsck` ends the orphans before it looks at the trees.
* So our patch of `e2fsck` stays. NixOS could do with its own, as any Linux does, and has ours since #7185.

### Why the writer cannot wait for itself

* **Its handle.** `ext2_fresh_ready` runs before `ext2_tx_begin` in `piece_write`. A full journal has `jbd2_start` wait for a commit, and a commit waits for the open handles alone (`jbd2_tx_close`), of which the writer has none. Between two extents `ext2_tx_room` ends the handle and starts another when the room is used up.
* **Its locks.** The writer holds the file's locks. A commit takes no lock of a node: it writes the named file's blocks from the cache by their owner (`ext2_commit_data`, `bcache_sync_owned`). The flusher waits for a file's lock for one second and passes on (`fresh_enter`).
* **Its commit.** The way asks for none. The data is named, and the next commit, whoever asks for it, writes it out.
* **Memory.** The data is in the cache already and the marks change nodes that are there or are read. A handle that finds no memory waits for reclaim (`ext2_memory_wait`), as every handle here, before the piece has taken anything.

## What ran

All of it on 26 December 2026, with the kernel of 570d9ec9a8 as BEFORE and the same with this change as AFTER.

* **The host test** `ext2_write_hosttest`, in its new group `leaf` (`--leaf-only`): it writes a file of six full leaves with a stop after each write, fills a hole of a full leaf, has the flusher divide an extent in a leaf with room for one entry and for two, and calls `fallocate` across a new leaf with a stop after each handle. Its own reader looks for a leaf behind the size, and the host's `e2fsck`, which has no patch, judges the volume. BEFORE fails from the second leaf on, AFTER passes, and so do the groups `late`, `told`, `turn`, `room`, `lost`, `rest`, `ahead` and `swap`, and every group of `ext4_extents_hosttest`.
* **The power cuts** of `rach2-ext4-half-1k`, whose load writes the first half of its file by single writes beside a process that syncs, and whose volumes the host's own `e2fsck -fn` checks after ours. Without the syncs the load forced nothing, and BEFORE passed. With them BEFORE leaves a volume that this `e2fsck` refuses, `end of extent exceeds allowed value`, in at least 6 of 400 cuts on x86-64 and 3 of 100 on i686; AFTER leaves none in 400 on either. The rules that did not change, `writing`, `growing`, `naming` and `runs`, pass 200 cuts each on both architectures.
* **The cost,** by the group `pieces` of [`write-cost/writecost.c`](write-cost/writecost.c), one run of each kernel side by side on a busy host:

| Case | BEFORE | AFTER |
|---|---|---|
| `apart`, a file of 20,000 pieces by writes | 884 ms | 886 ms |
| `steps`, one by `fallocate` | 59 ms | 55 ms |
| `brim`, small writes at the end behind a full leaf, each | 0.87 us | 1.74 us |
| `room`, the same with room for two in the leaf | 0.68 us | 0.75 us |
| `brim-beside`, another file's `fsync` beside 64 KiB written there | 4.6 ms, 34 sectors | 4.5 ms, 192 sectors |

So the cost is where it was looked for: while the last leaf is exactly full, a commit takes the file's new data with it. The command is

```
sh dev-log/95-ext4/write-cost/run.sh rach2 KERNEL ext4 build/tmp/pieces wc.only=pieces wc.rounds=1
```

Not read: `mballoc.c`, for the blocks Linux keeps ahead, and Linux's fast commit.
