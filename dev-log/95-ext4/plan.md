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
| K | **The change of the installed volumes** | `tools/lenovo/ext4move/` | 500 | Linux's tools and a volume of the shape of `/data`; needs nothing of ours |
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

### Three ways for /data

| | Time | If it fails in the middle | The way back |
|---|---|---|---|
| 1. The tools change it on the machine | the change itself was 12 s, below | the volume is in no defined state. The tools' undo file does not help after a cut: its index is written without a flush (`undo_io.c:469`), so the disk may have the change and not the old block | the whole copy, 106 GiB back |
| 2. A new volume and a copy back | 106 GiB out and back over the network with 1.26 million files, hours | an empty or half full volume until it ends | the whole copy; hard links, attributes and times all depend on the copying program |
| 3. **The tools change the copy, and the machine gets only the blocks that differ** | the copy out, 12 s, some 710 MiB back | the same blocks are written again, as often as needed, and the end is the same | the old bytes of the same blocks, 710 MiB, until the volume is first written |

**The recommendation is the third.** The work of the tools happens on a copy, where Linux mounts it, `e2fsck` checks it and every file is compared before the machine is touched at all. What the machine then does is to write a list of blocks. That cannot half succeed: a cut in the middle is mended by writing the list again from its start.

**Measured on 24 December,** on the testing PC in memory, with Linux's e2fsprogs 1.47.2, on a volume made as the installer makes `/data`: 137 GiB, 2.24 million inodes, 1.26 million of them used, 13 GiB of data.

| Step | Time |
|---|---:|
| `e2fsck -fy -D -E bmap2extent`: every file on extents, directories hashed | 3.9 s |
| `resize2fs -b`: 64 bits | 0.9 s |
| `e2fsck -fy` | 0.9 s |
| `tune2fs -O metadata_csum,metadata_csum_seed` | 2.8 s |
| `tune2fs -O has_journal,orphan_file -J size=256` | 0.8 s |

* 181,814 blocks differed at the end, 710 MiB in 4,424 runs. `/data` has eight times the data, but the blocks that change are its tables, directories and maps, which follow the number of files.
* **`orphan_file` leaves one wrong count,** 8 sectors in its own inode, which `e2fsck -fn` reports. `e2fsck -fy` afterwards mends it, and the check is then clean. So the last step is always that.
* On a volume with a tenth of the files, 120,002 of them, everything was the same before and after by Linux's mount: names, rights, owners, times, links, attributes and every byte.
* Not measured: the copy over the network, and the same steps on the external disk.

### The way, step by step

1. **The readers first.** The release puts the new kernel into both boot slots, the fallback and recovery, with every volume still ext2. An older kernel refuses ext4, so nothing changes while one of them could be asked to start from it.
2. **The copy.** From recovery, with nothing mounted: every used block of the volume goes to the external disk on the Mac. It never goes to the testing PC, since it holds the homes. A first round may run days before; the last sends only what differs, by a sum for each MiB, so that the machine is out of use for the shorter time. The copy is compared whole and is kept.
3. **The change of the copy,** on a second copy beside it, with the five steps above. Then `e2fsck -fn`, a mount by Linux in a guest on the Mac, and every file compared with the first copy. Then the same volume in a guest with our kernel.
4. **The list:** the blocks that differ, with their new bytes, their old bytes, and the sum of the whole volume before and after.
5. **The writing,** from recovery. The menu's default is recovery until the end. The tool, `volpatch`, first reads the volume and compares its sum: a volume that is not the one that was copied is refused. It writes the list, flushes, reads the volume whole again and compares the second sum. After a cut the machine is in recovery, and the same command runs again.
6. **The look before the first start:** `e2fsck -fn` and a read-only mount by the new kernel, names and sizes compared with the copy. Until now `volpatch` takes everything back.
7. **The first start** with `/data` written. From here the way back is the copy, which lacks what was done since. That is why steps 3 and 6 come before it.

### The order of the three

1. **Partition 3** first, by the same steps. It is the volume whose loss costs least. It could be made new as our own build, but it holds the fallback's accounts, keys and network, which would have to be carried over; the same way for all three volumes is one way to prove.
2. **The root image:** a copy of the file beside the old one, 4 GiB of the 24 free, changed in a guest as above, and named in the menu for one start (`bootctl rootimage`). The old file stays.
3. **`/data`** last, with partition 3 and the root image already proven.

A new installation is made as ext4 by the installer.

**The root image is a journal upon a journal.** Its flush becomes an `fsync` of a file, which commits `/data`'s journal; the order holds, at a cost. The start of the desktop is measured with it in a guest at meeting 4. If it shows, the image goes without a journal of its own, in the strict way.

### Every place that says ext2

A mount of an installed volume that names `ext2` is refused once the volume is ext4, and the machine does not start. So all of them choose by the superblock before step 2. Read at aa7334cee3, these name the type:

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
| The change of the volumes | on a volume of the shape of `/data` in a guest: `volpatch` cut at each write and run again; the way back cut at each write; a volume changed since the copy refused; a list with a wrong byte refused |
| What it costs | the starts, `names-scale.c`, an `fsync` beside a copy, the writes of a start of Steam, in the guest and once on the LENOVO |

**The LENOVO's disk sees none of the cuts.** It gets the trial start, the starts of the programs, the counts of writes, and the change itself.

## What can go wrong

* **A deadlock between a node's lock and a commit,** see the order of locks. This is the fault most likely to be found late, so the lock checker has the handle from hour zero.
* **A call that reserves too few blocks.** Each handle counts, and the tests' kernel stops at the first that passes its reserve. The Readme has a table of each call's largest.
* **A block written in place before its commit.** One place in the cache sends blocks to the disk, and it asks the journal. A missed case stops the tests' kernel.
* **Streams that do not fit together.** The interfaces are the manager's; a change to one is made by the manager in one commit that builds with every stream.
* **A split that breaks today's order.** It is made by moving whole functions, with no line changed, and the cuts of today run on it.
* **Two journals fill at once,** the image's and `/data`'s. The inner commit waits for the outer and never the other way round. The case is forced.
* **`/data` changes between the copy and the writing.** `volpatch` refuses it by the sum.

## Left out

* Fast commits, a journal on another device, quotas, encryption, verity, case folding, inline data, clusters of blocks.
* Growing a mounted volume, and defragmentation.
* Taking out today's order for volumes without a journal. It is as safe as what would replace it, and the way to ext4 does not need it.

## What approval covers

* The milestone as it stands, with one review and one release at its end.
* `data=ordered` as the default.
* The change of the LENOVO's three volumes after the release, by the third way and in the order above, with a whole copy of each on the external disk first.
* ext4 for new installations.
* Whether the Mac's three loops run.
