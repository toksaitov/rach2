# What making, renaming and removing a name costs beside Linux

[Issue #6916](https://github.com/toksaitov/rach2/issues/6916) asked that a change of a name cost what it costs on Linux. A start of Steam makes 21,600 such calls, 19,300 of them in `pressure-vessel`, which sets up its container. Measured on 23 and 24 December 2026 at 39723e030, the seventh system, at eedb6ba8b of `later/name-changes`, which is that system with this work, and on Linux 6.18.67. The work is in the ninth system, `later/ninth` 4f6c048cf.

* **In memory the calls cost what Linux's do.** That holds for the five that a start makes by the thousand, `mkdir`, `link`, `symlink`, `unlink` and `rmdir`, each at about half of what it cost before.
* **On the disk making a name costs less than on Linux, and a removal more:** 20 to 45 us of the processor's time against 2 or 3. A removal writes its directory's block in the call and waits for it. What is written, when and in what order was not to change here, so that stays, with the proposals of [steam-writes.md](steam-writes.md) for it.
* **The disk gets the same requests in the same order as before,** by the lists of eight loads.
* Two calls still cost more than on Linux in memory, a creation by `open` and a rename. `pressure-vessel` makes some 70 and 40 of them in a start, which is a fraction of a millisecond.

## The load

[`treecost.c`](../92-apps/unlink-cost/treecost.c) is the init of a guest with 4 processors. Its case `p` makes the calls that `strace` shows of `pressure-vessel`: a copy of a tree of 6,602 files, 1,252 directories and 1,528 symbolic links, 200 files replaced by a new one that is renamed over them, and the removal of the copy. Each name is relative to a descriptor of its directory, opened from the top one name at a time. `tc.bwrap=1` puts it in a root like bwrap's, a tmpfs in a mount namespace of its own.

A start makes these calls between much other work, so they do not find the processor's caches warm. `tc.cold=2048` reads 2 MiB of the program's own before each call. That is the table to go by.

## What a call costs

Microseconds a call in one guest on the testing host, two runs of five rounds on each kernel in turn, medians:

| tmpfs, cold caches | mkdir | link | symlink | unlink | rmdir | create | rename |
|---|---:|---:|---:|---:|---:|---:|---:|
| the seventh | 4.0 | 5.0 | 2.6 | 2.8 | 2.7 | 6.0 | 5.5 |
| eedb6ba8b | 1.5 | 2.3 | 1.5 | 1.5 | 1.2 | 5.8 | 4.3 |
| Linux | 2.0 | 2.0 | 2.0 | 1.7 | 1.1 | 2.7 | 3.4 |

| tmpfs, warm caches | mkdir | link | symlink | unlink | rmdir | create | rename |
|---|---:|---:|---:|---:|---:|---:|---:|
| the seventh | 2.0 | 3.2 | 1.6 | 1.7 | 1.5 | 4.4 | 4.1 |
| eedb6ba8b | 0.9 | 1.5 | 0.8 | 0.9 | 0.6 | 4.3 | 2.9 |
| Linux | 1.1 | 1.4 | 1.1 | 1.1 | 0.7 | 1.6 | 2.1 |

On the disk the wait hides the work, so the table gives the processor's time, from one run of five rounds. It is counted in steps of 4 ms for all the calls of a kind together, so `link` and `unlink` are good to 1 us and the others to 3 or more. Linux uses its ext4 driver without a journal, as NixOS does. A flush costs nothing in this guest.

| disk, cold caches | mkdir | link | symlink | unlink | rmdir | writes and flushes of the removal |
|---|---:|---:|---:|---:|---:|---:|
| the seventh | 13 | 6 | 3 | 24 | 42 | 6,475, 378 |
| eedb6ba8b | 10 | 6 | 8 | 25 | 45 | 6,475, 378 |
| Linux | 16 | 7 | 18 | 3 | 3 | 0, 0 |

**No start of Steam was timed with it here.** What the seventh system spends on the LENOVO, by the samples of two starts each:

| Processor's time in the calls that change a name, ms | all | the write request | the search for a process's root | the walks to the directory |
|---|---:|---:|---:|---:|
| home on the disk | 484, 544 | 72, 92 | 68, 64 | 20, 24 |
| home in memory | 244, 340 | 0 | 28, 24 | 136, 164 |

The search is gone with dfacd0842. The walks, half of the time in memory, are what 2c6b4a238 cuts.

## The changes

The branch begins with the last four commits of `later/no-passes` ([passes.md](passes.md)), and takes in `later/name-calls` fc665df0d, where a walk without the big lock reads the caller's own text. Then come two commits:

* **2c6b4a238, one walk in place of three.** A change of a name in a tmpfs walked to the directory without the big lock, found that a tmpfs needs that lock, and threw the walk away. It then put the directory's whole path together and walked again from the root, under the lock. Now it walks once, over the caller's own text with a `.` in place of the last name, and takes the lock for the change alone. ext2 walks in the same way and takes no such lock, as before.
* **eedb6ba8b, three small things done once.** A removal and a rename looked the name up once more, with a hold, only to read its immutable and append-only flags. They now read them where the walk without locks finds the node. A removal in a tmpfs read the clock twice and asked for the right to write the directory twice.

## What is left, and why

* **A removal on the disk:** the write of the directory's block, one for each name that the disk had. The rest is spread thin. Of the 164 and 144 ms that `unlinkat` has on the LENOVO beside the request and the search, the store of the inode has the most, 32 and 20 with all that it calls.
* **A rename over a name on the disk,** 410 to 530 us of the processor's time: it makes 25 writes and 2.5 flushes with the creation of the new file, and Linux one write and no flush.
* **A creation by `open` in a tmpfs,** 4.3 us against 1.6: it walks under the big lock as before. 94-4 of [plan.md](plan.md) is its place.
* **A rename in a tmpfs,** 2.9 us against 2.1.
* **The store of an inode in the block cache,** `inode_write`: one hold of the block in place of two would save a start on the LENOVO at most some 25 ms, by the samples. It is the center of what ext2 writes, so it was left alone.

## What a program sees

[`answers.c`](../92-apps/unlink-cost/answers.c) makes each of 15 kinds of call on 67 kinds of path in three ways, as root and as another user, and gives the answer with a digest of the tree after it: 6,030 lines.

* **From the seventh system 18 lines differ,** in a tmpfs and on ext2 alike: the removal of a directory or a file that is the root of a bind says that it is not empty or not a directory, as on Linux, and no longer that it is busy. That is the purpose of dfacd0842.
* On i686 and x86-64 the answers are the same.
* **From Linux 237 lines differ in a tmpfs, and all of them did before.** They are for the later list:
  * The settings `fs.protected_hardlinks` and `fs.protected_regular` are on here and off in a plain Linux guest. Only these make one kernel do what the other refuses.
  * A call that has two reasons to be refused gives the other one: for a name that is not there in a directory that may not be written, for `RENAME_NOREPLACE` over a name in such a directory, for a link into another mount that is read-only, for a directory over a file, and for a file over a directory above it.
  * A removal or a rename of a mount point is busy here before its kind is looked at.

## How it was tried

Each once, on x86-64 and i686, in a tmpfs and on ext2:

* [`change-race.c`](../92-apps/unlink-cost/change-race.c): three processes change the same names of four directories while the directory above moves, mounts come and go over a name, and the right to write one directory is taken and given back. It keeps account of each name, link and inode. No fault in 763,115 calls in memory and 13,534 on the disk on x86-64. The seventh passes it too, and Linux in memory.
* [`namecheck.c`](../92-apps/unlink-cost/namecheck.c) and [`names-race.c`](writes/names-race.c): the path of a directory that moves, 30,000 random changes against a list, and listings and lookups beside changes. No fault.
* The kernel with the lock-order checker made no report in any of the three.
* **The list of writes:** [`writes.py`](../92-apps/unlink-cost/writes.py) keeps each request of a load of `ext2cut`. The loads `renames`, `moves`, `locks`, `tree`, `names`, `saves`, `saves-copy` and `sizes` give the seventh's list to the last request, twice on x86-64 and once on i686.
* **Power cuts:** every cut of `ops`, `ops-root`, `ops-moves` and `renames-beside` passes, 57,669 in all.
* All but the cuts ran again on the tree of 4f6c048cf, the join with the ninth: the races on its three kernels, the answers and the lists on x86-64. No fault, the same answers, the same lists.

**Not checked:** no host test was run. The 403 that link on the seventh by a short build of their own link here too. The two commits have not run on the LENOVO: the ninth's kernel that the manager tried there on 24 December, 945080ef7, has the four before them and not these. The load `places` has no fixed list, since two runs of the seventh differ, and it fails its count of flushes on the seventh as well: 600 moves take 1,759, where it allows fewer than one for 10. Its cuts were not judged.
