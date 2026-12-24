# The proof of the joined kernel for faster program starts

Task 6859 proves d37cbf3af, the head of `fixup/2026-12-23-speed`, on 23 December 2026: the records of open files' names by directory, the fork that gives way, the copy-on-write batches, the cached walk without the big lock, the TCP poll without it, and the repair of the rename's lock order. All of it runs in QEMU under KVM in WSL on the testing PC. Times are the owner's, UTC+6.

The PC reset itself at 07:41, in the first minute of the first run on this head. The objects written last before it were deleted and built again, and the kernels came out as they were:

| Kernel | SHA-256 |
|---|---|
| x86-64 | `848a52a68ac06e8961bcdebf0a4ce8eb1939607252c1b1c701a4500b81e893cc` |
| i686 | `29921f9ccd7ece7f0758689116c20b0d1b87c0e6a03fc757ecbbcb6c565c2f74` |
| x86-64, lock checker | `f0dd6a3a030cf78b35b0552d9cd469d452fb4acdfa51687547b94959bbd0d854` |
| i686, lock checker | `5bae63ee6b1a975a0f5fc77014580b2c82e2a31a282204eca63e79998cd12ab1` |

## Passed on this head

| Part | Ended | Result |
|---|---|---|
| Named cases of `default`: fork, copy on write, mremap, names, rename, namespaces, mounts | 07:48 | 60 of 60 on each architecture |
| Named cases of `fdlock`, `ext2`, `ext2stop`, `mount`, `overlay`, `fuse`, `loopdev`, `krffsmount`, `uring`, `renlockmusl` among them | 07:53 | 35 of 35 on each architecture |
| Named cases of `cgroup2`, `memory`, `mempressure`, `smp`, `maprace`, `stress` | 07:55 | 16 of 16 on each architecture |
| `memprobe-8192` of `bigmem` on x86-64, and `bindhold` and `exclusion` of `textbusy` | 07:56 | 3 of 3 |
| `namesmusl` on ext2 with 192 MiB, swap and four processors, 20 minutes, x86-64 | 08:06 | 60,430 renames, 14,761 unlinks, 18,042 renames of directories, 285,911 opens and 138,721 forks beside each other, no wrong name; `e2fsck -fn` finds the volume clean |
| The same, i686 | 08:06 | 56,098 renames, 13,766 unlinks, 17,118 renames of directories, 234,602 opens and 131,569 forks, no wrong name; `e2fsck -fn` finds the volume clean |
| Named cases of `default` on the lock checker's kernels | 08:07 | 60 of 60 on each architecture, no report |
| `zap-8192` on x86-64 and `zap-4096` on i686, by hand in turn with 58310f9c6, five runs of each | 08:08 | 20 of 20 on both kernels, no hold of 16 ms |
| `zap-8192` and `zap-4096` in the test runner | 08:12 | 2 of 2 |
| Power cuts of `ext2cut renames`, x86-64 | 08:16 | 2916 cuts at 1091 writes: `e2fsck -fn` passes and the volume mounts after each |
| Named cases of the file systems on the lock checker's kernels | 08:11 | 34 of 35 on each architecture; `renlockmusl` was stopped for its silence on a busy disk, and runs again |
| Named cases of memory, `memprobe-8192`, `zap-4096` and `textbusy` on the lock checker's kernels | 08:17 | all but `zap-8192`, whose long hold is `paging_rss_check`, which only that kernel makes |
| `renlockmusl` on the lock checker's kernels, its disks in memory | 08:18 | passed on each architecture; no report in the first nine rows, whose console the stopped run kept, nor in 3000 rounds of the last, `freed`, by hand |
| Power cuts of `ext2cut renames`, i686 | 08:19 | 2916 cuts at 1091 writes: `e2fsck -fn` passes and the volume mounts after each |
| `namesmusl` on the lock checker's kernels, 5 minutes with memory full, both architectures | 08:23 | no wrong name, no report, both volumes clean |
| `latemusl` (i686), `shmswapmusl`, `swapoffmusl` and `swapvmamusl` with two processors on the lock checker's kernels | 08:24 | all pass, no report |
| Power cuts `ops-moves`, `moves`, `saves`, `names`, `places` and `rename_x86_64`, x86-64, seed 6315 | 08:27 | 10,042, 5394, 15,038, 3684 and 881 cuts, none loses a synced file or leaves a volume `e2fsck` complains of |
| `swapmusl` and `swapvmamusl` with one processor, both architectures, and `forkyieldmusl huge` (x86-64) on the lock checker's kernels | 08:25 | all pass, no report |
| Power cuts `ext2cut renames-beside`, i686 and x86-64 | 08:43, 08:44 | 10,611 and 11,404 cuts: `e2fsck -fn` passes and the volume mounts after each |

## What failed on the way

* `zap-8192` and `zap-4096` failed at 07:56, each with one hold of the big lock past 16 ms. A limit on the processor time of all accounts, 2000 ms in each 100, stopped every guest for up to 38 ms at a time, in 5646 of 10,228 periods. The kernel's record gives 20.8 of the hold's 20.9 ms to the host, and 35.1 of 35.4. With processors of their own both cases pass, on this kernel and on 58310f9c6. `memprobe` now judges a hold without the host's time in it.
* Three older failures of the same cases had no such time in their records, 39 to 64 ms without a tick beside at most 3.7 ms of steal. They came at a load of 36 to 60 on 32 processors, 58310f9c6 fails so too when a busy program shares the guest's processors, and none came again on quiet ones. The cause is not proved.
* `renlockmusl` was stopped after 150 s of silence on the lock checker's kernels. Its last row waits for a flush in each of 3000 rounds, and power cuts beside it made a flush 14 ms. It now prints a line for every 300 rounds.
* `zap-8192` cannot pass on the lock checker's kernel, which walks all page entries in one hold (`paging_rss_check`).
* The first run on the lock checker's kernels booted plain ones, since the script did not pass the checker's flag to `make`. It was not counted.

## The head with the repair of rmdir

Loop v found that a file moved out of a directory lost its only name when the directory was removed at once and the power went before the cache had written the new one (#6873). `later/moved-out`, 72c024d67, is the installation's branch with the repair, 42 lines in `ext2_dir.c`, and a line of progress in `renlockmusl`. The kernels proved here were built from the same sources under another commit and differ from its own in the 12 bytes of the commit's name.

The repair is in `rmdir` and in a rename of a directory over an emptied one, on ext2 alone, so the cuts of names and the cases of the file systems run on this head. The loads, the cuts `renames` and `renames-beside`, and the cases that boot the RAM image do not reach it, and stand as proved above.

| Kernel of 72c024d67 | SHA-256 |
|---|---|
| x86-64 | `1d0de7a41fe649a6a81c22da1f72f005abcf51fa09443aab1762a78d18840660` |
| i686 | `f18ed694bfee09427de79c43c5e598da89aad7d9c1fa8ebbc6d9fbe1a64c4e73` |

| Part | Ended | Result |
|---|---|---|
| Power cut `ops-deep`, seed 6315 | 08:33 | 10,084 cuts on x86-64 and 9835 on i686, no synced file lost |
| Power cut `ops`, seed 6315, x86-64 | 08:34 | 13,315 cuts, no synced file lost |
| Named cases of the file systems on the lock checker's kernels | 08:36 | 35 of 35 on each architecture; two reports, `mount` in `overlay.tmpfs` and `ext2 node` in `overlay.ext2`, which 58310f9c6 gives too |
| Power cut `ops-moves`, seed 6315 | 08:36 | 9892 cuts on x86-64 and 9833 on i686, no synced file lost |
| Named cases of the file systems, plain | 08:37 | 35 of 35 on each architecture |
| Power cut `ops-pressure`, seed 6315 | 08:42 | 13,103 cuts on x86-64 and 13,256 on i686, no synced file lost |
| Power cuts `ops`, `ops-moves`, `ops-root`, `ops-pressure`, `ops-deep`, `moves`, `names`, `places` and `saves`, seed 6315, both architectures | 08:47 | 185,283 cuts in 18 runs, no synced file lost |
| The same `ops-deep` on d37cbf3af, without the repair, x86-64 | 08:48 | fails as it must: at least 3 of 9801 cuts lose a synced file, the first at entry 3381 |
| Power cut `ops-deep-inside`, the volume in a file behind a loop device, seed 6315 | 08:49 | 11,172 cuts on x86-64 and 11,178 on i686, no synced file lost |
| Power cut `ops-deep`, seed 101, x86-64 | 08:49 | 10,858 cuts, no synced file lost |

The other cuts with new seeds were stopped at 08:49, when the head changed.

## The head that takes the change of 19 December back

A second loss came from the same change, 2a42f0d43: a file renamed away whose old name a new file takes at once. The new entry could reach the disk before the removal of the old one, so a lookup found the old file after a loss of power, also when the new one was synced. `later/moves-back`, 1c74d2048, takes the change back whole. A move again writes its old name's removal before it goes on.

| Kernel of 1c74d2048 | SHA-256 |
|---|---|
| x86-64 | `7200f5bfda117eb4525284497c52688167c44594829b26d0c303dd81ce612514` |
| i686 | `4b8ff5e96c2e04216ffa521e59eccf2091f54796b2aa14345e18b89ebdc966b3` |

| Part | Ended | Result |
|---|---|---|
| Named cases of the file systems on the lock checker's kernels | 08:56 | 35 of 35 on each architecture; the two older reports of the overlay |
| The same, plain | 08:57 | 35 of 35 on each architecture |
| A load of saves under a name freed by a rename beside it, by one into another directory, by one with the new file renamed there, and by an unlink, x86-64 and i686 | 08:55, 08:59 | 1420 cuts on each, each mounted again: no two entries of one name, each synced file under its name |
| The same load on d37cbf3af | 08:55, 08:58 | fails as it must: at least 24 of 1456 cuts leave two entries of one name, and in at least 17 a lookup finds the old file |
| Loop v's two host rows of the first loss, with the headers of each architecture | 09:00 | pass; on the sources of 7c9b91bc9 both fail |
| Power cut `ops-deep`, seed 6315 | 09:01, 09:03 | 10,242 cuts on x86-64 and 10,121 on i686, no synced file lost, no two entries of one name; on d37cbf3af at least 3 of 10,141 cuts on x86-64 and 3 of 10,091 on i686 lose `a.27` |
| Power cut `ops-moves`, seed 6315, x86-64 | 09:03 | 10,126 cuts, no synced file lost |
| Loop v's power cut `backups` (`later/cut-backups`) | 09:14, 09:16 | 1720 cuts on each architecture, each mounted again; on d37cbf3af at least 23 of 922 cuts on each leave two entries of one name |
| `namesmusl` on ext2 with 192 MiB, swap and four processors, 20 minutes, x86-64 | 09:18 | 48,062 renames, 11,747 unlinks, 14,600 renames of directories, 268,273 opens and 154,619 forks beside each other, no wrong name; `e2fsck -fn` finds the volume clean |
| The same, i686 | 09:18 | 46,221 renames, 11,327 unlinks, 14,164 renames of directories, 241,786 opens and 138,952 forks, no wrong name; `e2fsck -fn` finds the volume clean |

From here on the cuts look for two entries of one name in every directory, which `e2fsck` does not report.

## The head with the repair for directories

Loop a found by reading that a directory's rename to a name just freed had the same fault, older than 19 December (#6880): the moved directory's inode did not change before its new entry, so the entry waited for nothing. `later/renamed-directory`, 95ec8b117, stores the inode first. It is `later/moves-back` with 13 lines more in `rename_dir`, eight of them its comment.

| Kernel of 95ec8b117 | SHA-256 |
|---|---|
| x86-64 | `0333df75656bf87f0a75f9c61eb7f7e5f90987668be1c358f14fae49f6418a6b` |
| i686 | `8882f3c6adae01ca460f01714310d3436cb6e1801a84a4b9c09024d996d96dca` |

| Part | Ended | Result |
|---|---|---|
| Power cut `swaps` (`later/cut-directories`), 20 directories put in the place of others by five ways | 09:05 | 800 cuts on each architecture, each mounted again: every name leads to a directory with its own synced file |
| The same on d37cbf3af and on 1c74d2048 | 09:04, 09:05 | fails as it must on each architecture: at least 12 of 754 cuts leave two entries of one name, and a lookup finds the old directory |
| Named cases of the file systems, plain | 09:09 | 35 of 35 on each architecture |
| Power cut `backups` | 09:13 | 1720 cuts on each architecture, each mounted again, no two entries of one name |
| Named cases of the file systems on the lock checker's kernels | 09:17 | 35 of 35 on each architecture; the two older reports of the overlay |
| Loop a's random operations on names in the ext2 host test (`later/random-names`), with the headers of x86-64 | 09:29 | 300 sequences from five seeds, none with a fault; on 1c74d2048 17 of the first 60 have one |
| The whole ext2 host test, with the headers of each architecture | 09:33 | passes |
| `namesmusl` on ext2 with 192 MiB, swap and four processors, 20 minutes, x86-64 | 09:37 | 41,517 renames, 10,131 unlinks, 12,481 renames of directories, 240,907 opens and 145,368 forks beside each other, no wrong name; `e2fsck -fn` finds the volume clean |
| The same, i686 | 09:38 | 41,588 renames, 10,132 unlinks, 12,486 renames of directories, 229,345 opens and 124,511 forks, no wrong name; `e2fsck -fn` finds the volume clean |

**The power cuts of names,** by seed, as cuts on x86-64 and on i686. `e2fsck` judges the volume each cut leaves, and every directory is read for two entries of one name, as `later/cut-backups` does; the cuts of `renames`, `renames-beside` and `update` are then mounted and judged again; those three are cut at each write, so one seed covers them. `places` was run without its limit on the flushes, which this head must exceed: its 600 moves take 1759 flushes, where 72c024d67 took none, since each old name is on the disk before its file moves on. No cut lost a synced file or left two entries of one name or a fault that a stop may not leave:

| Case | Seed 6315 | Seed 101 | Seed 202 | Seed 303 |
|---|---|---|---|---|
| `ops-deep` | 10,514 and 10,599 | 11,378 and 11,305 | 11,349 and 11,272 | 9860 and 10,014 |
| `ops-moves` | 10,333 and 10,742 | 10,150 and 10,018 | 9710 and 9645 | 9316 and 9146 |
| `ops-root` | 21,405 and 21,456 | 21,274 and 21,375 | 20,954 and 20,949 | 21,425 and 21,476 |
| `ops` | 13,309 and 13,274 | 13,444 and 13,426 | 13,311 and 13,316 | 13,388 and 13,421 |
| `ops-pressure` | 13,288 and 13,329 | 13,410 and 13,584 | 13,362 and 13,298 | 13,417 and 13,479 |
| `renames` | 2916 and 2916 | | | |
| `renames-beside` | 9913 and 9964 | | | |
| `saves` | 15,038 and 15,038 | 15,038 and 15,038 | 15,038 and 15,038 | 15,038 and 15,038 |
| `names` | 3684 and 3684 | 3684 and 3684 | 3684 and 3684 | 3684 and 3684 |
| `moves` | 6924 and 6924 | 6924 and 6924 | 6924 and 6924 | 6924 and 6924 |
| `places` | 9912 and 9937 | 9936 and 9917 | 9913 and 9913 | 9913 and 9913 |
| `update` | 1490 and 1490 | | | |

The cuts ended at 10:34 (UTC+6), 865,772 in all over both architectures, and no part of the proof has failed on this head. The second installation is this commit with the reading ahead.

A load for inotify, written after the proof, found on this head a fault older than the branch: `close` can return while another thread's open keeps the file open, so that a program just written and closed may fail to start with `ETXTBSY`. `later/freed-descriptor` repairs it for the installation after this one.

## The join for the installation after the second

`later/steam-start` joins loop d's paths kept in directories and summaries of directory blocks, Codex's opens without the namespace lock, loop a's walk of a tmpfs without the big lock and of a mount whose unmount is not decided, loop v's change to inotify and four more calls without that lock, and the repair of the late close. The proof ran on 08c12a851. 655b17e65, the head, gives the x86-64 system image one MiB more, without which `etude prepare` stopped, and changes no kernel source; the named cases ran on its tree.

| Kernel of 08c12a851 | SHA-256 |
|---|---|
| x86-64 | `a8e50dba703c4781ab4f97a13b7c6fa278d70ee6db14fc1f525ea2844a659d4d` |
| i686 | `2410d2783e3c4193eb5d1c18a3a5bbab0fafff7162395300580a49f2bc2d410e` |
| x86-64, lock checker | `ee347a9b1c42c29907d28074440212a001fcb86c700de49cb5e76022ebe070f8` |
| i686, lock checker | `ad581e101b15d9cd40f0f9267f6be4c237c9439dc1dee74e4889b00f18f6db86` |

| Part | Ended | Result |
|---|---|---|
| Named cases of the file systems, plain | 11:42 | 35 of 35 on each architecture |
| Named cases of the file systems on the lock checker's kernels | 11:43 | 35 of 35 on each architecture; the two older reports of the overlay |
| `machine.ext2.probe-closeheldmusl`, plain and on the lock checker's kernels | 11:55 | passes on each architecture |
| The same program with its row for `close_range`, on ext2 and on a tmpfs, on the four kernels | 11:50 | no file open after its close; the lock checker reports nothing |
| `inotifyloadmusl` for 60 s on ext2, on a tmpfs, and on ext2 with no standing watcher, on the four kernels | 11:49 | no event lost, doubled or late, with 9015 to 34,787 watches added and removed in a run; the lock checker reports nothing |
| `tmpwalkmusl` for 60 s, three times on each of the four kernels | 11:50 | 1.5 to 3.7 million walks in a run, each to a right file; nothing left in memory at 150 rests; the lock checker reports nothing |
| `namesmusl` on ext2 with 192 MiB, swap and four processors, 20 minutes, x86-64 | 12:19 | 68,306 renames, 16,527 unlinks, 20,582 renames of directories, 609,267 opens and 207,729 forks beside each other, no wrong name; as little as 6 MiB free and up to 76 MiB swapped; `e2fsck -fn` finds the volume clean |
| The same, i686 | 12:21 | 67,920 renames, 16,456 unlinks, 20,581 renames of directories, 573,660 opens and 201,826 forks, no wrong name; as little as 6 MiB free and up to 73 MiB swapped; `e2fsck -fn` finds the volume clean |
| The whole ext2 host test, with the headers of each architecture | 12:25 | passes |
| Loop a's random operations on names in it (`later/random-names`), with the headers of x86-64 | 12:25 | 300 sequences from five seeds, none with a fault |

**The power cuts of names,** seed 6315, judged as on 95ec8b117. No cut lost a synced file or left two entries of one name:

| Case | Cuts on x86-64 and on i686 |
|---|---|
| `ops-deep` | 10,170 and 10,658 |
| `ops-moves` | 10,499 and 10,528 |
| `ops-root` | 21,334 and 21,394 |
| `ops` | 13,291 and 13,297 |
| `ops-pressure` | 13,331 and 13,295 |
| `saves` | 15,038 and 15,038 |
| `names` | 3684 and 3684 |
| `moves` | 6924 and 6924 |
| `places` | 9933 and 9913 |
| `swaps` | 800 and 800 |
| `backups` | 1720 and 1720 |
| `renames` | 2916 and 2916 |
| `renames-beside` | 10,489 and 10,593 |
| `update` | 1490 and 1490 |

The cuts ended at 12:08 (UTC+6), 243,869 in all, and no part of the proof has failed on this head. What stays uncovered is at the end of this record.

**The late close.** `closeheldmusl` has three threads make one kind of call while a fourth writes a file, closes it and executes it; `ETXTBSY` says that the file was open after its `close`. Files so found, x86-64, of 2,000 closes, or of some 22,000 beside `close_range`:

| The other threads' call | 58310f9c6 | 95ec8b117 | b812b93df | 08c12a851 |
|---|---:|---:|---:|---:|
| `open` of a new file, relative name | 314 | 463 | 345 | 0 |
| `open` of a new file, whole path | 273 | 516 | 0 | 0 |
| `open` of a missing name | 410 | 645 | 1476 | 0 |
| `pipe` that fails | 0 | 0 | 0 | 0 |
| `socketpair` that fails | 295 | 257 | 635 | 0 |
| `close_range` | 120 | 177 | 54 | 0 |

**`EBUSY` from a walk beside an `umount`.** On 95ec8b117 `unmount_mount` marks its mount as going and then waits for the calls inside it, and a walk under the big lock that comes to the mount meanwhile is answered `EBUSY`, where Linux finds the mount or what is under it. `tmpwalkmusl` meets it on the i686 kernel of 95ec8b117 in 3 runs of 3 within 25 s, and on none of the x86-64 runs. Loop a's 7f5375899, which this head has, lets the walk enter a mount whose unmount is not decided, for the first second of the wait; here the load passes 3 runs of 3 on each kernel.

## The head of the third installation

ae3562d5b, the head of `later/third-final`, is the join with `SO_PEERPIDFD`, by which polkit's password helper learns who asks. Its kernel differs from the join's in the Unix sockets, their options and the pidfds alone, so the join's proof of the file systems stands for it, and what runs here is what the change touches.

| Kernel of ae3562d5b | SHA-256 |
|---|---|
| x86-64 | `a7daa46ab9a121efafe0e5fec789b57bc2bfbd712a0caedecdbaabc2dae8c0b8` |
| i686 | `e5b705c3eb860c18e432f8d0d9ccb43cc5940a217a4d72a5cfd236de3c22dcea` |
| x86-64, lock checker | `7aaedd8faa452b2cdaea23f57a004b75fb6a5cabc05714d6d737c993e62f523a` |
| i686, lock checker | `1e33de70d53aa329905be73654a6eef76bae8ec188df07f8f9a0c3f28fc31c1c` |

| Part | Ended | Result |
|---|---|---|
| Named cases of the file systems, plain | 12:49 | 35 of 35 on each architecture |
| `pidfdmusl` whole, `unixmusl`, `epollmusl`, `splicesockmusl` and `closeheldmusl`, by hand on the four kernels | 12:55 | all pass; the lock checker reports nothing |
| The same five in the test runner, and `machine.ssh.logins`, plain | 12:59 | 6 of 6 on each architecture |
| `guest.ia32.mixprobe`, which passes descriptors between i386 and x86-64 programs | 12:59 | passes |
| `xfce` of the installed remote desktop on this kernel, with the system disk of 21 December: login, keyboard layouts, clipboard and files both ways, sound, a dropped connection | 13:01 | passes |

**What it writes to ext2.** A reading of the whole difference in `rach2/sys/fs` and `syscall_fs.c` from 26a331fd5, the head before the join, finds no write added, left out or put in another order. Two writes may come at another moment: the blocks of a removed file are freed at its last `close`, no longer at the end of another thread's call, and a volume unmounted with `MNT_DETACH` below a walk is written out within a second of the walk's end, no longer at the next change of the mounts.

## What stays uncovered

* **Power cuts with other seeds.** The owner stopped the seeds 101, 202 and 303 at 12:49; the pass with seed 6315 is the proof. Of seed 101 these had passed on 08c12a851: `ops-deep`, `ops`, `ops-pressure` and `ops-root` on both architectures and `ops-moves` on x86-64, 130,000 cuts. Its `ops-moves` on i686 and its `saves` were stopped, its other cases and all of 202 and 303 never ran.
* **Long memory pressure on the LENOVO.** This kernel keeps a path for each directory and a summary for each of its blocks in memory. They have passed 20 minutes with memory full in QEMU, on both architectures, and nothing longer; the third installation does not run the long case.
* **`EBUSY` after the first second.** A walk that comes to a mount whose unmount has waited longer than a second may still be answered `EBUSY`. `tmpwalkmusl` met none in twelve runs.
* **The last head under the loads.** `namesmusl`, `inotifyloadmusl`, `tmpwalkmusl` and the power cuts ran on the join and not again on ae3562d5b, whose file systems are the same.
