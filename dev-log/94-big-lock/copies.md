# Copies and the page cache's calls without the big lock

Task #6949, the part of 94-9 of [the plan](plan.md) for `copy_file_range`, `vmsplice`, `close_range`, `fadvise64`, `readahead`, `cachestat`, `creat`, and i386's old `stat` and `lstat`, with their i386 forms. Written on 24 December 2026 and read beside Linux 6.18.67. The code is in `later/lock-out`, 605e8b6dbd, over 4327f46b32, and not installed. Nobody else has read it.

None of these calls takes the big lock any more, but for a file of a KRFFS. What is written to the disk, and in what order, is as before.

## The counts

[holds.c](copies/holds.c) makes each call 100 times and reads the holds of the big lock from `bkl/calls`. The counts are the same for x86-64, i686 and i386 programs on x86-64, but for the last row.

| 100 calls | ext2 before | tmpfs, overlay before | Now | KRFFS before | KRFFS now |
|---|---:|---:|---:|---:|---:|
| `copy_file_range` of 9,000 bytes | 398 | 100 | 0 | 100 | 100 |
| `vmsplice` into a pipe, and out of it | 100 | 100 | 0 | 100 | 0 |
| `close_range` | 100 | 100 | 0 | 100 | 100 |
| `close_range` that marks close-on-exec | 100 | 100 | 0 | 100 | 0 |
| `fadvise64`, `readahead` | 100 | 100 | 0 | 100 | 0 |
| `cachestat` of a file open for writing | 100 | 100 | 0 | 100 | 0 |
| `cachestat` of another user's file, refused | 100 | 100 | 0 | 100 | 100 |
| `creat` | 0 | 0 | 0 | 200 | 200 |
| the old `stat` and `lstat` on i686 | 100 | 100 | 0 | 100 | 200 |

`creat` had left the lock with `open`. For a file of a KRFFS the old `stat` takes it twice, as `stat64` does. The time of a call was not measured, nor what a start of the desktop gains.

## The locks

| Call | Lock here | Linux |
|---|---|---|
| `copy_file_range` | what `read` takes on the one file and `write` on the other; the big lock where one of them needs it (`copy_lock`) | `vfs_copy_file_range`, fs/read_write.c:1556: those of a splice from one file to the other |
| `vmsplice` | the pipe's; under it the regions' lock, to read, for the look at a page (`pipe_pin_allows`) | `pipe_lock`, fs/splice.c:1555, and `mmap_lock` in the pin |
| `close_range` | the hold of each entry (`fd_get`), and the table's lock for the mark | `file_lock`, fs/file.c:739-770 |
| `fadvise64`, `readahead` | none for the window and the random mark, each one word; the page cache's for the pages | none for `ra_pages`, `f_lock` for the mark, mm/fadvise.c:31-111 |
| `cachestat` | the inode's on ext2, the file's spinlock on tmpfs; the big lock to judge a reader of a file of a KRFFS | RCU, mm/filemap.c:4539 |
| the old `stat`, `lstat` | those of `stat64` | `cp_new_stat`, fs/stat.c:474 |

`fadvise64`, `readahead` and `cachestat` also no longer take the description's lock, so none of them waits for a read through the same descriptor. That lock kept nothing they use.

## The races, forced

[hold.py](copies/hold.py) puts a hold in each race's window and a switch over each protection, and [races.c](copies/races.c) starts the rival while the first call is held. On x86-64, i686 and the lock checker's kernel each of the 8 went wrong with its protection off and none with it on.

| Race | Protection | Without it |
|---|---|---|
| `close_range` marks an entry that `dup2` made, and another thread closes it | the hold of the entry | the entry is freed under the call |
| a copy of a KRFFS file beside a write that moves the file | the big lock | 10 bytes copied of 100: the size is that of a file made where the first was |
| user 1000 asks `cachestat` of root's file of mode 600 on a KRFFS, beside such a write | the big lock | allowed, by the owner of the file made there |
| `cachestat` on ext2 beside a truncation whose blocks another file takes | the inode's lock | 12 pages, where the file had 40 and then 0 |
| `cachestat` on tmpfs beside a truncation | the file's spinlock | a freed leaf of the file's table |
| `vmsplice` beside a `munmap` of its page | the regions' lock | the region is gone under the look at its rights |
| two `vmsplice` into one pipe | the pipe's lock | 100 of 200 bytes lost |
| a read that starts a window beside `POSIX_FADV_NORMAL` | one read of the word | a window of 0 pages |

In the last row the advice and a `cachestat` through the same descriptor ended while the read was held, with the protection on too.

## The checks

All ran in guests under KVM on the testing host.

* **Answers.** [answers.c](copies/answers.c) prints what each call answers, for root and for a user: 5,404 lines on each of x86-64, i686 and i386 on x86-64. Only those of i686's old `stat` and `lstat` changed, as the next chapter says.
* **The disk.** Under [writes.c](copies/writes.c), a fixed row of copies, advice and closes, it got 794 writes and 337 flushes at the same places, of the same lengths and in the same order from both kernels, twice on x86-64 and on i686.
* **Load.** [load.c](copies/load.c) runs all the calls beside writes, truncations, renames and removals in 12 processes for 10 s, on ext2, tmpfs, an overlay and the KRFFS root, and checks each byte it reads. On the three kernels 131,000 to 139,000 calls gave no wrong byte, each volume was unmounted, `e2fsck` found nothing, and the lock checker reported nothing.

The counts, the races, the load and the order of the disk's requests are those of the calls before the last commit, 605e8b6dbd, which changes only what i686's old `stat` puts in its structure. The answers are of the end.

Not checked: nothing has run on the LENOVO, no suite and no host test has run, and the desktop was not started on it. The host tests that include the changed files link.

## What changed in the old stat

i686 had a fill of its own for the old `stat` and `lstat`, calls 106 and 107. They now walk and fill as `stat64` does. musl does not make them.

* The owner of `/proc/PID` and of a device whose owner was changed, and the size of `/proc/PID/fd`, are given. They were 0.
* An id past 65535 is 65534, where it was cut: user 65536 read as root.
* An inode number, a link count or a size too wide for its field is `EOVERFLOW`, where it was cut. A file that an overlay shows from its lower layer is one, by its number.

They answer now as the i386 calls of x86-64 do.

Two host programs did not build before this change, and do again: the open test lacked a stub, and KRFFS's test had a function that nothing called, which the flags of its fixture `krffs_stat` refuse. The fixture `krffs_open` does not compile, since `vfs.c` has moved on under it (`type_moves`, `mount_named`, `nameless_above`, the member `anchored`); it is older than this change and left as it is.

## What is left

* Files of a KRFFS, #6945. When its nodes have locks of their own, `copy_range` needs them for its look at the input's size, as `sendfile` does in `copy_regular`.
* The pages in memory of a volume's files at its unmount (`filemap_unmount`), which [other-volumes.md](other-volumes.md) gave to this card. They are a step of the end of a mount, #6954. `splice` of `/dev/fuse` is free: its device's operations declare it, and `copy_lock` asks them.

## The programs

[build.sh](attributes/build.sh) and [guest.sh](attributes/guest.sh) of the attributes run them, with `PROGS` set to the full path of `copies/`:

```
build.sh TREE old; build.sh TREE new; build.sh TREE race COPIES/hold.py
guest.sh compare holds old new
guest.sh compare answers old new
guest.sh each races race
guest.sh each load new
guest.sh writes old new
```
