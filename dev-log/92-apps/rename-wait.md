# What programs wait for when they rename and remove files

[Issue #6864](https://github.com/toksaitov/rach2/issues/6864) asked how long the starts of Firefox, Chromium, VS Code, IDEA and Steam wait for the disk in calls that change names, where Linux waits for nothing, and what could safely wait less. This is the count and the plan. No code of the file system, the block layer or the cache was changed: each step below needs the owner's yes.

## Result

* The first window of Firefox, Chromium, Code and IDEA hardly waits for these calls. On a disk that flushes in 5 ms no difference stands out from the noise. On one that flushes in 40 ms the middle start is 0.3 to 1.3 s later on Rach2, and from 0.4 s earlier to 0.2 s later on Linux, with ranges that overlap.
* Steam waits for them for seconds. At every start its container program removes 9,818 names one after another, which takes 4.3 to 8.4 s on Rach2. All 10,000 removals of a start take 0.14 s on Linux.
* Steam's second update installs in 32 s on Rach2 against 7 s on Linux when a flush is free, and in 69 s against 8 s when it costs 5 ms. The first update takes 9 and 11 s against 7 and 6 s. The figures that Steam's Readme gave until d0c660696, 142 s and 357 s, are from before #6571.
* Three of the waits are needless with the order of the writes left as it is: the root's flush made twice, the names that an `unlink` settles one block at a time, and the orders kept after names that the disk already has.
* A rename promises no program that anything is saved, and neither does an `unlink`. `fsync` does. So the rest of their waits can go to the write-back, as long as the order stays: an inode is on the disk before its name, and a removed name is gone from the disk before its inode is freed.

## How it was measured

All runs were in QEMU under KVM on the testing host on 2026-12-23, beside other work, with 4 processors and 8 GiB, on copies of one installed desktop at 5530dbe13. The accounts were throwaway ones. Steam was not signed in, and no agreement was accepted: IDEA's first window is its User Agreement.

* Rach2 ran a kernel with [`count.patch`](rename-wait/count.patch), which records each call that changes a name or a size or waits for the disk, with its time and its reads, writes and flushes. The patch is for measuring and is not in the tree.
* Linux was NixOS's 6.18.67 on the same disk image. It mounts the volumes with its ext4 driver and no journal, since Linux's ext2 driver refuses to write a volume with `extra_isize`. Its trace leaves out the calls of 32-bit programs, Steam's first updater among them.
* [`flushcost.c`](rename-wait/flushcost.c) gives each flush of the disk a set cost in QEMU: 0, 5 or 40 ms.
* The starts used loop m1's scripts from `task/6858`. "Drawn" is the time to the first window with its content.

## What the starts call

Medians of three warm starts up to the drawn window, with flushes of 5 ms. The time is that of all threads together, and most of them are not threads the window waits for. A cell has the calls and their time, and for Rach2 the flushes in them.

| Program | Renames | `unlink` | `fsync` and `fdatasync` | The same on Linux: renames, `unlink`, syncs |
| --- | --- | --- | --- | --- |
| Firefox | 5 over a file: 107 ms, 10 flushes | 2: 2 ms, 0 | 7: 196 ms, 14 | 7: 0.8 ms; 6: 0.2 ms; 9: 69 ms |
| Chromium | 21 over a file: 909 ms, 39; 4 to a free name: 24 ms, 3 | 13: 235 ms, 10 | 5: 345 ms, 21 | 24: 1.4 ms; 15: 0.6 ms; 5: 53 ms |
| Code | 1 over a file: 29 ms, 2; 2 to a free name: 13 ms, 1 | 8: 61 ms, 6 | 17: 313 ms, 34 | 3: 0.2 ms; 216: 2.4 ms; 17: 149 ms |
| IDEA | 7 over a file: 152 ms, 10; 3 of directories: 46 ms, 4 | 2: 5 ms, 0 | 7: 387 ms, 24 | 11: 0.9 ms; 16: 0.7 ms; 7: 63 ms |
| Steam, a later start | 35 over a file: 884 ms, 55; 74 to a free name: 33 ms, 0 | 9,848: 8,512 ms, 146 | 38: 1,422 ms, 101 | 107: 3.6 ms; 10,123: 135 ms; 37: 294 ms |

* The Linux counts of `unlink` include files in `/dev/shm`, which the Rach2 counts leave out.
* `create` waits for almost nothing: 8 to 115 calls a start and 1 to 41 ms. `mkdir` takes under 2 ms but in Steam, where 1,468 take 0.4 s, 0.1 s of it waiting. `link` occurs only in Steam, 6,724 times in 0.3 s, with no wait. No `truncate` waited, and nothing called `sync_file_range`.
* Firefox's one `rmdir` took 62 ms and 7 flushes.
* Chromium's renames are LevelDB's: each database renames its `LOG` over `LOG.old` when it is opened, and waits for two flushes to keep an old log.
* An `fsync` flushes the disk 2 to 4 times on Rach2 and once on Linux.
* A start from a cold cache, right after the guest's own start, reads more and calls the same. Three or four of each took 25 to 40 flushes in Firefox, 62 to 78 in Chromium, 44 to 49 in Code and 33 to 45 in IDEA on Rach2, and 4 to 17 on Linux. Their windows came at anything from 1.9 to 28.6 s on both, so nothing about the wait can be read from them.

### What the window waits for

Five warm starts at each cost, the median and the range, in seconds to the drawn window.

| Program | Rach2, 0 ms | Rach2, 40 ms | Linux, 0 ms | Linux, 40 ms | Main thread on Rach2, 40 ms |
| --- | --- | --- | --- | --- | --- |
| Firefox | 2.00 (1.39 to 3.14) | 2.25 (2.02 to 3.43) | 1.60 (1.34 to 4.04) | 1.80 (1.71 to 2.46) | 7 flushes, 0.39 s |
| Chromium | 1.33 (0.92 to 4.03) | 2.58 (1.07 to 3.87) | 1.18 (0.76 to 1.66) | 1.15 (0.80 to 2.80) | 4 flushes, 0.35 s |
| Code | 3.27 (2.16 to 3.67) | 4.50 (3.03 to 12.01) | 3.82 (2.70 to 7.09) | 3.41 (2.41 to 7.55) | none |

A window that waits for N flushes in turn comes N times 40 ms later. So it waits for some 6 flushes in Firefox and at most some 30 in Chromium and Code. The LENOVO's flush was not measured here. In September an append of 4 KiB there took 8.1 ms with six writes and six flushes ([milestone 50's fault 49](../50-shortcomings/plan.md)), 1.35 ms for a pair. At that cost these windows would gain 10 to 40 ms, which nobody sees.

### Steam

A later start of Steam, three at each cost, in seconds to the sign-in window: 18.4, 18.7 and 24.2 on Rach2 and 7.7, 12.5 and 20.4 on Linux with free flushes; 16.9, 21.3 and 25.3 against 7.2, 9.3 and 9.7 with flushes of 5 ms.

`pressure-vessel`, the program that sets up Steam's container, removes the copy of the runtime that the start before left, 9,818 names, in one thread. Each removal writes a block of the directory and waits for that write. The waiting is 2.8 to 4.1 s of the 4.3 to 8.4 s. One removal in each start, of `ld-2.31.so`, which has other names, took 0.4 to 2.2 s by itself, with 40 to 564 flushes.

The first start installs two updates. These are the times of `Installing update` in Steam's own log:

| | Rach2, 0 ms | Linux, 0 ms | Rach2, 5 ms | Linux, 5 ms |
| --- | ---: | ---: | ---: | ---: |
| First update | 9 s | 7 s | 11 s | 6 s |
| Second update | 32 s | 7 s | 69 s | 8 s |

The second update renames each installed file `NAME` to `NAME.old` beside it, moves the new file to `NAME` from another directory, and in the end removes each `NAME.old`, all in one thread:

| Calls of the second update on Rach2 | Calls | 0 ms: time, flushes | 5 ms: time, flushes |
| --- | ---: | --- | --- |
| `NAME` to `NAME.old`, both in one block of the directory | 2,679 | 10.0 s, 4,930 | 34.6 s, 3,719 |
| `NAME` to `NAME.old`, in two blocks | 3,761 | 0.5 s, 0 | 0.8 s, 0 |
| The new file to `NAME` | 13,768 | 4.8 s, 36 | 14.7 s, 1,596 |
| `unlink` that settles moves made before | 29 and 35 | 4.3 s, 998 | 6.6 s, 494 |
| Every other `unlink` | 6,224 and 6,423 | 5.6 s, 0 | 5.8 s, 0 |

This answers what [rename-flushes.md](rename-flushes.md) left open: the update moves to free names, and what still waits is not a rename over a file.

## What one call costs

[`patterns.py`](rename-wait/patterns.py), 20 rounds each after a `sync`, with flushes of 5 ms. A cell has the middle time, and the writes and flushes a round.

| Call | Rach2, `/data` | Rach2, `/` | Linux, `/data` |
| --- | --- | --- | --- |
| `fsync` after an overwrite in place | 11.6 ms, 2.0, 2.0 | 23.1 ms, 4.0, 4.0 | 5.8 ms, 3.0, 1 |
| `fdatasync` after an overwrite in place | 5.8 ms, 1.1, 1.1 | 12.0 ms, 2.1, 2.1 | 5.7 ms, 3.0, 1 |
| `fsync` after an append | 13.6 ms, 4.5, 2.5 | 36.4 ms, 10.1, 6.0 | 6.7 ms, 3.5, 1 |
| `fsync` of a new file | 18.7 ms, 6.0, 3.0 | 41.8 ms, 11.0, 7.0 | 6.2 ms, 4.0, 1 |
| Write a file, rename it over another | 13.6 ms, 6.1, 2.0 | 31.0 ms, 10.0, 5.0 | 0.12 ms, 1.0, 0 |
| The same with an `fsync` before the rename | 24.4 ms, 9.0, 3.1 | 53.8 ms, 14.9, 9.0 | 6.1 ms, 4.0, 1 |
| Rename a synced file to a free name in its block | 11.4 ms, 2.0, 1.9 | 23.3 ms, 3.8, 3.7 | 0.01 ms, 0, 0 |
| `unlink` or `rmdir` of what is on the disk | 0.3 ms, 1, 0 | 0.02 ms, 0, 0 | 0.01 ms, 0, 0 |

On `/` the last row's write goes into the image file's cache, so it is no write of the disk yet.

## What each call waits for, and why

| Call | Before it returns | What the order protects | Can it wait for the write-back? |
| --- | --- | --- | --- |
| `create`, `mkdir`, `link`, `symlink` | nothing | no name on the disk for an inode that is not there; no count below the names | it does |
| Rename of a file to a free name, the two names in different blocks | nothing, since #6571 | the file keeps a name at every stop | it does |
| The same, both names in one block, the old one on the disk | the raised count, a flush, the block, and a flush before the next one's count | the same | yes. One write of the block has both changes |
| Rename over a file | the new file's data and bitmaps, a flush, its inode, a flush, the name | the name never leads to an unwritten inode or to empty data; the old inode is not freed or given away while the name on the disk still leads to it | yes, if the old inode is held until the disk has the new name |
| `unlink`, `rmdir` | the directory's block, with no flush | the inode is not freed while a name on the disk leads to it | yes, if the inode is held in the same way |
| `unlink` of a file moved before, or with other names | every directory block the disk lacks, one at a time | the file's other name, and the names of the directories above it, are on the disk before this one goes | the order must stay; the flush for each block need not |
| Rename of a directory | the whole chain | one name at every stop, and `..` with it | yes in principle, but it is rare |
| `fsync` | data, a flush, the inode, a flush, the name, a flush | what the program is told is saved | no |

The code is `rename_file`, `dir_replace`, `dir_remove_at`, `ext2_moved_settle`, `links_commit` and `path_commit` in `rach2/sys/fs/ext2_dir.c`, and `node_write_out` in `rach2/sys/fs/ext2_file.c`.

No promise is lost by waiting. The block that a rename or an `unlink` writes today is not flushed, so a power cut just after the call can already undo it. What changes is how long that is so: until the write-back, 30 s, instead of until the disk's next flush. A stop of the kernel without a power cut undoes nothing today and would undo as much as a power cut then. SQLite with a rollback journal takes the `unlink` of the journal as its commit and by default does not sync the directory after it, so an undone `unlink` takes back a commit, though it damages nothing. Linux's ext4 commits every 5 s. Steps 5 and 6 should do the same for these blocks.

## The plan

The steps are in the order in which they would be made. Each is a commit of its own with its own proof. The times are from the counts above, not from a build with the change.

### Without a change of order

1. The loop device's flush syncs the image file with `vfs_fdatasync` in place of `vfs_fsync` (`loop_flush`, `rach2/sys/block/loop.c`). The file's times alone then cost no write and no flush.
   * Gain: each flush of the root takes one flush of the disk, not two, so an `fsync` on `/` takes about half its time. Nothing in the five starts, whose files are in `/home`.
   * Risk: after a power cut the image file has an older time. `fdatasync` still writes the inode when a write took a new block.
   * Proof: `ext2cut`'s volume in a file, once in an image with holes that the load fills. `loopdev`.
2. `ext2_moved_settle` and `links_commit` have the cache write all the directory blocks they need together, a level at a time with one flush for a level, as `way_sweep` does for one block.
   * Gain: 0.4 to 2.2 s of each Steam start and 4 to 6 s of the second update, less the writes that are left.
   * Risk: low. The blocks and their order are the same. The call must not take blocks that go dirty while it runs, or a busy volume keeps it.
   * Proof: `moves`, `places`, `ops-moves`. A new case: 600 files moved with no sync, then one of them removed, and the same with hard links, where the removal may take no more than 10 flushes.
3. `path_commit` passes over a directory whose name the disk already has. It keeps an order after it today, and with four directories made since the mount above a file the 6 orders an operation may keep run out, so that the rename writes and flushes. Of the second update's moves whose whole path the record shows, 318 of 823 with four directories waited and none of 2,658 with fewer.
   * Gain: 1,596 flushes, about 9 s, of the second update at 5 ms.
   * Risk: low. The test is the one `newdirs_sweep` makes before it drops such a record.
   * Proof: `moves`, `places`, `ops-moves`. A new case: moves into directories six deep, made and synced before, with no flush allowed.

### The repair of #6571 for one more case

4. A rename to a free name in the same block of the directory, whose old name the disk has, leaves the removal in the cache and the count raised, as every other move to a free name does (`hold` in `rename_file`).
   * Gain: 2,679 renames of the second update, 10 s with free flushes and 34 s at 5 ms. The case beside it, which has the repair, takes 0.13 to 0.22 ms a rename.
   * Risk: low. A stop leaves the old name or the new one, since one block has both, with a count that may be one too high, which the check sets.
   * Proof: `renames` and `renames-beside`, which have this rename already. A new case of Steam's update: 600 synced files renamed to `NAME.old`, new ones moved to `NAME`, the old ones removed, with no sync, in fewer flushes than one for ten renames.

### A new hold on what loses its name

5. `unlink` and `rmdir` leave the removal in the cache. The inode keeps its count and its blocks on the disk, and is not freed, until the disk has the directory's block. It is the hold of #6571 for the other side.
   * Gain: the 2.8 to 4.1 s that each Steam start waits, and 2.6 to 4.3 s of the second update. Perhaps some of the rest of those calls' time, which is the processor's. A directory removed with all its names would write its blocks once at most.
   * Risk: the largest here, since a mistake frees an inode or a block that a name on the disk still leads to. What has to be right:
     * The space of removed files comes back later. `ENOSPC` must first settle the held files and try again, and `statfs` must count their blocks as free, as for the frees that a truncate keeps.
     * Steam holds 9,818 inodes at once. The list needs a bound that wakes the flusher.
     * `sync`, unmount, a remount and shutdown must settle the list, as they do `em->moved`.
     * A count may be held for more than one name, since the same file can be moved or linked again meanwhile. Today that settles it at once, which would bring the wait back.
     * The blocks go to the disk after 5 s, not 30, for the reason above.
   * Proof: `tree`, `mix`, `names`, `names-mix`, `locks`, `truncs` and the four `ops`. A new case, cut at every write and mounted again: 600 synced files, some with two names, removed with no sync while a second process makes files that want their inodes and blocks, once with room and once on a full volume. Then the same with the hold broken on purpose, which must fail.
6. A rename over a file leaves the new name in the cache, ordered after the new file's inode as now, and holds the file it replaces as step 5 does.
   * Gain: two flushes for each save without an `fsync` and one with. That is 39 flushes in Chromium's start, 10 in Firefox's, 10 in IDEA's and 55 in Steam's. The windows gain 10 to 40 ms on an SSD, and more on a slow disk.
   * Risk: that of step 5. A stop leaves the old contents or the new and never an empty file, as today. Keeping the name in the cache without the hold was tried on purpose for [ext2cut-results.md](ext2cut-results.md): `renames` failed at cut 29.
   * Proof: `saves`, `saves-copy`, `renames`, `renames-beside`. A new case: 40 directories where `LOG` is renamed over `LOG.old` three times with no sync.

Steps 1 to 4 are small and keep the order the power cuts have already proved. By the counts they and step 5 take the second update to about 16 s, from 69 s at 5 ms and from 32 s with free flushes, where Linux takes 7 or 8 s. Steps 5 and 6 are one piece of work with one new mechanism, for a milestone of their own. Each step also needs `places` and `places-flusher`, every case of `ext2cut` once on both architectures at the end, the lock checker's kernel, and the counts of this document again.

### Not proposed

* Fewer flushes in an `fsync`. Data, inode and name each need the one before on the disk. With the inode first, a stop could show a file with what an earlier file left in its blocks. With the name first, it could lead to an inode that the disk still has from a removed file, since the allocator may take a just freed inode again before the disk has the free. Only an `fsync` that changed nothing but times could write data and inode under one flush, at the cost of a time newer than the data after a stop. That saves one flush in 2 to 4 of Firefox's 17 to 22 syncs, too little for a new rule.
* The rename of a directory. The starts make 1 to 4.

## Beside Linux, soft updates and a journal

What a power cut can leave, on a volume without a sync in the last seconds:

| After the cut | Rach2 now | With the plan | Linux's ext2, and ext4 without a journal | Soft updates | A small journal |
| --- | --- | --- | --- | --- | --- |
| A name that leads to an unwritten or freed inode | no | no | yes | no | no |
| A block that two files hold | no | no | yes | no | no |
| A saved file empty or with old blocks, when it was renamed with no `fsync` | no | no | yes | no | no, when data goes before the commit |
| A renamed file with neither name | no | no | yes | no | no |
| A renamed file with both names | yes | yes | yes | yes | no |
| A link count above the names | yes, the check sets it | yes, for longer | yes, and below them too | yes | no |
| Blocks and inodes marked used that nothing names | yes | yes, those of up to 5 s of removals | yes | yes | no |
| Changes of the last seconds undone | yes | yes | yes | yes | yes |
| The volume needs a check | yes | yes | yes | yes, it can run later | no, the log is replayed |

* Linux's ext2 orders nothing. `ext2_rename` changes the pages and the inodes and returns, and the write-back takes them in any order (`fs/ext2/namei.c:318` in Linux 6.18.67). It writes a directory at once only with `dirsync` (`fs/ext2/dir.c:440-451`). In 6.12.115, which our comments cite, it always did. So Linux is fast here because it leaves the repair to `e2fsck`. A program that saves with no `fsync` is safe there only by luck, but that ext4's driver starts the data's write at a rename over a file (`fs/ext4/namei.c:3871`), without waiting for it.
* Soft updates are what this driver does already in most calls: each cached block knows what must be on the disk before it. Where two changes in one block wait for each other, soft updates write the block with the later change taken out. Rach2 keeps an older image of the block, writes one inode's part of it, or holds a count. Steps 4 to 6 finish that work for the last calls that write at once, and take nothing else from it.
* A small journal would make every one of these calls free and an `fsync` two flushes, against the 3 of a new file now. It would replace most of the ordering in the cache. It also writes every metadata block twice, changes the format on the disk, and needs a replay in the kernel's mount, the recovery system and the installer. The plan gets the same for renames and removals without it. A journal is worth weighing again only if `fsync` itself becomes the complaint.

## Not checked

* The LENOVO. Its lock was held by another task all the while, so its flush cost is from September's figure, and no step has a time from it. `patterns.py /data` there, on the installed system, takes a minute and needs no boot.
* Any build with a step of the plan in it. The gains are reckoned.
* i686, and disks other than QEMU's virtio one.
* Linux's calls in Steam's first update, which a 32-bit program makes. Its times are from Steam's log.
* IDEA past its agreement, and enough cold starts for a median.
* Suites, host tests and a review. No code of the tree changed.

## To run it again

[`guest.sh`](rename-wait/guest.sh) starts a guest on either kernel, and [`starts.sh`](rename-wait/starts.sh) makes the starts with [`measure.py`](rename-wait/measure.py). [`calls.py`](rename-wait/calls.py) prints a Rach2 record by kind of call, [`linux.py`](rename-wait/linux.py) a Linux one, and [`window.py`](rename-wait/window.py) the medians of a set. Each says how it is used at its top.
