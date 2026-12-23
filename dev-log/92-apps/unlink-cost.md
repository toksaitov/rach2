# What the kernel does at each name made and removed

[Issue #6877](https://github.com/toksaitov/rach2/issues/6877) asked what the kernel does for a quarter of a millisecond at each removed file, when nothing else runs and the disk's flush is free, and what of it can go with every write and its order left as they are. The work is Steam's: its container program copies a runtime of some 9,000 names by hard links at each start and removes the copy of the start before.

The load has had more words since, and the same calls are measured on the seventh system and after it in [changes.md](../94-big-lock/changes.md).

## Result

* A removal costs one write of the directory's block, for which the call waits. Handing that write to the disk is 6 in 10 of the kernel's samples in it, and the rest is spread over functions of at most 3 in 100 each. Linux writes nothing in the call and takes 4.5 to 8.5 us, where Rach2 takes 160 to 290.
* Two changes on `later/kept-path` take work of the processor away and no write. Making the copy takes 28 in 100 less time, and removing it 7 to 13 in 100 less of the processor's. A call that only reads by a deep directory's descriptor gains most: task 6882 measured 1.0 to 2.4 us for an `openat` or `fstatat` 14 levels down, from 10 to 11 ([relative-names.md](relative-names.md)).
* The one removal that waits alone, of the loader `ld-2.31.so`, writes every directory block that went dirty since the last `link`: 5,849 writes and 473 flushes. It needs only a few of them. That changes what a power cut finds, so it is left for the next release.
* The repair of that wait on `later/needless-waits`, fd3a03f1e, saves 373 of the flushes and spends 1.9 s of the processor. It should not be installed as it is.

## How it was measured

[`treecost.c`](unlink-cost/treecost.c) is the init of a guest with an ext2 disk of 2 GiB with the features of an installed volume. It makes 6,602 files, 1,252 directories and 1,528 symbolic links below a path as deep as Steam's, and then in one thread makes a copy of that tree by `link`, `mkdir` and `symlink` and removes it. [`run.sh`](unlink-cost/run.sh) boots it under KVM with 4 processors, their memory given at the start, and QEMU's `cache=unsafe`, with which a flush costs nothing. [`medians.py`](unlink-cost/medians.py) gives the medians, and [`where.py`](unlink-cost/where.py) the functions where the samples fell. Linux is NixOS's 6.18.67 with its ext4 driver and no journal, as in [rename-wait.md](rename-wait.md), in the same guest on the same disk.

The testing host was busy with other work, and the same kernel's removal took from 1.9 to 4.0 s for all the names at different times. So two kernels are compared only where they ran in turn, and figures of different tables are not.

## Where the time goes

A removal, of 870 samples on 72c024d67 before the changes:

| Part | Share |
| --- | --- |
| Handing the write to the virtio disk, which leaves the guest | 47% (61% with a SATA disk) |
| The path of the directory whose descriptor `unlinkat` was given, walked to the root (`ext2_path`) | 12% |
| ext2's own work on the entry and the inode | 8% |
| The request's bookkeeping, locks, the sleep and the wake | the rest |

In a tmpfs, where nothing is written, an `unlink` takes 1.1 us.

The calls that make the copy, in us each:

| Call | Rach2, 72c024d67 | Linux |
| --- | --- | --- |
| `link` | 17 to 28 | 35 to 44 |
| `mkdir` | 13 to 19 | 21 to 232 |
| `symlink` | 17 to 30 | 67 to 134 |
| `open` that creates | 28 | 125 |

So making was already faster on Rach2 than on Linux. The guest makes only the calls that change names. By the manager's reading of the LENOVO's trace on #6877, seven tenths of the time there goes to opening, `stat` and closing the files to copy, which is not in these figures. Some 40 in 100 of the samples in a `link` were in reading the directory's last block, three times for each new name: once to find that the name is absent, once more under the lock, and once to find room.

## The changes

Each is a commit on `later/kept-path`, on top of `later/renamed-directory` 95ec8b117. Neither touches a write, a flush or their order. Two more there change tests alone: a77db6124 a host test, and f1b5e0550 the FUSE case that failed beside this work. `later/kept-path-joined` has the same four on top of `later/one-call`, which shares no file with them.

* 6cd38e16c has a directory keep its path. Every `*at` call asks for the path of its directory, and the path was made again each time, two reads of a directory and two locks for each level. The mount now counts the beginning and the end of each rename of a directory, the only thing that changes a live directory's path, and a kept path is used while the count is the same.
* 54ee44e09 keeps a directory block's summary, a filter of its names and its largest free space, true at each change. Before, a change dropped it, so the block that takes the new names never had one. Directories of 2 to 7 blocks have summaries now too. With the old limit of 8 blocks the change gained nothing that showed, since half of the names here go into smaller directories.

Eight rounds on each kernel in turn, 1c74d2048 (`later/moves-back`) against both changes before they moved to 95ec8b117, whose repair touches only the rename of a directory, medians with the range:

| | virtio, before | virtio, after | SATA, before | SATA, after |
| --- | --- | --- | --- | --- |
| Make the copy, ms | 192 (150 to 215) | 139 (125 to 153) | 179 (154 to 203) | 128 (116 to 157) |
| `link`, us | 20.3 | 14.4 | 18.9 | 13.4 |
| `symlink`, us | 22.2 | 14.6 | 22.0 | 13.3 |
| Remove it, ms | 2,681 (1,928 to 3,152) | 2,740 (2,439 to 3,104) | 2,160 (2,015 to 2,542) | 1,943 (1,809 to 2,060) |
| Processor time of that, ms | 600 | 556 | 728 | 632 |
| Writes and flushes, make | 87, 35 | 87, 35 | 87, 35 | 87, 35 |
| Writes and flushes, remove | 9,383, 10 | 9,383, 10 | 9,383, 10 | 9,383, 10 |

On virtio the removal's time shows no difference. The wait for the write hides what the processor saves.

`ext2_hosttest --dir-scale-only`, which makes 8,740 links in one directory, counts the buffer cache's visits by quarter: 109,694, 152,205, 192,026 and 232,234 before, and 99,778, 143,693, 183,522 and 223,718 after.

## The removal that waits alone

Before a file with several names loses one, the others must be on the medium, or a power cut leaves the file with none. ext2 does not know where the others are. It keeps the mark of the last `link` on the mount, and `links_commit` writes every directory block that was dirty then, one after another, each after the inodes it waits for. The loader is the first file with other names that Steam removes after its copy, so it pays for the whole copy:

| Kernel | That one `unlink` | Processor time in it | Writes | Flushes |
| --- | --- | --- | --- | --- |
| 72c024d67 | 1.00, 1.00, 1.05 s | 0.22 to 0.30 s | 5,849 | 473 |
| bf7d7c77a, `later/needless-waits` | 2.72, 3.10, 3.28 s | 2.1 to 2.4 s | 4,925 | 100 |

In a later hour, in turn, 72c024d67 took 2.02 s and 1c74d2048 2.04 s, medians of six, with the same 5,849 writes and 473 flushes. The two changes above leave it as it is: 1.54 s in three rounds alone.

fd3a03f1e gathers the blocks into batches. But after each block written for a directory block it reads again all that this one waits for, about a hundred inodes in a large directory: 7 in 10 of the samples are in `way_level` below `way_sweep`.

By reading, two narrower rules would do. Neither is built.

* Write only the blocks with the other names of this file, and the names of the new directories above them. The node has the blocks of its new names in its list for `fsync` (`name_commit`). It lacks the directories they are in, which must be recorded beside them, and when the list has overflowed or the node has left memory, the rule of today must hold.
* A name the disk never had takes nothing off the disk when it goes, so nothing need be written before it. `name_unwritten` proves this today for a file's only name. Steam's loader has its old name on the disk and loses the new one within seconds.

Either changes which blocks a power cut finds written, though each file still has a name. So they belong with the deferred removals that [steam-start.md](steam-start.md) plans, with the same tests of a cut at every write.

## What was checked and what was not

All of it on the testing host, on 2026-12-23. The kernels are those of 54ee44e09.

* Both kernels, i686 and x86-64, link at each commit.
* [`namecheck.c`](unlink-cost/namecheck.c) on both: the path of an open directory after renames of it and of those above it, 3,000 rounds of such renames while two threads ask for the path, and 30,000 random changes in a directory of 44 blocks against a list of what it should have. No faults, and `e2fsck -fn` finds none on the volume. On a kernel with both changes broken on purpose it reports the wrong paths and loses a name.
* `ext2_hosttest` whole, at a77db6124, with the headers of each architecture. It cuts the power at 681 places of the write-back. a77db6124 changes one row of it, which had two failures before: the row fails the read of a block in the search for room, and a full block is now passed by its summary without that read.
* 20 minutes of `namesmusl`, the load of renames, binds, mounts and removals of `task/6859`, on each architecture, in a guest of 192 MiB that swaps ([`names.sh`](unlink-cost/names.sh)): 12,946 renames on x86-64 and 9,713 on i686, no failure, no inode lost, and `e2fsck -fn` finds nothing. In 45 s beside the same other work 95ec8b117 made 239 renames and 54ee44e09 made 350.
* The file systems' cases, 71 on each architecture: `fdlock`, `ext2`, `ext2stop`, `mount`, `overlay`, `fuse`, `loopdev`, `krffsmount` and `uring`. On the plain kernels all passed but `machine.fuse.io` on x86-64, a fault of the test, below. On the lock checker's kernels 140 of the 142 passed in the first run, and `machine.ext2.probe-renlockmusl` did not finish within the runner's 150 s on either architecture: both guests had 4 processors of the host, which other work used too. Run again one at a time, it passed on both, in 94 s on i686 and 113 s on x86-64.
* `machine.fuse.io` failed 10 of 80 boots on 95ec8b117 and 13 of 80 on 54ee44e09, and has no ext2 volume. Its load fills memory to a floor and then read `MemFree` a second time to judge, when the kernel could have freed a few pages. f1b5e0550 has it judge by the reading that ended the load, and hold the memory until reclaim has run, which 3 of 180 boots of the first half of the repair showed to be missing. The whole repair passed 180 of 180 on both kernels and 20 of 20 on i686.
* The lock checker's reports in those cases are as on 95ec8b117, whose x86-64 kernel gives those of the loop device and the stick in the same cases at the same places, and where task 6859 saw the overlay's: a mount's lock taken while another mount's is held, for a loop device whose file is on a mount and for the overlay, two ext2 nodes for the overlay, and the buffer cache's `bcache_wb` taken with interrupts off when a stick is pulled.
* The row `freed` of `renlockmusl` renames a directory without a pause, and each rename ends every path kept on the volume. The renames are no slower: 758 to 1,181 a second before and 688 to 1,363 after, in four pairs in turn. A thread beside them that reads the root of a process made 4,000 to 11,000 reads a second before and 11,000 to 57,000 after, since a kept path answers it between two renames.
* Another loop read 6cd38e16c and 54ee44e09 and found no fault. Task 6882 asked a77db6124 for names by the descriptor of a directory that had moved, was removed, or was covered by or part of a mount: the same 3,823 answers as from 95ec8b117.
* Not checked: the LENOVO, a start of Steam, and times on i686.
