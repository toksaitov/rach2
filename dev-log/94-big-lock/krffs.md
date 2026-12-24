# KRFFS without the big lock

Task #6945, the KRFFS of step 94-9.9 of [the plan](plan.md) and the root of 94-4.4. Written on 24 December 2026. The code is on `later/lock-out`, 68bc413134, and not installed. The base of the counts and answers is 90c19c7b45, and Linux's lines are 6.18.67's. The chat has not read it.

KRFFS is the file system of the first root, which a guest and the recovery system start from, in memory or on a disk, and of volumes that `mount` places. The root had code of its own beside a volume's. Now both are one type.

* **No call on a file or a name of a KRFFS takes the big lock.** On the base each took it 1 to 27 times. A creation and its removal held it for 3.9 ms on a root on a disk, and 0.5 ms on a volume.
* **Nothing else on the machine takes it for a KRFFS either**, but the mount and the unmount of a volume. While one was mounted, every walk that slept, every mount call and every sync took it.
* **What is written to a disk, and in which order, is as before** ([below](#the-disk)).
* **Twenty-four races were forced** on x86-64, i686 and the lock checker's kernel. Each goes wrong without its protection and right with it.
* **Seven answers of 452 differ from the base**, all nearer to Linux's ([below](#what-answers-otherwise)).
* **One hole was mine**, in the clean mark of a root at a power off. Its repair is #6944's, 8c9c66bde8.

## What the big lock guarded

A KRFFS is a ring of nodes, each a header with the file's name and its bytes after it. A file that grows past its room moves to another place in the ring. On the base a pointer to the header was the file, so a move had to find everyone who held the file and tell them: every descriptor table, socket, loop device, watch, mapping, working directory and mount. Only the big lock kept those still.

Now a node that somebody holds has one record in memory, which stays where it is and says where the node is. A move changes one word of it. The walks over the holders are gone.

| What | The base | Now | Linux's ext2 |
|---|---|---|---|
| the table of nodes in memory, and the last put | the big lock; the root had no table | a spinlock of the volume, `lock` | `inode_hash_lock`, fs/inode.c:65 |
| who holds a file | the walks over all holders | a count in the record | `i_count`, `iput`, fs/inode.c:1945 |
| one write of a file at a time | the big lock and the namespace lock | the file's `write` | `i_rwsem`, include/linux/fs.h:848 |
| a file's bytes, for a reader | the big lock | no lock: the copy is made again when the file moved or was cut meanwhile | the folio's lock and flags, mm/filemap.c:2510 |
| a file's place and length | the big lock | `ring`, shared | `truncate_mutex`, fs/ext2/ext2.h:674 |
| the free blocks | the big lock and the namespace lock | the namespace lock, and `ring` alone for each header stored | a lock for each group, `s_blockgroup_lock`, 102 |
| the names, for a lookup and a listing | the big lock | `ring`, shared; a change of a name has it alone from its first look to its end | the directory's `i_rwsem`, shared, fs/namei.c:1832 |
| mode, owner and times | the big lock | the namespace lock and `ring`; a walk reads a copy under `lock` | `i_rwsem`, and no lock to read |
| the pages of a root on a disk | the big lock | a spinlock of the page cache, let go for each read, write and flush | the folio's lock, mm/page-writeback.c:2903 |

The order is ext2's: the file's `write`, the mount's namespace lock, `ring`, a buffer or the page cache's lock, `lock`. All but the last two are sleeping locks.

**One change of a volume still runs at a time**, from its first request to its last, under the namespace lock. That keeps the order on the disk. It is coarser than ext2, where two files grow side by side. A read waits for no write. It does wait while a name is made, moved or removed, since a lookup must not see half of that.

**The page cache of a root on a disk** let a reader poll for the disk with interrupts off. Now the reader sleeps, and a second reader of the same page waits for the first one's read.

## The count

[count.c](krffs/count.c) makes each call 100 times in a guest of four processors and reads `bkl/calls`. The base on x86-64, holds and their length for one call:

| Call | Root on a disk | Volume |
|---|---:|---:|
| `stat` | 2, 1.2 us | 2, 1.0 us |
| open and close | 3, 1.7 | 3, 1.5 |
| read of 4 KiB | 1, 1.2 | 1, 0.5 |
| write of 4 KiB | 1, 106 | 4, 45 |
| `fstat` | 1, 1.8 | 1, 0.1 |
| listing | 3, 8.5 | 3, 1.1 |
| `fsync` | 1, 4.4 | 2, 0.3 |
| `ftruncate` | 1, 3498 | 10, 194 |
| `chmod` | 2, 139 | 2, 1.7 |
| `flock` and unlock | 2, 0.1 | 2, 0.1 |
| `statvfs` | 2, 1.5 | 2, 1.2 |
| `mmap`, a touch and `munmap` | 3, 1.5 | 2, 0.5 |
| create and `unlink` | 7, 3881 | 27, 470 |
| `mkdir` and `rmdir` | 6, 3318 | 26, 527 |
| `rename` | 3, 1180 | 8, 180 |
| `bind`, close and `unlink` | 7, 3205 | 27, 580 |
| `chdir` | 2, 1.2 | 1, 1.4 |
| `sync` | 1, 44 | 3, 3.6 |
| `vfork`, `execve`, exit and wait | 1, 0.2 | |

**Every row is 0 now**, on x86-64 and i686. The lock checker's kernel counts 2 for the mapping, which is its own check of the resident pages, as [the page on mappings](mappings.md) says.

An unmount and a mount of a volume took it 21 times for 3.8 ms, and take it 15 times for 3.9. #6954 takes them out: [volumes.md](volumes.md).

How long a call takes was not measured.

## The disk

[writes.c](krffs/writes.c) makes a fixed row of changes on a root on a disk and on a volume: files written, cut, grown, moved, renamed and removed, some held open, directories, times, syncs and an unmount. The host records every request ([requests.py](kernel-threads/requests.py)). `fsck.krffs` finds nothing on any of the disks.

| | Writes | Flushes | Base and now |
|---|---:|---:|---|
| root, x86-64 | 2256 | 1662 | the same in every run |
| root, i686 | 2245 | 1662 | the same in every run |
| volume | 2325 | 1843 | the same, or one of the other orders below |

**On a volume the order hangs on the clock, on the base too.** When a sector's edge cuts a file's time, a write must not leave half of a new time. So when both halves would change, the file moves (`krffs_prepare_data`). For one file of this row the edge lies after the low bytes of the seconds. A write in the same second as the one before it stays in place, and a write in a later second moves the file. I saw both in the logs of two guests of the base. The row therefore has two other orders, of 2331 and 2332 writes, and once a third, of 2301. The base's checker kernel gave the first three of these four orders within one batch of five guests, and the kernels of this task gave only those three. This code has not changed.

[syncs.c](krffs/syncs.c) makes, moves, cuts and removes files beside `sync`, `syncfs`, `fsync` and unmounts for 4 s. Some 300 changes beside 800 to 3,000 syncs on each of the three kernels lost no byte, and `fsck.krffs` finds nothing.

## The races, forced once

[hold.py](krffs/hold.py) puts a pause into each window and a switch over each protection, and [races.c](krffs/races.c) has the second program come in the pause, once without the protection and once with it. The first ten rows are forced on the root and on a volume. The same on x86-64, i686 and the lock checker's kernel, which reported nothing.

| Race | Without the protection | With it |
|---|---|---|
| a read and a move of the file | 512 bytes of another file | its own bytes |
| a read and a truncation | 512 bytes of another file | 0 bytes |
| a lookup and a move | the file is found without its bytes | found whole |
| the last put and a lookup | finds a record that is being freed | makes a new one |
| an open of a directory and its `rmdir` | both succeed | the `rmdir` is `EBUSY` |
| two appends | 1050 bytes of 1400 | 1400 |
| a change of both times and a `stat` | one of the two new times | both |
| a rename over a name and a listing | the name is missing | it is there |
| two first lookups of one node | two records for it | one |
| a last put that frees the node, and a creation | the new file is not there | it is |
| two readers of a page that is not in memory | the second reads a page not yet filled | waits, both right |
| a store and the write of its page | the store is lost | kept |
| a store of two pages and an eviction | 4 bytes of 8 | 8 |
| an `fsync` and a write in flight | ends before the write | ends after it |

An unlink beside the last close of the file came out right with every protection, and needs none of its own.

## What answers otherwise

[answers.c](krffs/answers.c) prints 452 lines, and seven differ, the same seven on every kernel:

* The link in `/proc/PID/fd` of a file without a name shows its path with ` (deleted)`, as on Linux. It showed the directory, or `/` on the root. Four lines.
* On the root a `connect` to a socket file that was renamed succeeds. It was refused.
* On the root a file under a loop device can be removed. It was `EBUSY`. A rename over it succeeds too.
* On a volume an `unlink` whose path is too long for the format is `ENOENT`, since no such file can be there. It was `ENAMETOOLONG`.

Other calls of my small programs, and reading the code, show more:

* On a root mounted read-only, `link` and `unlink` are `EROFS` before any other error, as on the other types.
* An `unlink` or a `rename` answers 0 once the name is gone. When freeing the node then fails, the volume halts. It was `EIO`, for a removal that had happened.
* An `rmdir` on the root of a directory that only a walk holds succeeds, or is `ENOTEMPTY`. It was `EBUSY`.
* A `chmod` whose file was removed after its walk changes that file and is 0. When the directory was removed it is `ENOENT`.
* A write to the root is no longer cut at 64 KiB for each call.
* A relative path may be 4095 bytes long. The root counted its directory's path too.
* The debug shell's commands go through the VFS, like any program's.

## Faults met on the way

* **A root on a disk could be marked clean over a change that was half made**, a fault of this task. The shutdown asks once whether a change is under way, writes everything out and clears the dirty flag. The big lock kept other processors' writers out in between, and no longer does. The readers of #6944 and #6954 found it, and [power.c](volumes/power.c) forces it. The repair takes the root's namespace lock for good before the look. It is #6944's 8c9c66bde8 and lands by itself. Until then a guest with a KRFFS root on a disk has the hole. An installed system does not start from one.
* **A listing of a volume could go on inside another file's bytes**, on the base. A read of a directory began where the last had ended, and a removal could have made that place part of a file. It now starts at the ring's start each time and skips what it has shown.
* **A new socket could answer for a removed one**, on the base. A socket, a pipe and a lock were found by the place of their node, which another file may have by then. They are found by the record.
* **A directory that had been bound stayed in use after the unmount**, a fault of this task until a67e2c8fe8.
* **`mount` on a target that is not there answered `EBUSY`** when the device was already mounted, where it must be `ENOENT`, since 7998ee41f6 on this branch. 8d452ae1ee repairs it.
* **Five places changed a mount's flags without the step that all changes of them take**, which the big lock had hidden. A halt beside a remount could lose one of the two. 5e5c74de0d.
* **The walk gate of debugfs had a stop that no walk reached** since ext2 left the namespace lock, so a row of `vfsprobe` tested nothing. The row stops elsewhere now (1806e5cbde).

## What still takes the big lock

* The making and the end of a KRFFS volume, until #6954 is on `later/lock-out` ([volumes.md](volumes.md)).
* The opens of devices, the setting up of a loop device, `F_SETPIPE_SZ`, and the shutdown, on a KRFFS as on any other type.

**Left as they were:** `rmdir` of a directory that a program has open or stands in is `EBUSY`, and Linux removes it, since the format has no place for a directory without a name. A shrinking file finds its private mappings by the number the file had when it was opened, which on a volume a move changes.

## The checks

On x86-64, i686 and the lock checker's kernel, in guests on WSL:

* on 68bc413134, the count, the 452 answers, the requests of `writes.c` and all of `races.c`;
* on ae530d81cd, `syncs.c`;
* on cb919840c3, x86-64 alone, the suites' own programs for mounts, walks, loop devices and KRFFS and 49 small ones: what fails there fails with the same words on the base.

Two rows of `vfsprobe` on an ext2 root fail. `shared-links` fails on the base too. `walk-fault`, a walk of `/proc`, is not reached on the base. Neither touches a KRFFS, and neither is repaired.

The host tests of what changed ran alone and pass: `open`, `corefile`, `krffs`, `krffsmount`, `pagecache` with its two others, `lock`, `fd`, `name`, `exit`, `loop_attach` and `mm`. The power cuts of KRFFS are in `krffs`.

**Not checked:** the suites, a guest that starts from a KRFFS for longer than these programs, and the LENOVO, which has no KRFFS.

## Running the programs

[run.sh](krffs/run.sh) starts a program as process 1 on each kernel named, side by side, and prints its lines. `W` is a directory with the kernels in `k/`, whose names end in `64`, `32` or `dep`, and `TREE` a built tree, for its musl and KRFFS tools. `ROOT=disk` starts from a KRFFS on a disk, and `LOG=1` keeps the requests of both disks and checks them at the end. `sh run.sh count KERNEL`, `LOG=1 ROOT=disk sh run.sh writes KERNEL`, and so `syncs`. After `sh run.sh answers OLD NEW`, [cmp.sh](krffs/cmp.sh) `OLD NEW` prints the lines that differ. For `races`, run `python3 hold.py TREE` in a clean checkout, build its kernels and start them with `ROOT=disk`.
