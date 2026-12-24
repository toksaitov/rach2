# 95 ext4: the plan

One milestone on the branch `milestone/95-ext4`. It moves the installed system to ext4, with ext2 and ext3 as formats that Rach2 starts from, reads and writes as well. Drafted on 24 December 2026 and written new on 25 December, for two reviews and then for approval. Nothing is built.

The first draft made ext3 a release of its own on the way. The journal is still the first need, but it is now built beside the rest and not before it. A line of Linux below is of 6.12.115, a line of ours of master aa7334cee3, a line of e2fsprogs of 1.47.4.

## The owner's decisions

"We want to migrate the system to ext4, still have solid boot and and general mount support for ext2 and ext3, build a solid parallelized plan, review with agy neon xhigh, and Astra xhigh, ensure maximum parallelism, maximum velocity, not at an expense of security and reliability though."

Before it: "It is probably better to add ext3 and ext4 support, to be more robust and compatible with Linux systems."

## Goal

* **The installed system runs on ext4:** partition 3, the root image and `/data`.
* **A power cut leaves a volume as it was at one moment,** a few seconds back at most, with everything that `fsync` promised. The next mount replays the journal and checks nothing else.
* **Disks go both ways.** An ext2, ext3 or ext4 disk that Linux made is read and written on Rach2, and what Rach2 wrote Linux mounts and its `e2fsck` finds clean, after a pulled plug too.
* **A machine starts from each of the three types:** the system and the fallback. Recovery, whose own root is in memory, checks and mounts each.
* **Programs wait less.** `rename`, `unlink` and `rmdir` of linked files no longer wait for the disk in the call. How much of Steam's 0.64 s of disk goes is measured, not promised.

### Done, in figures

* At every write of ext2cut's load `runtime`, 6,000 cuts or more, on ext4 and on ext3, the replay by Rach2 and the replay by `e2fsck` give the same files and the same metadata, and `e2fsck -fn` is clean after either.
* A commit of git after `git gc` survives every cut. Today 24 of 3,680 cuts lose it.
* A volume of `mke2fs -t ext4` with its default features is written by Rach2 and by Linux in turn, five times each, and is clean after each turn.
* Nine starts pass after a pulled plug: the system, the fallback, and recovery with its check, each with volumes of ext2, ext3 and ext4.
* A mount after a cut takes under a second on a volume with 200,000 files in the guest. With today's check it took 559 ms, and Linux took 94 ms with 9 MiB of journal.
* No start of the six programs is slower than on 7c843e1bb7, and `names-scale.c` shows `rename`, `unlink` and `rmdir` within twice Linux's ext4.

## What is there

* **The driver** is 17,400 lines over the block cache, `bcache.c`, of 6,300. It reads block pointers, blocks of 32 bits, descriptors of 32 bytes and plain directories, and writes volumes with blocks of 4 KiB.
* **Nearly all metadata goes to the cache through one function,** `ext2_write_owned` (`ext2.c:3722`), which 28 calls reach by `ext2_write_bytes`. The others are `ext2_write_unnamed` and the drain of the batch of file writes (`drain_mark`, `ext2_batch.c:826`). A block can therefore join a transaction in three places, whoever called.
* **Every change enters through one of 14 functions** that admit it (`admit_create` to `admit_fallocate`, `ext2.c:4813`). A handle opens and closes around the same calls. Four changes come by other ways and need handles of their own: attributes (`ext2_xattr`), the last close of a removed file (`em_reap`), the drain of the batch and the storing of inodes by the flusher and by `sync`.
* **The order of writes** without a journal is 3,531 lines in 151 functions. It holds: 6,010 cuts passed on 24 December. It stays as it is for volumes without a journal.
* **The driver runs on the host already,** whole, with the cache, in `ext2_hosttest` and in the fuzzer. A stream needs no kernel to begin.
* **e2fsprogs 1.47.4 is built for Rach2** and knows the whole format. Recovery has `e2fsck`, `resize2fs` and `mke2fs`, but not `tune2fs`.
* **GRUB reads FAT alone,** and the kernels and recovery lie on FAT. Nothing that boots before the kernel reads ext4.

## Design

### One driver under three names

As in Linux, where `fs/ext4` serves all three (`super.c:150`), the driver is one, registered as `ext2`, `ext3` and `ext4`. The kernel's own mounts, and `mount` without a type, choose by the superblock. A volume with features its named type lacks is refused with the features named. One with a journal mounted as `ext2` has the journal left alone, and after a cut it is refused.

| Volume | File maps | Written |
|---|---|---|
| ext2 | pointers | in today's order |
| ext3 | pointers | through the journal |
| ext4 | extents, and pointers in old files | through the journal |
| ext4 without a journal | extents | in the strict way of `sync` mounts (`ext2_em_strict`) |

### The journal

A layer of its own, `jbd2.c`, that knows blocks and transactions and nothing of inodes. The names of its operations are Linux's, so that a reader can hold the two side by side; the code is ours.

| Part | Ours | Linux |
|---|---|---|
| A call that changes metadata | opens a handle with the number of blocks it may change; its blocks join the running transaction | `start_this_handle`, `transaction.c:316` |
| The commit | every 5 s, at an `fsync`, or when the transaction is a quarter of the journal: file data, then blocks and revokes to the journal, a flush, the commit block with a flush | `commit.c:348` |
| A block changed again while it is committed | the commit keeps the older bytes. The cache has older images of a block today (`bcache_change`); that part stays | `do_get_write_access` |
| Writing in place | only after the commit; then the journal's tail moves | `checkpoint.c` |
| A freed block | is given out again only after the commit; a freed metadata block gets a revoke record, so that a replay does not write it over a file's new data | `revoke.c:326` |
| An open file without a name, a truncation cut in half | the orphan list, or the orphan file, ended at the next mount | `orphan.c:101` |
| Replay | find the end, gather the revokes, write | `recovery.c:489` |
| A write error in the journal | the journal is aborted, the mount goes read-only, nothing more is written in place | `jbd2_journal_abort` |

**Read and written:** superblock version 2, revokes, 64-bit tags, checksums 2 and 3, and the older commit checksum. **Not written:** a journal on another device, asynchronous commits, fast commits. A replay that would need one of these is refused whole and left to `e2fsck`.

**A read-only mount replays too,** as on Linux, unless the device is read-only or `noload` is given. Recovery's look at a volume says `noload`.

### The order of locks

The order is Linux's (`super.c`, the comment on lock ordering): **a file's or directory's own lock first, then the handle, then the locks inside.** The first draft had it the other way round, which would have been wrong.

Our danger is a node's lock taken inside a handle. One program holds a handle and wants file B; another holds B and opens a handle, which waits for a commit, which waits for the first program's handle. Nobody goes on. So every node lock of a call is taken before its handle. The driver takes such locks deep inside today: the child in `child_take` and in `inode_new`, the file in `ext2_link`, the parents on a path walk. The stream of the names moves each one out or shows why nobody can hold it, as for a new inode no one has seen. The lock checker learns the handle as a lock, so that a missed one is reported at its first use and not at its first deadlock.

The commit takes no node lock at all. It finds a file's data by the list the transaction has.

### The three data modes

| Mode | A file's new data | After a cut | Cost |
|---|---|---|---|
| `data=ordered` | on the disk before the commit that names its blocks | never another file's old bytes | one write |
| `data=writeback` | whenever the flusher comes | a file may show old bytes of the disk | the least |
| `data=journal` | through the journal | data and names of one moment | each byte twice |

**All three are built and `ordered` is the default, as on Linux.** `writeback` can show one account's deleted bytes in another's file, which today's driver never does.

The price of `ordered` is that one program's `fsync` waits for the new data of others in the transaction. Linux's ext4 softens it by choosing a file's blocks only when the data goes out. Our batch holds 1 MiB of data and chooses at the write, so an `fsync` beside a copy of 4 GiB is measured as soon as the journal runs. If it waits longer than on 7c843e1bb7, the late choice of blocks is built before the release, by the stream of the files.

A rename over a file writes the new file's data first, as `ext4_alloc_da_blocks` does (`namei.c:3878`).

### ext4's format

| Feature | In this milestone |
|---|---|
| `extent` with unwritten extents, `64bit`, `flex_bg`, `uninit_bg`, `huge_file`, `dir_nlink`, `extra_isize`, `metadata_csum`, `metadata_csum_seed`, `orphan_file` | read and written: the defaults of `mke2fs -t ext4` in 1.47 |
| `dir_index` | read and written, with all of Linux's hashes |
| `ea_inode`, `inline_data`, `large_dir`, `meta_bg`, `mmp`, `bigalloc`, `quota`, `project`, `verity`, `casefold`, `encrypt` | no default of `mke2fs`: refused or mounted read-only, as each flag asks, and named in the log |

### Blocks of 1 and 2 KiB

`mke2fs` gives them to every volume below 512 MiB. They are read-only today, because the cache's buffer is 4 KiB and holds up to four blocks, so that writing one writes its neighbours too early.

* With a journal, a buffer keeps one mark for each volume block in it, and the commit takes the marked ones. The interface names the volume's block from the start, so this comes in later without touching the callers.
* Without a journal such a volume is written in the strict way: each change goes out before the next is made, so a neighbour is never early. It is slow, and safe.

### A disk nobody trusts

A stick is mounted by a user, so every number on it may have been chosen to hurt.

* **One load for each kind of block checks it before anyone uses it:** lengths, counts, block numbers inside the volume and outside its own tables. The code behind the load does not check again and does not read the disk by another way.
* **Every walk has an end that does not come from the disk.** An extent tree has a depth of at most 5, which must fall by one at each level; a hashed directory has at most two levels; a replay reads at most the journal's length in each pass; the orphan list ends after as many steps as there are inodes; a chain of colliding names ends with the directory's blocks.
* **Memory has a bound.** A journal of 1 GiB may hold 260 million revokes. The table grows only to a fixed share of memory, and past it the mount is refused with a word on `e2fsck`.
* **The journal is inode 8,** a regular file inside the volume, and none of its blocks may be the target of a replay. A replay may not write the journal over itself.
* **A checksum is no proof of good will.** The fuzzers compute the right checksum after each change they make, so that the bad numbers behind it are reached.
* **An error on a stick costs the stick,** never the kernel. A superblock may ask for a panic at the first error (`s_errors`), and our driver obeys today (`ext2.c:4231`), as Linux's does. So whatever mounts a stick for a user gives `errors=remount-ro`, which overrides it; stream J finds each such place.

## Streams

### Hour zero: the interfaces

The manager writes it in three commits, before the streams that need it. No behaviour changes: the 6,010 cuts and `ext2_hosttest` give what they gave.

1. **The split into files by owner.** `ext2_dir.c`, 4,557 lines, becomes the entries of a directory, the operations on names, the order without a journal, and the paths. `ext2_file.c` gives off the block map and the sync. `ext2.c`, 5,418, gives off the superblock and mount, the inodes, and the admission.
2. **The interfaces**, below.
3. **Every new file, empty,** in the manifests, the host tests, the fuzzers and the registry of tests, so that no two streams edit a list. The 13 comparisons with `vfs_ext2_type` become one function.

| Interface | What it gives | Behind it at first |
|---|---|---|
| `ext2_tx_begin`, `_more`, `_end` | a handle with room for so many blocks and revokes, more room, its end | nothing on a volume without a journal, as `ext4_get_nojournal` (`ext4_jbd2.c:33`) |
| `ext2_tx_forget`, `_data`, `_wait` | a freed metadata block, a file's data that a commit must write first, the wait for a commit | nothing |
| `ext2_map`, `ext2_unmap` | a run of a file's blocks: where, how many, a hole, unwritten; and its release | the pointers |
| `ext2_meta_get`, `ext2_meta_put` | one load and one store for each kind: superblock, descriptor, both bitmaps, inode, directory, attributes, extents, orphan file | today's reads, checks and `ext2_write_owned` |
| `ext2_dir_find`, `_add`, `_remove`, `_next` | a name in a directory | the scan |
| `bcache_journal` | what the cache asks before it writes a block in place, and what it tells afterwards | "yes" |
| `ext2_blk_t` | a block number of 64 bits | 32 bits checked at the edges |

The repairs of the fix-up that is running change `ext2_dir.c`, `ext2_file.c` and the sync. Hour zero begins when they have landed.

### Who writes what

A stream writes the files in its row and no other. It asks another file's owner for a change.

| | Stream | Files it alone writes | Lines | Proves itself on |
|---|---|---|---:|---|
| A | **The journal's core:** handles, the running and the committing transaction, commit, revoke, checkpoint, abort | `jbd2.c` | 1,100 | the host, with a small cache of its own that loses power at any write |
| B | **The cache under a journal:** no write in place before the commit, the older bytes, reclaim, the bound on memory, the marks in a buffer | `bcache.c`, `bcache.h`, `writeback.c` | 600 | the host, `bcache_hosttest`, with a journal of ten lines |
| C | **The replay:** three passes, all tags and checksums, CRC-32C, the orphans at mount | `jbd2_recover.c`, `crc32c.c`, `ext2_orphan.c` | 900 | images that Linux and `debugfs` cut and wrote, with `e2fsck -E journal_only` beside it |
| D | **The names on handles:** the 14 entries, the last close, the lock order, create to rename, attributes and ACLs, the orphan list | `ext2_admit.c`, `ext2_names.c`, `ext2_order.c`, `ext2_path.c`, `ext2_acl.c`, `ext2xattr.c` | 900 | the host, with handles that count and refuse one block too many |
| E | **The files on handles:** the batch, write, truncate, `fsync` and `sync` as commits, the data modes | `ext2_file.c`, `ext2_batch.c`, `ext2_sync.c` | 900 | the same |
| F | **Extents:** look-up, insert, split, merge, release, unwritten ones, `fallocate`, `FIEMAP`, `SEEK_HOLE` | `ext4_extents.c`, `ext2_map.c` | 1,500 | images of `mke2fs` and Linux; each tree it writes is read by `debugfs` and `e2fsck` |
| G | **Hashed directories:** search, insert, split, listing with stable positions, the hashes | `ext4_htree.c`, `ext4_hash.c`, `ext2_dir.c` | 900 | the same, with names whose hashes collide |
| H | **Groups, 64 bits, checksums, features:** descriptors of 64 bytes, flexible and uninitialized groups, the table of features | `ext2_super.c`, `ext2_inode.c`, `ext2_meta.c`, `ext2_alloc.c`, `ext2_check.c`, `ext4_csum.c` | 1,100 | the same |
| I | **The rig:** cuts with three replays side by side, Linux as the writer, a disk that loses its cache, cuts inside a replay | `tests/system/ext2cut/`, `tests/system/ext4/` | 1,200 | Linux alone at first: its ext3 and ext4, cut and replayed by `e2fsck` |
| J | **The system around it:** every place that says ext2, `mke2fs` profiles, images, installer, recovery with `tune2fs`, manual pages | `utils/`, `nix/`, `tools/image/`, `tools/flow/`, `krffs/manifests/`, `kernel.c`, `man/` | 700 | guests on ext2, then on each type as it comes |
| K | **The change of the installed volumes** | `tools/lenovo/ext4move/` | 500 | Linux's tools and a volume of the shape of `/data`; needs nothing of ours until the starts in a guest |
| L | **Blocks of 1 and 2 KiB:** the marks at each caller, the strict way | by leave of B, D, E and H, after they have landed | 600 | the cuts of the others on volumes of 1 and 2 KiB. Nothing waits for it |

Each stream also writes its own host test, its own fuzzer and its part of the Readmes. The fuzzer comes with the first function that reads a disk.

**Mounting ext4 read-only comes first of all.** It needs the look-up of F, the descriptors and the table of features of H, and no journal but a clean one. One loop writes both pieces, some 400 lines, right after hour zero, and gives them to F and H to grow.

**Every stream has a second reader:** a loop of another stream, which reads what lands within the hour of its landing. A reads B and B reads A, D and E read each other, C and I, F and G, H and L, J and K. For A to E and K the reader reads for the disk: what is lost if the power goes at this line.

### Where the streams meet

| | Meeting | Needs | Proves |
|---|---|---|---|
| 1 | **ext3 is written** | A, B, C, D, E, I | the cuts, the revokes, a full journal, the races, errors of the disk, shortage of memory |
| 2 | **ext4 is written, no journal** | F, G, H | Linux and `e2fsck` beside ours on the same trees, side by side with meeting 1 |
| 3 | **ext4 with its journal** | 1, 2 | the cuts of meeting 1 on ext4, and the turns with Linux |
| 4 | **The installed system on ext4** | 3, J, K | the nine starts, the walk of the change, the starts of the programs |

### The critical path

Hours are guesses, from the last fix-up: 91,500 lines in the kernel and 39,000 in the tests in 42 hours with five to eight loops, near 300 lines an hour for a loop. The journal's streams are reckoned at a third of that.

**Hour zero 3, the journal's core 10, meeting 1 8, meeting 3 4, meeting 4 4: 29 hours.** Stream A is on it, and after it the faults that meeting 1 finds, which is the least certain figure of all. Splitting the cache (B) from the core (A) took about 6 hours off it. A journal split further would have two loops in one file.

| Loop | Five loops, by hours | Eight loops, by hours |
|---|---|---|
| 1 | C 0-6, D 6-15, G 15-23 | C 0-6, G 6-14, meeting 2 17-21 |
| 2 | I 0-8, B 8-16, meeting 1 16-24 | I 0-8, then runs the cuts |
| 3 | K 0-6, E 6-15, H 15-24 | helps hour zero, ext4 read-only 3-7, H 7-17 |
| 4 | helps hour zero, ext4 read-only 3-7, F 7-17, J 17-24 | K 0-6, F 6-17 |
| 5 | helps hour zero, A 3-13, L 13-19, helps meeting 1 | helps hour zero, A 3-13, meeting 1 13-21 |
| 6 | | helps hour zero, B 3-11, L 12-18 |
| 7 | | D 3-12, helps meeting 1 |
| 8 | | E 3-12, J 12-19 |
| All | meetings 2 and 3 24-29, meeting 4 29-33 | meeting 3 21-25, meeting 4 25-29 |

* **Five loops: about 33 hours. Eight: about 29,** the length of the critical path, so that a ninth would gain nothing. The three more are the Mac's, which run only on the owner's word.
* If the guesses are off by half, it is 50 and 44.
* C, I, K and J need no interface and begin before hour zero has ended.
* After it come the user test, the review, its repairs and the release, as for every milestone, and then the change of the LENOVO.

## The installed volumes

Read on the LENOVO on 24 December: `/data` is partition 6, 137 GiB with 106 used and 24 free, 1.26 of 2.24 million inodes. The root image is a file of 4 GiB on it, 1.1 used. Partition 3, the GNU root, is 48 GiB. Partition 5 and partition 7 are not touched.

### The way: out to the external disk, back onto a new volume

The owner's decision of 25 December: "External disk, use that one to copy and move".

* **Set aside: a change in place.** The tools make it in 12 s on a volume of `/data`'s shape, 710 MiB written, every file the same afterwards. But a cut in the middle leaves the volume in no defined state, and the tools' undo file does not help, since its index is written without a flush (`undo_io.c:469`).

**The new volume is made on the external disk and proven there, and only then moved.** The other form, a new empty volume on the machine that is filled file by file over the network, would leave the machine without its data for as long as that takes, and compare the files only at the end. In this form partition 6 is not written before a whole ext4 volume with every file has been compared, checked by Linux and started in a guest. The move is then a copy of blocks: a cut or a lost network costs one piece, which is sent again.

**What holds for the whole time:**

* **Every start leads to recovery.** Recovery is the menu's saved default from the first step to the last; the menu was made for that (`mkdisk_grub.sh`, "A repair is not one boot"). Recovery starts from its own partition and runs in memory, so it does not need partition 6. The machine's own state is nowhere needed to go on.
* **The Mac keeps the record.** A program there, `volmove`, moves pieces of 64 MiB over ssh and notes each with its sum once it is on the disk and has been read back. When it is started again it goes on after the last noted piece.
* **The Mac stays awake** by `caffeinate`, which ends with the program. An external disk that is unplugged gives an error at the next write; the program stops, says so, and goes on from the record once the disk is back and holds the pieces it should.
* **A lost network or a hung machine** ends the piece under way. The program tries it again for as long as it is let, and reports after four minutes.
* **Nothing is asked of the owner in the middle,** and nothing starts before the owner has said when the machine is free, with the hours below in hand.

### Step by step

| | Step | Its check | If it stops here | The way back |
|---|---|---|---|---|
| 1 | Recovery becomes the saved default and is started. The other partitions stay as they are | recovery answers, its kernel reads ext4, partition 6 is not mounted | the machine is in recovery | the saved default as before, a restart |
| 2 | **Out:** the whole partition 6, free blocks too, to one file on the external disk | the sum of the partition, taken while it is read; a second read of the partition gives the same; the file read back from the external disk gives the same; `e2fsck -fn` of the file is clean; a guest starts from it as in step 6, which proves the way back | partition 6 is not written; goes on at the piece | as step 1 |
| 3 | **The list of the original,** from the image, mounted read-only by Linux in a guest on the Mac: for each name its type, rights, owner, size, times, link text, device numbers, extended attributes and ACLs, flags, holes, SHA-256 of its bytes, and which names are one file | the count of files is the superblock's | made again | as step 1 |
| 4 | **The new volume,** a second file on the external disk of the partition's exact size: `mke2fs -t ext4` with the defaults, 4.5 million inodes (one for 32 KiB), the old label and UUID, the inode tables written out. Linux copies every file from the read-only image (`rsync -aHAXS --numeric-ids`) | step 3's list made from the new volume is the same in every column; `e2fsck -fn` is clean | the new file is made again | as step 1 |
| 5 | **The root image** in it is made new as ext4 in the same way, as `root.ext4`, and takes the place of `root.ext2`, which stays in the first image | its own list, the same; `e2fsck -fn` | the same | as step 1 |
| 6 | **A start in a guest** from the new volume, with our kernel, emulated on the Mac, on a throw-away layer over the file, and with no network at all | the system comes up to the login window, its health checks pass, `/data` is ext4 with its journal | nothing was written, not even to the new file | as step 1 |
| 7 | **In:** the pieces of the new file that hold a used block, to partition 6, in rising order. The first piece, with the superblock, is overwritten with zeros and flushed before any other, and gets its bytes last | each piece read back from the disk after a flush; at the end the whole again, and `e2fsck -fn` in recovery | **partition 6 is not whole.** Its first piece is zeros, so nothing takes it for a volume, old or new. The machine is in recovery; goes on at the piece | step 2's image written back, the same way, some 28 minutes |
| 8 | **A trial start** of the new root image (`bootctl rootimage`), recovery still the saved default | the login window, the health checks, no error in the log, the count of files | a restart leads to recovery | step 2's image, which lacks only what the trial wrote |
| 9 | **The normal start:** the saved default is the system again | as every install's | the fallback on partition 3 | the image lacks what was done since; from here a fault is mended and not undone |

* **Partition 3 goes first,** days before if the machine is free, by the same program and the same steps: 48 GiB, and its loss costs least. Between the two the system on `/data` is as it was. From then on the fallback is an ext4 system that has been started.
* **Before all of it** the release's kernel is in both boot slots, the fallback and recovery. An older kernel refuses ext4.
* **Not kept by a copy of files:** inode numbers, the time of a file's last change of state (`ctime`) and of its birth. Git reads its index again once for it. Whether anything on the volume remembers inode numbers, such as an overlay's `origin` attributes, is searched for in the rehearsal, on a list of the attributes' names alone.

### Time and writes

Measured on 25 December: 256 MiB from the LENOVO to the external disk in 3.1 s, 83 MiB a second with the ssh's start in it; the external disk writes 360 MiB a second. The network sets the pace.

| Part | Minutes |
|---|---:|
| Out, 137 GiB | 28 |
| The second reads and the check | 15 |
| The new volume, 106 GiB in 1.26 million files, on one disk (a guess) | 30 to 60 |
| Both lists and their comparison (a guess) | 20 to 30 |
| Two starts in a guest, emulated (a guess) | 30 |
| In, 106 GiB | 22 |
| Reading back, check, trial and normal start | 15 |

**Some 3 to 3.5 hours for `/data`, and one to 1.5 for partition 3.** The machine is needed for the whole of it. The rehearsal replaces the guesses, and the owner gets the hours before a time is named.

* **It writes 106 GiB once on the LENOVO's disk** for `/data` and what partition 3 holds, and is therefore done once.
* **The rehearsal is on the testing PC, in memory,** with a made-up volume of the same shape: 137 GiB in a sparse file, 1.26 million files with links, holes, ACLs and attributes, and 13 GiB of data, which is what memory has room for. All nine steps run in a guest whose disk loses its power at each write of step 7, whose network goes away in each step that uses it, and whose copy disk fails. `volmove` runs there as it will run on the Mac. No byte of the owner's goes there.

### The copy

* **It stays** on the external disk, in a dated directory of its own among the backups, until the owner says otherwise. No sweep touches it.
* **Only programs read it,** to copy and to compare. Nobody opens a file of it, no list of names leaves its directory, and nothing of it goes to the testing PC.
* **The files never lie loose there.** That file system ignores owners and rights, so they stay inside the images of the volumes.
* **Room:** two files of at most 137 GiB and partition 3's two of at most 48, of 696 GiB free.

### The root image

It is a journal upon a journal. Its flush becomes an `fsync` of a file, which commits `/data`'s journal; the order holds, at a cost. The start of the desktop is measured with it in a guest at meeting 4. If it shows, the image goes without a journal of its own, in the strict way.

A new installation is made as ext4 by the installer.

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
| The installer and the release | six mounts in `utils/rach2-install`, two in `tools/flow/nixstage.sh`, one in `tools/lenovo/debian-ref/bootpart.sh` |

**Comparing the type is the quieter fault,** since nothing is refused:

* The kernel has 13 comparisons with `vfs_ext2_type`: the page cache, the lookup of names, the overlay, which would refuse its layers, and `syscall_fs.c` and `syscall_proc.c`. Hour zero makes them one function.
* `init` (`utils/init.c:4305`) and `bootctl` (`utils/bootctl.c:2340`) send a volume with errors to recovery's `e2fsck`. An ext4 volume with errors would never be checked.
* `rach2-steam`, `crysis.sh` and `bootpart.sh` look for `ext2` in `/proc/mounts`.

The search is made again at meeting 4 and before the first volume changes.

## The proof

No proof of the first draft is dropped. They run sooner because they run side by side, in memory, on volumes of 64 to 512 MiB, and because each fault is forced and not waited for. None runs twice on the same code.

| What | How |
|---|---|
| Cuts of our writes | at each write three copies of the disk: Rach2 mounts one, `e2fsck -E journal_only` replays one, and Linux mounts one at a sample of the cuts. The same files, the same bytes, `e2fsck -fn` clean on each |
| What a cut may take | one rule in place of a list for each call: with a numbered log of the calls, everything up to some call is there and nothing after it, and everything that was synced is there |
| Cuts of Linux's writes | Linux 6.12 runs the loads on the recorded disk; Rach2 replays each cut |
| A cut during the replay | each write of a replay is cut too, and the next replay ends in the same volume |
| A start after a cut | the nine starts; and on the installed system in a guest with all three volumes on ext4, a journal to replay on each in turn and on all at once. The GNU root mounts inside NixOS, and a volume with its error bit set is sent to `e2fsck` |
| A disk that loses its cache | the writes since the last flush are dropped in part and in another order |
| Revokes | a directory's block is freed, given to a file and filled before the next commit, then the cut: the file's data stays |
| The journal's edges | a full journal, its wrap, the largest transaction, 64-bit tags, each checksum version, a damaged block of each kind |
| Races and locks | the lock checker's kernel over every load; each new protection forced once with it and once without, on x86-64 and i686; the deadlock of a node lock inside a handle forced for each of the 14 entries and the four other ways |
| A hostile disk | each stream's fuzzer from its first day, with right checksums; at each meeting 60 s for each part; and one volume for each bound of "A disk nobody trusts", made by hand to break it |
| Errors of the disk | a failed write in the journal, in place and in the data |
| Memory | a commit under shortage: what may not be written in place is bounded by a quarter of the journal, and reclaim passes over it |
| Volumes without a journal | the 6,010 cuts of today, after hour zero and at the end, since the split moved their code |
| The change of the volumes | the rehearsal on a made-up volume of the shape of `/data`: all nine steps, the power lost at each write of step 7 and of the way back, the network lost in each step that uses it, the external disk lost, a wrong byte in a piece, a partition that changed after step 2; each time `volmove` goes on or refuses, and the lists are the same at the end |
| What it costs | the starts, `names-scale.c`, an `fsync` beside a copy, the writes of a start of Steam, in the guest and once on the LENOVO |

**The LENOVO's disk sees none of the cuts.** It gets the trial start, the starts of the programs, the counts of writes, and the change itself.

## What can go wrong

* **A deadlock between a node's lock and a commit,** see the order of locks. This is the fault most likely to be found late, so the lock checker has the handle from hour zero.
* **A call that reserves too few blocks.** Each handle counts, and the tests' kernel stops at the first that passes its reserve. The Readme has a table of each call's largest.
* **A block written in place before its commit.** One place in the cache sends blocks to the disk, and it asks the journal. A missed case stops the tests' kernel.
* **Streams that do not fit together.** The interfaces are the manager's; a change to one is made by the manager in one commit that builds with every stream.
* **A split that breaks today's order.** It is made by moving whole functions, with no line changed, and the cuts of today run on it.
* **Two journals fill at once,** the image's and `/data`'s. The inner commit waits for the outer and never the other way round. The case is forced.
* **`/data` changes between the copy and the writing.** It is not mounted from step 1 to step 7, and `volmove` reads the partition's sum again before it writes the first piece.

## Left out

* Fast commits, a journal on another device, quotas, encryption, verity, case folding, inline data, clusters of blocks.
* Growing a mounted volume, and defragmentation.
* Taking out today's order for volumes without a journal. It is as safe as what would replace it, and the way to ext4 does not need it.

## What approval covers

* The milestone as it stands, with one review and one release at its end.
* `data=ordered` as the default.
* The change of the LENOVO's three volumes after the release, out to the external disk and back as above, partition 3 first, at a time the owner names.
* ext4 for new installations.
* Whether the Mac's three loops run.
