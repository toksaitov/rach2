# 95 ext3 and ext4: the plan

Two milestones in one stack on the branch `milestone/95-ext4`: 95 is ext3, the journal; 96 is ext4, the format that Linux systems make today. Drafted on 24 December 2026, for approval. Nothing is built.

The journal is the cure for the order of writes that [writes.md](../94-big-lock/writes.md), chapter 1, asks for. That chapter proposed it "in ext3's form"; this plan takes the form whole, in Linux's own format, so that each volume can be read, repaired and written by Linux and by Rach2 in turn. A line of Linux below is of 6.12.115, a line of ours of master aa7334cee3.

## Goal

* **A power cut leaves a volume as it was at one moment,** a few seconds back at most, with everything that `fsync` promised. The next mount needs no check of the whole volume: it replays the journal.
* **Disks go both ways.** A disk that Linux made as ext3 or ext4 mounts and is written on Rach2; what Rach2 wrote, Linux's kernel mounts and its `e2fsck` finds clean. That holds after a clean unmount and after a pulled plug.
* **Programs wait less.** `rename`, `unlink` and `rmdir` of linked files no longer wait for the disk in the call. Steam's start has 0.64 s of disk in it today ([starts-beside-linux.md](../94-big-lock/starts-beside-linux.md)); how much of it goes is measured, not promised.

### Done, in figures

* 95: the installed system runs on ext3 volumes. At every write of the load `runtime` of ext2cut, 6,000 cuts or more, the volume mounts, the replay by Rach2 and the replay by `e2fsck` give the same files and the same metadata, and `e2fsck -fn` is clean after either.
* 95: a commit of git after `git gc` survives every cut. Today 24 of 3,680 cuts lose it. A program that syncs one of its files and not the others it names gets what Linux's ext3 gives it, by the same case run on both.
* 95: a mount after a cut takes under a second on a volume with 200,000 files in the guest. Ours took 559 ms with its check there, and Linux 94 ms with 9 MiB of journal.
* 96: a volume that the current `mke2fs -t ext4` makes, with its default features, is mounted writable, passes the same cuts, and is clean by Linux's `e2fsck` after ours, and by ours after Linux.
* Both: no start of the six programs is slower than on 7c843e1bb7, and `names-scale.c` shows `rename`, `unlink` and `rmdir` within twice Linux's ext4.

## What is there

* **The driver.** `ext2.c`, `ext2_alloc.c`, `ext2_batch.c`, `ext2_check.c`, `ext2_dir.c`, `ext2_file.c`, `ext2_acl.c` and `ext2xattr.c`, 17,000 lines, over the block cache, `bcache.c`, 6,300. It knows `filetype`, `sparse_super`, `large_file` and `extra_isize`. A volume with a journal that needs replay, extents, 64-bit numbers or flexible groups is refused; one with `has_journal` that was unmounted cleanly mounts as ext2, and its journal is neither read nor written, as Linux's ext2 driver does it.
* **Its order of writes.** 3,531 lines in 151 functions, eight sets of rules, told block by block by each call. They took 15 repairs since 1 December.
* **The tools.** e2fsprogs 1.47.4 is built for Rach2: `mke2fs`, `e2fsck`, `tune2fs`, `resize2fs`, `dumpe2fs`, `debugfs`. They know the whole format already. The recovery system runs `e2fsck`.
* **The proof.** ext2cut records every write and flush of a load and mounts the disk as it stood after each. `ext2stop`, 11,600 lines of host rows and a fuzzer stand beside it.
* **What does not matter here.** GRUB's images read FAT alone, and the kernel and the recovery system lie on FAT, so nothing in what boots reads ext3 or ext4.
* **What is missing.** The kernel has no CRC-32C, which ext4's metadata and the newer journals carry, and block numbers in the driver are 32 bits.

## Design

### One driver, three names, and a journal beside it

As in Linux, where `fs/ext4` serves ext2, ext3 and ext4 (`super.c:150`), the driver is one and is registered as `ext2`, `ext3` and `ext4`. The name says which features a mount accepts: an ext4 volume mounted as `ext3` is refused with the features named. The boot path and `mount` without a type choose by the superblock. A volume with a journal mounted as `ext2` is what it is on Linux: the journal is left alone, and after a cut the mount is refused.

The journal is a layer of its own, `rach2/sys/fs/jbd2.c` with `jbd2.h` and `jbd2_recover.c`, that knows blocks and transactions and nothing of inodes, as `fs/jbd2` is. The names of its operations are Linux's, so that a reader can hold the two side by side; the code is ours.

### The journal

| Part | Ours | Linux |
|---|---|---|
| A call that changes metadata | opens a handle with the number of blocks it may change; its blocks join the running transaction; closes the handle | `start_this_handle`, `transaction.c:316` |
| The commit | every 5 s, at an `fsync`, or when the transaction reaches a quarter of the journal: file data, then the blocks and the revokes to the journal, a flush, the commit block with a flush | `jbd2_journal_commit_transaction`, `commit.c:348` |
| A block changed again while it is being committed | the commit keeps the older bytes. The cache has older images of a block today; that part stays | `do_get_write_access` |
| Writing in place | only after the commit, by the flusher, and then the journal's tail moves | `checkpoint.c` |
| A block freed | is given out again only after the commit; a block of metadata that is freed gets a revoke record, so that a replay does not write it over a file's new data | `ext4/mballoc.c`, `revoke.c:326` |
| A file that is open and has no name, a truncation cut in half | the orphan list in the superblock, ended at the next mount | `ext4/orphan.c:101` |
| Replay | three passes: find the end, gather the revokes, write | `do_one_pass`, `recovery.c:489` |
| A write error in the journal | the journal is aborted, the mount goes read-only, and nothing more is written in place | `jbd2_journal_abort` |

**The formats read and written:** journal superblock version 2, revokes, 64-bit tags, checksums version 2 and 3, and the older commit checksum. A journal on another device, asynchronous commits and Linux's fast commits are not written. A volume whose journal needs a replay that uses one of the three is refused with the reason, never half replayed; `e2fsck` replays it.

**A read-only mount replays too,** as on Linux, unless the device itself is read-only; `noload` leaves the journal alone. This changes today's rule that such a mount writes nothing, and the recovery system's look at a volume must therefore say `noload`.

### The three data modes, and the one we use

| Mode | A file's new data | After a cut | Cost |
|---|---|---|---|
| `data=ordered` | on the disk before the commit that names its blocks | a file never shows another file's old bytes | one write |
| `data=writeback` | whenever the flusher comes | a file may show old bytes of the disk | the least |
| `data=journal` | through the journal | data and names of one moment | each byte twice |

**All three are built, and `data=ordered` is the default, Linux's own.** `writeback` shows one account's deleted bytes in another's file after a cut, which today's driver never does, so it is for scratch volumes. `journal` writes each byte twice, which wears an SSD twice as fast and halves the speed of a copy. It costs little to build beside the others, and a volume that carries it as its default must mount.

**The known price of `ordered`** is that one program's `fsync` waits for the new data of every other file in the transaction: on ext3 a browser stood still beside a large copy. ext4 cured it by choosing a file's blocks only when the data goes out, so that data nobody synced is in no transaction. Our batch chooses them at the write. So 95 measures an `fsync` beside a copy of 4 GiB, and the later choice of blocks is a task of the stack, in 96, where the extents make it cheap. Should 95 show an `fsync` that waits longer than on 7c843e1bb7, that task moves in front of the installed volumes' change.

A file replaced by a rename keeps either its old or its new contents. In `ordered` that follows by itself; once blocks are chosen late, the rename writes the new file's data first, as `ext4_alloc_da_blocks` does (`namei.c:3878`).

### ext4's format

| Feature | In 96 | Why |
|---|---|---|
| `extent`, unwritten extents with them | read and written | every ext4 volume; one record for up to 128 MiB; `fallocate` without writing zeros |
| `64bit` | read and written | the default of `mke2fs`; the block numbers in the driver become 64 bits, on i686 too |
| `flex_bg`, `uninit_bg`, `huge_file`, `dir_nlink`, `extra_isize` | read and written | the default |
| `metadata_csum`, `metadata_csum_seed`, `orphan_file` | read and written | the default of e2fsprogs 1.47; a wrong checksum is an error by the policy that `errors=` sets |
| `dir_index` | read and written, all of Linux's hashes | the default for ext3 as well; until then the driver clears a directory's index flag at a change, as Linux's ext2 does. Large directories are searched by a scan today |
| `ea_inode`, `inline_data`, `large_dir`, `meta_bg`, `mmp`, `bigalloc`, `quota`, `project`, `verity`, `casefold`, `encrypt` | not written | no default of `mke2fs`. Each is refused or mounted read-only as its flag asks, and the log names it |

**Volumes with blocks of 1 or 2 KiB stay read-only,** as today, since the cache's block is 4 KiB. `mke2fs` makes such volumes below 512 MiB. A replay of their journal is done.

### What becomes of the old order of writes

A volume with a journal uses none of the eight sets of rules. A volume without one, an ext2 stick, still needs an order. For the whole stack the present code stays for it, untouched and covered by its tests.

It goes in the last task, once no installed volume uses it: a volume without a journal is then written in the strict way that `sync` mounts have (`ext2_em_strict`), or in Linux's, which keeps no order and leaves the rest to `e2fsck`. **The recommendation is strict, with its cost on a stick measured first.** If a copy to an ext2 stick is more than a third slower, the old rules stay one release longer and the figures go into the next plan.

## The installed volumes

The LENOVO has three ext2 volumes of ours: partition 3 with the GNU root, partition 6, `/data`, with the store and the homes, and `/data/nixos/root.ext2`, the root image on `/data`.

1. **First the readers.** The kernel with replay goes into both boot slots, the fallback system and the recovery system, on ext2 volumes as they are. An older kernel refuses a volume that needs a replay, so no volume gets a journal while one of the four could be asked to boot from it. This is the install of the stack, and it changes no volume.
2. **Then the journal, in place.** From the recovery system: `e2fsck -fn`, `tune2fs -j`, `e2fsck -fn`. `tune2fs` writes the journal's own blocks and the superblock and moves no file. The sizes are its defaults: 128 MiB for a volume of 16 to 32 GiB, 256 MiB up to 64 GiB, 1 GiB from 128 GiB. For `/data` the plan gives 256 MiB, so that it does not take room from the homes. Partition 3 goes first, a trial start from it, then the root image, then `/data`.
3. **The way back** is `tune2fs -O ^has_journal` after a clean unmount. The volume is then the ext2 it was, with every file written meanwhile. No step formats a volume, and none writes over a file.
4. **ext4 is not turned on in place.** `tune2fs -O extents` would leave the old files as they are and could not be taken back. A volume becomes ext4 when it is next made: by the installer, from 96 on the default for a new installation, and on the LENOVO at a clean install, if one is ever ordered. Until then its volumes stay ext3, with all that a cut needs.

**The root image is a journal upon a journal.** Its flushes become an `fsync` of the image file, which commits `/data`'s journal; the order holds. What the image's journal and its blocks hold is data to `/data`, so it goes out twice and not four times, and each inner commit costs an outer one. The cost is measured on the start of the desktop before step 2 goes on to `/data`. If it shows, the image goes without a journal of its own and is written strict, and the next clean install gives the root a partition.

Before step 2 the sign-ins and the homes are copied as before every install.

### Every place that says ext2

By the rule above, a mount of an installed volume that names `ext2` works until the first cut and then refuses the volume, and the machine does not start. So all of them choose by the superblock before step 2. Read at aa7334cee3, these name the type:

| Volume | Where |
|---|---|
| `/data` and the root image, at boot | the kernel mounts both itself, by `vfs_ext2_type`: `ext2_root_mount` and `init_root_image`, `rach2/kernel.c:2869` and `:3525` |
| The installed root in NixOS's fstab | `nix/system/rach2.nix:39` |
| The GNU root, partition 3, from NixOS | `nix/apps/gnu/default.nix:68`, `nix/network/nm-import.nix:70`, `tools/flow/network-trial.py:87` |
| The GNU root as the fallback: its own root and `/data` | the fstab in `krffs/manifests/os-real-gnu.manifest:141` and `rach2-metal-disk.manifest:177`; `init`, whose type `auto` means ext2 alone (`utils/init.c:3875`) |
| The menu's lines of both slots | `rach2.rootfstype=ext2`, `tools/image/mkdisk_grub.sh:186`. The word stays valid and names the driver, so that no line of an installed menu has to change |
| Recovery | `init` mounts the volume of a root image to check the image, `utils/init.c:2054` |
| The installer and the release | six mounts in `utils/rach2-install`, two in `tools/flow/nixstage.sh`, one in `tools/lenovo/debian-ref/bootpart.sh` |

**Comparing the type is the quieter fault,** since nothing is refused. These places ask whether a mount is `ext2` and would take an ext3 volume for something else:

* The kernel, 13 comparisons with `vfs_ext2_type`: the page cache (`filecache.c`), the lookup of names (`dcache.c`), the overlay, which would refuse its layers, and `syscall_fs.c` and `syscall_proc.c`. They become one question, whether the driver is this one, asked in one function.
* `init` (`utils/init.c:4305`) and `bootctl` (`utils/bootctl.c:2340`), which send a volume with errors to recovery's `e2fsck`. An ext3 volume with errors would never be checked. They read the journal's recovery flag beside the valid bit too.
* `rach2-steam`, `crysis.sh` and `bootpart.sh`, which look for `ext2` in `/proc/mounts`.

The search is made again on the stack's branch before step 2, the tests among it, since the code moves until then.

## The proof

Every load is short, on a disk in memory, once per kernel. "Both ways" is the rule of each row: Rach2 after Linux, and Linux after Rach2.

| What | How |
|---|---|
| Cuts of our writes | ext2cut's loads on an ext3, then an ext4 volume. At each write, three copies of the disk: one is mounted by Rach2, one replayed by `e2fsck -E journal_only`, one mounted by Linux in a guest at a sample of the cuts. The three hold the same files with the same bytes; `e2fsck -fn` is clean on each |
| What a cut may take | the state is that of one moment: with a numbered log of the calls, everything up to some call is there and nothing after it, and everything that was synced is there. One rule in place of a list for each call |
| Cuts of Linux's writes | the same loads run by Linux 6.12 on the recorded disk; Rach2 replays each cut and `e2fsck -fn` is clean |
| A start after a cut | an installed system in a guest with all three volumes on ext3: the plug is pulled while partition 3, the root image and `/data` each have a journal to replay, one at a time and then all at once. NixOS starts, the fallback starts, and recovery checks each volume. The GNU root mounts inside NixOS, and a volume with its error bit set is sent to `e2fsck` |
| A cut during the replay | each write of a replay is cut too, and the next replay ends in the same volume |
| A disk that loses its cache | the writes since the last flush are dropped in part and in another order, which only correct flushes survive; the checker of ext2cut has the log for it |
| Revokes | a directory's block freed, given to a file and filled before the next commit, then a cut: the file's data stays |
| The journal's edges | a full journal, its wrap, a transaction as large as it may be, 64-bit tags, each checksum version, a damaged block of each kind |
| Races | the lock checker's kernel over the loads; each new protection forced once with it and once without, on x86-64 and i686 |
| Damaged volumes | the fuzzer over the journal, the extents, the hashed directories and the group descriptors, 60 s for each part |
| Errors of the disk | a failed write in the journal, in place and in the data: the mount goes read-only and nothing newer than the last commit is in place |
| Memory | a commit under memory shortage: what cannot be written in place before the commit is bounded by a quarter of the journal, and reclaim passes over it |
| What it costs | the starts, `names-scale.c`, an `fsync` beside a copy, the writes of a start of Steam, on the guest and once on the LENOVO |

**The disk of the LENOVO sees none of the cuts.** On it run the trial start, the starts of the programs, the counts of writes, and `e2fsck -fn` before and after each volume's change.

## Tasks

Each closes with its proof, its part of the Readmes and its man pages. The numbers in brackets are lines of kernel code, guesses by the size of the same part of Linux and of ours.

### 95: ext3

| | Task | Files | Waits for |
|---|---|---|---|
| 95-1 | **The replay** [900]: journal superblock, the three passes, checksums, CRC-32C, the orphan list at mount, `noload`, the choice of the type by the superblock for the kernel's own mounts too, and one question in place of the 13 comparisons with `vfs_ext2_type`. A volume that Linux left after a cut mounts; ours are ext2 still | `jbd2_recover.c`, `jbd2.h`, `ext2.c`, a CRC file, `kernel.c`, `vfs.c`, the files of the comparisons | - |
| 95-2 | **The checker:** ext2cut with three replays side by side, the rule of one moment, Linux as the writer, cuts within a replay | `tests/`, `tools/` | - |
| 95-3 | **Transactions** [1,600]: handles, the running and the committing transaction, the older images, commit, revoke, checkpoint, abort, the bound on memory; in the cache one state "not in place before its commit", which victims, flusher and reclaim respect | `jbd2.c`, `bcache.c`, `writeback.c` | 95-1 for the format alone |
| 95-4 | **The driver on handles** [1,500]: every change of names, inodes, bitmaps, blocks and attributes reserves and joins; the orphan list; `fsync` and `sync` as commits; frees kept until the commit. The table of each call and its reserve goes into the Readme | the `ext2*.c` files | 95-3 |
| 95-5 | **The data modes** [400]: `ordered`, then `writeback` and `journal`; `commit=`, the volume's own default, `/proc/mounts`; an `fsync` beside a copy measured | `ext2_file.c`, `ext2_batch.c`, `jbd2.c` | 95-4 |
| 95-6 | **The tools and the system:** `mke2fs` profiles, the image builders, the installer, recovery with `noload` and replay, `e2fsck.conf`, the boot's check left out after a replay, the steps for the installed volumes with their way back, walked in a guest with a cut at each write; every mount and comparison of "Every place that says ext2", but for the kernel's, which are 95-1's | `tools/image/`, `tools/flow/`, `nix/`, `utils/`, `krffs/manifests/`, `vendor/gnu/apps/`, `vendor/e2fsprogs/` | 95-1; its walk 95-5 |

**Checkpoint slice:** `runtime` with the three replays, Linux as the writer, the cut within a replay, revokes, and the start after a cut of each of the three volumes.

### 96: ext4

| | Task | Files | Waits for |
|---|---|---|---|
| 96-1 | **64-bit numbers, flexible and uninitialized groups** [600], the group descriptor of 64 bytes | all of the driver, `ext2_alloc.c` first | 95-4 |
| 96-2 | **Checksums** [500] of superblock, groups, bitmaps, inodes, directories, attributes and extents, the seed, the orphan file | each file's load and store | 96-1 |
| 96-3 | **Extents** [1,500]: look-up, insert, split, merge, truncate, unwritten extents, `fallocate` with punch and zero range, `FIEMAP`, `SEEK_HOLE` | `ext4_extents.c`, `ext2_file.c` | 95-4, 96-1 |
| 96-4 | **Hashed directories** [900]: search, insert, split, the listing in hash order with stable positions, the hashes of Linux | `ext4_htree.c`, `ext2_dir.c` | 95-4 |
| 96-5 | **Blocks chosen when the data goes out** [900]: a reservation at the write, one run for a file, the rename that writes first | `ext2_batch.c`, `ext2_alloc.c` | 96-3 |
| 96-6 | **ext4 as the installer's default,** `resize2fs` and the growth of a new root, the images | `tools/image/`, `nix/`, `utils/` | 96-2 to 96-4 |
| 96-7 | **The old order out** [-3,500], by the measurement above | `bcache.c`, the `ext2*.c` files | the installed volumes have journals |

**Checkpoint slice:** a volume of `mke2fs -t ext4` with its defaults, written by each side in turn five times over the same tree, the cuts of `runtime` on it, a file of 1 TiB with holes, a directory of 200,000 names.

96-7 waits for step 2 on the LENOVO, so it is the first task after the stack's release and not a part of it.

### Order and time

95-1 and 95-2 begin at once, side by side, and 95-6 with them. 95-3, 95-4 and 95-5 follow one another; they are the length of 95. In 96 the checksums, the extents and the directories go side by side after 96-1.

| | Loops at once | Hours, a guess |
|---|---:|---:|
| 95 | 3 | 20 to 30 |
| 96 | 3 to 4 | 15 to 25 |
| The end: user test, review, repairs, release | | as every stack's |

The base of the guess: during the last fix-up 91,500 lines went into the kernel in 42 hours with five to eight loops, some 300 lines an hour for each loop with their proofs. The journal is slower work than that, since its three middle tasks touch the same code and each must be read by a second loop for the disk. So the figure for 95 is three times what its lines alone would take.

## What can go wrong

* **A call that reserves too few blocks** stops the journal in the middle of a change. Each handle counts what it used; the tests' kernel stops at the first that passes its reserve, and the table in the Readme has each call's largest.
* **A lock held across a commit's wait.** A handle is opened before any node's lock, as Linux does it, and the lock checker learns the handle as a lock.
* **The cache writes a block before its commit.** The one new state is tested at the single place where the cache sends a block to the disk, so a missed case stops the tests' kernel and never reaches a disk silently.
* **Two journals fill at once,** the image's and `/data`'s. The inner commit waits for the outer; the outer never waits for the inner. The case is forced.
* **A fault found after the volumes changed.** The way back takes a clean unmount and a minute from recovery, and the older kernel then reads the volume as ext2.

## Left out

* Fast commits, a journal on another device, quotas, encryption, verity, case folding, inline data and clusters of blocks.
* Growing a mounted volume, and defragmentation.
* The conversion of a volume in place to ext4.
* Blocks smaller than 4 KiB for writing.

## What approval covers

* The two milestones in this order and as one stack, with the checkpoint slices and one release at the end.
* `data=ordered` as the default.
* The change of the LENOVO's three volumes to ext3 in place, after the release, in the four steps above.
* ext4 for new installations only.
