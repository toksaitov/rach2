# Where a start of Steam takes a second more than Linux

One start of Steam to its painted sign-in window, on the LENOVO, for [issue #6897](https://github.com/toksaitov/rach2/issues/6897): the records of a0165bb2c (three starts, 23 December 2026) beside those of Linux 6.18.67 (two). Then what the largest row, the removal of names, writes to the disk. Nothing of what is written, or when, was changed. [steam-writes.md](steam-writes.md) has the disk's whole part and [writes.md](writes.md) the decision about it.

* **Ours takes 8.31 s and Linux 7.34.** 0.82 s of the 0.97 pass before Steam's first window.
* **About 0.7 s are the disk, and Linux's record has no disk in it:** its files lay in memory over a disk that was read only.
* **8,937 names removed in a row are 8,937 writes that the calls wait for,** half a second on the LENOVO.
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

The ninth, 945080ef7, took 8.26, 8.34 and 8.18 s to the picture, on the disk; the manager started it.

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

## Making it again

* `python3 steam-start/iolog.py` in a checkout adds `/sys/kernel/debug/bkl/iolog`: each request of a block device with its process and the functions that led to it. It is for measuring only.
* `io.sh TAG PROCESSORS PORT` starts Steam twice in a guest and keeps the log of the second start; `io.py TAG ROWS` sorts it.
* `t.py` takes the means of the LENOVO's records, `d.py` names their samples, `cls.py` makes the table above and `ch.py` prints the chains of calls of one row. The records lie on the testing host, in the paths at the top of `t.py`. The scripts have that host's paths in them.
