# FAT, exFAT, the overlay, FUSE and the mount calls in steps without the big lock

Task #6939, step 94-9.9 of [the plan](plan.md) but for KRFFS, and the calls that step 94-9.8 left. The code is on `later/lock-out` and on `later/other-volumes`, 691a40aad9, and not installed. It was written over the eighteenth system, 1772d1a360, up to 6ca92f298f, and then joined with the other parts ([below](#on-laterlock-out)). The chat has read FAT and exFAT (13f021083b, 3cb8ce58dd); the overlay, FUSE and the join nobody else has. The base of the counts is 6e28cf0549, and Linux's lines are 6.18.67's.

* **No call on a file or a name of these four takes the big lock.** On the base each took it 1 to 21 times, but for the overlay's reads.
* **A slow stick holds up nobody else.** An open of `/proc/self/maps` waited up to 1.0 s beside a FAT stick that takes 200 ms for a request, and up to 2.4 s beside an exFAT one. Now it takes 0.2 ms at most in the same guest, and nothing else there more than 1.2.
* **A FUSE server that never answers holds only those who asked it**, and SIGKILL ends their wait.
* **The disk gets the same requests in the same order** on FAT and exFAT.
* **An overlay or a FUSE is mounted without the big lock** and takes it once at its end, for 1 us at most. On the base an overlay took it for 0.5 ms and 0.6.
* **Seventeen races were forced** on x86-64, i686 and the lock checker's kernel. Without its protection each went wrong, and with it none did. An eighteenth, which I took for a fault, was none.

## The count

[count.c](other-volumes/count.c) makes each call 100 times in a guest of four processors and reads `bkl/calls`. The base on x86-64, holds and their length for one call; i686 has the same holds, but for two more in FUSE's `stat` and `fstat`.

| Call | FAT | exFAT | Overlay on ext2 | FUSE |
|---|---:|---:|---:|---:|
| walk (`stat`) | 1, 0.7 us | 1, 0.7 us | 0 | 9, 39 us |
| open and close | 2, 1.4 | 2, 1.4 | 0 | 21, 120 |
| open to write, and close | 2, 1.4 | 2, 1.5 | 1, 0.8 | 21, 99 |
| read of 4 KiB | 1, 0.8 | 1, 0.4 | 0 | 1, 1.0 |
| write of 4 KiB | 7, 99 | 7, 97 | 1, 0.6 | 3, 8.2 |
| `fstat` | 1, 0.2 | 1, 0.2 | 0 | 3, 6.4 |
| listing | 3, 0.9 | 3, 0.8 | 0 | 9, 30 |
| `fsync` | 3, 0.2 | 3, 0.2 | 2, 4.1 | 3, 5.7 |
| `ftruncate` | 14, 292 | 7, 133 | 1, 14 | 5, 22 |
| `statvfs` | 1, 0.7 | 1, 0.7 | 0 | 9, 51 |
| create and `unlink` | 7, 86 | 11, 213 | 2, 2.4 | not counted |
| `mkdir` and `rmdir` | 19, 429 | 14, 232 | 4, 14 | not counted |
| `rename` | 3, 41 | 3, 43 | 10, 195 | not counted |

The FUSE server itself took 17 holds for one `stat`, 25 us. **Every row is 0 now**, the server's too, on the three kernels.

A mount and an unmount of a volume still take it, and give it back while they wait for the disk. Holds and their length, from a root of ext2 as an installed system has it, the same holds on i686:

| | Base | Now |
|---|---:|---:|
| FAT, mount and unmount | 5, 1.3 ms and 15, 1.1 ms | 5, 1.3 ms and 13, 1.1 ms |
| exFAT, mount and unmount | 17, 2.6 ms and 14, 0.8 ms | 17, 2.8 ms and 12, 0.9 ms |
| overlay on ext2, mount and unmount | 1, 0.5 ms and 2, 0.6 ms | 0 and 1, under 1 us |
| FUSE, unmount | 3, 0.7 ms | 1, under 1 us |

While a KRFFS is mounted each takes it 1 to 4 times more.

## The longest wait beside a slow volume

One process works on the slow volume without a pause, on a stick of 200 ms a request or a FUSE server that sleeps 200 ms before each answer, and five others make one call each, over and over. The longest of some 4,000 to 20,000 calls, in ms, x86-64 and i686:

| Call | Beside nothing, base | now | Slow FAT, base | now | Slow exFAT, base | now | Slow FUSE, now |
|---|---:|---:|---:|---:|---:|---:|---:|
| open and read of `/proc/self/maps` | 0.1, 0.3 | 0.1, 0.1 | 900, 997 | 0.2, 0.2 | 1399, 1200 | 0.1, 0.2 | 0.3, 0.6 |
| `stat` on the first root | 0.1, 0.1 | 0.1, 0.6 | 3.9, 6.1 | 0.1, 0.2 | 1.1, 0.8 | 0.1, 0.1 | 0.8, 0.6 |
| read on the first root | 0.1, 0.1 | 0.1, 0.4 | 3.4, 4.5 | 0.2, 0.1 | 0.8, 0.5 | 0.3, 0.1 | 0.6, 0.3 |
| create and `unlink` on a tmpfs | 0.1, 0.1 | 0.1, 0.1 | 3.5, 4.2 | 0.9, 0.2 | 1.5, 0.9 | 0.2, 0.3 | 0.6, 0.4 |
| `fork` and wait | 2.3, 0.9 | 0.8, 0.5 | 6.8, 8.8 | 1.2, 0.9 | 3.4, 3.3 | 0.5, 0.5 | 1.1, 2.2 |

These are of 6ca92f298f on a quiet host. On `later/lock-out` 9a756cc613 gave 0.2 to 0.4 ms for `/proc/self/maps` beside the sticks. The later commits were counted while the host had more to run than processors: the longest call took 7 ms beside nothing and 11 beside a slow volume, a `fork` 18 and 24, so those runs say nothing about the locks.

In an earlier run the base's `/proc/self/maps` waited 2.4 s beside the exFAT stick. On the lock checker's kernel no call of ours took more than 1.7 ms. In a pair of guests side by side, both with an ext2 root, the base's open waited 1000 and 1399 ms beside the two sticks and ours 1.9 and 1.9, and no other call of either took more than 6.5.

**The stick was not waited for under the big lock on the base either**, since any sleep gives it back. What waited was the open in `/proc`. Its walk was checked against a count of all changes of names, on any mount. A create under way on the stick had that count odd, and sent the open to the way under the big lock, where it waited for the change to end. ff5826b814 checks it by the names that its own walk noted, as every other open is.

**On the base a program could stay in one call beside a slow FUSE.** An open with `O_CREAT` began its walk again whenever any name had changed meanwhile. While others make and remove files, and an answer takes 200 ms, that is every time: after 5 s one open had sent 8 LOOKUP and 17 GETATTR, and no CREATE. Now it goes again only when a name of the same directory changed. Four of the six guests that counted on the base did not come to the end of their part beside the slow FUSE in 60 to 100 s, which fits but was not traced there. So the table has no base for it; the two that did come to the end waited up to 21 and 16 ms.

## What each lock guards

| What | Linux | Ours |
|---|---|---|
| FAT, exFAT: the writes and truncations of a file | `i_rwsem` (`generic_file_write_iter`, mm/filemap.c:4427) | the file's `write`, which the VFS takes first |
| changes of names, the table of clusters, the free count | `s_lock` (fat.h:81), `fat_lock` (79); exFAT `s_lock`, `bitmap_lock` (exfat_fs.h:275) | the mount's namespace lock, for the whole change |
| entries of the directories, for a lookup and a listing | `s_lock` (namei_vfat.c:707, dir.c:608) | the volume's `names`, held by a change to its end |
| the nodes in memory, a node's last put, a file's length and first cluster | `inode_hash_lock` (fat.h:100) and the inode's own | the volume's spinlock `lock` |
| the overlay: one copy up of a file | `ovl_inode_lock` | the file's `copying`, which SIGKILL ends |
| two names of one upper file | the upper inode's `i_rwsem` | the upper inode's write lock, taken by a write through the overlay |
| what a lookup or a listing sees of a change | the directory's `i_rwsem` | `fs->tree`, held to write only while the layers stand between two states |
| FUSE: the queue, the requests, the nodes, their attributes and pages | `fiq->lock`, `fc->lock`, `fi->lock`, `i_rwsem` | one sleeping lock of the connection |
| all pages of FUSE files, for reclaim | the page cache's | `page_lock`, a spinlock |
| the list of the connections that fusectl shows | `fuse_mutex` | `fuse_connections`, a spinlock |
| a context of `fsopen` | `uapi_mutex` (fs/fsopen.c:56, 474) | the context's lock, killable |

**FAT and exFAT.** One change of a volume runs at a time, from its first request to its last, as before. That is what keeps the order on the disk. A lookup waits for a change of names on the same volume, and not for a write of a file's bytes. A read waits for no write. It notes how often the file was cut, copies, and reads again when that number moved, since a cluster may have become another file's by then.

**The overlay.** An open that copies a long file up holds up no other change of the overlay. The copy gets its name under `fs->tree`, and none if the file was removed meanwhile.

**FUSE.** The connection's lock is let go for every wait for the server, for every copy to or from a program's memory, whose fault may ask the same server, and for work on a backing file. So one lock is enough where Linux has several: no holder waits for the server. A change of names holds the mount's namespace lock while the server works, as Linux holds the directory's `i_rwsem`. SIGKILL ends a wait for that lock as well, and a killed thread sends nothing more. `/proc` reads the path of a FUSE file from its record and does not ask the server.

**The walk.** The name cache keeps no name of FAT, exFAT or FUSE, since several spellings name one file, or the server says how long a name stands. A walk without the big lock asks the type for each name (`VFS_NAMES_ASKED`), and goes again when a name of the same directory changed meanwhile.

## The calls that make a mount in steps

Loop d took these calls off the lock at the same time, in 59085eb5c3 on `later/lock-out`, and that version stands. Mine was dropped at the join, but for one thing: SIGKILL ends the wait for a context's lock. [steps.c](other-volumes/steps.c) counts each call once, in a guest whose root is ext2, on x86-64 and on the join.

| Call | Base | Now |
|---|---:|---:|
| `fsopen`, the options of `fsconfig`, `fsmount`, `fspick`, `open_tree` with a clone, `mount_setattr` by a path, a read of the messages, the close of a context | 1 | 0 |
| the close of a detached tree | 2 | 0 |
| `FSCONFIG_CMD_CREATE` of tmpfs or `proc` | 1 | 0 |
| the same of an overlay | 1 | 0 |
| the same of FAT, of exFAT | 3, 9 | 2 or 3, 9 |
| `FSCONFIG_CMD_RECONFIGURE` | 1 | 1 |
| `open_tree` without a clone | 1 | 0 |
| `move_mount(fd, "")` | 2 | 0, 1 for `proc` |
| `mount_setattr(fd, "")` | 1 | 0 |
| `fspick` of `.` or of a descriptor itself | 1 | 1 |
| the close of the only mount of a FAT | 10 | 8 |

All 70 answers are those of the base, on x86-64, i686 and the lock checker's kernel, errors among them. While a KRFFS is mounted these calls take the lock as `mount` does.

A context has a lock of its own, so two threads that make one context make one mount, and the second gets `EBUSY`. On Linux any signal ends the wait for it; ours ends by SIGKILL alone.

## On later/lock-out

`later/lock-out` holds what all loops take off the lock. This part went onto it in 7a1c863114, and its last commits in 7d0b9279f9 and 691a40aad9. Three things came of the join:

* The mount calls in steps are loop d's, as said above.
* io_uring's calls run there without the big lock, so an entry of FUSE's ring holds its io_uring by a reference of its own (`uring_hold` in `publish_entry`, `uring_put` in `drop_entry`).
* FUSE's `cache_shrink` already runs without the big lock: it takes the pages' spinlock and only tries a connection's. Loop a's `task/6940` puts `bkl_enter` there, and at that join this version is the one to keep.

An overlay and a FUSE have the value `VFS_ENDS_MOUNTS` of `ends_unlocked`, which says that `mount` and `unmount` of the type run without the big lock.

## What is written

[writes.c](other-volumes/writes.c) makes a fixed row of changes on a FAT and an exFAT disk: files written, cut, grown, renamed and removed, some of them held open, directories made, moved and removed, times, syncs, a full directory, a mapping and an unmount. The host records each request with its data ([requests.py](kernel-threads/requests.py)). The logs of the base and of 691a40aad9 are the same byte for byte on x86-64, i686 and the lock checker's kernel, and `fsck` finds nothing.

| | Writes | Flushes |
|---|---:|---:|
| FAT | 1797 | 1752 |
| exFAT | 1235 | 1012 |

**The power cuts exist in the host tests**, which stop the disk at each write of a change and read what is left. Run once, on 6ca92f298f: `fat32` passes, with 603, 704 and 543 stops, and so do the 469 stops of `exfat`. Three rows of `exfat` could not run here, since they need an image that `mkexfat_external.sh` makes on another system.

**Four things differ, none of them in a request of that row:**

* `rmdir` of a directory that a program holds, and a rename over one, answered `EBUSY`. Now they succeed as on Linux. The entries go at once, in the old order, and the clusters at the last close, as an unlinked file's do. A power cut before that leaves clusters that no file has, as it does for a file. Nothing can be made or found in such a directory (`ENOENT`).
* `st_nlink` of a removed file or directory that is still open is 0.
* **A `chmod` or `utimensat` on a directory that a program had reached by a child's `..` wrote 32 bytes into the child's first cluster**, over its entries. It writes the directory's own entry now. The host test has a row for it, which fails on the old driver.
* FUSE sends no GETATTR for the last name of a walk, nor for a directory in which a change of names looks. The LOOKUP before it brought the attributes.

## Faults met on the way

* **A `write` to a file of an overlay answered 0** when the first page of the buffer had just left memory. The VFS brings the page in and goes on (c81f89e104, in the eighteenth); forced below.
* **A tmpfs under an overlay could stop the kernel.** The overlay removes a directory of its upper layer with the parent's lock alone, and tmpfs asserts the lock of the directory too. tmpfs takes it now, as ext2 does (d33cc232cc).
* **Appends through two hard links of one file of an overlay** each had a lock of their own name, and could write one over the other. They share the upper inode's lock now.
* **A FUSE request was shown to the device before it was known whether the ring would carry it.** Without the big lock a poll could then report a request that no read found, and the suite's own check of the ring failed 1 time in 12 while this was written. It is offered once that is known (54df43e437).
* **A removal beside the last close of a directory lost clusters** of FAT and exFAT, a fault of mine that the chat found by reading. `fat_put` and `ex_put` read the node's parent before the node left the list. An `rmdir` in between gave the node a hold on the parent, which nobody gave back, and when the parent was removed later its clusters stayed taken until a check. It is read afterwards now (691a40aad9); forced below.
* **An entry of the ring's list was followed after a sleep** in which it may have gone, on the base too. The list is walked again from its head. Found by reading.
* **The lock checker reports the power off with two disks mounted**, as one lock taken twice: `shutdown_mount` in `kernel.c` takes the lock of each mount in turn and keeps it, and the checker knows them by one name. The base does the same, and nothing hangs.
* **An append of a killed program could cover another's**, a fault of 54df43e437 that the chat found by reading. SIGKILL ends the wait for a FUSE mount's lock, and the caller went on without it. A request is refused then, but a write into the writeback cache or to a passthrough file sends none: it read the size, and its bytes landed there, whatever another program had appended meanwhile. Such a write is `EINTR` now, before the size is read, and so is a piece of a core dump (f0a56303d9). The other calls that take this lock on a FUSE file send a request before they change anything. A loop device's write goes on, since it has a place of its own and would be lost.
* **One fault that I named was none.** The message of e069d631ff says that a close by another thread beside `fsmount` left a tree mounted for good. The call that allocates a descriptor keeps its number to the call's end, so the close waits. The forced run showed it, and f865f18f6e takes the check back.

## The races, forced once

[hold.py](other-volumes/hold.py) puts a pause into each window and a switch over each protection, and [races.c](other-volumes/races.c) has the second program come in the pause, once with the protection and once without. The same on x86-64, i686 and the lock checker's kernel, which reported nothing. All on 691a40aad9, but for the ring's, which the pause makes likely and not certain: on 6ca92f298f it went wrong on all three kernels, on the join in 2 runs of 12.

| Race | Without the protection | With it |
|---|---|---|
| overlay, two programs open one lower file to write | the second copy replaces the first, whose write is lost | the second waits, both writes are there |
| overlay, a write whose buffer's page leaves memory | answers 0 of 4096 | 4096 |
| `fsconfig`, two makes of one context | both answer 0 | 0 and `EBUSY` |
| FAT and exFAT, a lookup and a new file in the slot it reads | the new file shows 1000 bytes of 5000 | 5000 |
| FAT and exFAT, two appends | 8192 bytes of 12288 | 12288 |
| FAT and exFAT, a lookup and the last put of the node | finds a node that is being freed | makes a new one |
| FAT and exFAT, a read and a truncation whose clusters another file takes | 512 and 4096 bytes of the other file | 0 bytes |
| FAT and exFAT, a removal of a directory and its last close | the parent's cluster stays taken | none is lost |
| FUSE, an answer and the last put of the node | finds a node that is being freed | makes a new one |
| fusectl, a lookup and an unmount | finds a record that is gone | the unmount waits |
| FUSE, SIGKILL to a program that waits for the mount's lock beside a silent server | never ends | ends at once |
| FUSE, a request between the ring and the device | the server's read finds nothing (`EAGAIN`) | right |
| `fsmount` and a close by another thread | needs none | the tree ends, the disk is free |

[append.c](other-volumes/append.c) forces the append of a killed program, on a kernel with [append-hold.py](other-volumes/append-hold.py). One program holds the mount's lock with a request that waits, a second waits for the lock to append 8192 bytes and is killed there, and a third appends 4096. The same on the three kernels, on f0a56303d9:

| The append | Without the look for the lock | With it |
|---|---|---|
| writeback cache, `write` and `writev` | all 4096 bytes of the third are lost | all there, none of the killed one's |
| passthrough file, `write` and `writev` | all 4096 bytes of the third are lost | all there, none of the killed one's |

A lookup in fusectl still has the big lock, since its type has no marks yet, so `hold.py` gives it back there: the list's own lock is tried alone.

[making.c](other-volumes/making.c) puts the mounts side by side for 4 s on four processors: two programs make, use and unmount overlays, two do so with FUSE, one mounts two FUSE at once from one descriptor, and one reads fusectl and `mountinfo`. Some 1,600 to 2,100 overlays, 3,400 to 3,900 FUSE and 225 to 349 pairs on each kernel gave no wrong answer, of each pair exactly one mount succeeded, and the list was empty at the end.

With the silent server, which never answers a CREATE, three programs worked on beside it: a read of a file of the same mount that is in memory, another FUSE, and other files. SIGKILL ended the asking call too.

## What still takes the big lock

* The making and the end of a FAT, an exFAT and a `fuseblk`, for the table of the disks (#6948). Their waits for the disk give it back.
* The pages in memory of the files of an overlay or a FUSE at its end (`filemap_unmount`), a step of the end of a mount (#6954). `splice` of `/dev/fuse` has left it since ([copies.md](copies.md)).
* FUSE's ring, whose buffers are pinned pages: the pins and their withdrawal, `mm/pin.c` and `mm/notify.c` (#6941, #6942).
* The files of fusectl, whose list has a lock of its own and whose type lacks the marks, which #6944 does away with.
* A reconfiguration of a mount (`config_change`) and a remount, which no card names yet.
* The thread of virtiofs and its mounts, since nothing here can run them.
* KRFFS, a backing file on it, and everything about mounts while one is mounted (#6945).

**Left, and other than on Linux:** an append to a passthrough file goes to the size the daemon answers. Linux hands the append to the backing file, which knows its own end (`fuse_passthrough_write_iter`, fs/fuse/passthrough.c:74). With a daemon that answered an old size, the second part of a `writev` landed on the first, 2048 bytes of 4096. With one that answers the size of its file nothing was lost.

**Coarser than Linux, by choice:** the changes of one overlay run one at a time, so a `chmod`, `rename` or `link` of a long lower file holds the others up while it copies. A lookup on FAT waits for a change of names anywhere on the volume, as under Linux's `s_lock`. A wait for a FUSE write-back does not end by SIGKILL, as on Linux.

## The checks

On x86-64, i686 and the lock checker's kernel, in guests on WSL, on 6ca92f298f and again on `later/lock-out`, there on 691a40aad9 but for the count, which is of f70ae1386e, two commits earlier:

* the count, the 70 answers of `steps.c`, the requests of `writes.c`, the 33 rows of `races.c` and, on the join, `making.c`;
* the overlay's own check, with its layers on tmpfs and on ext2;
* FUSE's four own checks, `core`, `cache`, `io` and `uring`. Before the join with the eighteenth `uring` ran 30 times and the others 15 times on each kernel, for the fault of the ring.

The host tests `fat32` and `exfat` ran on x86-64, on 6ca92f298f. The other host tests and fuzz harnesses that hold a changed file link, five of them after a repair, and were not run.

**Not checked:** the suites, a desktop, a real stick and the LENOVO. virtiofs is only compiled, since this host has no `virtiofsd`.

## Running the programs

[run.sh](other-volumes/run.sh) makes the disks, starts a program as process 1 on each kernel named, side by side, and prints its lines. `W` is a directory with the kernels of [build.sh](memory-files/build.sh) in `k/`. `sh run.sh count KERNEL`, `LOG=1 sh run.sh writes KERNEL`, `ROOT=ext2 sh run.sh steps KERNEL`, and so `making`. For `races`, which needs `ROOT=ext2` too, build with `hold.py` as the third argument of `build.sh`, in a clean checkout. `append` needs `ROOT=ext2` and `append-hold.py` in its place. For the ring's race, run FUSE's check `uring` on that kernel with the words `race.wide race.ring`, and with `race.wide` alone for the right case.
