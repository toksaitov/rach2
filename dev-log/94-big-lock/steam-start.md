# Where a start of Steam takes a second more than Linux

One start of Steam to its painted sign-in window, on the LENOVO, for [issue #6897](https://github.com/toksaitov/rach2/issues/6897): the records of a0165bb2c (three starts, 23 December 2026) beside those of Linux 6.18.67 (two). Then what the largest row, the removal of names, writes to the disk. Nothing of what is written, or when, was changed. [steam-writes.md](steam-writes.md) has the disk's whole part and [writes.md](writes.md) the decision about it.

* **Ours takes 8.31 s and Linux 7.34.** 0.82 s of the 0.97 pass before Steam's first window.
* **About 0.7 s are the disk, and Linux's record has no disk in it:** its files lay in memory over a disk that was read only.
* **8,937 names removed in a row are 8,937 writes that the calls wait for,** half a second on the LENOVO.
* **`later/removals-in-order` makes 996 of them,** behind the same order: [The repair](#the-repair). It is in no version; the owner decides.
* **What is left beside the disk:** sockets, pipes, reads and writes 0.24 s of processor time, page faults 0.18, names 0.11.

## The start

| Seconds | Ours | Linux | More |
|---|---:|---:|---:|
| to Steam's first window: its container is set up, Steam loads | 5.73 | 4.90 | 0.82 |
| from there to the sign-in window | 2.19 | 2.10 | 0.09 |
| from there to its picture | 0.39 | 0.33 | 0.06 |

The seventh system was measured with its files on the disk and in memory:

| The seventh, seconds to | On the disk | In memory |
|---|---:|---:|
| the first window | 6.16 | 5.45 |
| the picture | 8.74 | 8.02 |

The ninth, 945080ef7, took 8.26, 8.34 and 8.18 s to the picture on the disk, and 7.19 and 7.37 s in memory, where Linux takes 7.28 and 7.40; the manager started it, without the watcher. So the two are level but for the disk.

**Processor time of the kernel, all processors, in s,** from a sample each 4 ms. Linux's sampler files 0.54 s under no call (the entry of every call, `writev`, `mmap`, the calls of 32-bit programs), so both sides are sorted by function here (`cls.py`). A row of 0.10 s is some 25 samples a start and can be off by a fifth.

| | Ours | Linux | More |
|---|---:|---:|---:|
| rename, remove, make a name (21,500 calls) | 0.55 | 0.14 | 0.41 |
| sockets, pipes, reads and writes | 0.53 | 0.29 | 0.24 |
| page faults | 1.08 | 0.90 | 0.18 |
| `fdatasync` (37 calls) | 0.12 | 0.00 | 0.12 |
| names: open, stat, access, close | 1.25 | 1.14 | 0.11 |
| mounts and the rest | 0.14 | 0.05 | 0.09 |
| futex | 0.10 | 0.04 | 0.06 |
| poll, epoll, select | 0.16 | 0.12 | 0.04 |
| fork, exec, exit | 0.20 | 0.20 | 0.00 |
| ioctl | 0.04 | 0.07 | -0.03 |
| mmap, munmap and their kin | 0.27 | 0.34 | -0.07 |
| interrupts and kernel threads | 0.20 | 0.32 | -0.12 |
| the entry and the return of all calls | 0.23 | 0.36 | -0.14 |
| **All** | **4.87** | **3.99** | **0.88** |

| Waits, in s | Ours | Linux |
|---|---:|---:|
| for the disk, while nothing of it ran | 0.35 | 0.00 |
| for a processor, some of it waited | 0.45 | 0.20 |
| for the big lock, all threads; it is in the table above | 0.25 | |

In the first row 0.10 s were the question, for each removed name, which process has it as its root. The ninth asks it only on the KRFFS root (`vfs_leaf_root`).

## The removals

`pressure-vessel` sets up a copy of Steam's runtime in each start and removes the copy of the start before: 7,637 `unlink` and 1,300 `rmdir`, in 932 blocks of directories. Each writes its directory's block and waits (`dir_commit` with `DIR_NOW`, `ext2_dir.c`).

| The same removals on the LENOVO, by the count of removed names each 0.1 s | s |
|---|---:|
| files on the disk | 0.62 |
| files in memory | 0.14 |

The new copy takes 0.55 s in both.

**Each request of a second start in a guest, at 945080ef7,** by the function that asked for it (`iolog.py`, `io.py`). The log holds 16,384 requests and was full 4.1 s into the start. The guest's disk is slower than the LENOVO's, so the shares carry over and the times do not.

| Who writes | Requests | KiB | ms |
|---|---:|---:|---:|
| removals by the container's builder | 8,937 | 35,748 | 1,184 |
| `fdatasync` that writes the whole device, nearly all of it one call of Steam (3,234 requests, 390 ms) | 3,406 | 21,744 | 403 |
| a new inode, whose bitmap has removals in it and goes first | 1,649 | 9,800 | 181 |
| a new block, for the same reason | 333 | 1,320 | 46 |
| other removals | 91 | | 17 |
| `rename` | 121 | | 13 |
| `fdatasync` of one file | 57 | | 8 |
| the write-back thread | 1,741 | 6,964 | 5 |

These are the counts that [steam-writes.md](steam-writes.md) has from 39723e030, made in another way: 9,006 removals there and 9,028 here. **On Linux the same removals write nothing:** the ext2 driver of 6.18.67 writes in the call only with `dirsync` (`fs/ext2/dir.c:444`), and so does ext4.

## What a repair has to keep

The directory's block could stay in the cache, with the file's lower count, and so the freeing of its inode and blocks, ordered behind it (`bcache_order_after`). Some 900 writes would take the place of 8,937, and no call would wait. `task/6897-old-names` does this for a file that keeps another name, and rests unjoined, since [writes.md](writes.md) proposes a journal in its place. **The owner decides, after the `fdatasync` of #6926.** Whichever it is, the reading found these:

* **The trap of 1c74d2048.** On 19 December 2a42f0d43 left the old name's removal of a `rename` in the cache, and on 23 December 1c74d2048 took that back: a loss of power could take a synced file's only name, or bring its older namesake back. So the names that stay go to the disk first (`links_commit` does this), and a new name waits for a removal of the same name that is still in the cache in another block of the directory.
* **One block of a directory at most may hold such removals.** A chain of blocks ordered behind each other costs a flush for each link, so a removal in another block first writes the earlier one.
* **What says that a removal is pending must outlive the directory's node:** a table of the mount, as `struct ext2_newdir` is, emptied when the inode is freed.
* **`rmdir`** writes the directory's own pending block before its entry goes.
* **A file in a write-back batch** (`ext2_writeback_holds`) keeps `DIR_NOW`, since its count is stored later and without the order.
* **A count that could not be stored** has to be followed by the write of the directory's block.
* **Not checked:** whether `bcache_sync_slot`, which writes a part of an inode table's block, keeps to the order in every case.

**What changes for a user:** after a loss of power a name removed in the last seconds can be there again, with its file whole.

**The proof it needs:** power cuts in memory (`later/cuts-in-memory`) after each write of a load that removes links, last names and directories and makes the same names again, beside a synced file, with `e2fsck` after each cut; then one start on the LENOVO.

## The repair

`later/removals-in-order`, over `later/sync-own-file` (#6926), in two steps. The first keeps back the removal of a name whose file has another, the second that of a last name and of a directory.

**The writes of the second start of Steam in a guest,** counted as above, one start each:

| Who writes | `later/sync-own-file` | Step 1 | Step 2 |
|---|---:|---:|---:|
| the container removes names | 7,637 | 1,714 | 83 |
| the container removes directories | 1,300 | 1,920 | 913 |
| **all its removals** | **8,937** | **3,634** | **996** |
| their time in the guest, ms | 1,835 | 1,060 | 474 |
| new inodes of the container | 1,863 | 1,865 | 1,875 |
| `fsync` and `fdatasync` of Steam and others | 394 | 387 | 390 |

The host was shared, so the times are rough; the counts are not. The window of the start of step 1 did not come (#6881); the container was ready by then. On the LENOVO the removals took 0.48 s more on the disk than in memory; by the count of the writes step 2 takes back about 0.4 s of it. No start on the LENOVO has shown it yet.

**Why a last name may wait.** What a free changes follows the name's block by itself: the inode's part of the table block takes the order, the bitmaps go after the table block, and no block and no inode is given out before the bitmap with its clear bit is written. A pointer block and an attribute block take no order, so a file with either (above 48 KiB) has its last name written at the call as before.

**What an fsync still promises.** It writes the removals made before it, by the records of their directories. Written as "every directory block older than the last removal", as step 1 had it, one `fdatasync` of Steam wrote the whole new copy of the runtime behind step 2, 4,932 writes; by the records it is 390 again.

**Power cuts,** at every write with each write since the last flush lost in turn, or after each write and at drawn points (`ops`, `runtime`, `closed`):

| Case of `ext2cut` | Kernel | Cuts | Result |
|---|---|---:|---|
| `again`: names and directories removed and given again in another block | step 2 | 2,699 | passes |
| the same, a new name not waiting for the removal: the trap of 1c74d2048 | step 1 less the wait | 1,304 | fails: a name twice in its directory |
| the same, the free not waiting for the name | step 2 less the wait | 2,579 | fails: a name on a freed inode |
| `ops` | step 2 | 13,820 | passes |
| `runtime` | step 2 | 5,991 | passes |
| `closed` | step 2 | 6,019 | passes |
| `renames-beside` | step 1 | 12,173 | passes |

**What a power cut could do then that it cannot do today:** a file or an empty directory removed in the last half minute can be there again, the file whole, if nothing was synced since. **What stays:** a synced file is there under its name with its bytes, no name leads to another file or to a freed inode, no name stands twice, and what was removed before an `fsync` is gone after it.

**What is left of the container's writes:** 913 for the directories, one for each before it goes, and 1,875 for new inodes. Some 900 of those are repeats: a bitmap block cannot hold a cleared and a set bit at once, so 200 times a new symlink after a removal writes it first.

## Making it again

* `python3 steam-start/iolog.py` in a checkout adds `/sys/kernel/debug/bkl/iolog`: each request of a block device with its process and the functions that led to it. It is for measuring only.
* `io.sh TAG PROCESSORS PORT` starts Steam twice in a guest and keeps the log of the second start; `io.py TAG ROWS` sorts it.
* `sock-calls.c`, as process 1 of a guest, times the calls on Unix sockets, pipes, eventfds and cached files, and counts the switches of a client and a server that ask and answer. [name-calls.md](name-calls.md) says how such a program is built and started.
* `poll-wakes.c`, in a guest or on Linux, puts a poll or a select to sleep on each kind of descriptor and makes the event it waits for. On Linux the row of a pty's room sometimes does not sleep, since the terminal is emptied behind the write; on ours the two rows of TCP's urgent data fail, which our TCP does not report, before the filter of `later/unix-calls` as after it.
* `stream-room.c`, in a guest or on Linux, has a sleeping sender and a polling one keep the queue of a stream and of a sequenced-packet pair full, and counts the waits over a second, which a lost wake for room makes.
* `t.py` takes the means of the LENOVO's records, `d.py` names their samples, `cls.py` makes the table above and `ch.py` prints the chains of calls of one row. The records lie on the testing host, in the paths at the top of `t.py`. The scripts have that host's paths in them.
