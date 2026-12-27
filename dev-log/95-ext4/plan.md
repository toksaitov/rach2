# 95 ext4: the plan

One milestone on the branch `milestone/95-ext4`. It moves the installed system to ext4, with ext2 and ext3 as formats that Rach2 starts from, reads and writes as well. Drafted on 24 December 2026, written new on 25 December, and written again the same night after [two reviews](#the-reviews). The owner approved it whole on 25 December, with the team's five loops; the Mac's three stay stopped.

The first draft made ext3 a release of its own on the way. The journal is still the first need, but it is now built beside the rest and not before it. A line of Linux below is of 6.12.115, a line of ours of master aa7334cee3, a line of e2fsprogs of 1.47.4.

## The owner's decisions

"We want to migrate the system to ext4, still have solid boot and and general mount support for ext2 and ext3, build a solid parallelized plan, review with agy neon xhigh, and Astra xhigh, ensure maximum parallelism, maximum velocity, not at an expense of security and reliability though."

Before it: "It is probably better to add ext3 and ext4 support, to be more robust and compatible with Linux systems."

## Goal

* **The installed system runs on ext4:** partition 3, the root image and `/data`.
* **A power cut leaves a volume whole,** its names and sizes as they were a few seconds back at most, with everything that `fsync` promised. The next mount replays the journal and checks nothing else.
* **Disks go both ways.** An ext2, ext3 or ext4 disk that Linux made is read and written on Rach2, and what Rach2 wrote Linux mounts and its `e2fsck` finds clean, after a pulled plug too.
* **A machine starts from each of the three types:** the system and the fallback. Recovery, whose own root is in memory, checks and mounts each.
* **Programs wait less.** `rename`, `unlink` and `rmdir` of linked files no longer wait for the disk in the call. How much of Steam's 0.64 s of disk goes is measured, not promised.

### Done, in figures

* At every write of ext2cut's load `runtime`, 6,000 cuts or more, on ext4 and on ext3, the replay by Rach2 and the replay by `e2fsck` give the same files and the same metadata, and `e2fsck -fn` is clean after either.
* After a commit of git behind `git gc`, every branch leads to a whole commit at every cut. Today it does not at 24 of 3,680 cuts.
* A volume of `mke2fs -t ext4` with its default features is written by Rach2 and by Linux in turn, five times each, and is clean after each turn.
* Nine starts pass after a pulled plug: the system, the fallback, and recovery with its check, each with volumes of ext2, ext3 and ext4.
* A mount after a cut takes under a second on a volume with 200,000 files in the guest. With today's check it took 559 ms, and Linux took 94 ms with 9 MiB of journal.
* No start of the six programs is slower than on 06f1eddb77, and `names-scale.c` shows `rename`, `unlink` and `rmdir` within twice Linux's ext4.

## What is there

* **The driver** is 17,400 lines over the block cache, `bcache.c`, of 6,300. It reads block pointers, blocks of 32 bits, descriptors of 32 bytes and plain directories, and writes volumes with blocks of 4 KiB.
* **Nearly all metadata goes to the cache through one function,** `ext2_write_owned` (`ext2.c:3722`), which 28 calls reach by `ext2_write_bytes`. The others are `ext2_write_unnamed` and the drain of the batch of file writes (`drain_mark`, `ext2_batch.c:826`). A block therefore leaves the driver in three places, whoever called; leave to change it is asked earlier, where the bytes change.
* **Every change enters through one of 14 functions** that admit it (`admit_setattr` to `admit_fallocate`, from `ext2.c:4813`). Each needs a handle. Changes come by other ways too, which need handles of their own or must wait for none: attributes (`ext2_xattr`), the last put of a file (`ext2_put`, `em_reap`, `ext2_late_free`), the storing of inodes by the flusher and by `sync`, the marking of an error, a remount and an unmount.
* **The order of writes** without a journal is 3,531 lines in 151 functions. It holds: 6,010 cuts passed on 24 December. It stays as it is for volumes without a journal.
* **The driver runs on the host already,** whole, with the cache, in `ext2_hosttest` and in the fuzzer. A stream needs no kernel to begin.
* **e2fsprogs 1.47.4 is built for Rach2** and knows the whole format. Recovery has `e2fsck`, `resize2fs` and `mke2fs`, but not `tune2fs`.
* **GRUB reads FAT alone,** and the kernels and recovery lie on FAT. Nothing that boots before the kernel reads ext4.

## Design

### One driver under three names

As in Linux, where `fs/ext4` serves all three (`super.c:150`), the driver is one, registered as `ext4`, `ext3` and `ext2`, in that order, since BusyBox's `mount` without a type tries `/proc/filesystems` from the top. The kernel's own mounts choose by the superblock. A volume with features its named type lacks is refused with the features named.

| Volume | File maps | Written |
|---|---|---|
| ext2 | pointers | in today's order |
| ext3 | pointers | through the journal |
| ext4 | extents, and pointers in old files | through the journal |
| ext4 without a journal | extents | not at all: mounted read-only |
| any with a journal, asked for as `ext2` | | not at all: refused for writing, so that no journal is passed by in silence. `rach2.rootfstype=ext2` on a boot line stays valid and means the driver |

A tree that splits moves names and block maps between blocks, so a cut between two ordered writes can lose what was there before. Today's order has no rule for that, and its 6,010 cuts say nothing about it. Hence no writing of ext4 without a journal in this milestone.

### The journal

A layer of its own, `jbd2`, that knows blocks and transactions and nothing of inodes. The names of its operations are Linux's, so that a reader can hold the two side by side; the code is ours.

| Part | Ours | Linux |
|---|---|---|
| A call that changes metadata | opens a handle with the number of blocks it may change; its blocks join the running transaction | `start_this_handle`, `transaction.c:316` |
| Leave to change a block | asked before the first byte changes, not after | `do_get_write_access` |
| A block of a committing transaction | the commit gets a frozen copy of its own, which goes to the journal and never to the block's place | `b_frozen_data`, `transaction.c` |
| The commit | every 5 s, at an `fsync`, or when the transaction has its share: file data, then blocks and revokes to the journal, a flush, the commit block with a flush | `commit.c:348` |
| The checkpoint | the blocks to their places, a flush, then the new tail and its flush, then the room is used again. A replay ends the same way | `checkpoint.c:341` |
| A freed block | is given out again only after the commit, by every allocator. A freed metadata block gets a revoke record, and older writes of it are finished or called off first | `revoke.c:326` |
| A block changed again after its revoke | the revoke is cancelled | `jbd2_journal_cancel_revoke`, `revoke.c:414` |
| An open file without a name, a truncation cut in half | the orphan list or the orphan file, ended at the next mount | `orphan.c:101` |
| Replay | find the end, gather the revokes, write | `recovery.c:489` |
| An error | the journal is aborted, see below | `jbd2_journal_abort` |

**Read and written:** superblock version 2, revokes, 64-bit tags, checksums 2 and 3, and the older commit checksum. A journal of version 1 is replayed and then made version 2, as the first revoke needs it. **Not written:** a journal on another device, asynchronous commits, fast commits. A replay that would need one of these is refused whole and left to `e2fsck`.

**A read-only mount replays too,** as on Linux, unless the device is read-only, which is refused, or `noload` is given. Whoever only looks at a volume says `ro,noload`, and such a mount cannot be made writable.

**What is freed and needs a revoke:** a directory's block, a pointer block, a block of an extent tree, a block of attributes, the block of a long symbolic link.

#### What a mount writes, and when

Linux wipes a journal when `needs_recovery` is clear (`super.c:6053`), whatever commits it holds, and takes `s_start` of 0 for an empty one. So the marks come before the first change.

| Moment | `needs_recovery`, and `orphan_present` with an orphan file | `s_start`, `s_sequence` | `s_state` |
|---|---|---|---|
| Unmounted | clear | 0 | valid |
| Mounted for writing | set and flushed before the first handle opens | 0 until the first commit | stays valid, as on Linux (`super.c:3114`) |
| The first commit after an empty journal | set | written before the commit's blocks, and on the disk with the flush before its commit block (`commit.c:387`) | valid |
| Unmount, or a remount to read-only | cleared last: no writer, the orphans ended, the last commit, all blocks in place, a flush, the journal empty, a flush | 0, before the marks go | valid |
| After an abort | stays set | stays | the error bit |

So the sign that a volume needs recovery is `needs_recovery` and no longer the valid bit alone. `init`, `bootctl` and the kernel's probe ask one function for it.

#### Errors

* **What aborts:** a failed write or flush in the journal, in a checkpoint, or in a replay. A failed write of a file's data was among them until #7207, since the commit would name a block with another file's old bytes. Now the file alone loses the bytes, as on Linux, and the log's copy does not name the block as written ([refused-data.md](refused-data.md)).
* **After an abort** nothing is written in place, not by calls under way either: today's `ext2_writes` stays true on a stopped mount (`ext2.c:3866`), so a journaled mount gets its own answer. The tail is not moved past what a checkpoint failed to write.
* **Everybody who waits wakes with the error,** and `fsync`, `syncfs` and the mount upon a loop device get it.
* **Marking an error waits for nothing.** `ext2_mark_error` writes the superblock and waits for it today. Inside a handle that would be a wait for the handle's own commit, so a journaled mount notes the error in the journal's superblock and in memory.

### The cache under a journal

Today a block's older image is kept only while ordering tokens are held (`bcache_change` returns at once without them), and such an image is written in its place. Neither fits a journal. So the frozen copy is new, and today's images stay with ext2.

* **One rule for every way to the disk.** Buffers leave the cache by single writes, by runs, by reclaim, by discard and by shrinking. Each asks the journal, and each tells it when the write is done, naming the version it wrote, so that an old write that ends late does not mark a newer change as clean.
* **The unit is the volume's block and not the buffer.** A buffer is 4 KiB and may hold four blocks of 1 KiB, one a file's data that must go now and one metadata that may not. Leave, frozen copy, write and revoke are all for a range of a buffer. This is in the interface from hour zero.
* **Memory has a share for each journal.** `/data`'s journal is 1 GiB, a quarter of it 65,536 buffers, and the whole cache on i686 has 32,768 at most (`bcache_limit`). So a transaction ends at a quarter of its journal or at its share of the cache, whichever is less. All journals together may hold half of the cache, frozen copies counted; with two of them each has two transactions of an eighth, 4,096 buffers on i686. A mount whose share is under four times the largest call is made read-only.
* **A commit needs no memory it does not have.** The pages for its descriptors, revokes and commit block are set aside at mount.
* **No thread of a journal writes back for a device that stands on it.** Today a commit of `/data` that looks for a buffer may pick a dirty one of the root image (`victim_may_be_written`), write it, and so wait for its own commit.

### The files

* **The batch is off on a volume with a journal.** It changes the inode and its own copies of the bitmaps before anything is stored (`writeback_commit`, `ext2_batch.c:640`), which a transaction cannot see. The journal does its work instead: a thousand small writes change the same bitmap in one transaction. A write takes its blocks in one piece per handle, up to 1 MiB. What it costs is measured at meeting 1. ext2 keeps the batch as it is.
* **`fsync`** writes the file's data, mapped pages too, waits for it, commits the transaction that has its metadata, and flushes. **An overwrite that changes no metadata is waited for all the same,** and flushed by itself when no commit does it. The root image's journal stands on this.
* **A truncation waits for data of a committing transaction** (`transaction.c:2733`): otherwise the commit would keep the old size over blocks whose data was thrown away. The same for a hole and for a file whose last name is gone.
* **An unwritten extent reads as zeros,** in reads, page faults and read-ahead. A write of part of a block fills the rest with zeros and never reads the disk. It is turned into a written one only for the range whose data is on the disk. `ext2_map` says "unwritten" from hour zero.

### The order of locks

The order is Linux's (`super.c`, the comment on lock ordering): **a file's or directory's own lock first, then the handle, then the locks inside.**

Our danger is a node's lock taken inside a handle. One program holds a handle and wants file B; another holds B and opens a handle, which waits for a commit, which waits for the first program's handle. Nobody goes on.

* **A handle opens inside the operation, after the last node lock,** and not in the functions that admit a call, which run before the child is locked (`ext2.c:4851` and on). The driver takes such locks deep inside: the child in `child_take` and in `inode_new`, the file in `ext2_link`, the parents on a path walk. Stream D moves each one out or shows why nobody can hold it, as for a new inode no one has seen.
* **It closes before a page fault.** `user_refault` gives the node's lock back and takes it again (`ext2_file.c:79`). A long write is many handles, one for each piece.
* **More room is given at once or refused, never waited for.** A truncation or a release that is refused ends its handle at a point where the volume is whole, with the file on the orphan list, and opens the next.
* **No file is freed under a directory's lock.** Today the last `unlink` does it in place (`child_unlinked`). With a journal the call puts the file on the orphan list, and it is freed at its last put, in pieces.
* The lock checker learns the handle as a lock, of a class of its own for each mount, so that a missed one is reported at its first use and not at its first deadlock.

The commit takes no node lock at all. It finds a file's data by the list the transaction has.

### Orphans

Stream C owns both forms and their calls, `ext2_orphan_add` and `_del`; the others only call. In the list the next orphan stands in `i_dtime`, which `inode_encode` clears at every store today (`ext2.c:3955`), so the encoder keeps it for a file on the list. When the orphan file is full, the list is used beside it. A mount ends both.

### Ordered data, and nothing else

`data=ordered`, Linux's default, is the one mode: a file's new data is on the disk before the commit that names its blocks, so nobody sees another file's old bytes.

* **`data=writeback`** may show one account's deleted bytes in another's file, and **`data=journal`** needs revokes for data. Both are refused by name as mount options. A volume whose superblock asks for one is mounted `ordered`, with a line in the log. What either left in a journal is replayed.
* **Its price** is that one program's `fsync` waits for the new data of others in the transaction. Linux's ext4 softens it by choosing a file's blocks only when the data goes out. An `fsync` beside a copy of 4 GiB is measured as soon as the journal runs. If it waits longer than on 06f1eddb77, the late choice of blocks is built before the release, by the stream of the files.
* A rename over a file writes the new file's data first, as `ext4_alloc_da_blocks` does (`namei.c:3878`).

### ext4's format

| Feature | In this milestone |
|---|---|
| `extent` with unwritten extents, `64bit`, `flex_bg`, `huge_file`, `dir_nlink`, `extra_isize`, `metadata_csum`, `metadata_csum_seed`, `orphan_file` | read and written: the defaults of our `mke2fs -t ext4` |
| `dir_index` | read and written, with all of Linux's hashes. Our `mke2fs.conf` lacks it, unlike Linux's, and gets it for ext3 and ext4 |
| `uninit_bg`, the older checksum of descriptors, which `mke2fs` gave by default until e2fsprogs 1.43 of 2016 and `metadata_csum` replaces | read and written since 26 December (#7208), for the disks that an older Linux made; a volume with both is mounted read-only |
| `ea_inode`, `inline_data`, `large_dir`, `meta_bg`, `mmp`, `bigalloc`, `quota`, `project`, `verity`, `casefold`, `encrypt` | no default of `mke2fs`: refused or mounted read-only, as each flag asks, and named in the log |

Four parts are easy to miss, and each breaks Linux or `e2fsck` when it is:

* **Attributes and ACLs inside the inode.** Linux puts small ones there, behind the fields of an inode of 256 bytes. Our `attr_read` looks at the block outside alone (`ext2.c:5033`), so an ACL that Linux wrote would not hold on Rach2. The whole inode is read, written, summed and, when freed, cleared.
* **Groups never used.** With `metadata_csum` too, a group may be marked as having no bitmap and no zeroed inode table yet. Whoever takes its first block or inode writes them.
* **The tail of a directory's block,** 12 bytes with its checksum. `ext2_mkdir` leaves no room for it today.
* **A directory with a link count of 1** has 65,000 subdirectories or more (`dir_nlink`).

Block numbers have 64 bits up to the last caller: the map of a file, swap files (`swapfile.c:286` multiplies a 32-bit one), `i_blocks` in units of a block with `huge_file`. A file with pointers gets no block above 32 bits.

### Blocks of 1 and 2 KiB

`mke2fs` on Linux gives them to every volume below 512 MiB; ours always takes 4 KiB. They are read-only today. With a journal they are written like any other, by the ranges above. A small ext2 volume is written in the strict way of `sync` mounts, each change out before the next; since 26 December it is written back as one of 4 KiB is ([several-writes.md](several-writes.md#blocks-of-1-and-2-kib)). Each of the two is let in when its cuts pass at meeting 3; one that has not passed by the end stays read-only, as today, and holds nothing up.

### A disk nobody trusts

A stick is mounted by a user, so every number on it may have been chosen to hurt.

* **One load for each kind of block checks it before anyone uses it.** The code behind the load does not check again and does not read the disk by another way.
* **Every walk has an end that does not come from the disk.**
* **Memory has a bound.** A table that the disk sizes grows only to a fixed share of memory, and past it the mount is refused with a word on `e2fsck`.
* **A checksum is no proof of good will.** The fuzzers compute the right checksum after each change they make, so that the bad numbers behind it are reached.
* **An error on a stick costs the stick,** never the kernel. A superblock may ask for a panic at the first error (`s_errors`), and our driver obeys today (`ext2.c:4231`). The driver itself makes that read-only for a removable disk, whoever mounts it and at every remount, unless the mount says `errors=panic`.

| Stream | What its loads check |
|---|---|
| H | **a map of the volume's own blocks:** superblocks, descriptors, every group's bitmaps and inode table, the journal, the orphan file. With `flex_bg` they lie in other groups, so today's look at one group (`ext2_data_block_ok`) is not enough. No file, directory or replay touches them. Sizes: descriptors of 64 to 1,024 bytes, a power of two; groups for each flexible one; no shift, product or sum past its type; descriptors read as needed and not all held |
| C, journal | the inode that `s_journal_inum` names, not 8 taken for granted: a regular file with a link, no hole, nothing unwritten, no block twice or of the volume's own. In its superblock: the block size, at least 1,024 blocks, no longer than the file, first and start inside, one user, known features, one kind of checksum. Each tag and revoke inside its block, each target inside the volume and outside the journal |
| C, orphans | a cycle ends at its first repeat; the orphan file is at most 512 blocks, each with its magic and checksum |
| F | a depth of at most 5 that falls by one at each level; entries not above the room, and none empty above a leaf; sorted, no overlap, no sum past 32 or 48 bits, the child's first block as its parent says; a length of 0 refused. 0x8000 is no error: it is a written extent of 32,768 blocks (`ext4_extents.h:150`) |
| G | at most two levels, the count within the limit and the limit exact, no block twice on the way down, known hashes, `.` and `..` with their lengths. A chain of colliding names ends with the directory's blocks |
| D | attributes inside the inode: their room, each name and value inside it, no two values over each other |

## Streams

### Hour zero: the interfaces

The manager writes it in three commits, with the loops that have no early stream. No behaviour changes: the 6,010 cuts and `ext2_hosttest` give what they gave.

1. **The split into files by owner.** `ext2_dir.c`, 4,557 lines, becomes the entries of a directory, the operations on names, the order without a journal, and the paths. `ext2_file.c` gives off the block map with `fallocate`, and the sync. `ext2.c`, 5,418, gives off the superblock and mount, the inodes with their last put, the attributes, and the admission.
2. **The interfaces**, below, each with its contract in a comment.
3. **Every new file, empty,** in the manifests, the host tests, the fuzzers and the registry of tests, so that no two streams edit a list. The 13 comparisons with `vfs_ext2_type` become one function.

`ext2_internal.h` and `jbd2.h` stay the manager's. Each stream has a small header of its own with its part of the mount and of the node, which those two include.

| Interface | What it gives | Behind it at first |
|---|---|---|
| `ext2_tx_begin`, `_more`, `_end` | a handle with room for so many blocks and revokes; more room, at once or not; its end | nothing on a volume without a journal, as `ext4_get_nojournal` (`ext4_jbd2.c:33`) |
| `ext2_tx_access`, `_dirty`, `_forget` | leave to change a range of a buffer, the change made, a freed metadata block | nothing |
| `ext2_tx_data`, `_wait` | a file's range that a commit must write first, the wait for a commit | nothing |
| `ext2_map`, `ext2_unmap` | a run of a file's blocks: where, how many, a hole, unwritten; and its release | the pointers |
| `ext2_meta_get`, `ext2_meta_put` | one load and one store for each kind: superblock, descriptor, both bitmaps, inode, directory, attributes, extents, orphan file | today's reads, checks and `ext2_write_owned` |
| `ext2_block_free` | the one release of blocks, held back until the commit | today's |
| `ext2_orphan_add`, `_del` | a file to be ended at the next mount | nothing |
| `ext2_dir_find`, `_add`, `_remove`, `_next` | a name in a directory, a position in its listing | the scan |
| `bcache_journal` | what the cache asks before it writes a range in place, and which version it wrote | "yes" |
| `ext2_blk_t` | a block number of 64 bits | 32 bits checked at the edges |
| `crc32c` | the checksum of everything | the code, some 40 lines |

The repairs of the fix-up that is running change `ext2_dir.c`, `ext2_file.c` and the sync. Hour zero begins when they have landed.

### Who writes what

A stream writes the files in its row and no other. It asks another file's owner for a change.

| | Stream | Files it alone writes | Lines | Hours | Proves itself on |
|---|---|---|---:|---:|---|
| A1 | **Handles:** the running transaction, leave, frozen copies, the shares, revokes | `jbd2_tx.c`, `jbd2_revoke.c` | 700 | 5 | the host, with a small cache of its own that loses power at any write |
| A2 | **The commit:** its thread, ordered data, tags and checksums, checkpoint, abort, the journal's superblock | `jbd2_commit.c`, `jbd2_checkpoint.c` | 700 | 5 | the same |
| B | **The cache under a journal,** for blocks of every size: no write in place before the commit, versions, reclaim, the stacked devices | `bcache.c`, `bcache.h`, `writeback.c` | 1,100 | 8 | the host, `bcache_hosttest`, with a journal of ten lines |
| C | **The replay and the orphans:** three passes, all tags and checksums, hostile journals; both forms of orphans, at mount and at work | `jbd2_recover.c`, `ext2_orphan.c` | 1,300 | 9 | images that Linux and `debugfs` cut and wrote, with `e2fsck -E journal_only` beside it |
| D | **The names on handles:** the 14 entries, the lock order, create to rename, `dir_nlink`; then attributes and ACLs in the inode and outside | `ext2_admit.c`, `ext2_names.c`, `ext2_order.c`, `ext2_path.c`; `ext2_acl.c`, `ext2xattr.c`, `ext2_xattr_ops.c` | 1,400 | 7 + 3 | the host, with handles that count and refuse one block too many |
| E | **The files on handles:** writes in pieces, truncate, unwritten ranges, `fsync` and `sync` as commits, ordered data | `ext2_file.c`, `ext2_batch.c`, `ext2_sync.c` | 1,000 | 8 | the same |
| F | **Extents:** look-up, read-only first; insert, split, merge, release, unwritten ones, `fallocate` | `ext4_extents.c`, `ext2_map.c` | 1,400 | 10 | images of `mke2fs` and Linux; each tree it writes is read by `debugfs` and `e2fsck` |
| G | **Hashed directories:** search, insert, split, listing with stable positions, the hashes, the tail | `ext4_htree.c`, `ext4_hash.c`, `ext2_dir.c` | 950 | 8 | the same, with names whose hashes collide |
| H1 | **The mount and the allocator under a journal:** the marks above, remount, unmount, whole inodes on handles, blocks held back | `ext2_super.c`, `ext2_inode.c`, `ext2_meta.c`, `ext2_alloc.c` | 800 | 5 | the same |
| H2 | **Groups, 64 bits, checksums, features,** read-only first; the map of the volume's own blocks. The same loop as H1 | the same, `ext2_check.c`, `ext4_csum.c` | 1,400 | 8 | the same |
| I | **The rig:** cuts with three replays side by side, Linux as the writer, a disk that loses its cache, cuts inside a replay | `tests/system/ext2cut/`, `tests/system/ext4/` | 1,200 | 8 | Linux alone at first: its ext3 and ext4, cut and replayed by `e2fsck` |
| J | **The system around it:** the kernel's probe, the order of the types, every place that says ext2, `mke2fs.conf`, images, installer, recovery with `tune2fs`, the release's checks, manual pages | `kernel.c`, the table of types in `vfs.c`, `utils/`, `nix/`, `tools/image/`, `tools/flow/`, `tools/inspect/`, `krffs/manifests/`, `vendor/e2fsprogs/`, `man/` | 900 | 7 | guests on ext2, then on each type as it comes |
| K | **The change of the installed volumes** | `tools/lenovo/ext4move/` | 600 | 6 | Linux's tools and volumes in memory; needs nothing of ours until the starts in a guest |

Each stream also writes its own host test, its own fuzzer and its part of the Readmes. The fuzzer comes with the first function that reads a disk. **F and H2 land ext4 read-only as their first commits,** each in its own files.

**Every stream has a second reader:** a loop of another stream, which reads what lands within the hour of its landing. A1 and A2 read each other, so do B and H, C and I, D and E, F and G, J and K. For A to E, H and K the reader reads for the disk: what is lost if the power goes at this line.

### Where the streams meet

| | Meeting | Needs | Proves |
|---|---|---|---|
| 1 | **ext3 is written.** It begins with one file, made, synced and replayed; the names join as D lands | A1, A2, B, C, E, H1, I, then D | the cuts, the revokes, a full journal, the races, errors of the disk, shortage of memory, a journal on a journal; the cost of writing without the batch |
| 2 | **ext4 is read, and its trees are written,** on the host and in guests, without cuts | F, G, H2 | Linux and `e2fsck` beside ours on the same trees |
| 3 | **ext4 with its journal** | 1, 2 | the cuts of meeting 1 on ext4, blocks of 1 and 2 KiB, and the turns with Linux |
| 4 | **The installed system on ext4** | 3, J, K | the nine starts, the walk of the change, the starts of the programs |

### The hours

**All of them are guesses,** from the last fix-up: 91,500 lines in the kernel and 39,000 in the tests in 42 hours with five to eight loops, near 300 lines an hour for a loop. The journal's streams are reckoned at a third of that.

| Loop | Five loops, by hours | Eight loops, by hours |
|---|---|---|
| 1 | C 0-9, F 9-19, helps meeting 1, meeting 2 21-25 | C 0-9, G 9-17, meeting 2 17-21 |
| 2 | I 0-8, E 8-16, G 16-24, meeting 2 | I 0-8, J 8-15, then runs the cuts |
| 3 | K 0-6, D 6-16, J 16-23, helps meeting 1 | K 0-6, F 6-16, meeting 2 17-21 |
| 4 | hour zero 0-3, A1 3-8, H1 8-13, H2 13-21, meeting 2 21-25 | hour zero 0-3, A1 3-8, D's names 8-15, meeting 1 |
| 5 | hour zero 0-3, A2 3-8, B 8-16, meeting 1 16-24 | hour zero 0-3, A2 3-8, D's attributes 8-11, meeting 1 11-19 |
| 6 | | hour zero 0-3, B 3-11, meeting 1 11-19 |
| 7 | | hour zero 0-3, H1 3-8, H2 8-16, meeting 2 17-21 |
| 8 | | hour zero 0-3, E 3-11, meeting 1 11-19 |
| All | meeting 3 25-29, meeting 4 29-33 | meeting 3 21-25, meeting 4 25-29 |

* **Five loops: about 33 hours. Eight: about 29.** The three more are the Mac's, which run only on the owner's word. If the guesses are off by half, it is 50 and 44.
* **No single stream decides the length any more.** With eight loops the journal and the format end within two hours of each other. The figures did not fall by the splits, since the reviews also found work that the last draft had not counted.
* The least certain figure is meeting 1. Its first cut that passes replaces the guesses that follow it.
* C, I, K and J need no interface and can begin before hour zero has ended.
* **Not in these hours:** the rehearsal of the change, the user test, the review, its repairs, the release, and the change of the LENOVO.

## The installed volumes

Read on the LENOVO on 24 December: `/data` is partition 6, 137 GiB with 106 used and 24 free, 1.26 of 2.24 million inodes. The root image is a file of 4 GiB on it, 1.1 used and every block allocated. Partition 3, the GNU root, is 48 GiB. Partition 5 and partition 7 are not touched.

### The way: out to the external disk, back onto a new volume

The owner's decision of 25 December: "External disk, use that one to copy and move".

* **Set aside: a change in place.** The tools make it in 12 s on a volume of `/data`'s shape, 710 MiB written, every file the same afterwards. But a cut in the middle leaves the volume in no defined state, and the tools' undo file does not help, since its index is written without a flush (`undo_io.c:469`).

**The new volume is made on the external disk and proven there, and only then moved.** The other form, a new empty volume on the machine that is filled file by file over the network, would leave the machine without its data for as long as that takes, and compare the files only at the end. In this form partition 6 is not written before a whole ext4 volume with every file has been compared, checked by Linux and started in a guest. The move is then a copy of blocks: a cut or a lost network costs one piece, which is sent again.

**What holds for the whole time:**

* **Two disks hold a whole copy before partition 6 is written.** The external disk has the old volume and the new one. If it alone failed in the middle of step 7, nothing whole would be left. So the used blocks of the old volume also lie on the Mac's own disk, compressed, at most 106 GiB of 136 free, and are compared after they are written.
* **Every start leads to recovery.** Recovery is the menu's saved default from the first step to the last; the menu was made for that (`mkdisk_grub.sh`, "A repair is not one boot"). A pending `next_entry` would go before it, so it is cleared. Recovery starts from its own partition and runs in memory, so it does not need partition 6. The machine's own state is nowhere needed to go on.
* **The Mac keeps the record.** A program there, `volmove`, moves pieces over ssh and notes each with its sum once it is on the disk, flushed, and has been read back.
* **The record says what it is a record of:** the direction, the source's sum, the disk's serial and the partition's UUID, its first sector and length, and the list of the pieces. `volmove` refuses to go on when one of them differs. It then reads every noted piece back before it skips it.
* **One receiver at a time.** A new one starts only when the last has ended, so that a write that hung in the network does not land over a newer one.
* **The Mac stays awake** by `caffeinate`, which ends with the program. An external disk that is unplugged gives an error at the next write; the program stops and says so.
* **A lost network or a hung machine** ends the piece under way. The program tries it again for as long as it is let, and reports after four minutes.
* **Nothing is asked of the owner in the middle,** and nothing starts before the owner has said when the machine is free, with the hours below in hand.

### Step by step

| | Step | Its check | If it stops here | The way back |
|---|---|---|---|---|
| 1 | Recovery becomes the saved default, `next_entry` is cleared, and recovery is started. The other partitions stay as they are | the boot block read back; recovery answers, its kernel reads ext4, partition 6 is not mounted | the machine is in recovery | the saved default as before, a restart |
| 2 | **Out:** the whole partition 6 to one file on the external disk, and from that its used blocks to the Mac's disk | the sum of the partition, taken while it is read; a second read of the partition gives the same; the files flushed, opened anew and read back give the same; `e2fsck -fn` is clean; a guest starts from the first as in step 6, which proves the way back. Both are then read-only | partition 6 is not written; goes on at the piece | as step 1 |
| 3 | **The list of the original,** from the image, mounted `ro,noload` by Linux in a guest on the Mac: for each name its type, rights, owner, size, time of change, link text, device numbers, ACLs and attributes, the flags a user sets, SHA-256 of its bytes, and which names are one file | two readings of the names agree | made again | as step 1 |
| 4 | **The root image** is made new as ext4, a file by itself: `mke2fs`, then Linux copies its files as in step 5 | its list, the same as the old image's; `e2fsck -fn` | made again | as step 1 |
| 5 | **The new volume,** a second file on the external disk of the partition's exact size: `mke2fs -t ext4 -E lazy_itable_init=0,lazy_journal_init=0`, 4.5 million inodes (one for 32 KiB), the old label and UUID. Linux copies every file (`rsync -aHAX --numeric-ids`), then the flags, which `rsync` leaves out. The new root image goes in **under its old name, `/nixos/root.ext2`,** with every block written | the list made from the finished volume is step 3's, the root image apart; `e2fsck -fn` is clean | the new file is made again | as step 1 |
| 6 | **A start in a guest** from the new volume, with our kernel, emulated on the Mac, on a throw-away layer over the file, and with no network at all | the system comes up to the login window, its health checks pass, `/data` is ext4 with its journal; our kernel's own list of rights, ACLs and attributes is Linux's | nothing was written, not even to the new file | as step 1 |
| 7 | **In:** see below | every piece read back from the disk after a flush; `e2fsck -fn` in recovery | **partition 6 is not whole,** and nothing takes it for a volume. The machine is in recovery; goes on at the piece | step 2's image written back, the same way, some 22 minutes |
| 8 | **A trial start of the menu's own entry** (`bootctl trial candidate`), recovery still the saved default | the login window, the health checks, no error in the log | a restart leads to recovery | step 2's image, which lacks only what the trial wrote |
| 9 | **The normal start:** the saved default is the system again. It starts the entry and the image that step 8 has tried | as every install's | the fallback on partition 3 | the image lacks what was done since; from here a fault is mended and not undone |

**Step 7, and the way back, sector by sector.** A volume is taken for one by two bytes, the magic at byte 1,080, in the third sector. A disk writes one sector whole or not at all, and nothing larger.

1. The boot block is read back once more: recovery is the default and nothing is pending. The partition is read again, and its sum is still step 2's.
2. The third sector is overwritten with zeros, flushed and read back. From here no kernel, `init` or `bootctl` takes the partition for a volume.
3. Every used block of the new volume goes in, in rising order, but for that sector. Which blocks are used is read from the new volume's own bitmaps, and never from zeros or holes in the file: an empty journal and an empty inode table are zeros that must be written over what lies there. Free blocks are not sent, which spares the disk 31 GiB, and not compared.
4. All of it is flushed, read back from the disk and compared.
5. The third sector goes in, is flushed and read back.

Until 5 nobody runs `e2fsck` on it, since it looks for a second superblock when the first is bad (`unix.c:1557`) and might find the old volume's.

**What else holds:**

* **Partition 3 goes first,** days before if the machine is free, by the same program and the same steps: 48 GiB, and its loss costs least. Between the two the system on `/data` is as it was, so a fallback on ext4 with `/data` on ext2 is one of the starts that are proven. From then on the fallback is an ext4 system that has been started. Changed on 27 December: `/data` goes alone, and the next release writes partition 3 whole as ext4 ([move.md](move.md#partition-3)).
* **Before all of it** the release's kernel is in both boot slots, the fallback and recovery. An older kernel refuses ext4.
* **Before all of it, one of two things for the check of a volume,** of which the first is done. Rach2 maps a block first and tells the file's size when the data is on the disk. So a cut could leave a whole leaf of a large file's tree behind the size, where on Linux by the source only `fallocate` does. The volume is sound, and our `e2fsck` takes it since #7145. That of a Linux on a stick stops there, and with `-y` takes blocks from the file ([upstream.md](upstream.md#e2fsck-clears-a-leaf-of-an-extent-tree-that-lies-behind-the-size)). `e2fsck -p` after a cut replays the journal, makes no full check and passes with either. Nothing in our NixOS starts its own one on these volumes; a person can.
  * **No leaf behind the size,** in the driver since #7177: a file's tree gets a new leaf only in the commit that tells the volume the whole file, and `fallocate` stores the size with each step. No promise changes, and every `e2fsck` takes the volumes but where `FALLOC_FL_KEEP_SIZE` was used, as on Linux. This kernel is in both slots, the fallback and recovery, before partition 3 goes. [size-with-mapping.md](size-with-mapping.md) has each way into the tree, what it costs and what ran.
  * **Ours in NixOS,** not needed with the first: done since #7185 all the same. nixpkgs' e2fsprogs has the patches of `vendor/e2fsprogs` and is put into the finished system, so that nothing that depends on it is built anew ([nix/Readme.md](../../nix/Readme.md#repaired-packages)). A Linux on a stick still refuses such a volume.
  * **Not Linux's order,** the size told in the transaction that maps the blocks. Our driver takes them at the `write`, up to 5 seconds before the data goes out, so a cut would leave zeros at the end of a file that is now shorter and whole.
* **The name `root.ext2` stays,** since the menu, `release.sh` and `nixstage.sh` ask for it and the kernel goes by the superblock. The next release therefore finds its image, which the rehearsal shows with one more upgrade.
* **Not kept by a copy of files:** inode numbers, the time of a file's last change of state (`ctime`) and of its birth, and which zeros are holes. Git reads its index again once for it. Whether anything on the volume remembers inode numbers, such as an overlay's `origin` attributes, is searched for in the rehearsal, on a list of the attributes' names alone.

### Time and writes

Measured on 25 December: 256 MiB from the LENOVO to the external disk in 3.1 s, 83 MiB a second with the ssh's start in it; the external disk writes 360 MiB a second. The network sets the pace.

| Part | Minutes |
|---|---:|
| Out, 137 GiB | 28 |
| The second reads and the check | 15 |
| The second copy on the Mac, and its comparison (a guess) | 20 |
| The new volume, 106 GiB in 1.26 million files, on one disk (a guess) | 30 to 60 |
| Both lists and their comparison (a guess) | 20 to 30 |
| Two starts in a guest, emulated, and our kernel's list (a guess) | 40 |
| The partition read again before the first write | 5 |
| In, 106 GiB | 22 |
| Reading back, check, trial and normal start | 15 |

**Some 3.5 to 4 hours for `/data`, and one to 1.5 for partition 3.** The machine is needed for the whole of it. The rehearsal replaces the guesses, and the owner gets the hours before a time is named.

* **The rehearsal at the full size has replaced the guesses,** on the same day; [its times](../../tools/lenovo/ext4move/Readme.md#results) are in the tools' Readme. The names cost 11 minutes, 3 for the list and 8 for the new volume, and our kernel's list and the two starts 10 by emulation. Its bytes lay in memory, so the external disk's share is still reckoned: seven passes over 106 GiB, 5 minutes each at 360 MiB/s. With the network's 28 and 22 minutes and the partition's own reads, `/data` was to take some two to two and a half hours.
* **A second rehearsal, on 27 December with the released kernel and programs, had the LENOVO's bytes in use,** 111.7 GiB. With the times of the small run from the Mac beside it, `/data` takes some three to three and a half hours. The hour more is mostly our kernel's list, which the Mac's emulation gives 28 minutes and not 8, and the names of the new volume on the external disk. [The steps of the move](move.md#all-of-it) have the time of each.
* **It writes 106 GiB once on the LENOVO's disk** for `/data` and what partition 3 holds, and is therefore done once.

### The rehearsal

On the testing PC, in memory, with made-up files. No byte of the owner's goes there. `volmove` runs there as it will run on the Mac.

| Volume | What is done | Size of it |
|---|---|---|
| **Small:** 256 MiB, 2,400 files with links, holes, ACLs, attributes, flags | step 7 and the way back cut at every write, the two bytes' sector and the boot block's writes among them; the network lost at every message; each time `volmove` goes on, and the changed ranges are compared | some 600 cuts and as many losses. One round, with everything compared and `e2fsck`, took 0.3 s on 25 December, so minutes |
| **The full shape:** 137 GiB in a sparse file, 1.26 million files, 8 GiB of data | all nine steps from end to end, once whole, once with 20 stops at chosen places (the first and the last piece, both sides of the magic's sector, the external disk gone, a wrong byte, a partition that changed after step 2), once the way back; then one upgrade of the system | three walks. Its files take some 40 of the 53 GiB that memory had free that day; a sum over 8 GiB takes 5 s, so the copying of 1.26 million files and the starts set the hours |

### The copies

* **They stay:** on the external disk, in a dated directory of its own among the backups, and on the Mac, until the owner says otherwise. No sweep touches them.
* **Only programs read them,** to copy and to compare. Nobody opens a file of them, no list of names leaves their directory, and nothing of them goes to the testing PC.
* **The files never lie loose.** They stay inside the images of the volumes. The rights inside an image stop nobody who can read the image, and the whole one holds the free blocks too, with what was deleted.
* **The copy on the Mac's disk** is readable by the owner's account alone.
* **Room:** two files of at most 137 GiB and partition 3's two of at most 48, of 696 GiB free on the external disk; at most 106 GiB of 136 on the Mac's. `volmove` asks for the room before it starts.

### The root image

It is a journal upon a journal. Its flush becomes an `fsync` of a file, which writes the file's bytes, commits `/data`'s journal when that has changed, and flushes; the order holds, at a cost. The start of the desktop was measured with it in a guest, and the cost does not show ([starts.md](starts.md)). The image keeps its journal, since ext4 without one is not written. If the cost shows, it is the outer `fsync` that is made cheaper: the image is allocated and written in full, so its overwrites change no block map.

A new installation gets its `/data` as ext4 from the installer. The two root images, the GNU root's and the installed system's, stay ext2 in this release, which tests and installs the same files, and partition 3 is ext2 until the volumes are changed. They become ext4 in the release after that, by `GNU_ROOT_TYPE` and `NIX_ROOT_TYPE`: both say so since #7285, and that release writes partition 3 as ext4 ([move.md](move.md#partition-3)).

### The start of a machine

* **One probe for every way to boot.** `ext2_root_at` (`rach2/kernel.c:2845`) refuses every incompatible feature but `filetype`, a volume with a journal to replay among them. One function takes its place, for the partition, the identity and the image.
* **The replay comes first,** before the root inode or anything else is kept from the volume. It reads the superblock and what leads to the journal, replays, forgets both and reads them again. It runs in the thread that mounts, since at that hour no other thread of ours does, the flush of `/data` under the image's replay included.
* **A replay that fails reaches recovery with the device's name.** A volume that was refused stands in no mount table, where `init` looks today. `/data` is looked at before the image on it. Recovery tries once and then waits for a person.

### Every place that says ext2

A mount of an installed volume that names `ext2` is refused once the volume is ext4, and the machine does not start. So all of them choose by the superblock in the release that comes before the change. Read at aa7334cee3, these name the type:

| Volume | Where |
|---|---|
| `/data` and the root image, at boot | the kernel mounts both itself, by `vfs_ext2_type`: `ext2_root_mount` and `init_root_image`, `rach2/kernel.c:2869` and `:3525` |
| The installed root in NixOS's fstab | `nix/system/rach2.nix:39` |
| The GNU root, partition 3, from NixOS | `nix/apps/gnu/default.nix:68`, `nix/network/nm-import.nix:70`, `tools/flow/network-trial.py:87` |
| The GNU root as the fallback: its own root and `/data` | the fstab in `krffs/manifests/os-real-gnu.manifest:141` and `rach2-metal-disk.manifest:177`; `init`, whose type `auto` means ext2 alone (`utils/init.c:3875`) |
| The menu's lines of both slots | `rach2.rootfstype=ext2`, `tools/image/mkdisk_grub.sh:186`. The word stays valid and names the driver, so that no line of an installed menu has to change |
| Recovery | `init` mounts the volume of a root image to check the image, `utils/init.c:2054` |
| The installer and the release | six mounts in `utils/rach2-install`, two in `tools/flow/nixstage.sh`, one in `tools/lenovo/debian-ref/bootpart.sh`. The installer's looks at partitions (`:2155`, `:2757`, `:3198`) become `ro,noload`: without it they would replay, and so write, a volume of another system |

The search at b368ded17d, by stream J, found these besides:

| Volume | Where |
|---|---|
| `/data` and the root image, read by a check of the release | `nix/boot/release_check.py:809` and `:811`, `nix/boot/beside_check.py:222` |
| A volume that util-linux's `mkfs` and `fsck` are given | they run `mkfs.TYPE` and `fsck.TYPE`, and `blkid` calls our ext2 volumes ext4, since they have `extra_isize`. The GNU root had the names of ext2 alone, `vendor/gnu/install_root.sh:632` |
| The features of the volumes we make | written out in `tools/image/mkext2.sh`, `nix/boot/mkroot.sh`, `nix/guest-store/mkstore.sh`, `tests/system/systemd/mkdisk.sh` and `nix/boot/check.py`. They are in one file now, `tools/image/extprofile.sh`, for each of the three types |
| A volume that a bench makes itself, always ext2 | `tools/lenovo/memaccept/guest.sh:136`, `bed/nctx/fallback.py:116`, `tools/etude/native_prepare_image.c:336`, and the suites' own disks. They name what they have made, and stay |

The search at d6139bf267, once all three types were written, found the last ones:

| Volume | Where |
|---|---|
| The installed root and `/data`, judged by the release's acceptance, which refused a root of another type than ext2 or krffs | `tests/system/accept/metal_accept.sh`, its C twin `tests/cases/machine/metal_accept.c` and `tests/system/metal_installed_disks.sh` |
| `/data` of the LENOVO, mounted or looked for by four checks run there | `tests/native/crysis.sh`, `display.sh`, `gpuvideo.sh` and `keptcopy.sh` |
| The volumes of the check of the real system, always ext2 | `tests/system/generations/check.py`; they are ext4 now, but for the trial's |
| The disk of the user test's installed machine, always ext2 | `tests/fixtures/user-test/disk.py`; it is ext4 now |
| The data partition of a new installation, ext2 when nothing was said | `make_data` of `utils/rach2-install`, and the mounts of `tests/cases/machine/datapart_scenario.c`; both are ext4 now |
| The image of the GNU root, always ext2 | the rule of `os-real-gnu.ext2`, `mk/gnu-image.mk`; its type is `GNU_ROOT_TYPE` now, ext4 since #7285 |
| Programs that take ext2's number in `statfs` for ext2's ways. `direntmusl`, `mapmusl`, `tmpfilemusl`, `statxmusl`, `dirprobe`, `mvtest` and `vfsprobe` were run on an ext4 root | `vfsprobe` refused the root, and `direntmusl` asked a directory listed by hashes for byte places |

A list in place of a type, `ext4,ext3,ext2`, is what a shell script and an fstab say. `auto` would have util-linux's `mount` ask `blkid`, and a kernel without ext4 refuse our ext2 volumes.

**Comparing the type is the quieter fault,** since nothing is refused:

* The kernel has 13 comparisons with `vfs_ext2_type`: the page cache, the lookup of names, the overlay, which would refuse its layers, and `syscall_fs.c` and `syscall_proc.c`. Hour zero makes them one function.
* `init` (`utils/init.c:4305`) and `bootctl` (`utils/bootctl.c:2340`) send a volume with errors to recovery's `e2fsck`. An ext4 volume with errors would never be checked, and one to replay would not be seen as such.
* `setidcheck`, one of the release's checks, knows the features of ext2 alone (`tools/inspect/setidcheck.c:2110`) and would refuse every ext4 image. It learns the new profile.
* `rach2-steam`, `crysis.sh` and `bootpart.sh` look for `ext2` in `/proc/mounts`. `nix/read-ahead/read-ahead.c:32` reckons with ext2's pointer blocks, which costs time at most.

The search is made again at meeting 4 and before the first volume changes.

## The proof

They run side by side, in memory, on volumes of 64 to 512 MiB, and each fault is forced and not waited for. None runs twice on the same code.

| What | How |
|---|---|
| Cuts of our writes | at each write three copies of the disk: Rach2 mounts one, `e2fsck -E journal_only` replays one, and Linux mounts one at a sample of the cuts. The same files, the same bytes, `e2fsck -fn` clean on each |
| What a cut may leave | the rules below, checked for each replay by itself |
| Cuts of Linux's writes | Linux 6.12 runs the loads on the recorded disk; Rach2 replays each cut |
| A cut during the replay | each write of a replay is cut too, and the next replay ends in the same volume |
| The marks of a mount | a cut at each write of a mount, a first commit, a remount, an unmount and an abort. Linux finds every commit that was answered for |
| A start after a cut | the nine starts; and on the installed system in a guest with all three volumes on ext4, a journal to replay on each in turn and on all at once; the fallback on ext4 with `/data` on ext2, and back. A volume with its error bit set, and one whose replay fails, are sent to `e2fsck` |
| A disk that loses its cache | the writes since the last flush are dropped in part and in another order, each of a checkpoint's two flushes left out once: the case then fails |
| Revokes | transaction 1 writes a directory's block, 2 frees it, 3 gives it to a file, which is filled and synced, then the cut. The case reads the journal and stops as void unless 1 is still in it. The file's data stays. Then the same block becomes metadata again. Once for each kind of freed block |
| The journal's edges | a full journal, its wrap, the largest transaction, 64-bit tags, each checksum version, a damaged block of each kind |
| Races and locks | the lock checker's kernel over every load; each new protection forced once with it and once without, on x86-64 and i686; a page fault in a write, and the deadlock of a node lock inside a handle, forced for each of the 14 entries and the four other ways |
| Old bytes | a disk filled with a pattern, and a second account that looks for it: after a truncation beside a commit, in the rest of a block of an unwritten extent, after a cut of each |
| A hostile disk | each stream's fuzzer from its first day, with right checksums; at each meeting 60 s for each part; and one volume for each line of the table of checks, made by hand to break it |
| Errors of the disk | a failed write or flush in the journal, in place, in the data and in a replay, and a disk pulled out. After it nothing is written in place |
| Memory | the cache's limit set below a quarter of the journal, two journals one upon the other, and the disk almost full at once |
| High block numbers | a sparse disk of 20 TiB with files past block 2^32, a swap file among them, on both architectures |
| Volumes without a journal | the 6,010 cuts of today, after hour zero and at the end, since the split moved their code |
| Turns with Linux | attributes and ACLs in the inode, groups never used, directories of 65,000 and more, ext3 with and without a pulled plug, mounted with a type and without |
| The change of the volumes | the rehearsal, above |
| What it costs | the starts, `names-scale.c`, small writes without the batch, an `fsync` beside a copy, the writes of a start of Steam, in the guest and once on the LENOVO |

**What a cut may leave.** Not a prefix of the calls: in ordered mode a write over old data may reach the disk before an earlier call that has nothing to do with it.

* **Metadata** is that of a whole number of transactions: names, sizes and maps as after some call, and every call before it.
* **What a sync answered for** is there, whatever else is.
* **Data written over old data and not synced** is the old or the new, block by block.
* **New data** is there wherever the size and the map say so; never another file's bytes.
* **Git** has a case of its own, the open one of `dev-log/94-big-lock/steam-writes.md`: branches packed by `git gc`, a commit that makes the name anew, then the cut. Every branch leads to a commit that is there whole. With a `sync` after the commit it is that commit.

**The LENOVO's disk sees none of the cuts.** It gets the trial start, the starts of the programs, the counts of writes, and the change itself.

## What can go wrong

* **A deadlock between a node's lock and a commit,** see the order of locks. This is the fault most likely to be found late, so the lock checker has the handle from hour zero.
* **A call that reserves too few blocks.** Each handle counts, and the tests' kernel stops at the first that passes its reserve. The Readme has a table of each call's largest.
* **A block written in place before its commit.** Every way out of the cache asks the journal, and the driver of the disk in the tests' kernel asks once more. A missed case stops it.
* **Small writes slower without the batch.** Measured at meeting 1, when the journal is new and can still be changed.
* **Streams that do not fit together.** The interfaces are the manager's; a change to one is made by the manager in one commit that builds with every stream.
* **A split that breaks today's order.** It is made by moving whole functions, with no line changed, and the cuts of today run on it.
* **Two journals fill at once,** the image's and `/data`'s. The inner commit waits for the outer and never the other way round. The case is forced.
* **`/data` changes between the copy and the writing.** It is not mounted from step 1 to step 7, and `volmove` reads the partition's sum again before it writes the first sector.

## Left out

* Writing ext4 without a journal, `data=writeback`, `data=journal`.
* `FIEMAP`. `SEEK_HOLE` stood here too, and came with the milestone all the same, in `cb27ce5b93`.
* Fast commits, a journal on another device, quotas, encryption, verity, case folding, inline data, clusters of blocks.
* Growing a mounted volume, and defragmentation.
* Taking out today's order for volumes without a journal. It is as safe as what would replace it, and the way to ext4 does not need it.

## What approval covers

* The milestone as it stands, with one review and one release at its end.
* **Two exceptions from `AGENTS.md`, for this milestone alone:** the second reader of each stream, where the rule knows no review but the one at the end; and the cuts, races and fuzzers at the four meetings, where the rule has no suites run before the end's review. A fault in a journal costs files, and a loop that finds it in the hour it was written still knows the code.
* `data=ordered` as the only mode.
* The change of the LENOVO's three volumes after the release, out to the external disk and back as above, with the second copy on the Mac's disk, partition 3 first, at a time the owner names.
* ext4 for new installations.
* The team's five loops. The Mac's three stay stopped, so the left column of [the hours](#the-hours) holds.

## The reviews

Two reviews of 81c8181117, on the branch `later/ext4-plan`, on 25 December gave 45 findings, put together as 34 points. Each was checked against the code. All are taken but for one claim in point 25.

| Point | | Where |
|---|---|---|
| 1 A second disk with a whole copy | taken: all used blocks, not a part | The way; step 2 |
| 2 The switch is one sector | taken | Step 7 sector by sector |
| 3 What the record is a record of | taken | The way |
| 4 Which pieces are sent | taken: by the bitmaps | Step 7, 3 |
| 5 The image keeps its name | taken | Steps 5, 8 and 9 |
| 6 The comparison | taken. The root image is made first, so one comparison sees the finished volume | Steps 3 to 6 |
| 7 The rehearsal's size | taken, one round measured | The rehearsal |
| 8 Mount states | taken | What a mount writes, and when |
| 9 Two flushes at a checkpoint | taken | The journal |
| 10 Frozen copies, one rule for all writes | taken | The cache under a journal |
| 11 The batch is off | taken; no sound way to keep it was found, since it changes the inode before the store | The files |
| 12 Errors | taken | Errors |
| 13 Revokes | taken | The journal; The proof |
| 14 Truncation waits | taken | The files |
| 15 `data=ordered` alone | taken | Ordered data, and nothing else |
| 16 Memory | taken: a share for each journal | The cache under a journal |
| 17 Two journals | taken. The image's blocks are all allocated today and stay so | The cache under a journal; The files; The root image |
| 18 Handles | taken | The order of locks |
| 19 Orphans | taken | Orphans |
| 20 Unwritten extents | taken | The files |
| 21 Attributes inside the inode | taken | ext4's format |
| 22 Blocks of 1 and 2 KiB | taken: stream L is part of B | Blocks of 1 and 2 KiB |
| 23 ext4 without a journal | taken: read-only | One driver under three names |
| 24 64-bit block numbers | taken | ext4's format |
| 25 A disk nobody trusts | taken as a table by stream. **Refused: that an extent of length 0x8000 has no length.** Linux defines it as a written one of 32,768 blocks (`ext4_extents.h:150`) | A disk nobody trusts |
| 26 Features | taken; `dir_index` is added to our `mke2fs.conf` | ext4's format |
| 27 The kernel's probe | taken | The start of a machine |
| 28 No journal passed by | taken | One driver under three names |
| 29 A replay that fails | taken | The start of a machine; Every place that says ext2 |
| 30 `setidcheck` | taken | Every place that says ext2 |
| 31 What a cut may leave | taken | The proof |
| 32 The streams | taken, in a table of our own | Streams |
| 33 The hours | taken | The hours |
| 34 Two exceptions from the rules | taken | What approval covers |

## The end review

The review of 25 December 2026 read the branch from `c3f9fc4215` on, in 17 parts, ext4 first and then all that the fix-up of 23 and 24 December changed. Parts 1, 2, 3, 16 and 17 are the reviewer's, and the team's loops read the others. #7064 and #7104 then went through the findings one by one and looked for each repair in the code. The parts are counted as they stood after that check, since some findings weighed less than they were given.

| Part | High | Medium | Low | Refuted |
|---|---:|---:|---:|---:|
| 1 The journal | 4 | 3 | 1 | 0 |
| 2 The replay, the mount, orphans and checksums | 7 | 1 | 1 | 1 |
| 3 Extents, the map, inodes and metadata | 8 | 0 | 1 | 0 |
| 4 Names, hashed directories and attributes | 1 | 3 | 0 | 0 |
| 5 The start, recovery, the installer and e2fsck's patches | 1 | 1 | 1 | 0 |
| 6 The change of the installed volumes | 3 | 4 | 2 | 0 |
| 7 ext4's system tests, pages, build and documents | 0 | 3 | 5 | 0 |
| 8 The network | 1 | 0 | 0 | 0 |
| 9 Memory, swap and System V IPC | 6 | 1 | 1 | 0 |
| 10 Processes, the scheduler, signals and timers | 1 | 1 | 2 | 0 |
| 11 The calls on files, the VFS and io_uring | 2 | 1 | 2 | 0 |
| 12 The other file systems | 1 | 3 | 1 | 0 |
| 13 The drivers | 2 | 1 | 0 | 0 |
| 14 The tests of the fix-ups | 0 | 1 | 4 | 0 |
| 15 The system's modules, the user programs and the pages | 0 | 0 | 6 | 0 |
| 16 ext2 as the fix-ups changed it | 3 | 2 | 1 | 1 |
| 17 The cache, the block layer, the allocator, new data and `fsync` | 2 | 1 | 1 | 0 |
| Read ahead of parts 16 and 17 by the loops | 2 | 5 | 3 | 0 |
| All | 44 | 31 | 32 | 2 |

That is 109 found, 107 repaired and 2 refuted, and two of the 107 are refuted in part. Five of the repairs, in parts 2, 5, 6 and 15 and in what was read ahead, were not whole at first and were repaired again. Point 4 of part 16 and points 2 and 3 of part 17 took more than one commit too. The commits are on the two cards, and those of faults that the installed system has are in the tables of [the next section](#faults-of-the-installed-system).

Loops that had not written the repairs read them again, on cards of their own. The faults those readings found, and those repaired off the list below, are not in the counts. On 25 December from 18:00 to 22:04 (UTC+6) they took 86 commits, beside 20 for the findings of parts 16 and 17 and 14 that change only tests, texts or what the check of a push asks for. Some of the 86 mend what an earlier repair of that day had left or brought. Their repairs are in the tables of the next section too, where the installed system has the fault.

Refuted:

* Part 2, 7: that a passing want of memory while a mount frees an orphan marks the volume as damaged and drops the orphans behind it. The error does not come out of that step: a transaction and the read of a block ask for their memory again until they have it (`tx_again` in `ext2_tx.c`, and `ext2_meta.c`), the list of the blocks to free has a small one on the stack in its place (`ext2_map.c`), and a tree that is freed whole needs no new block (`tree_prepare` in `ext4_extents.c`).
* Part 16, 3: that a file's new size may reach the disk before the bytes under it. It may, inside the file's last block on a volume without a journal, where the bytes are zeros until they come. Linux's ext2 keeps no such order either (`__ext2_write_inode`, fs/ext2/inode.c:1560, and fs/fs-writeback.c:1771 in 6.18), and [the Readme](../../rach2/sys/fs/ext2.Readme.md) says so.
* In part 16, 6: that an inode's times could be stored half changed. Linux reads them without a lock too (fs/ext2/inode.c:1561). The rest of the finding, on the mode and the owner, is repaired.
* In part 17, 3: that a strict mount has to flush a USB stick after each single write of a bitmap or an inode. Linux flushes none of them (fs/ext2/balloc.c:553 and inode.c:1304), and mount(2) and the Readme no longer promise it. The rest, on a write to a file and on the superblock's state, is repaired.

### The fix-ups it read

The end owed the fix-up of 23 and 24 December a review, and this was it. Its eighteen installs are in the records [first](../fixups/2026-12-23-first.md), [second](../fixups/2026-12-23-second.md), [third](../fixups/2026-12-23-third.md), [fourth](../fixups/2026-12-23-fourth.md), [fifth](../fixups/2026-12-23-fifth.md), [seventh](../fixups/2026-12-23-seventh.md), [eighth](../fixups/2026-12-23-eighth.md), [ninth](../fixups/2026-12-24-ninth.md), [tenth](../fixups/2026-12-24-tenth.md), [eleventh](../fixups/2026-12-24-eleventh.md), [twelfth](../fixups/2026-12-24-twelfth.md), [thirteenth](../fixups/2026-12-24-thirteenth.md), [fourteenth](../fixups/2026-12-24-fourteenth.md), [fifteenth](../fixups/2026-12-24-fifteenth.md), [sixteenth](../fixups/2026-12-24-sixteenth.md) and [nineteenth](../fixups/2026-12-24-nineteenth.md), which has the seventeenth and the eighteenth too, and the whole is in [leftovers](../fixups/2026-12-23-leftovers.md). The round of 25 December, which put the first of this review's repairs into the installed system with some changed packages, came later and is not among them.

### What stays

No finding stays open. What was known before the review is in [its brief](review-brief.md#what-is-known-and-stays). These came up beside the findings. What of them is a fault of a file system or touches the safety of data is repaired before the release, from #7104 on, and its line leaves the list with its repair. One of the others can lose data without an error, as on Linux: a SATA disk that does not count its starts, when its power dips. None of the rest does, stops the system or opens a hole. Most are a difference from Linux. A line says whether the installed system, `c6294dd20f`, has it.

Files and volumes:

* On ext4, a move that fails, and whose undoing the disk refuses too, leaves the file or the directory with both names. Both lead to it, and the volume asks for `e2fsck`, which mends it. The installed system has no ext4.
* On ext2 without a journal, a rename within a block of a directory changes both names in one write of the block. A disk that wrote only a part of the block when the power went can leave neither, and the check puts the file or the directory in `lost+found`. The same holds for a new name, whose entry and the shortened record in front of it go in one write, so that the names behind it can be out of reach when the two lie in two sectors; and for a copy in the directory of its original, which is then removed. Linux 6.18.67's ext2 does the same in all three: `ext2_rename` adds the new name and removes the old one (fs/ext2/namei.c:377, 391), each change is marked in the cache alone (`ext2_commit_chunk`, dir.c:84), and `ext2_handle_dirsync` writes nothing unless `sync` or `dirsync` holds for the directory (dir.c:444). To write the first change before the second would cost each such call a write and a flush of the disk, and would make a stop with two names of a directory likelier, at which the check asks a person. ext3 and ext4 do not have the tear, since both changes are in one commit of the journal. The installed system has it.

Disks:

* A stick that tells of a reset of its own while it has writes that no flush has followed is given up, where Linux goes on. That is on purpose: those writes may be gone. The program hears of the error. The installed system has it, and fails a request there at the first answer that is lost.
* A SATA disk that says neither in its statistics nor in its SMART data how often it was powered on is taken to have kept its cache when its power dipped for a moment, as Linux takes every disk, and the next flush is answered as done. The start's log names such a disk. The installed system asks no disk.
* A flush that a SATA disk itself failed is not sent again, where Linux sends it. That is on purpose: a disk may drop what it could not write from its cache, and answers the next flush well. The program hears of the error. The installed system has it.
* After a stick's reset the controller's data toggle begins again with the stick's, by a command that QEMU's controller carries out. That a real stick then takes the next request is not proved, since QEMU keeps no toggle. A stick that still differs loses that answer too, and the request is sent again, five times at most. The installed system does not send the command.

The boot menu:

* A boot partition without 8 KiB of free room, or without a free entry beside the menu's in its directory, has no place for the menu's copy, and the menu is written in place there. A loss of power in an update of a full menu can then still lose an entry that a person has put behind Rach2's own, which `bootctl` says before it writes. A disk that Rach2 installed has the room.
* A menu that an older `bootctl` left damaged before the first start with this one has no copy to come back from. The rest of a person's entry in it stays, is named by each command, and can start its kernel at every start until `bootctl config` puts a menu in, since nothing tells it from commands that were written so. The installed system can have such a menu.

Memory:

* On i686 the kernel's heap has 256 MiB of addresses whatever the memory, where Linux's i386 kernel has up to 896 MiB for the same. When they are used up, a process is ended with memory free, the one whose end gives the most of them back, as Linux ends one when that memory is used up, and a request that the kernel makes for itself or under a lock is refused. Another place for the heap needs another layout of i686's addresses. The installed system is x86-64 and has the whole fault that is in the table below.
* While programs use up the memory and write to a volume in an image that is itself in an image of a tmpfs, a write that finds the volume full can take up to 8 s: it waits for the journal's commit, which gives removed files' blocks back, and that commit for the volume below. Linux waits there too (`ext4_should_retry_alloc`); its longest call was 5 s in one run of each load. With room on the volume the longest took 2 s. The longer waits of this load, and the stands, are repaired in the table below.

KVM:

* When Rach2 is itself a guest on a PC whose processors' time counters disagree, as the testing PC's do by half a microsecond, and its start finds them in step by chance, its KVM calls the clock stable, and the clock of a guest of its own can run back by as much between two processors. Linux does the same. Where its start finds them out of step, a guest is no longer told so. The installed system has both, but it is no guest.

The lines from here on came up after the release, on 27 December, in the repairs on the branch of the move to ext4 that end the table below. They say how that branch stands, and what the installed system does is said only where it was read.

The network:

* A download over a path with a long round trip is bound by the window, which is half of the receive buffer (`TCP_WIN_OF` in `tcpbuf.h`), where Linux 6.18 offers the share of the buffer that the data has taken of it so far (`tcp_win_from_space`, include/net/tcp.h:1662). It shows where memory is small, since the buffer grows to one byte in 128 of the memory at most on both (`tcp_mem_init` in `tcpbuf.c`; `tcp_init`, net/ipv4/tcp.c:5339): in a guest of 256 MiB over a round trip of 21 ms a download reached 36 MiB/s against Linux's 45, with frames out of order and without them, and in guests of 1 GiB both reached 98.
* Data that came past a hole is kept in 128 ranges for a connection, and what comes past a 129th hole is dropped and sent again, where Linux keeps what the receive buffer has room for (`tcp_ooo_add` in `tcp.c`; `tcp_data_queue_ofo`, net/ipv4/tcp_input.c:5205). A path of 45 ms that brings one frame in twenty 5 ms late opens fewer: a Linux sender reached 18 MiB/s with 3 segments sent again, and 22 to a Linux receiver. The installed system keeps 8 ranges, and reached 5 there.
* A Rach2 with two processors that is a guest on a host with fewer processors than its guests ask for receives slower than Linux in its place: with eight guests of two processors on six, 95 MiB/s against 155, the medians of eight runs each, and with one processor each 187 against 213. Samples of one such guest found the reader in a spin for a lock under `wq_wait`, from `socket_wait`, in 59 of 147, and the receive path in a spin under `tcp_rx_blocks` in 20. Which lock it is, and whether it is the whole difference, is not traced. A waiter tries the lock on every turn there (`q_lock_virt` in `spinlock.c`), where Linux as a guest of KVM halts it and has the lock's holder wake it (kernel/locking/qspinlock_paravirt.h). On a host with a processor for each of the guest's the two receive alike, 573 against 599 MiB/s. The installed system has it, but it is no guest.
* While a connection that was translated lives, the connection tracking reads every packet of every namespace, also after the chain that translated it is gone (`ct_tracks` in `conntrack.c`), so that the connection goes on being translated. Linux takes the translation's hooks out with the chain (`nf_nat_unregister_fn`, net/netfilter/nf_nat_core.c:1286). The installed system reads every packet at all times.
* Two of Linux's switches are missing, and both behave as Linux with the switch at 1, where it stands by itself: `nf_conntrack_tcp_loose`, by which a connection that was open before the first rule is picked up, and `tcp_dsack`, by which data that came twice is reported.
* The RTL8168 hands up eight frames in a pass (`R8168_POLL_BUDGET`, `rach2/sys/network/driver/rtl8168.c`), where Linux takes up to 64 (`NAPI_POLL_WEIGHT`, include/linux/netdevice.h:2821), so that at most eight segments of a stream are joined there. A longer pass keeps the interrupts off for longer and wants a measurement on the card, where the joining has not run.
* Wi-Fi, a tap and vhost-net join no segments of a stream (`rach2/sys/network/tcp/tcpjoin.c`): the wireless thread and a tap hand over one frame at a time, and vhost-net sleeps between frames and holds its acknowledgements for a batch already. Wi-Fi may gain most, since an acknowledgement takes time on the air, and needs the radio to be measured.

Devices added while no memory is free:

* A PCI card that is added to a running machine is refused when no memory is free and the list of the functions is full, as it is at 64 of them and each time it has doubled, since the list grows on the heap from there (`pci_list_add`, `rach2/sys/pci.c`); the log says so.
* The probe of a virtio disk or network card that is added at such a moment can fail when one of its own requests finds no memory, where a console waits (`rach2/sys/virtio`). A disk, a network card and an rng that were added in the same shortage as the consoles came up on x86-64.

Mapped files:

* One program that reads a mapped file larger than the memory gets 335,000 pages a second in a guest of 128 MB, and Linux 436,000 there; no lock is in it ([the record](fault-unlocked.md#no-lock-of-the-whole-file)).

### Repaired on the last night

These faults of the installed system, `c6294dd20f`, came up on the night of 25 December, while the release was prepared and its suites ran, and this release repairs them. Each has its row in the table below. The first four were on the branch before the night's last batch, and the batch brought the other eight.

* A SATA disk whose port did not come to a stop after an error stopped the whole system; now that disk alone is switched off.
* An NVMe disk that did not come to a stop, or was gone from the machine, stopped the whole system in the same way.
* A new process, or a write to a file in memory, could be refused though most of the memory was free.
* A read or a write on FAT32, exFAT or KRFFS could fail with nothing wrong on the disk, at a moment when every block kept in memory was in use.
* Containers of `runc`, and so of Docker, did not start: `runc start` refused each one that `runc create` had made.
* A build by Nix could end as failed though it had been made.
* A program that had the table of another program's mounts open could not read it any more once that program had ended.
* A 32-bit program that listed a directory could get an error in place of the names.
* A file that one thread had closed could stay open for a moment while another thread closed many files at once, so that a program just written could not be run at once.
* A volume could be refused at its mount for lack of memory, on a machine with little of it, though the memory was there.
* A service, a container or a terminal session could get as little as half of its share of a busy processor.
* After a grow of a volume that was cut short, the check at the mount called sound blocks lost.

Two more repairs of the batch are of faults that the installed system does not have, since its kernel is the x86-64 one and GCC builds it: on i686 the kernel could stop in the middle of a program's work, and TinyCC compiled some calls and comparisons wrongly, which broke a kernel built on Rach2 itself.

## Faults of the installed system

The end review reads this milestone together with the fix-up it stands on, so some of what it found is in the installed system too, `c6294dd20f`. This is the list of those faults, with what goes wrong for a user, what holds now and the commit. The installed system has them until this milestone is released and installed. The first findings, in swap, in merged fences and in FUSE, are not here, since their repairs went into `c6294dd20f` before its install.

All but twelve were found by reading the code; the refusals of memory while most of it was free, a read or a write that failed while every block in memory waited for one in use, the table of mounts of a program that has ended, the listing by a 32-bit program, the name below a `/proc` that is mounted at no path, the close beside `close_range`, the control group that could not be removed though its list was empty, the mount refused for lack of memory, the group with less than its share, the blocks called lost after a grow that was cut, the memory that went to swap beside large reads, and `mincore`'s answer for a page of a file came up when this milestone's release was prepared. None is known to have been met on the LENOVO but the last, which the release's native case `musl/coremusl` met there. Most need a rare moment, a disk that fails or a damaged one. Most were then forced in a host test, whose row fails without the repair; the other repairs are proved by reading alone.

Files and disks:

| What could go wrong | What holds now | Commits |
|---|---|---|
| The card in a USB reader could be written over with another card's data | A unit whose card was changed, or taken out, takes no more reads and writes, also when the answer that told of it was lost in the transfer or came in part, and the new card comes as a new disk. A hard disk behind USB goes on | `fc1cfed813`, `0da76bc169`, `ad4f6f7d5f`, `e9ba47d7e2`, `8cd88e4fe9`, `03901ce7d3`, `46eab0e7e0` |
| An `fsync` could be answered though a USB stick had lost the data | The stick's requests fail, the program hears of it, and the stick comes as a new disk. When the stick tells of the loss only later, with another command, the next `fsync` fails | `59849e1ed5`, `4efab986eb` |
| The first `fsync` on a USB stick that refuses to tell whether it is write-protected could be answered as done though the stick had not carried it out | The stick is asked why it refused before it is used, and a flush counts as done only by an answer of its own | `8cd88e4fe9` |
| A USB hard disk that had stopped its motor could fail each request until it ran again, and its volume became read-only with what was not yet written lost | A request waits 30 seconds for the disk to become ready, and a disk that waits to be started is started | `8cd88e4fe9` |
| `rach2-install --data`, given again, could make the data partition anew, and all of `/data` was gone | The volume there is checked and mended, and one that cannot be read or mended, that lost its superblock and has a backup of it, or that is too small to have one, ends the run with nothing written over it | `fd6605368b`, `be135e3a19`, `88d2c93101`, `1d35827f6b` |
| The disk could be lost until the next start after one error of its link, also a sound one that needed more than five seconds to come back from the reset, and an `fsync` could then be answered with nothing flushed | The port comes back from its reset. A disk that needs longer is looked for each second and its link reset again, for a minute and a half, and what waits for it runs once it is back. One that stays away is switched off, and every request for it fails | `8b67e67132`, `c884a1c8be`, `2f9824d10a`, `18a355f3bc`, `bc77cb8a4d`, `c0051cdbe2`, `8d14c69dd7` |
| After a loss of power a file that grew later could show old bytes of its own where zeros belong | The end of the last block is made zeros before the file grows, and in a page read ahead | `3e7099074b`, `e76b82ec14` |
| A file closed for the last time while its volume was shut down or remounted read-only could miss its last times, size or blocks | The last closes wait until the volume's writes have ended, or are stored with them | `3b2b624818`, `512386e036` |
| A file on a damaged disk from elsewhere could lose blocks that it was to keep | A cut counts the blocks it keeps right for every size | `43312e5850`, `0a4b3707e2` |
| After a loss of power a name removed before an `fsync` could be back, or a file moved into a new directory could be without a path | A removal and a new directory's name stay noted until the disk has them | `f3e04198c5` |
| After a loss of power a removed file could be gone while a name given just before it, or a directory above that name, was not there: a branch that `git gc` had packed, say | The names are counted, and a removal waits for each of them and for the directories above it | `e8f67a6cd8`, `44100ce69f` |
| A file that grew could take in what a program had stored through a mapping behind its old end, where zeros belong | The rest of the last page is made zeros before the file grows | `908b5ce181` |
| On a disk that had not answered for minutes, older data could come back over newer, in a file or in the memory of a program that had been swapped out | The place of a write without an answer takes no other write until the disk has answered it, and the program or the volume hears of an error | `ff9b43a79f` |
| When a SATA disk lost a single command, every later write to it could fail until the next start, and its volume became read-only, though the disk was sound | The disk's port is reset once a command has had no answer for 30 seconds, a flush for 60, as on Linux, and what was under way runs again, up to twice, with 30 seconds more each time. A disk that is only slow, and needs up to a minute and a half for a command, loses nothing | `ddc82d46bd`, `8e81713b37` |
| After a command that was given up while a SATA disk still worked on it, the next command could move the wrong data | The disk's link is reset before the next command, and nothing is sent to another disk that answers then | `dc8f0a665e` |
| When a SATA disk's port did not come to a stop after an error, the whole system stopped with a panic | The disk's link is reset, and the disk goes on. When the port runs on after that too, the disk is switched off until the next start and every request for it fails. The memory that it may still write into is given to nobody, and the rest of the system goes on | `3af48b2553` |
| When an NVMe disk did not come to a stop after a command it had not answered, or was gone from the machine by then, the whole system stopped with a panic | The disk loses its access to memory and is switched off until the next start. Every request for it fails, and the rest of the system goes on | `4a0399703c` |
| When a program's page had to come from a SATA disk at a moment when the kernel could not sleep, and the disk took more than five seconds for a command under way, that command failed, a write or a flush too, though the disk was sound, and the volume could become read-only | The disk's port is reset, the page is read, and the command runs again after it, once. Only the read of the page can fail | `1646b50cec` |
| What was just saved could be gone though its `fsync` had been answered, when a SATA disk started again by itself, as after a dip of its power | The disk is asked after each reset of its link how often it was powered on, and the next `fsync` fails, once for each volume of the disk. One that does not count its starts is as before | `4b4c93c22e` |
| One error of a SATA disk's link that had passed a moment later failed a read or a write, with several under way all of them, and the volume could become read-only | The command is sent again up to five times, as on Linux, after a reset of the link where the error was the link's. A sector that the disk cannot read fails at once | `6f5d8ac339` |
| A write that had waited more than half a minute for a slow SATA disk, and that the disk then lost, failed after two minutes, and the volume became read-only | The two minutes begin with each command that is sent, so that a lost one is sent again first | `eea6b05ea3`, `5ed44b00ff` |
| After an error of a SATA disk the whole machine could stand still for some seconds, up to ten when several commands were under way | The disk is waited for beside the programs, and the machine stands for two thousandths of a second at most | `e631ae5be2` |
| A SATA disk that needed longer to come back after an error was given up until the next start, though it was sound | It has a minute, and its link is reset three times more meanwhile, as on Linux, also early in the start and on a controller without an interrupt | `2cb78f6dab`, `c5cb45dace` |
| A SATA disk behind a bad cable failed every request whose errors came back at each try, since the link kept its speed and commands stayed queued | After several errors or lost commands the disk is sent one command at a time, and its link is slowed from 6 Gb/s to 3 and to 1.5, by the same counts and times as on Linux, and what failed is sent again. The start's log names each step. A disk that still says which it is and answers nothing more is given up after 6 minutes, or after 15 when every step has to be tried first | `d58f5ef72b`, `8e81713b37` |
| What a SATA disk had answered and not yet written could be gone without an error, when the disk started again by itself in the moment after one of several commands under way had failed | The disk's link is reset, and the disk is asked whether it lost its power, as after any other start of its own | `8b952cd7ce` |
| A guest whose host had slept could have its root read-only until the next start, though its disk was sound | The sleep costs one of the four waits of 30 seconds that a disk is given, and not all of them; on the old ATA driver it costs one second of 30 | `c33dc9a01d`, `ea136279c6` |
| A sound volume could be reported as damaged, and so be checked at the next start or become read-only | The search for a file's name goes on at a whole entry after a change of the directory | `38b9852b57` |
| A volume whose check in recovery was cut short, for want of memory or by a signal, say, was passed over from then on as one with faults that only a person can mend, though the check could have mended it | Such a check says nothing of the volume, and the next restarts try it again, three times at most | `5befeaea48`, `5361bf86a1` |
| A loss of power while the menu's changing part was written, at an update or when a check was armed, could have every start after it go to recovery or to a trial, with no menu shown | The old menu is cut short from its end before the new one is written, so the disk has one of the two, whole or cut short, and GRUB runs nothing of a block that is cut short | `bfdcf39809` |
| After a loss of power while the menu's changing part, or a menu of the user's own, was written, recovery's check of a damaged volume, or a trial, could be armed later and not run | The part that was cut short is taken out before another is put in, and GRUB runs that one | `a368c198b1`, `cde8b56f98`, `5271d58340`, `9a5446e85e`, `bd88c0d48a` |
| An entry that a person had put behind one of `bootctl`'s blocks in the menu could be gone after the next check was armed or the next trial made, when that block had lost its last line or the menu had Windows line ends. With such line ends a trial could also start the image of the one before it | Only the block goes, whatever the line ends are | `9a5446e85e`, `bd88c0d48a` |
| When the last line of a menu of the user's own ended in a backslash, GRUB joined the block that `bootctl` put behind it to that line, and ran the commands of recovery's check at every start | Such a line has no end and is taken out before a block is put there | `5271d58340`, `7c581e0e06` |
| With a menu of 4 MiB, where the slot that Rach2 makes has 8 KiB, `bootctl` could write past its buffer | The menu is refused as too long for a block | `be63f09328` |
| When a menu of the user's own was put in and its file had no newline at the end, GRUB could drop its last `if` or entry | The last line gets its newline | `13d081ef6f` |
| An entry that a person had put behind one of `bootctl`'s blocks in the menu could be gone when the power went while that block was replaced | The entry stays where it is: a comment takes the place of the old block, and the new one goes behind the entry | `3094233a47` |
| Such a loss of power could also leave the end of a block without its start in the menu, and GRUB then started one image at every start with no menu shown | The next `bootctl` command that writes the disk takes that rest out and says so, and `bootctl status` names it | `cea4563748` |
| In a menu where an older `bootctl` had already put recovery's check behind a line that ends in a backslash, each start went to recovery until the block was replaced | The next `bootctl` command that writes the disk takes the line out and says so, and `bootctl status` names it | `5f112d2381` |
| With Windows line ends in the menu, `bootctl status` printed a carriage return behind the volumes of recovery's check and behind the trial root's image | It prints none | `130c743b35` |
| On a USB stick a loss of power while a partition grew, or while a new kernel or boot loader was put in place, could leave neither copy of the partition table, or a boot loader in part | Each such write is on the stick before the next one begins | `8c288150b0` |
| A disk on the old ATA driver that had not answered a write for half a minute, and then went on, could take the next write at the first one's place, and that write was answered as good | A command that is given up is ended in the drive too, before the next one is sent | `145de8428b` |
| A `sync` could be answered as good though a disk on the old ATA driver had failed to write out its cache | The failure reaches the `sync` | `28aeccbff8` |
| A write to a disk on the old ATA driver that was gone, or a read of its last sector, could be answered as done | Only a disk that says it is ready has ended a command well | `bc67585646`, `b15a702160`, `45ca11c178` |
| A write to a disk on the old ATA driver that started again by itself in the middle of it, as after a dip of its power, could be answered as done | The controller must say too that the disk has ended the transfer, or the write fails | `477f036417`, `3aec13c8f7`, `ca726983d1` |
| What was just saved could be gone though its `fsync` had been answered, when a disk on the old ATA driver started again by itself before or in the flush of its cache | The disk's registers tell of the start, and the next `fsync` fails, once for each volume on the disk | `a4c155cce2` |
| An NVMe disk that lost a single command took no more writes at that place until the next start, and one that had failed or started again by itself answered nothing more, though the disk was sound, and its volume became read-only | The controller is reset once a command has had no answer for a minute, and at once when it has failed, and what was under way runs again. When it may have lost what was in its cache, the next `fsync` fails, once for each volume | `1046dda2b5`, `362b2610a9` |
| With a dead disk on NVMe or the old ATA driver under a KRFFS root, a restart waited half a minute for each piece that was still to write | The disk is given up after one minute on the old ATA driver and after two at most on NVMe, and the restart goes on | `95c5a3d1a0`, `1046dda2b5` |
| A virtual machine could be switched off in the middle of taking a disk out of use on another processor, with the disk still able to reach the memory | The power off waits until the disk is out of use, and after five seconds takes it out of use itself | `2070ec8e1d` |
| On an old computer whose disk moves its data through the processor, a sector could be moved before the disk was ready for it | The disk has its time after each sector | `477f036417` |
| A write that a disk on the old ATA driver had done could be answered as failed, when a program's read of a bad place on the same disk failed in the same moment, and the volume became read-only | Each command is judged by its own end | `4952dea807` |
| The first `fsync` on a USB stick that has no cache, and counts the bytes of short answers wrongly, failed, and its volume became read-only | The stick's reason counts by the length it gives itself, as on Linux | `5de6772912` |
| A USB stick that needed more than ten seconds for one write was given up, and its volume became read-only with what was not yet written lost | A read or a write has 30 seconds and a flush 60, as on Linux | `1d63352ba8` |
| A write that a USB stick had done, after it had mended an error by itself, was answered as failed, and the volume could become read-only | The write is good when all its bytes have moved | `c145b829cf` |
| A USB stick that counts the bytes it moved wrongly did not come up, or failed each read and write | The stick's first answers show that it counts wrongly, and from then on the bytes that moved count, as on Linux | `51eb268ea5` |
| After an error that made the kernel reset a USB stick, one more request could fail | The controller begins to number its packets again together with the stick | `c4d7c48054` |
| When many requests waited for a slow USB stick, the last ones could fail after two minutes though the stick had not been sent them | The two minutes of a request begin when the stick is sent it, as on Linux | `8d0c1988a4` |
| A read or a write on FAT32, exFAT or KRFFS could be answered as failed, with nothing wrong on the disk, when every block that the kernel had in memory for the disks was changed and waited for one that was being read or written in that moment. A rename on FAT32 or exFAT that failed so half way left the file with no name, and a KRFFS volume on a disk could turn read-only and lose what was written since its last sync. ext2 tried again | The read or the write waits for that block | `a841fec0df` |
| The same three could fail a read or a write, with nothing wrong on the disk, when no block that the kernel had in memory for the disks could be given up for it | The kernel takes memory for one more, or waits while memory is short, as Linux does | `d7d09edeaf` |
| A loop device over a volume that had failed could not be detached, so that the volume stayed mounted until the next start | The detach goes on, and the failure is in the log | `a33968a81b` |
| What a program wrote to a loop device after it was detached, or after the USB stick with its file was pulled, could go into the file attached there next | The device is given to no other file before its last close | `903e2c0837`, `f9724abda6` |
| After a USB stick was pulled, its volume could stay mounted though the loop device over a file on it had been unmounted, until the next command to a loop device | The last unmount lets go of the file, or the end of what was still under way on the device then, and the volume can be unmounted | `56cb9d6bcf`, `1fa5717fe5`, `c1f1580366` |
| When the volume under a loop device was lost, a USB stick pulled, say, and another file was attached to the same device at once, an old block could in a rare moment be written into the new file | The device, like the number of a disk that went, is given to nothing else until the last such write has ended | `f41ce8e8fe`, `b00388f793`, `c019a861a6` |
| When a volume that had stopped at an error was unmounted and mounted again at once, an older block could in a rare moment be written over what the new mount had mended | The unmount ends only once every write to the volume has ended | `622c4cbf9b` |
| In a virtual machine whose disk had stopped answering, a page of memory could in a rare moment be written over after another program had been given it | A read or a write that is given up returns only once the disk is stopped | `a52714afa6` |
| An `fsync` through an overlay could report an old error again at each call | Each open file hears of an error once | `0f548411b2` |
| After a read of the disk had failed at a change of an open file, a loss of power could leave blocks written to that file later with what the disk had held there before | The file's inode waits for its data, as any other file's does | `c3f0bbac5c` |
| After a loss of power a file just removed, or replaced by a rename, could still have its name, with zeros in place of all its bytes past the first 48 KiB | The disk has the removal before the file's list of blocks is cleared there | `6ddb2b808d` |
| After a loss of power a name just removed, or given to another file by a rename, could lead to an inode already freed, or a file could count fewer names than it had, when the file had been written a moment before or memory was short | The disk has the removal before the lower count | `ea4de482e9`, `685c0ba7e8` |
| A file that programs had mapped and then removed could, in a rare moment, keep its space on the disk after its last user had gone, and a change that a failed read had kept in memory could miss its store at the file's last close | Each close goes by the count as it is in that step, and the last asks for what the mappings left | `7f1d7889da`, `ecf34cde89`, `67ed720d18` |
| When memory ran out in the middle of a rename, or a block could not be read there, the rename failed, but a directory had both its old and its new name, and a file or an empty directory that was to be replaced could be gone; a removal could lose the file's blocks until `e2fsck` ran | The rename and the removal go on without that memory, and wait for the disk in its place. A rename that meets a block it cannot read takes the new name back. Where that fails too, a file counts both names, and a directory keeps both until `e2fsck` runs, which the volume asks for. Neither can be removed before, since the removal of one freed the directory under the other | `8e47b230d1`, `e9c52a2781`, `ca118f8000`, `6efdd77c94`, `4ae18218d0`, `aea0b22dd7` |
| On a volume without a journal, a file whose rename failed half way at a block that could not be read had both names, as it should. When the old one was then removed, a loss of power within half a minute could leave the file without a name, in `lost+found` after the check | The new name is on the disk's medium before the old one goes | `4ae18218d0` |
| When the maps of two files on an ext2 volume of more than 8 TiB led to one block, the log named that block by a negative number | It names it by its own | `2a5153716e` |
| After a loss of power a file whose owner or mode had just been changed could have a part of the old one beside the new | The disk gets the owner, the group and the mode as one change left them | `21f705863a` |
| After a move on an exFAT volume whose last write failed, the `..` of the moved directory could lead to the directory it had left | It leads to the one where the directory is found | `83bdd350ad` |
| When a rename on a FAT32 or exFAT volume failed part of the way, for a block that could not be read or written, the file could be left without a name, and so could the one that it was to replace | Both keep their names and their bytes, or the rename is done, and the disk has it so before the error is answered | `098a7e3f11`, `dd6048971e`, `403e1a165e` |
| After a rename on FAT32 whose last write failed, an open file could be stored later over the entry of another | The open file goes with its new entry | `dd6048971e` |
| After an unlink or an rmdir on FAT32 or exFAT that failed part of the way, an open file could be stored later over the entry of another, and its space could stay taken | The name is back, or the open file is marked as removed and gives its space back at its last close | `098a7e3f11`, `dd6048971e` |
| When a stick was pulled, or the power went, while a file on a FAT32 or exFAT volume was renamed over another, the name could lead to neither | The name leads to the old file or to the new one at every moment. Only an exFAT name with entries of another system's own past it can be gone, between two writes, with the bytes of both files kept for the check; and one whose first two entries another system wrote in two sectors is found again once a mount to write has checked the volume, while `fsck.exfat` offers only to delete it | `403e1a165e`, `098a348da2` |
| When a file or a directory could not be made on a FAT32 or exFAT volume, for a write that failed or, for a file on exFAT, for want of memory, its name could be there later all the same, or a cluster stay taken | No name is left, and the cluster is free, unless the disk took neither the new entry nor the old one back | `403e1a165e`, `d7b9f87592` |
| A rename over an empty exFAT directory with an entry that only another system knows removed the directory, which `rmdir` refuses to do | The rename fails with `EROFS` too | `8ed3c9065f` |
| A file on a FAT32 or exFAT volume that was removed while open could have the inode number of a file made after it | It has a number of its own from its removal on | `403e1a165e` |
| Files written to a volume in a loop device just after it was mounted could be gone at the next mount | A mount that is refused has let go of the device before another can begin | `e18e63ca7d` |
| The end of an image written to a USB stick from recovery could be missing after an `fsync`, or after a power off with no `fsync` | Both wait until the stick has the data on its medium | `549bb2a56b`, `4f5ffbb283` |
| On a volume without a journal that was mounted with `sync`, a write to a file, there, through an overlay over it or through a FUSE mount that passes through to that overlay, was answered while its bytes were in memory alone | The write waits until the disk has them on its medium | `3292b0955e`, `1c37d12e58`, `d383ecc763` |
| A write to a loop device whose file is on a volume mounted with `sync` was answered while its bytes were in memory alone | The write waits until the disk has them on its medium | `3dbf58ad27` |
| On a volume mounted with `sync`, a program that crashed was reported as ended while its core file was in memory alone | The core file is on the disk's medium first | `c2d9730ca4` |
| A write to an ext2 volume with room for only a part of its bytes failed and wrote none of them, so that a program that writes in large pieces could not use the last of the space | The blocks that fit are written and the program is told how many bytes went in, as on Linux | `2252bf8358` |
| A file could be made, renamed or removed through a mount just after `mount` had made that mount read-only, when the change had begun a moment before | `mount` says that the mount is busy, or the change is refused | `e745d70c98` |
| A file system could be made read-only while a program had a file there open to write through an overlay, or through a FUSE mount that passes files through to it, so that what the program wrote next was refused, and that file could be run as a program meanwhile | `mount` says that the file system is busy, and the file does not run | `a141bbd00a`, `2b3fb5be3b` |
| When a file system was made read-only while an overlay copied a file to it, the open of that file failed, and the part that was copied kept its space on the disk | `mount` says that the file system is busy until the copy has ended | `ea2ae3ad08` |
| A file or a directory that was removed through an overlay could keep its space on the disk below until some later lookup. Until then that file system could not be made read-only, and a shutdown left one without a journal marked for a check, with the space taken until `e2fsck` ran | The space is free when the removal returns | `d3f2c67893` |
| A USB stick of ext2 mounted with `sync` or `dirsync` and pulled after a change could pass for one unmounted cleanly, and so not be checked at the next mount | The mark that it is in use is on the stick's medium before the first change | `b256dbe317` |
| `syncfs` could say that a KRFFS volume was saved though the volume had stopped at an error | It answers with the error | `a6db07138d` |
| A volume in a file of a FUSE mount could be damaged with no error reported, when the program that serves the mount had failed a write | The next flush of the volume answers with the error | `fa18b7d5bc` |
| An append to a file that a FUSE mount passes through to a file below could go over what another program had just added there, also when that file passes through to another in its turn, a write through it could be undone by an older page of a mapping, and an `fsync` could be answered with the bytes in memory alone, or after the disk had refused them | The append goes to the end that the last file below has, all parts of a `writev` as one, the mappings take the write, and the `fsync` puts that file on its disk and tells a failure from before | `bf379cd01e`, `840f2b80ed`, `a10aa1793a`, `eefa7b574e` |
| A program that watched a file heard nothing of what was read and written there through a FUSE mount that passes files through to it | It hears of both | `5d32f82d5a` |
| After the program that serves a FUSE mount had refused bytes kept in memory for it, the `fsync` of their file could be answered as good, and that of another file fail | The error stays with its file, also when no program has it open, and each open file hears of it once | `4d64be3fe4`, `3d54dd4eff`, `9448c99e59`, `3a37e8ceee` |
| On a FUSE mount that keeps writes in memory, a file that one program looked up in the moment another closed it could keep an older size, so that its last bytes were hidden and an append went over them | The size is asked for again before the file is used | `bcf43c4ad5`, `b754a86c9b` |
| On a FUSE mount a program that asked for a file's attributes in the moment another cut the file, changed its mode, reserved space in it or gave it a link could bring the old ones back for as long as the program that serves the mount lets them be kept, so that an append went to the old end | What the change left stays | `b754a86c9b`, `cc7766dc6e` |
| On a FUSE mount an `open` that made its file could fail with `EINTR` when a signal came meanwhile, with the file there, so that the next try with `O_EXCL` found it | The open succeeds | `cbb6a451d2`, `d15d5c4c30` |
| After a direct read or write on a FUSE mount had told a program that bytes kept in memory were refused, `close` told it again | It is told once | `3655cd0f4d` |
| On a FUSE mount a file with two names, of which one was removed, could keep from the next open that bytes kept in memory for it had been refused, when only `close` had told it | The next open hears of it once, as long as the file has a name | `3d54dd4eff`, `fe76f884da` |
| On a FUSE mount whose program gives a new file the number of one still in use, each look at the new file failed until the old one was closed | The new file is found and read at once, and the calls on the old one answer with an error | `ec98fc531b` |
| On a FUSE mount a signal that a program handles, a timer's say, could end its call with `EINTR`, a `stat` too, when the program that serves the mount had not yet read the request | The call goes on until that program answers, which is told of the signal. Only a signal that ends the program ends the call | `b93135794a` |
| A long write at 16 TiB or past it could fail on a FUSE mount that keeps writes in memory | It goes to the program in pieces that it can take | `57eb875688` |
| After a read across 16 TiB of a file on a FUSE mount, bytes from there could be read as the file's first ones, and a write beside them could put them into the file | Nothing from past 16 TiB is kept in memory | `4e296a96cc` |
| A file on a FUSE mount that was renamed to its own name could be removed, when the program that serves the mount renames by a copy and a removal | The name is looked up, and the program hears nothing of the rename | `dcf175fb37` |
| A program that watched a file or its directory was told of a move when the file was renamed to its own name, or to another name of the same file | It is told nothing, since nothing changes | `382f05102b` |
| On FAT32 and exFAT a program that watched a file was told, after a rename or a removal of it, of what was done to the next file with its place in the directory, and no more of its own | The watch follows its file | `9e16c02d12` |
| On FAT32 and exFAT a watch that was added in the moment its file was renamed could be told of nothing | It is put on the file wherever that is then | `9e16c02d12` |
| A copy of a file with holes took the file's full size on the disk, since a program that asked where the holes are was told that there are none | It is told where they are on ext2, ext3, ext4 and tmpfs, and the copy is as small as the file ([figures](holes.md)) | `cb27ce5b93` |
| No program was told when a file was made, though the disk keeps it | `statx` gives it on ext2, ext3, ext4, tmpfs, FAT32 and exFAT | `d25949450c` |

Memory:

| What could go wrong | What holds now | Commits |
|---|---|---|
| A program's change to its private copy of a file could reach the file and every other program that has it | The copy is made whenever a file or another program may have the page | `7654331de3` |
| With swap on, some memory was not given back until the programs that had it ended, so that short memory got shorter | It is given back as other swapped memory is | `1450e466f3` |
| Programs could be ended for want of memory while the pages of large files that they had mapped stayed in memory unused | Such pages are given back while the file is still mapped, also behind many that a program has locked | `65a78a1e66`, `97d4c36c04`, `044d6611f3` |
| A program could be ended for want of memory while a large file that was mapped was being written to the disk, though most of the file's pages could have been given back | The writing rests now and then, so that such pages are given back meanwhile | `1a0a99914b` |
| A program could stand still for want of memory while another program wrote a large file that was mapped, though most of the file's pages could have been given back | The kernel looks again in a moment, and the program that writes rests now and then | `e7c03dc5a0` |
| A program in a group with a limit on its memory, a service's or a container's, that read a large file through a mapping could be ended at the limit, or stand still, with little in the group but pages of files that could have been read again | Such pages are given back first | `aba974d5e0`, `4ee2f03786` |
| Once short memory had emptied the cache of files, a program that read a file could wait a tenth of a second for each 4 KiB of it, for as long as nothing else took or gave back memory | The cache takes a page as soon as the memory is back | `9747999765` |
| The kernel could take twice the memory it needs for its list of evicted pages, 128 KiB in place of 64 on a PC with 32 MiB | It has room for the pages it manages, and no more | `f4d5558c30` |
| A new process, or a write to a file in memory, could be refused though most of the memory was free | A file in memory asks for small pieces alone, and the kernel takes back memory that it keeps for the disks before it refuses | `7ec4da6256`, `84e94e07d5` |
| A send on a local socket, or a new process, could be refused though most of the memory was free, once the kernel's own share of it was full | The kernel goes on into the rest of the memory, the data of a long message has pages of its own, and a send waits for memory before it is refused | `78392a5611`, `c381ac9fb6` |
| The kernel could use the record of a thread, of a FUSE mount or of a network namespace that was already freed, which can stop the machine | Each record stays until its last reader is done, and nothing is looked for in a namespace that has ended | `fa3adcacd3`, `507a329626`, `13c440efb4`, `79cf515443` |

Waits, and calls that answered wrong:

| What could go wrong | What holds now | Commits |
|---|---|---|
| In a rare moment a listing of `/dev` could stop the machine | The listing goes on with the next name | `b50391af22` |
| The end of a request to `io_uring` could stop the machine | The file that the request held is let go as at the end of a call | `c7e92b8018` |
| One program could hold up every other that waits by `epoll` or `io_uring` | Neither waits for one program's memory or sockets any more | `53d2aa1db0`, `0eb77a83b4` |
| A mount could stay busy, so that it was never unmounted | Each lookup leaves the mount it entered | `708d42377c`, `b586d3292d` |
| A removal through an overlay could wait for ever while root remounted the volume below | The removal waits outside the volume, and the remount goes on | `7cc77256f8` |
| Taking the Intel card from its driver could wait until a restart, and a device given to a virtual machine could stay held after its last close | Both end | `76c5f8a830`, `70e3e4c299`, `eee8c344fc` |
| After a USB device was refused or pulled in the middle of a request, the devices plugged in after it could be refused too, until the next start | Each device begins with its control endpoint ready, whatever the one before it left | `854d73e6a2` |
| An open that asked to stay below a directory could, in a rare moment, open a file outside it, on an overlay, a FUSE mount or a FAT32 or exFAT volume | Such an open stays below the directory, or finds no file | `222fdd65fc`, `54a11103c6`, `a947e38ffd`, `0e8b04c384`, `14c588f435` |
| `runc start` refused every container that `runc create` had made, as one that had stopped, since a name below a directory of a `/proc` that is mounted at no path was looked up without its first letter | The whole name is looked up | `6c0097247a` |
| On a FUSE mount a directory that one program looked up in the moment another renamed it could lose its place, so that `..` and the current directory failed in it until the next look | It stays where the look found it | `14c588f435` |
| On a FUSE mount whose program takes names without regard to case, a directory renamed to its own name in another case could lose its place, so that `..` and the current directory failed in it until the next look | It is known for the directory renamed, and keeps its place | `e6567395fb` |
| A build by Nix could end as failed though it had been made, since the control group of its ended processes was refused its removal for a moment after its list read empty | The list shows a process until its group can be removed | `e4e46dc132` |
| A semaphore could have a wrong value after a program that had asked for its changes to be undone | The undo is the sum of the changes, and a call that would pass its bound is `ERANGE` | `927e790ed2` |
| A program that had the table of mounts of another program open could not read it any more once that program had ended | The table is read on, since the open holds what it shows | `b7309d2c48` |
| A 32-bit program that listed a directory into memory of which it may not write the later part got an error in place of the names before that part | It gets those names, and the next listing goes on behind them | `15a1d57bfc` |
| A program that listed a directory into memory of which it may not write the later part got an error in place of the names before that part | It gets those names, and the next listing goes on behind them | `0af4c3c649` |
| After the window of a terminal was closed, a program that read from it got the end of its input, as from a person's Ctrl-D, could still read what had been typed before and set the terminal's modes, and the shell of the session was told only when it was in the foreground | A read under way fails with `EIO`, later ones give the end, what was typed is dropped, the modes cannot be set, and the shell gets `SIGHUP`. The programs in the foreground get theirs when it ends, as on Linux | `5b74e1f1f1`, `6d4fe68062` |
| A program that waits with `poll` on the terminal of a program that had ended was told that there was more to read, where each read failed | It is told of the hang-up alone once the output is read | `c2b10cfef3` |
| A program that asks for a signal when a file has input (`O_ASYNC`, `F_SETSIG`, `FIOASYNC`) got none, and the calls failed or passed over the wish | The owner gets the signal from a pipe, a socket, a terminal, an event device, an `inotify` descriptor, a virtio port, the `/dev/fuse` of a mount and a tap device. It tells the end of a connection by Linux's codes: `POLL_HUP` when both directions have ended, `POLL_IN` when the peer sends no more, `POLL_ERR` for a reset or a refusal | `80c53958a1`, `e5a548253d`, `e875e6c844` |
| `sync_file_range`, with which `git` and databases have a file's data written before they ask for it to be safe, was an `fdatasync` of the whole file: 1,000 small files with one `fsync` behind them took 1.6 seconds on ext2, in a guest whose disk answers at once | It writes the data and leaves the journal and the disk's cache to the next `fsync`. The same files take 0.15 seconds on ext2, and 0.2 on ext4, where they took 0.8 | `57453e8d17` |
| `sync_file_range` on a FUSE mount had the program that serves it save the whole file | That program is sent the bytes of the range alone, as on Linux | `6bf055adeb` |
| `getcwd` in a `/proc`, a `/sys`, a `/dev` or a `/dev/pts` that is mounted at no path gave a path that leads elsewhere | It begins with `(unreachable)`, as on Linux | `3b0f728ef5` |
| `/proc/net/tcp` named the socket of a connection whose program had closed it, until the connection ended | It has 0 there | `55d664a432` |
| A 32-bit program could not read or write a processor's registers by the group calls of `/dev/cpu/N/msr`, and no program got a disk's read-ahead from `BLKFRAGET` | Both answer | `bb65bd9912`, `20f374caaa` |
| A file that one thread closed while another thread of the program called `close_range` could stay open until that call ended, so that a program just written and closed could not be executed at once | `close_range` holds none of the descriptors it closes or marks, and the close ends the file's use | `0046972252` |
| A mount of an ext2 volume could be refused for lack of memory while the caches held enough of it, when the free memory stood at the reserve, as on a machine of 32 MiB | The mount asks again for the memory it was refused, from its own record on, once reclaim has had a turn | `a80563b6d6`, `ee1fa2a7ae`, `7f17b242e5` |
| A mount of any type, a bind, a move and `fsconfig`'s making of a file system could be refused for lack of memory at a moment when no page was free, though the caches held enough: with 128 MiB, beside a program that filled memory and one that read files, in each of six guests | The call asks again for the memory it wants before the file system's own once reclaim has had a turn, for four seconds at most, and then fails | #7234 |
| After a grow of a volume that was cut while `resize2fs` wrote the resize inode anew, the check at the mount reported the blocks kept for the descriptor tables as lost, 315 of them on a volume of 1 GiB, though none was | They are counted by themselves, as reserved blocks that the resize inode does not name, and the volume is still marked for `e2fsck` | `e43615f5b1` |
| A group of processes, a service's, a container's or a terminal session's, could get as little as half of its share of a busy processor, for as long as it ran there | A group's load goes from a processor that its processes have left, and its weight is computed again at the end of each of its turns | `bf08d998cb`, `7945d73d3f` |
| After a rename, what a program did through a descriptor that it had opened before was told to the `inotify` watch of the directory that the file had been in, under its old name, and through one opened before the watch to no directory, so that a file manager or an editor saw a change of a name that was gone | It is told to the watch of the directory that the file is in, under the name that it has there, after a move to another directory and an exchange too, as on Linux, and a watch with `IN_EXCL_UNLINK` hears no more of it once the name is removed | `36424b380b` |
| An `inotify` watch of a file ended when the file's last name was removed, though a program still had it open, on every file system, and what was done with the file after that was told to nobody | It ends when the last descriptor or mapping of the file is closed too, as on Linux, and so on the KRFFS boot root and for a message queue. That of a control group stays, as Linux's does | `707723689e`, `80a33390d6`, `de632ee9cc`, `b27551552e` |
| No `inotify` watch was told that a directory was listed, nor a directory's that an extended attribute of a file in it was changed, nor one with `IN_EXCL_UNLINK` that a removed file was cut by `ftruncate` | Each is told, as on Linux | `f85575d416` |
| What was done through a device that a program had opened before the watch was told to no directory's watch, and the same of a directory on KRFFS, FAT32, exFAT and FUSE | It is told to the watch of the directory that the device or the directory is in, also when the directory has been removed since | `707723689e`, `177c1920e0` |
| Nobody that watched a device or a FIFO with `inotify` was told of its reads and writes | Its own watches are told, and its directory's are not, as on Linux; of 17 kinds of read, write and seek that were counted on both architectures, none runs an instruction more than before while there is no watch | `8dc66d2924`, `7b1dbf61a1` |
| A program could watch a file or a directory of `/proc` or `/sys` with `inotify` and was told nothing; and the link in `/proc/PID/fd` of an open `fdinfo` file named `/proc/PID/stat`, and that of an attribute of a PCI device its `uevent` | Its opens, its reads and writes, the listings of a directory and the closes are told, to the directory as well, as on Linux, and each link names its file. With no watch a read of such a file runs some 15 instructions more, and one of any other file none | `5be41b387e` |
| A `truncate` of a path, and a change of attributes through a symbolic link, were told to the `inotify` watch of the file and not to that of the directory it is in | Both are told, the directory first, as on Linux | `c92e8d0396` |
| The close of a program that `execve` had run was told to no `inotify` watch, nor the open and the reads of a program | Each is told, the close when the last process that runs the program ends, as on Linux | `2ed8066b2e` |
| No `inotify` watch was told that `execve` had opened a program in vain, since a program was writing to it | The open and the close are told, after a script's own, as on Linux | `d39b283681` |
| When a directory was removed, or another renamed over it, at the moment a program opened it, the open could succeed and be told to no `inotify` watch of the directory above, nor what was done through it afterwards: up to one in four of those that met the removal, with memory free, on tmpfs, ext4, FAT32 and FUSE. One opened anew through its descriptor's link in `/proc` after its removal was told to nobody either | Each open that succeeds and its close are told, on exFAT too, as on Linux, also where every third request for the memory of such a record is refused | `98cac137f0`, `0e4fdafe82` |
| The `inotify` watches of a removed file that nobody had open ended after its directory had heard of the removal, and those of a file with two removed names, open by both, at the last close by either | They end before the directory hears of the removal, and with the first of the two names to be let go of, as on Linux | `036db23aa7` |
| On a FUSE mount whose program gives a new file the number of one that was removed and is still open, the two shared their locks of `flock` and `fcntl` | Each has its own | `36424b380b` |
| On a FUSE mount whose program lets no attributes be kept, a `statx` asked that program twice, once to learn whether the file is the root of the mount | It asks once | `36424b380b` |
| mount(8) said that `/proc/mounts` leaves out a file system's own options | The page has what is shown | `c0b680ba89` |
| A program that asked with `mincore` how much of a file is in memory was told of the pages that it had touched itself alone, so a cached file looked as if it were not | The call asks the pages that the kernel has of the file, as on Linux. Who may not write the file is told that every page is there. No data was at risk, and core files were right | `1937a5d1f5` |

The review did not find these three, which came up while the milestone's systems were used on 25 December:

| What could go wrong | What holds now | Commits |
|---|---|---|
| With `/data` full the system could become read-only, at once and at every start | The system's image has all its blocks from the first, and a write into a hole of an image may take the blocks kept for root | `606c45a862`, `921727e410` |
| The eject button of the file manager unmounted a USB disk and then showed an error | The disk is flushed and the button succeeds | `7bdf536e32` |
| A USB stick that was pulled without an eject did not open when it was plugged in again | The desktop finds the old mount and takes it away, and the stick opens | `60562e6a5e` |

Nor did it find these twenty-seven, which were repaired on 26 December:

| What could go wrong | What holds now | Commits |
|---|---|---|
| On a full disk TinyCC left a program, an object or a library cut short and said that it had succeeded | It names the file and the reason, ends with status 1 and removes the file. A device or a pipe that the output names stays | `3fec983a23` |
| When a crashed program's core file met a full disk, or 16 TiB in `/dev/shm`, it was cut short and nothing said so | The kernel's log has the program, the place and the error | `d768b9c242` |
| In the kernel's debug shell, which a start with `rach2.rescue` gives, `exec` ended at once with a fault for a program that needs shared libraries | The program runs, as any other | `dd10b26cf4` |
| The unmount of an ext2 volume on a slow disk took as long as its blocks one after another, two minutes for 2,000 blocks of 52 ms | Up to six requests are under way at once, and only a block that must follow another waits for it | `16952584ed` |
| An ext2 volume with blocks of 1 or 2 KiB, which `mke2fs` on Linux gives to every one under 512 MiB, was slow, since each change waited for the disk: 1,000 small files took 2 to 3 seconds | It is written back as one with blocks of 4 KiB, and they take a hundredth of that | `0fa94e6087` |
| A program that went through a mapped file larger than the memory was slow, since its pages were read one at a time: 12,000 to 17,000 pages a second in 128 MB with two processors | A fault reads up to 32 pages with one request, the next 32 are asked for before the program comes to them, and the disk's buffers give back their part of the memory: 157,000 to 258,000 pages a second on a quiet host, as Linux with the window it takes on an SSD. With four such programs it was over half of Linux's rate then ([figures](fault-unlocked.md#the-next-window)) | `4c18eb0d96`, `17848d20df`, `7b66d39239`, `f495ed33ef`, `cfcdf57c5b` |
| A program that went through a file it had mapped for writing was half as fast, 109,000 to 163,000 pages a second, since none of the file was read before the program came to it | It is read ahead as any other file, 286,000 to 371,000 pages a second, as on Linux ([figures](fault-unlocked.md#a-disk-that-turns)) | `1dd3347619` |
| On a hard disk, SATA or USB, several programs that read large files at once spent most of the disk's time on moving its head, since it was read 128 KiB at a time | 2 MiB at a time, 1 MiB on USB, as Linux's rule has it: four readers get two to four times as much, one up to twice as much. An SSD and a stick are read as before | `7cca8c0f6e`, `beed71b7f2` |
| Several programs that read one large mapped file at once waited for each other, and for the kernel as it took memory back, at one lock for the whole file, and got a little over half of Linux's rate | They share that lock while they bring pages in, and need none for a page in memory, nor does the kernel to take one back: four readers get 873,000 pages a second where they got 522,000, and Linux 995,000 ([figures](fault-unlocked.md#no-lock-of-the-whole-file)) | `ba8d2e984b`, `46fa8c84eb` |
| A program that read a large mapped file from a USB disk stood still for each piece that was read ahead, and got a fifth less than on Linux | The next piece is read while the program goes on: 25,000 pages a second from a hard disk of 150 MB/s where it was 21,000, as on Linux ([figures](fault-unlocked.md#a-usb-disk)) | `e7fe4c4a51` |
| Beside programs that read mapped files larger than the memory, the memory of another program went to swap again and again while it was in use, and the program ran at a quarter of its speed | Its memory stays, as on Linux, and the readers are no slower | `095a160a06`, `d95c5d8f38`, `6792b5168f` |
| Beside a program that read a large file, another program was ended when swap was 90% full, though half of the memory held pages of that file, which the kernel could have dropped | A program is ended for full swap only when more than 90% of the memory is used too, as `systemd-oomd` has it | `5edf1c7c08` |
| When memory was short, an unmount just after a program had let go of a mapped file could say that the volume was busy | The program goes on, or ends, only once the kernel has let go of the file too | `4fe7f4efa2` |
| When memory was short, a store far out in a mapped file of several TiB could wait without end | The kernel takes at most five small blocks of memory for it, where it took one of up to 32 MiB | `8082c1555c` |
| A program that filled the memory could stand at its end for a minute and more without being ended, on a busy machine or beside a group with `memory.low` | Reclaim goes on behind the disk's dirty blocks where the batch before it ended, and takes the protected pages when nothing else is left, so that the program is ended | `4e3c658072`, `ee3091be2d` |
| In the last seconds before such a program was ended, another program could stand for up to 5 seconds at a time | The disk's dirty blocks are written at once when reclaim meets nothing else, and the longest such sleep is under half a second, as on Linux | `96f860f2e8` |
| Thunar, the panel's launchers and the other programs that save a file by GLib could leave it empty on a full disk, as Mousepad had, in the NixOS system and in the GNU root | The old file stays as it was | `003163bdbf`, `895987cde2` |
| When the power went just after `git` had made a tag or packed its branches on an ext2 volume, the name could lead to an object that was not on the disk. A volume with a journal did not show it | `git` has the disk write an object before the name that leads to it, by its own setting `core.fsync`. A small commit takes some 60 ms more on ext4, and `git add` of 1,000 files 6 seconds in place of a tenth of one ([figures](git-sync.md)) | `c4ac925c91` |
| When the power went while a file was cut, the `e2fsck` of NixOS could leave old bytes in it, take its attributes or count its blocks wrongly, and it gave up on a superblock half written | It has the repairs of ours | `baebe4b91c` |
| In the GNU root `findmnt --verify` warned of lines in `/etc/fstab` that are right | It takes a list of types as `mount` does | `dbccbfb8db` |
| `debugfs` dropped an attribute without a word on a volume that can hold none | It names the feature that the volume lacks | `5d1504036b` |
| After a grow of the system's volume that lost its power half way, `growroot` run again did not grow it, and `e2fsck -fy` had to be run by hand. No file was lost | `growroot` mends what such a cut leaves and grows the volume ([record](cut-grow.md)) | `669a1796e2` |
| `e2fsck -n` named a wrong resize inode or a wrong checksum of a group's descriptor and said by its status that there was no fault, and on another volume it never ended | It ends with status 4, and it ends | `de550b3522`, `b728b57b25` |
| The installer said that it erases everything on the disk, but a data partition of an earlier installation stayed there with its files, for whoever got the computer next | The installer names such a partition before it writes and says when it keeps it, and its page says how to clear a disk before it is given away | `40a239945a` |
| A new installation on a machine that had lost its power could ask whether to make a new file system over `/data`, though only its journal had to be replayed. A yes took every file on it | The installer replays the journal and mends the volume before it looks, and keeps the files | `40a239945a` |
| `/data` could fill up with no word on the desktop until a program failed to save a file | A notice comes when 1 GiB is left, and another at 64 MiB | `6711486955` |
| When memory was short, a program that wrote a file in memory, as in `/dev/shm`, was told that the disk is full, though swap could have made room | The write waits until there is room, as on Linux, and a program is ended only when nothing else gives any | `e0efd4de34` |
| Such a write by a service or a container at its memory limit failed in the same way, while most of what it held was pages of files that can be read again | Those pages are given back first | `e0efd4de34` |
| A program in a service or a container with a limit on its memory was ended when it needed more, though swap had room | Its memory goes to swap, which counts for the service or the container and can have a limit of its own, and a program is ended only when neither has room, as on Linux | `ff2eb19fec`, `147d196c17` |
| With `vm.overcommit_memory` at 2, a program that stored into a mapped file in memory stood without end once the limit was reached | It gets `SIGBUS`, as on Linux | `4ad61e7dca` |
| For want of memory a new name in `/dev/shm`, or in another file system in memory, could be refused as on a full disk | The program is told that memory is short. A new file whose own record finds no room is still refused as on a full disk, as on Linux | `184b6e1350` |

Nor did it find these, which were repaired by 27 December:

| What could go wrong | What holds now | Commits |
|---|---|---|
| A program's core file had the memory that the program had asked by `MADV_DONTDUMP` to leave out, though the call said that it had succeeded | The memory is left out, as on Linux, until `MADV_DODUMP` takes the mark away, and `/proc/PID/smaps` shows the mark | `637a861248` |
| A copy of a file in `/dev/shm` with space that `fallocate` had set aside took that space too, as zeros | Space that nobody has written is a hole to a program that asks, as on Linux, so that a copy leaves it out | `a82f44f2c0` |
| After `bootctl fsck` by hand, a boot menu that an older `bootctl` had left with a line ending in a backslash led to recovery at every start, until another command was given there | Recovery takes that line out itself and the next start is the system's. The rest of the menu stays byte for byte, and a whole menu is not written | `196ec10050` |
| One write of a file's data that the disk refused made an ext2, FAT32, exFAT or KRFFS volume read-only until it was unmounted, and what other programs had not yet written there was lost | The file alone loses the bytes, as on Linux. The write or the file's next `fsync` says so, and the volume goes on. No bytes of another file stand in their place, as they can on Linux | `003c4a8074`, `e2ce1e2bda`, `1e48c4eb9e` |
| Space in a file of `/dev/shm` that `fallocate` had set aside and then met again was a hole to a program that asks, where Linux gives it as data | It is data from the second call on, but for what a call that memory refused, and that runs again, had set aside itself | `11d55d963b` |
| The `inotify` watch of the directory in `/proc` of a process that had ended was told of the next process with its number | It hears nothing of that process, as on Linux, nor of what is done through a descriptor that was opened there before any watch was on `/proc`, its close above all: that is told to the watch of its own process, ended or not | `e1812f8c9b`, `709c5094ef` |
| No `inotify` watch was told when the kernel changed a value in `/sys`, but for some of a control group's | A backlight's `actual_brightness` and the files of events of a control group are told, the group's to its directory as well, as on Linux | `c743cd27a7` |
| `pids.events.local` counted a refused `fork` at the control group that had forked | It is counted at the group whose limit refused it, as on Linux | `c743cd27a7` |
| Any other call of a program that runs as root, such as a service's, could fail for lack of memory at a moment when no page was free, though the caches held enough, where a user's call waited: with 128 MiB, beside a full cache of files, 43 of 4608 calls on x86-64 and 222 on i686. A pipe, a pseudo-terminal or a directory opened in `/proc`, `/sys` or `/dev` could be refused to anyone as if too many files were open | The call runs again once reclaim has had a turn, for four seconds at most, and then fails, as Linux reclaims before it fails a call. Those three wait in the same way, and say that memory is short when there is none | `097277a19d`, `f54722a3f8` |
| A request that a program submits through io_uring, a read, a write, a wait for a file or a timeout, could fail for lack of memory at a moment when no page was free, though the caches held enough: with 128 MiB, beside a full cache of files, up to 15 of 16384 requests of root and up to 71 of a user | It waits for reclaim and runs again, as a call does, and fails after four seconds with no memory for the kernel's own use | `884b46d4a3` |
| A user's write to a file opened with `O_SYNC` whose sync found no memory for a moment was made again after its bytes were in the file, so that an append stood there twice; and an `fsync` that found none in the same moment as it learned of an earlier write the disk had lost ran again and answered that all was well | The write is not made again, and the `fsync` fails. Both say that memory is short | `3057ccd53b` |
| A program's network call, a connect, a listen, the making of a raw socket, a bind, the join of a group or an address or a route set by `ifconfig` or `route`, could fail for lack of memory at a moment when no page was free, though the caches held enough: with 128 MiB, beside a full cache of files, up to 289 of 41072 connects of root and up to 700 of 41536 of a user. A datagram could be lost in its send though the call said that it was sent, and a card could come up without its IPv6 address | The call runs again once reclaim has had a turn, for four seconds at most, and then fails, as Linux reclaims before it fails one, and an address, a route or a card is changed whole or not at all. In the same load none fails. A datagram that was lost after its send, where it was delivered, has a row of its own, below | `b2781e0ebc`, `7916ef988d`, `7c326b05c5`, `761aee4ef8` |
| A lock on a file by `fcntl` or `flock`, a timer of `timer_create` and a request by netlink, as `ip` and `ss` make, could fail for lack of memory at a moment when no page was free, though the caches held enough: with 128 MiB, beside a full cache of files, 13 such calls of root and 200 of a user in 8 s on x86-64, and 2 and 11 in 10 s on i686. A program that listens to netlink for changes of the network missed some there and was told `ENOBUFS`, 3 times in 7 s on x86-64 and twice on i686 | The call, or the one request of a send, runs again once reclaim has had a turn, for four seconds at most, and then fails with the error it had, as Linux reclaims before it fails one. A request that made its change is not made twice. A notice for which there is no memory is kept and given in its order as soon as there is some. In the same load none fails and none is missed. | `c29259a6c9`, `158e52d00f`, `916aff4a4d`, `f038e4e57f`, `6299805270` |
| A program that opens a file by a handle it kept, as a file server or a backup does, could be told that the file is gone, and a write to a `uevent` file of `/sys`, as udev makes for each device as it starts, that it is not permitted, at a moment when no page was free, though the caches held enough. Seen by a kernel that refuses each request for memory once, on both architectures; no program was seen to meet it | Both calls run again once reclaim has had a turn, for four seconds at most, and then say that memory is short. A search that had no memory for a directory is not taken for one that did not find the file, and a write that is refused has sent nothing | `1438726b27` |
| A lock of memory by `mlock`, a debugger's read or write of the memory of its program, a read or write of `/proc/PID/mem` and one by `process_vm_readv` or `process_vm_writev` could fail for lack of memory at a moment when no page was free, though the caches held enough, as if the address were wrong, `mlockall` could leave pages out, and the command line and the environment of a process in `/proc` could end early: with 128 MiB, beside a full cache of files, 93 of 436860 such calls of a user on i686 | The call waits for reclaim and goes on or runs again, for four seconds at most, and then fails with the same error as before; the two texts then fail too and are never cut short. In the same load none fails. A mapping made with `MAP_POPULATE` or `MAP_LOCKED` left out a page that found no memory until `662ef54c2e`, below | `1d571b071b`, `e83d24b19c` |
| At a moment when no page was free, though the caches held enough, a program that asked for more heap by `brk` could be told that there was none, a core file could be missing, cut short or have zeros for a page, a desktop could find few modes for a monitor or none, a frame or the pointer could stay off the screen of virtio-gpu, a camera could give fewer buffers than asked or not start, and the server of a FUSE file system could miss that a signal had ended a program's wait. Seen by a kernel that refuses requests for memory one at a time, on both architectures; no program was seen to meet it | `brk`, the query of a monitor, the change of the screen and the camera's calls run again once reclaim has had a turn, and each step of a core file is asked for again, for four seconds at most. A change of the screen that has no memory for its commands fails before anything of it is shown. A FUSE request has the room for its signal from the start. With the same kernel none of these goes wrong. A USB camera's start was refused memory in its host test alone | `2caa9fea34`, `2bc5e456de`, `7a7dbf4345`, `651223a073`, `981b50b03b`, `102816ad50`, `55be02fa4e` |
| A request of `iw`, `wpa_supplicant` or `nft`, or one that lists the connections the firewall keeps, could fail with `ENOMEM` at a moment when no page was free, though the caches held enough: with 128 MiB, beside a full cache of files, 12 such requests in 8 s on x86-64 and 6 on i686. A program that listens to Wi-Fi, as `wpa_supplicant` does, could miss an event and not be told: 6 of 3260 events of a software radio's scans there on x86-64 and 8 of 3078 on i686 | The request runs again once reclaim has had a turn, for four seconds at most, and its answer is given whole or not at all. The rules that `nft` sends as one change are taken back whole before they are tried again, and their answers are made before the rules change. An event of Wi-Fi needs no memory to be made, and one that finds none on its way to a listener is kept and given in its order, as other notices are. In the same load no request fails and no event is missed, and a kernel that refuses each request for memory once makes none of them fail. An operation of the radio that itself finds no memory still fails at once, since the thread that does it waits for nothing | `e858f62a24`, `8f5b6ad513` |
| At a moment when no page was free, though the caches held enough, a program that made a file with `O_CREAT` and `O_EXCL`, as most make a temporary file or a lock file, a pipe or a device with a name, a socket's file or a message queue could be told that the name was there already, since the call ran again and found what it had made itself. An `fsync` that learned of a write the disk had lost could say only that memory was short, and the next that all was well; `unshare` could fail and leave the program with a root and a working directory of its own; and on the Lenovo's graphics a program's drawing could lose the work it was to wait for, or a buffer keep its old layout though the call succeeded. Seen by a kernel that refuses a call's requests for memory from any one of them on, on both architectures and for i386 programs, the graphics in their host tests alone; no program was seen to meet it | The call takes its memory before it makes the name, or waits for reclaim where it stands, for four seconds at most. The `fsync` tells the lost write, and the other calls change nothing before they fail. With the same kernel no call on files, queues or `unshare` goes wrong so on ext2, ext4, FAT32, exFAT, KRFFS, tmpfs, an overlay or FUSE. When the four seconds ended in vain at the last step, an open on an overlay or on FUSE failed with its file made, until `abaeb4d703`, below. A bind to a path leaves none, and the same bind works again: of 576 on five file systems, on both architectures and by i386 programs, each refused at one request once or to the end, none left a file, where the kernel before left 23 of 612, all on FUSE ([the guest](call-refused/bindpath.c)) | `a2ec044709`, `e521c2f715`, `ca6bffb7eb`, `1bbe2ca4a9`, `c42386cbfc`, `62a313ee7d`, `57ffd96257`, `54200eb2d6`, `5b5b492845`, `f6156e380e` |
| On an ext2 volume without a journal, as the installed system's root is, two blocks could wait for each other when a program made a directory while no page was free, some time after a file there had been synced: nothing of the volume could be written from then on, and every call on it failed with `EIO`. Seen by the same kernel, in each of its 12 runs on ext2; no program was seen to meet it | A block that has waited for another does not wait for it again after an order that is met already. In six runs of the same guests no block waits so and every call ends well | `893c998989` |
| A read of a file could stop in the middle, as at the end of the file, at a moment when no page was free, though the caches held enough and the file had more; the bytes it gave were right, and the next read gave the rest, but a program that takes a short read for the end would lose it. A write to a file in memory could stop so too, as on a full disk, and a write to a FUSE file and a `sendfile`, `splice` or `copy_file_range`. With 256 MiB, beside a full cache of files, 1 of 185 reads and 16 of 185 `sendfile`s to a local socket on x86-64, and 5 of 567 and 57 of 568 on i686 ([the count](call-refused/cut.c)); Linux 6.18 cut none there. It is older than this milestone. A kernel that refuses 12 requests for memory in a row cuts 14 of 16 reads of 256 KiB from ext4 and through an overlay, and 14 of 16 writes to tmpfs, on both architectures; reads from FAT32, exFAT, KRFFS and tmpfs are whole there | The call goes on once reclaim has had a turn, and ends short only where a call that has moved nothing yet would fail for want of memory. With the same kernel every one of the eleven calls tried is whole on ext4, FAT32, exFAT, KRFFS, tmpfs, an overlay and FUSE ([the guest](call-refused/short.c)) | `8f7b338b7c` |
| A file system in an image that is a file of a tmpfs, as `mount -o loop` of a file in `/dev/shm` makes it, failed a write with an I/O error and became read-only when the kernel had no page for it: at the `memory.max` of a control group that had nothing to give back, on both architectures, and in a long shortage that a kernel for trials made. The installed system, `c6294dd20f`, has the first too. A shortage that programs make shows it too: with 192 MiB, a full cache and five programs that write through mappings, a write failed after three to five seconds on both architectures | The write waits for reclaim and is made. At a group's limit that nothing can be taken back for, it goes past the limit until it ends, where Linux ends a program of the group, or fails the write when it may end none | `ba0c7b2b9f` |
| Data that a program had written to a file system in an image on a disk, as `mount -o loop` makes it, could be lost when no page was free: kswapd wrote the block, the volume below found no memory to enter it in the tree of the image's file, and the loop device answered an I/O error. The block read back as zeros after the next mount, the first `fsync` answered `EIO` and the second 0, and `e2fsck` found nothing wrong. With 160 MiB, no swap, a process that holds all but 10 MiB and an image with a hole for every block written, 5 of 7 guests on x86-64 and 3 of 7 on i686 lost blocks, one or two of 8192 where they were counted. The installed system, `c6294dd20f`, answers so to every thread, by its code. With the image on a tmpfs kswapd asked for the page again without end, and every program stood for about half a minute until the rule for a long stall ended one | Kswapd's write that finds no memory is put off: the block stays dirty with no error recorded, and kswapd goes on to other blocks. With the same load none of 10 guests on x86-64 and 5 on i686 lost a block, nor did 12 in which the kernel refused such writes by itself. On a tmpfs none of twelve guests had a program ended, and every volume was clean by `e2fsck` | `cc5af18ef8` |
| The kernel stopped at the first write in a file system in an image that is a file of an overlay, on both architectures, in the installed system too | The image is written, as on Linux. One that is a passthrough file of FUSE is repaired by reading alone | `c9c41db7df` |
| A program whose own root is a directory below the root of a file system was told of every file there that it opened by a handle that the file is gone | It opens every file of the mount's file system, below its root or not, with the right to read any file, as on Linux. Without that right it opens none | `bc02491a89`, `1188a9888f` |
| At a moment when no page was free, though the caches held enough, `getcwd`, the links of `/proc/PID` and its maps could give a path from before a rename, and `/proc/mounts` and `umount` could keep the old path of a mount below a renamed directory for as long as the mount lasted; `rmdir`, `unlink` and `rename` could go on as if nothing were mounted at the name; `chroot` and `pivot_root` could move a program's working directory to the new root; a program that watches files by `inotify` could miss an event or be told of an overflow; a file, a directory or a link in `/dev/shm` could be refused as if the disk were full; a file sent over a Unix socket could be lost on its way; a new process could start without its own number in its memory; and a `close` that failed could run again on a file that another thread had just opened. Most were seen by a kernel that refuses each request for memory once, on both architectures, and the rest read in the code; no program was seen to meet any | The call takes the memory of the path before it changes anything, waits for reclaim and runs again, or waits where it stands when it has changed something, a rename's paths though the program is killed meanwhile, for four seconds at most. A rename and the removal of an open directory hold no lock meanwhile, since the kernel's reclaim may need one of theirs to write to an image that a loop device has on the same FAT32 volume or overlay ([the guest](call-refused/locked.c)). An event has 64 places kept for it. With the same kernel no path is old, no event is missed and no such call goes wrong. When the four seconds end in vain at an event, the watch is told of an overflow; at the paths of the mounts below a renamed directory, `/proc/mounts` keeps the old ones until the next rename | `19c6577701`, `c72eaf6ad6`, `a42ca39ff3`, `d8cd9619d1`, `af1be966a2`, `c2aed0c682`, `6a978020c8`, `3e2a5b3dcc`, `d1c017cff0`, `cfacda4fd8`, `3320ecf8d8`, `bc893b4c34`, `865f4796f4`, `b963641ee3`, `636f5458a5`, `b33f0f2427`, `f1883fde1b`, `145d652199` |
| At such a moment shared memory of `shmget` or `mmap` could stand in `/proc/PID/maps` without a name, a loop device could show no path of its file until it was detached, and the `lo` of a new network namespace could come up without `::1`. Seen by a kernel that refuses each request for memory once, on both architectures; no program was seen to meet it | The call fails before it changes anything, waits for reclaim and runs again, for four seconds at most. With the same kernel each has its name, its path and its address | `023e43a36d`, `70e92eb3a5`, `ffdd737297` |
| At such a moment a program that read a directory of the host by virtiofs, or ran from it, as the test guests run from the host's Nix store, could be told that memory was short or be ended by `SIGBUS`, since the kernel's thread that carries the requests waited for nothing, and a mount could fail with `EPROTO` or `EIO`. On any FUSE file system, as an NTFS disk is, the daemon might never hear that a file was closed, above all at the end of a killed program, and kept it open until the unmount; `umount` could return before an NTFS disk was written; and an open could take a named pipe for an ordinary file. Seen by a kernel that refuses each request for memory once, its own threads' and those of a program's end too, on both architectures, but for the `EIO` and the early `umount`, which were read in the code; no program was seen to meet any | The thread waits for reclaim, for four seconds at most, and needs no memory for a reply. What gives the daemon a file or a name back has its memory before the daemon is asked for it, and the word that ends an unmount has its own from the mount, so that a close, the end of a program and an unmount wait for none and hold no lock meanwhile. With the same kernel 1386 answers of a virtiofs share are right, and the daemon gets back every file and name that 1161 calls, 40 programs that ended and 40 lists of a directory took ([the count](call-refused/made.c)); of the 20 places where a close, an end or an unmount asked for memory none is left | `4e16870434`, `f96173164e`, `b33f0f2427`, `eed98dc880`, `9b55186374` |
| With a loop device whose file lies on a FUSE mount, an NTFS disk's say, a program that made, removed or renamed a file there, or appended to one, at a moment when no page was free waited up to four seconds with the lock of the whole mount, which the loop device's write takes too, so that the kernel's thread that frees memory stood meanwhile. Seen by the kernel that checks the order of its locks, which counts reclaim as one, on both architectures; no guest hung on it. And a call on a FUSE mount could end with `EINTR` and no signal when another had taken the place it had waited for, among the requests or in a directory | No request of FUSE waits for memory: one that must not fail goes in a request that each mount keeps, a page at a time. With the same kernel two mounts, a loop device on each and memory that goes to swap run beside programs that open, make, remove, list, append, map, mount and unmount, with 780 to 2400 requests for memory refused in 12 seconds, by programs of both architectures: it has nothing to say, no call fails, no file or name stays with the daemon, and both volumes are clean by `e2fsck` ([the guest](call-refused/fuselock.c)) | `4a14ef7ac4` |
| At such a moment `msync` could answer `EIO`, as for a failed disk, when one page of a mapped file found no memory on its way to the file. Nothing was lost: the page stayed to be written, no error was kept, and the next `msync`, `fsync` or turn of the kernel's own write-back wrote it; but a program that takes the error at its word, as a database does, may stop. Seen with one write refused by a kernel for trials, on both architectures; an `EIO` that a guest of i686 answered once with memory short, on one disk image inside another, was most likely this | With `MS_SYNC` the call waits for reclaim and runs again, for four seconds at most when no page is free at all, and then answers `ENOMEM`; with `MS_ASYNC` it answers 0, as on Linux, and the page is written later. With the same kernel the call answers 0, and the bytes are on the disk after a stop without an unmount | `11c64181a8` |
| At such a moment three more calls could answer `EIO` for a request for memory that was refused once: `swapon`, when it read the header of the file or the disk; an open to write of a file that a FUSE daemon passes through to another, when the other was opened; and `umount` of a file system mounted below a USB stick that had been pulled out. Nothing was changed or lost, and the same call made again worked. Found by reading, and seen with one request refused at each place by a kernel for trials, on both architectures and by i386 programs on x86-64 | Each waits for reclaim and runs again, for four seconds at most, and then answers `ENOMEM`. With the same kernel each answers as if nothing had been refused ([the guest](call-refused/eio.sh)). Before the repair 145 of the 162 programs of `tests/musl`, those that make no load of their own and need no accounts, ran with each request of their calls refused once, some 8,000 refusals on each architecture, and no call answered `EIO`; none of them reaches these three places or `msync` | `7bae7351d2`, `43d9aaa349`, `488f8e6880` |
| At such a moment blocks that a program had written to a file system in an image on an ext4 disk, as `mount -o loop` makes it, could be lost: they read back as zeros, the first `fsync` answered `EIO`, the second 0, and the volume stayed writable. The kernel's thread that takes memory back wrote them into a hole of the image's file, whose tree of extents had to split and found no memory for the copy of a node. With 160 MiB, nearly all of it held by one program, 8 of 14 guests lost 1 to 8 of the 8192 blocks they wrote, on both architectures. The installed system, `c6294dd20f`, has no ext4, and its ext2 asks for its blocks until it has them | The write is put off: the block stays to be written, and nothing is recorded against the volume. In 20 guests of a kernel for trials, which counts such writes, 661 found no memory, in 12 of the guests, and no block was lost ([the guest](call-refused/reclaimed.sh)) | `cc5af18ef8` |
| At such a moment a loop device, a network interface or a USB device that came could stay out of `/sys` for as long as it was there, and udev was never told of it, so that a program that waits for the device, as the desktop does for a disk, waited on. Seen for a loop device and a TAP, by a kernel that refuses its own threads' requests for memory once, on both architectures; no program was seen to meet it | The kernel's thread waits for reclaim, however long there is no memory, and then shows the device and tells of it, in its order. With the same kernel both are shown and told of | `49d33bf12d`, `6299805270` |
| At such a moment a USB stick, a keyboard or a camera that was plugged in could stay out until it was plugged in again, since one request of its driver for memory had been refused. Seen by a kernel that refuses each request of the USB and video threads once, on both architectures: 5 of a stick's 6 requests, 10 of a keyboard's 11 and up to 7 of a camera's 18 left the device out; no one was seen to meet it | The device waits for memory, however long there is none, and then works; meanwhile a program on another USB stick goes on, and after four seconds the log says that the device waits. With the same kernel every device comes, also after a second without any memory | `595b256b69`, `5bc195a410`, `500f3b2de3`, `d6b3ef9f78` |
| After a `connect` that the other machine refused or that found no answer, a program that tried the same socket again, as some clients do, was told by each later `connect` that it was connected (`EISCONN`) | The failure is told once, and the next `connect` begins a new connection, as on Linux | `84057e3490` |
| A program that gave a TCP connection more than 64 KiB in one blocking `write` or `send` was told that a part was sent, where Linux sends all, and one that did not look at the count lost the rest | The call returns once all is sent, or with a shorter count after a signal, a time limit or the end of the connection, as on Linux | `2e3f0e682d` |
| `socat` as a relay between two TCP connections, or between one and a program, stood for good once both directions were busy, since `poll` called a TCP or a local stream socket writable with one byte free, and `socat` then waited in its write of 8 KiB while nobody read the other way. No other program of the installed ones that were tried did so | `poll`, `select` and `epoll` call the socket writable once there is room for such a write, by Linux's rule for each kind. `socat` carries four connections of 16 MiB each way at once, also for a peer that stops for seconds | `b57719916b` |
| At a moment when no page was free, though the caches held enough, a datagram could be lost after its `send` had returned: between two programs of the machine, between containers through a bridge or a router, and from a virtual machine, since where it was delivered it was copied for the receiver's queue, the bridge's next port or the wait for a neighbour's address. With 128 MiB, beside a full cache of files, 127 of 1.3 million UDP datagrams were lost, most of them of 24000 bytes | Whoever keeps the packet takes the memory it lies in, as Linux queues the sender's buffer, and a datagram that comes in fragments is put together once there is memory. The same load lost none of 1.7 million, and with every such copy refused all 24 kinds of datagram that were lost before arrive, on both architectures ([the guest](call-refused/handed.sh)) | `4572226a99`, `b695dc07a8` |
| On i686, which reaches a page of a file through one of some 1,000 temporary places of the kernel, a read of a file in memory could answer `EIO` as for a failed disk, a cold read of a file or the start of a program could say that memory was short, and a program could be ended after a `fork`, while very many reads slept at once and had every place | A read that finds no place goes on through a small buffer, without a wait and without an error, and a quarter of the places is left to the work that does not sleep. x86-64, which the installed system is, has no such places | `39b7cb629b` |
| The answer of a USB device could be lost when more waited than the driver had room for and no page was free, so that a camera's picture or a key was missing. Seen in the host test alone | The answer waits in the record of its own request, which needs no memory, as on Linux | `ab498a9b10` |
| A console added to a running virtual machine while no page was free never came, neither one more port of a device that was there nor a new device, whose plug was lost already where the firmware's method for it asked for memory | It comes once there is memory, however long there is none, as on Linux, and the consoles that were there go on meanwhile. After seven seconds without any memory every console came, on both architectures ([the guest](call-refused/plug.py)) | `ccb43a1e3c` |
| A request to a USB stick that met one passing error, an answer that was lost or never came, was given up, and what was not yet written could be lost. In a guest whose stick left one transfer unanswered, 128 of 256 writes of a file failed | The stick is recovered and asked whether its card and its writes are still there, and the request is sent again, five times at most, to the same card alone | `bf2b16e4e5` |
| A USB stick that did not answer its own reset either was given up as a disk, with every write that waited. In a guest whose stick lost every ninth answer, and with every reset of its own made to fail, 240 of 256 writes failed | Its port is reset, and the disk stays and goes on once the same stick is back, as on Linux. In the same guest 59 resets of the port lost nothing | `d22ff44a88` |
| A FAT32 or exFAT volume could not go from read-only to writable, or back, while it was mounted | `mount -o remount` does it: to read-only all is written and the volume marked clean, to writable the mark is on the disk before the first change | `5829e71f5d` |
| While programs used up the memory and wrote to a volume in an image that is a file of a tmpfs, a read, a write or an `fsync` there took up to 11 s, an `msync` or a `syncfs` up to 15 s, and a program that only used memory up to 12 s, with 192 MiB on both architectures. With an image inside such an image and most of memory allowed for unsaved data every program stood for 34 to 38 s. A write to the inner image that found no page there still answered an I/O error, after which the volume was read-only and what was not yet written was lost, in one of two guests of a kernel for trials, which refuses each request of such a write once. The kernel's thread that takes memory back and its one writer of old data both waited in the image's own writes, and each program past the limit for unsaved data wrote the whole volume back, with the image's file locked | The volume on each loop device has two threads that write it back, as each device has on Linux, and the thread that takes memory back writes nothing there. One program at a time is held back past the limit, until there is room under it, and with no file locked. In the same loads a read, a write or an `fsync` took 0.9 s at most in the one image, an `msync` or a `syncfs` 3.1 s, where Linux 6.18 took 1.9 and 2.1 s, and any other program 0.15 s; in the image within the image a read, a write or an `fsync` took 8 s at most, an `msync` 9 s and a `syncfs` 14 s, where Linux took 5, 3 and 7 s, nothing stood, no write was lost, and every volume was clean by `e2fsck` ([the guest](call-refused/nest.sh)). It takes the place of what `cc5af18ef8` did | `66d72d1368` |
| An open that made a file on an overlay, or on a FUSE file system whose program makes a file and opens it by two requests, could fail for lack of memory after four seconds without a free page and leave the file behind, empty; and the close of a file on any FUSE file system, as an NTFS disk is, could answer `ENOMEM` then, with the program that serves it never told of the close. Seen by a kernel that refuses the thread every request for memory for six seconds, on both architectures: each such open and each close; no program was seen to meet it | The open waits until there is memory, however long there is none, and a close needs none, as on Linux. In the same guests, on both architectures, every open gives its file after the six seconds, every close answers 0 at once, and an `ENOMEM` that the serving program itself answers is still told ([the guest](call-refused/late.c)) | `6824db6e45`, `abaeb4d703` |
| A mapping that is to have its memory at once, by `MAP_POPULATE`, `MAP_LOCKED` or after `mlockall(MCL_FUTURE)`, and locked memory grown by `brk` or `mremap`, had only the first pages when memory was short, and the rest came at their first use, so that a program that locks its memory to be on time could wait there. It takes no rare moment: in a container at its limit whose memory was full of cached files, 16 of 1024 pages were there, on both architectures. A program killed while it filled a large mapping ended only when all was filled, for 320 MiB up to two seconds later | The call waits for a page as `mlock` does, and in the same container all 1024 are there within 3 ms; the suite of control groups checks it at `memory.max`. A page whose wait of four seconds was in vain still comes at its first use, and the call succeeds, as on Linux. A kill ends the filling at once | `662ef54c2e`, `401631d576` |
| Two programs joined by a TCP connection that both send before they read stood for good when each sent 2 MiB, where on Linux both finish: the buffers of a connection had one size, and in a guest with 256 MiB one direction took 575 KiB and both 1151 KiB | Both buffers grow with the use of the connection, by Linux's rules, in blocks taken as the bytes come and given back once they are read, within `tcp_rmem`, `tcp_wmem` and the bound on all connections, `tcp_mem`, which are files of `/proc/sys/net/ipv4` now; what a program sets by `SO_SNDBUF` or `SO_RCVBUF` stays. The same guest takes 1915 and 3831 KiB, as much as Linux allows a machine of that memory | `e5f3ffb240`, `95cc2497d9`, `4a0eb41426` |
| A program that wrote to a local stream socket whose other end had closed with bytes unread got `ECONNRESET` and no `SIGPIPE`, where Linux gives `EPIPE` and the signal, by which most programs end | As on Linux; the `ECONNRESET` is still there for a read or `SO_ERROR` | `2ae219691e` |
| A `connect` to a program of the machine, or from another machine to it, could fail with `ECONNREFUSED` when there was no memory for the connection at the moment its request came. Seen by a kernel that refuses each request for memory once | The request is dropped, and the peer sends it again a second later, as on Linux | `e2b6bbfb0a` |
| A `syncfs`, and an `msync` or an `fsync` of a large mapped file, went on while other programs wrote. The sync of a mapped file wrote also the pages stored to after it began, in pieces of 1 KiB, for each of which the block was first read from the disk. A `syncfs` waited for the mapped files and the devices of every other volume: beside a program that wrote to another disk it took 0.6 s at the median and 1.5 s at most, for 2 MiB of its own. In 50 s of writers on a volume in an image on a disk the longest `syncfs` took 5.8 s and the longest `msync` 2.3 s; the 25 to 43 s seen earlier did not come again on the kernel before this repair. Through an overlay a `syncfs` also answered 0 when the disk had refused a write | A sync writes the pages that were dirty when it began, each whole, and leaves those stored to since for the next, as Linux tags them; a `syncfs` writes the file system of its descriptor alone, for an overlay that of its upper layer, and tells a refused write once to each descriptor. Beside the other disk a `syncfs` takes 31 ms, as on Linux, and in the 50 s it took 0.5 s at most and an `msync` 0.4 s. With the power cut at each return, on ext4, an overlay and a loop device on both architectures and on ext3, all that was written before the call was there, names and sizes too ([the cuts](sync-beside-writers/kept.py), [the times](sync-beside-writers/sync.sh)) | `535d869a25`, `7e8508423e` |
| After an `umount -l` in one of two containers that share a tree of mounts, the other lost one mount more when it had put a mount of its own on top of one that went: the mount below that one went too, and its own showed one directory higher. Of 1000 random series of 20 mounts and unmounts in three mount namespaces 97 parted from Linux | The mount below stays, by the rule of Linux's `propagate_umount`, and the unmount and the question whether a mount is busy ask the same marks. The same 1000 series and 3900 more go as on Linux on both architectures ([the guests](umount-tree/turns.sh)) | `eb0b9bb0e2`, `eb0351d7bd` |
| An unmount on the host left its copies in a container of another user namespace, where they are locked, and the volume stayed in use | They go with it, as on Linux | `eb0b9bb0e2` |
| When a directory above a bind mount was renamed while there was no memory, the rename gave up after four seconds, and `mountinfo`, `mounts` and `getcwd` showed the old path from then on, until the next rename. While it waited every program read the old path | The rename waits until there is memory, and a program that reads a path meanwhile makes it right first. Seen on tmpfs, ext4 and FAT with a rename that was refused memory for six seconds, for two seconds beside a reader, and for two seconds with a SIGKILL ([the guest](umount-tree/places.sh)) | `aed4f4648b` |
| A program that held `/proc/PID/mountinfo` of a process in a chroot open lost the mounts below its root from the table when a directory above that root was renamed | The path of the root is worked out at each read, as on Linux | `aed4f4648b` |
| `shmat` after `mlockall(MCL_FUTURE)` attached a System V segment that was not locked, with none of its pages in memory, where Linux locks it and brings it in | As on Linux: the segment counts against `RLIMIT_MEMLOCK`, past which `shmat` answers `EAGAIN`, and its pages are there when the call returns | `335f673ea4` |
| A container had no `memory.swap.high`, so that a runtime that sets it got `ENOENT`, and only `memory.swap.max`, past which a program is ended, held its use of swap | The file is there. A program whose group is past it sleeps at its charges for as long as Linux makes it: with 4 MiB set, a program that needs 12 MiB in a group of `memory.max` 8M has 5632 KiB in swap after 9 s, and 5200 KiB on Linux after 8 | `0999c019ca` |
| `memory.zswap.writeback` took its writes and changed nothing: the pages of a container with 0 went to the disk all the same | None goes there, from memory or from the pool of compressed pages, nor from the containers below it. A page the pool does not take stays in memory, so that a program of 12 MiB that do not compress is ended in a group of `memory.max` 8M with swap free, as on Linux, after 0.2 s and there after 5 | `15bfd6a861` |
| At most a fifth of a container's `memory.max` was kept compressed in memory, and at its `memory.zswap.max` no page of its own made room for a new one. The fifth was there since compressed pages count as the container's memory and nothing gave them back for its limit: they could have filled it and ended a program with swap free, as they do on Linux while `shrinker_enabled` is N, its default, where a program of 60 MiB in 16 is ended | The bound is gone. A container that needs memory writes its own oldest compressed pages to the disk, by the rule of Linux's shrinker of zswap, and at `memory.zswap.max` the oldest for a new one. The same program lives with half of the 16 MiB in compressed pages; one whose pages compress to a 26th writes none to the disk. A part of 12 MiB in use beside 40 MiB that are not reads back up to 11 MiB from the disk the first time round and none after | `15bfd6a861` |
| A `connect` to a server whose accept queue was full failed with `ECONNREFUSED`, since the request was answered with a reset, where Linux lets it wait | The request and the last acknowledgement of a handshake are dropped at a full queue, as on Linux, and the other side sends them again, so that the `connect` succeeds once the server accepts. `tcp_abort_on_overflow` and `somaxconn` are files of `/proc/sys` | `75ec6c571a` |
| A receive over a path that does not scale the window, as QEMU's user network, was 5 to 10 per cent slower once the buffers grew: the table of a buffer's blocks ended at 65535 bytes, and each byte the reader had not taken yet took its place from the window. 5 to 16 per cent of the acknowledgements offered less than 56 KiB, and none do on Linux | The table has places for all the buffer may hold. 3 of 3310 acknowledgements offer less, all in the first MiB, and the median of 16 rounds in turns with the older kernels went from 305 to 358 MiB/s, which was 330 before the buffers grew | `58c0729f27` |
| An upload over ssh into the recovery system ran at 24 to 77 MiB/s on a line that carries 110. The one session's processor was busy for the whole transfer, more than half of it in ChaCha20, which Dropbear computed a block at a time in C; the window and the receive path cost nothing, and Linux with the same program was no faster in the same guest | Dropbear computes four blocks at a time with SSE2 on x86-64: 480 MiB/s in a guest where it was 298, and 248 with one processor where it was 179. What the LENOVO gains shows with the next release's recovery. The RTL8168's receive ring has 256 places in place of 64, as Linux's, against a line at its full rate; the card had lost no frame at the rates before. The upload at 24 MiB/s is not explained | `074cec7b65`, `b17b66bb60` |
| TCP sent no timestamps. A connection's sequence numbers go round in 4 GiB, 34 s at 1 Gbit/s, and a segment that the network kept for so long was taken as new data when its number was expected again: in a stream of 4 GiB in which one segment of 1000 bytes came a second time, after 25.8 s, the program read 1000 wrong bytes. Linux without timestamps does the same | Both ends send them, as on Linux, and a segment older than the last taken is dropped: no byte of the same stream is wrong, on both systems. They take 12 bytes of a segment, some 1 per cent of the rate. A round trip after a loss is timed by them too; that of a growing receive buffer stays timed by the window, which is never shorter, so that the buffer grows no later | `65dc56bdcb`, `ac31d44b40` |
| A bulk receive ran at half to two thirds of Linux's rate in the same guest. Each segment looked for its connection, took a record of the heap for the call that had the socket, woke the reader and, every second one, was acknowledged; an acknowledgement cost 6,900 cycles on virtio and 70,000 on an e1000, whose every send leaves the guest, of some 11,500 for the whole segment, and the checksum 880. Held acknowledgements alone gained little, since the rest stayed | The segments of a stream that a card received in one pass reach TCP as one, up to 32 KiB, as Linux's GRO joins them, but at TCP's entrance, so that everything below sees each frame as it was. The medians of rounds at the same moment, MiB/s, before, after and Linux: virtio 320, 430 and 468; e1000 114, 278 and 384; 64 streams 228, 336 and 348; i686 on virtio 306 and 498. Small turns and a path that loses or reorders frames are as before. The congestion window grows by the bytes acknowledged and not by the acknowledgements, which are fewer now, and an upload to Linux went from 248 to 315. The RTL8168 has the same pass, of eight frames, and has not run on the card. A tap, vhost-net and the wireless stack's thread hand over their frames singly and have none | `d07700ac1f`, `a71697b7c1`, `6b79110463`, `0e6ee8cf9d` |
| On ext4 and ext3 a `syncfs` or an `msync` beside programs that make, rename and remove many small files took several times as long as on Linux: on a disk of 64 MiB a second and a volume of 256 MiB a `syncfs` 0.45 s at the median, where Linux 6.12 took 0.08 s, and an `msync` 0.34 s, where Linux took 0.06 s. It wrote the data of files that were removed by then, and the files made since it began, twice | A removed file's data is dropped unless the commit under way names it, a commit writes what was dirty when its transaction closed, and a `syncfs` ends with the volume's own blocks, all as on Linux. The `syncfs` takes 0.19 s there and 0.11 s on a volume of 2 GiB, where Linux took 0.13 s, and the `msync` 0.11 s. What is left is the data of the new files that are still there, which a commit has on ext4 so that a cut leaves them whole, and on a small volume the wait for the commit that gives removed files' blocks back. With the power cut at each flush every file holds its own bytes, on both architectures ([the measurements and the cuts](removed-data.md)) | `dbc625d808`, `5214331d13` |
| A restart beside a SATA disk that had died took two and a half minutes, where Linux 6.18 took 81 to 124 s in the same guest: a silent command was waited for a minute and a half before the disk's port was first reset | A command is taken back after 30 seconds, and a disk that comes back and does not say which it is has 5, 10 and 35, as on Linux. The restart ends after 90 s beside a disk that shows no sign of life, and after 80 beside one that answers only the reset. A disk that says which it is and moves no data still has its six minutes, since it may only be slow; Linux gives it up after two when a flush is what it does not answer, and else never | `8e81713b37` |
| In a folder that had been removed while a program had it open, every call by `.` relative to the descriptor failed with ENOENT, on every file system: `openat`, `fstatat`, `faccessat` and `fchdir`, which work on Linux and which `ls` and `rm -r` make | They reach the folder, on tmpfs, ext4, FAT32, exFAT, the overlay and FUSE. It takes no new file, as before. `..` in it is the folder it was in, on ext2 to ext4 ENOENT once that is gone too. A FUSE server that no longer knows the folder is asked for it first and has the last word, which Linux leaves to it under `default_permissions` alone | `886626acbf`, `c4014a5677` |
| In a working folder that had been removed, `..` did not lead to the folder it was in once that one had been renamed, as `cd ..` in a shell there, where Linux climbs to it and a descriptor of the same folder did so here | It climbs to the folder it was in, wherever a rename has put that since, on every file system that removes a folder in use; on ext2 to ext4 ENOENT once that one is gone too | `ca926a4316` |
| A mount stayed in the table of its mount namespace, in `/proc/mounts` and `findmnt`, after another namespace had removed the folder or file it was on or renamed another over it, as a container may that shares a volume with its host; such mounts stayed for as long as the namespace did, with no name to unmount them by. Through a second bind of the same file system a folder or file with a mount on it could be removed, renamed over or exchanged, where Linux answers EBUSY | The mount leaves its namespace with the name, as after a lazy unmount and as on Linux, with the mounts below it, which stay on it; what is open on them still works. A mount on a file that has another name still stays, until the last of its names is gone. A mount point of the caller's namespace is refused with EBUSY by whichever bind the path reached it. On tmpfs and ext4 fourteen cases of it answer as Linux 6.18 does, on both architectures | `d195555d7f`, `30c0d91911` |
| A socket, a pipe and any other descriptor of no file system had the device number 0 in `stat`, which is that of the first KRFFS volume, the root of the test and recovery systems, so that the device and inode number of one could be those of a file there, by which `cat` and `cp` tell that their input is their output | A socket has the device number 8, a pipe 14 and the others 15, which no mount has, as Linux gives each of the three kinds a device of its own (net/socket.c:428, fs/pipe.c:1471, fs/anon_inodes.c:86) | `f4cd1c86fe` |
| On ext4 and ext3 a truncation and a punched hole had the data of the blocks they took out of a file written once more, to blocks that were free by then, where Linux drops the pages unwritten: a program that writes 1 MiB, cuts the file to 1 KiB and calls `syncfs`, eight times, had 8,544 KiB written to the disk | The handle that takes the blocks drops what is dirty of them, but for what the commit under way names, which was dirty when its transaction closed and is written. The same program has 384 KiB written. With the power cut at each flush beside programs that cut files to half, write others in their place and punch holes, every file has its old length with its bytes or the new one, on ext4 with blocks of 4 and of 1 KiB and on ext3, on both architectures; without the look at the commit under way 144 of 250 cuts leave a wrong file ([the cuts](removed-data.md#the-blocks-a-file-gives-up)) | `2c38e4278a`, `e40ec233ae` |
| When the power went while `bootctl` put a block of its own in a full boot menu, an entry that a person had put behind one of Rach2's could be lost, in 8 of the 14 states that such a loss can leave | The new menu is written whole into a second file, and one write changes to it, so that the disk has the old menu or the new one ([record](menu-copy.md)) | `aae5e97643` |
| The rest of a person's entry, whose start a loss of power had taken, started one system at every start with no menu shown, until `bootctl config` put a menu in | The next start of the installed system finds the menu damaged and puts it back from its kept copy. The console and the kernel's log say so, with each line that the copy lacks | `aae5e97643` |
| A volume of one group, at most 128 MiB, whose grow was cut while `resize2fs` wrote its only superblock was refused by `growroot` at every run, until a person ran `e2fsck -fy` | The next run of `growroot` mends it and grows it ([record](cut-grow.md#a-volume-of-one-group)) | `987889664a` |
| A TCP connection took a frame that came late for a lost one: the third later segment the peer reported began a recovery, which sent the segment again and halved the window, and no cut was taken back. With one frame in a hundred a millisecond late, an upload over a path of 20 ms ran at 0.9 MiB/s with 374 recoveries, where Linux 6.18 in the same guest ran at 59 to 73; at 100 ms, and with five in a hundred late, it did not end in two minutes | On a connection with SACK a segment is lost by its time and not by three later ones, as Linux's RACK tells it: once the round trip of the last delivery and a reordering window have passed since it went, with a timer for what has not waited that long. The window is nothing until the path is seen to reorder and a quarter of the least round trip from then on, with a step more for a report of a segment that came twice, and the distance a late segment came is measured for each connection. A cut that proves needless is taken back, by the echoed timestamps and by D-SACK, within a recovery, at its end and after a timeout, as Linux's undo does. The upload with one frame in a hundred late has 2 recoveries, both taken back, and 2 to 4 segments sent again, as Linux has 1 or 2; it runs at 8.7 MiB/s at 20 ms on both architectures, the rate of the same path with no late frame (8.4), and at 1.3 at 100 ms. A path that loses frames is no slower: in nine uploads each at 20 ms, 2.2 MiB/s before and after with 0.1 per cent lost, with 41 and 31 segments sent again, and in eight and seven with 1 per cent, 0.6 and 0.7, with 172 and 167 sent again and 5.5 and 3.3 timeouts, where Linux sent 117 to 120; a link of 50 Mbit/s with a queue of 100 frames carries 4.9 before and after. What is left to Linux's rate on a path of 20 ms or more is the first slow start, which ends at 64 KiB here and has no end on Linux: 8.4 MiB/s against 70 with nothing lost. Without that end, and with the two rules of Linux's HyStart, the rates are Linux's, 64 to 73 at 20 ms and 17 at 100; but a link of 200 Mbit/s at 100 ms with a queue of 300 frames then loses some hundreds of segments at once, of which the eight ranges a connection keeps tell little, and 2,849 segments went again in ten timeouts where Linux sent 448 to 1,496. That change is therefore not in: it waits on the branch `task/7294` until a connection keeps every range of such a loss. Each rule has a row in `tcp_hosttest` that fails without it | `779c43f07a`, `dd24239063`, `947974c023` |

The calls that wait for memory ran together once with all of these repairs, at `2a0a3d8fe8`: the programs of `call-refused` and `ring-refused` at once beside a full cache of files, with writers on ext4, on ext2 over a loop device, on a pipe, a local socket and TCP, and each program again with no memory to be had ([the guests](together/run.sh)). Beside the cache none of some twelve million calls failed, on x86-64, on i686 and by i386 programs on x86-64. With no memory each timed call ended after four seconds with its own error and worked again once there was some. No program was ended for memory, no write was lost, and the kernel that checks the order of its locks had nothing to say.

One stays as it is, since Linux does the same harm there and only a person's own command reaches it: who runs `e2fsck` on the file of an ext2 image while the image is mounted to read, and then makes that mount writable, has older blocks written over the repair. The Readme of ext2 says so since `6398e2d8e3`.

Another stays too: in a control group at its `memory.max` that may not swap, a program with several threads can be ended when almost no page is left for files. Linux does the same: a program that takes 16 MiB but for a few pages and whose threads then read 16 MiB of a file twice was ended on Linux 6.18 in 6 of 36 tries with 8, 16 or 24 pages left, here in 1 of 36 on x86-64 and in 6 of 36 on i686, and on neither in 48 tries with 40 pages or more ([the program](call-refused/threads.c)).

A difference in the mounts stays, in which no harm was seen: when a tree of mounts is moved inside one mount namespace to a mount that passes its mounts on to the moved one, Linux puts a copy on the moved mount as well, and Rach2 leaves that copy out. It parted 2 of 900 random series of 36 turns.

Differences in the walk of a path stay too, none of which lets a program reach a folder that Linux 6.18 keeps from it, by 22 lines of starts and events that were run on both: `chroot` moves a working folder outside the new root into it, where Linux leaves it outside; after `pivot_root` the mounts are hidden and shown and not moved, so that `getcwd` in the old root is ENOENT; on ext2 to ext4 the `..` of a removed folder is ENOENT once the folder it was in is removed too; a relative path that reaches 4096 bytes once joined to its start is ENAMETOOLONG; `O_TMPFILE` in a removed folder is ENOENT; and a few calls answer another errno than Linux's for a path that both refuse.

Two more are in comments of the kernel alone, `d217aa5248`. What the installed system has open besides, not found by this review, is in the record of the fix-up, [2026-12-23-leftovers.md](../fixups/2026-12-23-leftovers.md).
