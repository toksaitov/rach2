# Files in memory without the big lock

Task #6929, step 94-4.4 of [plan.md](plan.md). A file of a tmpfs, a memfd and shared anonymous memory are made, written, mapped, faulted, cut, sealed, renamed and removed without the big lock. The code is on `later/memory-files`, 8e7b0905f6, which holds the closed fifteenth system, b3ce548b30, and `later/mappings`, 6fcc356ee1. The fifteenth has the task's work up to ebce47b863. The commits after that nobody else has read, and none of it is installed. The KRFFS root is left to 94-9.9, for the reason [below](#the-krffs-root). Linux's lines are 6.18.67's.

## What it saves

[holds.c](memory-files/holds.c) makes each call 100 times and reads `bkl/calls`, which counts the holds of the big lock by call. The counts on a tmpfs, in `/dev/shm` and on a memfd are the same, and the same for x86-64, i686 and i386 programs on x86-64. The base is dd32fc9543.

| 100 of each | Holds before | Now |
|---|---:|---:|
| `memfd_create` and close | 200 | 0 |
| a picture: `memfd_create`, `ftruncate`, `mmap`, 16 pages stored to, `munmap`, close | 2200 | 0 |
| `mmap` shared, 16 pages stored to, `munmap` | 1800 | 0 |
| the same mapping and a `fork` | 1900 | 0 |
| `read`, `write`, `pwrite`, `ftruncate`, `fallocate`, `fsync`, `F_ADD_SEALS`, `F_GET_SEALS` | 100 | 0 |
| `msync`, by `later/mappings` | 100 | 0 |
| `open`, with `O_CREAT`, with `O_TRUNC`, with `O_PATH` | 100 | 0 |
| create, close and `unlink`; `mkdir` and `rmdir`; `link`; `symlink`; `mknod` of a FIFO or a file | 200 | 0 |
| `O_TMPFILE` and close; the same with a `linkat` and an `unlink` | 200, 400 | 0 |
| `rename`, `chmod`, `chown`, `utimensat`, `truncate`, `statvfs` | 100 | 0 |
| `getdents64` of a directory to its end | 200 | 0 |
| a Unix socket's `bind`, close and `unlink`; a `connect` and close | 400, 200 | 0 |
| shared anonymous memory, 16 pages stored to | 1800 | 0 |
| `shmat`, 16 pages stored to, `shmdt` | 1800 | 200 |
| `preadv`, `pwritev`, `sendfile`, `setxattr`, `mknod` of a device | 100 to 200 | 100 |

**A start of Chromium** on the desktop, to a painted page, in a guest with 4 processors. [chrome.sh](memory-files/chrome.sh) makes one start, and [count.py](memory-files/count.py) has the kernel count each call of a function of `tmpfs.c` and `shmem.c` under the big lock, with its callers.

| Calls under the big lock, in one start | All programs | Chromium's own |
|---|---:|---:|
| before, dd32fc9543 | 209,753 | 85,460 |
| ebce47b863 | 47,443 | |
| with sockets and watched directories, 3c0862dd25 | 20,903 | |
| with `O_TMPFILE`, merged with the fifteenth, a2d1ac9b09 | 13,679 | 1,804 |

Before, 62,490 of Chromium's were its page faults, 7,390 its `munmap`, 5,253 its `ftruncate` and 4,326 its `memfd_create`. All four are 0 now but for 8 calls at the end of one open file, which a fault let go of.

The holds themselves, by `bkl/calls`, in one start on each kernel without the counting. The new kernel also has what the fifteenth brought to other files, so the difference is not this task's alone.

| Holds in the start | Before | Now |
|---|---:|---:|
| all | 57,243 | 38,472 |
| page faults | 6,141 | 0 |
| `mmap` | 6,592 | 0 |
| `munmap` | 605 | 0 |
| `ftruncate` | 239 | 0 |
| `memfd_create`, which waited 4.2 ms for it in 231 calls | 231 | 0 |
| `connect` | 717 | 9 |
| `fcntl` | 220 | 2 |
| `openat` | 9,018 | 7,613 |

**The task asked for no hold for these files in a start of Chromium. That is met but for these:**

* 28 opens of a memfd through `/proc/self/fd/N`, by which Chromium gets a descriptor to read alone. The walk of `/proc` takes the lock, 94-6.2, and the open after it. A way of its own for this one path would go when that step comes, so it waits.
* Paths relative to a directory of `/proc`, from a process whose root its sandbox put in a tmpfs: 142 calls of `newfstatat` and 25 of `openat` take a hold of that root and give it back.
* The ioctl of `/dev/udmabuf`, since the device's operations take the lock.
* The sandbox's `chdir` and `chroot`, and one `statfs`.

## The data and its locks

Before, all of it was under the big lock, and the calls on an open file and the changes of names under the mount's namespace lock as well. Only lookups had left it.

| Data | Lock now | Linux |
|---|---|---|
| a directory's names; that a removed one gets none | the directory's `lock`, shared by lookups and listings | `i_rwsem` of the directory |
| a file's size, seals, inode flags, extended attributes | the file's `lock` | `i_rwsem`; `info->lock` for the flags |
| the order of writes, truncations and `fallocate`s while a writer's page is brought in | the file's `write_lock` | `i_rwsem` |
| links, parent, the first hold and the last | the mount's `walk`, a spinlock | `d_lock`, `i_lock`, `rename_lock` |
| mode, owners, access ACL, times | the node's `attrs`, a spinlock, and the count `moves` for readers | `i_rwsem`; RCU for the ACL |
| the table of names | `table_lock` to write, RCU to walk | the hash chain's bit lock, RCU |
| the pages | `lock` of `struct shmem`, a spinlock | `i_pages` and the folio's lock |
| the size against a fault | the same, and the count of zaps of each address space that maps the file | the folio's lock, `i_mmap_rwsem` |
| the address spaces that map the file | a list in `struct shmem`, `vm_spaces` | `i_mmap`, `i_mmap_rwsem` |
| mappings that may write, against a seal | a count under the lock of the pages | `i_mmap_writable` |
| a page a device may write | a pin (`frame_pin`) | `memfd_pin_folios`, `memfd_wait_for_pins` |
| the mount's pages against `size=` | one atomic step (`quota_take`) | `percpu_counter_limited_add`, mm/shmem.c:233 |
| the mount's inodes, the next inode number | the mount's `space`, a spinlock | `sbinfo->stat_lock`, mm/shmem.c:359 |
| the tables whose pages may go to swap | `shmem list`, a spinlock, and a hold for a walk | `shmem_swaplist_mutex` |

The order among them is in the table of locks of `rach2/sys/proc/Readme.md`, rows 3, 9, 10 and 14, and the rules in `rach2/sys/fs/tmpfs.Readme.md`.

## What stands in its place

| Commit | What it does |
|---|---|
| b07ca02246 | the pages get a spinlock. A fault, a mapping, a truncation and the last unmap need no big lock. A truncation walks the spaces that map the file, not every process |
| bce6d2dc27 | each file and directory gets its locks; `mknod`, `memfd_create` and the seals leave the big lock |
| 87b4e14d7a | `O_TRUNC` of a file that is there, and `O_CREAT` of one in a sticky directory, as `shm_open` and `sem_open` do |
| 3bec1867d0 | the lock checker knows a trylock of a mutex or an rwsem, which reclaim makes under the lock of the pages |
| ebce47b863 | a udmabuf pins its pages |
| e412329332 | the directory and the name of an opened directory, for its watches, from the tmpfs's own tree |
| ec93c4737f | `bind` to a path, `connect` and send by a path |
| d666e5a0d1 | `O_TMPFILE`, and `linkat` of a descriptor's file |
| 8e7b0905f6 | who makes files faster than their memory is freed waits for it, below |
| 38f0660a42, dd029e58ca, d3ee4ee126 | comments, host tests, Readmes, manual pages |

ab585a446e, 8108197e54, 3c0862dd25, a2d1ac9b09 and db399d9aaa merge `later/mappings`, `later/file-attributes` and the fifteenth.

## Faults found

| Fault | What a user could see | Where it was | Repair |
|---|---|---|---|
| `F_SEAL_WRITE` was given while a shared mapping could write, and such a mapping was made after it | the reader of a sealed memfd sees it change | on the base, and named in the manual page | bce6d2dc27 |
| The same with a udmabuf of the file | the same, through the device | on the base | ebce47b863 |
| A walk that must stay below a directory got its parent while a rename moved it | `openat2` with `RESOLVE_BENEATH` opens a file outside | came with bce6d2dc27; found by the manager's reader | c78199ceb6, theirs, in the fifteenth |
| Threads that make and remove files outran the one thread that frees them a grace period later | the kernel's heap is full: every call that needs its memory fails, a thread's start too | on the base as well; here a node takes 1 KiB in place of 512 bytes, so it came sooner | 8e7b0905f6 |

**A fifth fault came with this work itself:** `linkat` with `AT_EMPTY_PATH` looked its descriptor up twice, and a `dup2` between the two linked a file that nobody had checked. [linkfd.c](memory-files/linkfd.c) got the other file in 26,736 of 1,086,629 calls on x86-64, and in none since a7e28d260d.

The last one of the table came up in the load of `tmpf` on a busy host, as an `open` that answered `ENOSPC` in an empty mount: some 170,000 removed files waited to be freed. [pile.c](memory-files/pile.c) makes files with eight threads and reads how many callbacks of RCU wait, and [slow.py](memory-files/slow.py) holds the thread that runs them back a second each time, which makes the fault certain. A thread that queues a callback while 10,000 wait, Linux's `qhimark`, now sits out a grace period when it returns to user mode. On `later/page-lists` each processor runs its own callbacks in place of this ([page-lists.md](page-lists.md)).

| Eight threads, `O_TMPFILE` and close, x86-64 | Callbacks waiting at most | Refused |
|---|---:|---:|
| the thread held back, before the repair | 177,827 | 3,435,872 of 4,505,537 |
| the thread held back, after it | 10,016 | 0 |
| as it is, on the base | 165,541 | 0 |
| as it is, after the repair | 10,016 | 0 |

## The races, forced

[hold.py](memory-files/hold.py) puts a hold in each race's window and a switch over each protection; [races.c](memory-files/races.c) starts the rival while the first call is held. All ten go wrong with the protection off and right with it, the same on x86-64, i686 and the lock checker's kernel. They ran on db399d9aaa.

| Race | Protection off | On |
|---|---|---|
| a create beside the `rmdir` of its directory | both succeed: a file in a directory that is gone | `ENOTEMPTY` |
| two creates of one name | both succeed | `EEXIST` for one |
| two appends | the second lands on the first | one after the other |
| two writes that grow a file | the size is the smaller one | the larger |
| a store's fault, and a load's, beside a cut and a growth | the mapping keeps the page that was cut: it shows the old bytes, and its store never reaches the file | zeros, and the store is in the file |
| a fault that makes a page, beside a cut | the file has a page past its end | `SIGBUS` and no page |
| a seal beside a write | the file changes after the seal | the seal waits |
| a seal beside a new writable mapping | both succeed | the mapping is `EPERM` |
| two writes with one page left in the mount | the mount of 2 pages has 3 | `ENOSPC` for one |

## The checks

All ran in guests under KVM on x86-64, i686 and the lock checker's kernel, beside dd32fc9543 where a line compares. After db399d9aaa only the repair of 8e7b0905f6 changed the kernel, and both were built with no warning.

* **Answers.** [answers.c](memory-files/answers.c), 199 lines: the same but for the seals, which now answer `EBUSY`, `EPERM` and `EACCES` as Linux does. [opens.c](memory-files/opens.c), 235 lines: the same. Both on a2d1ac9b09. [socks.c](memory-files/socks.c), 119 lines on db399d9aaa, and [tmpf.c](memory-files/tmpf.c), 98 on 8e7b0905f6: the same but for the holds and the counts of the loads.
* **Load.** [load.c](memory-files/load.c): 423,989, 339,666 and 211,387 rounds on 8e7b0905f6, no fault, and the mounts end with the pages and inodes they began with. The loads of `socks` and `tmpf` there: nothing wrong. The checker reported nothing.
* **Swap.** [swapload.c](memory-files/swapload.c), files larger than the memory, cut, punched and sealed as they go to swap and back, with `swapoff` beside: 1480, 842 and 1169 rounds on db399d9aaa, no fault.
* **Pins.** [pinned.c](memory-files/pinned.c) on db399d9aaa: the seal is `EBUSY` while a udmabuf lives. `tests/udmabufprobe` passes on both architectures, on ebce47b863.
* **Chromium** paints its page on 8e7b0905f6, looked at in the picture of the screen.
* `musl/memfdmusl`, which has a new check of the seals beside mappings, passes on the three kernels, run alone on a2d1ac9b09. Linux answers that check alike.

The load of `socks` shifts work from the binds to the connects. Two threads bind, three connect and one renames, all in two directories, for 8 s on x86-64, three runs each: 743,000 to 888,000 binds before and 454,000 to 479,000 now, 1.2 to 1.3 million connects before and 5.5 to 6.4 million now. The connects no longer wait for the big lock, and share the two directories' locks with the binds. With binds alone it is 1.81 million against 1.51, one run each.

Not checked:

* No suite and no host test has run. The 112 host tests and 5 fuzzers that name a changed file link, for x86-64 only; what their changed rows answer is not known.
* Nothing has run on the LENOVO.
* The time a program gains was not measured.
* Firefox and VS Code were not started.

## What still takes the big lock

* `preadv`, `pwritev`, `sendfile`, and an open with `O_DIRECT`.
* `setxattr` and its kin, `chdir`, `chroot`, `inotify_add_watch`, `linkat` with `AT_SYMLINK_FOLLOW`.
* `mknod` of a device, for the device policy.
* The calls of System V shared memory, 94-9.5. The faults on a segment are free.
* The write-back of a disk file's pages, which also calls functions of `shmem.c`.
* Mounting, `/proc/self/mountinfo` and the walks of `execve`.

## The KRFFS root

Item 3 of the task was not done here. It is done since, with step 94-9.9 ([krffs.md](krffs.md)). It was left because an installed system has ext2 as its root, and a start of Chromium opens no file of KRFFS, so its holds cost a desktop nothing. Its nodes also did not stay in place: a change of the tree moved them in a ring, and whoever moved one found its holders by a walk of every descriptor table, under the big lock and the namespace lock, so a lock in each node would have had to move with it. A call there took the lock 1 to 5 times then, as before, and `mknod` once more than it did, since it walked without the lock first.

## Differences from Linux, for later

All but the `EBUSY` of a seal, which was given there, were there before, and none is needed by a program so far.

* `F_SEAL_WRITE` beside a pinned page is `EBUSY` at once; Linux waits some 150 ms for the pin to go. A page of an io_uring's registered buffer is let go when its mapping is, so the seal is given; Linux keeps it.
* A directory and a symbolic link report other block counts, `SEEK_HOLE` and `SEEK_DATA` find no holes, and an `fallocate` that ends in `ENOSPC` keeps the pages it got.
* `F_GETFL` leaves `O_TMPFILE` and `O_DIRECTORY` out, and `O_TMPFILE` in a removed directory is `ENOENT`, where Linux makes the file.
* A `connect` to a file that is no socket and may not be written is `ECONNREFUSED`, not `EACCES`.
* The events of a directory that is open keep the name it was opened by after a rename, and `getcwd` in a moved directory the path of the `chdir`.
* `swapoff` with more in swap than fits in memory may end other processes.

## Joining it

`later/fifteenth`, b3ce548b30, and `later/mappings`, 6fcc356ee1, are both merged in, so either moves to 8e7b0905f6 by fast-forward. Both branches had brought the same host tests to the new locks; the merge keeps the stubs of `later/mappings`.

## The programs

[build.sh](memory-files/build.sh) builds the three kernels of a tree, [guest.sh](memory-files/guest.sh) boots a program as the init of a guest, and [races.sh](memory-files/races.sh) does both for the races. `TREE` is a built tree, for its musl and tools.

```
build.sh TREE new
guest.sh compare answers old new
guest.sh each load new
races.sh TREE
MEM=160 DISK=512 SWAP=1 guest.sh each swapload new
build.sh TREE slow $PWD/slow.py; guest.sh each pile slow
```

[changed.sh](memory-files/changed.sh) builds a kernel with `count.py`, or with [why.py](memory-files/why.py), which logs each path that a connect or an open leaves to the lock. [chrome.sh](memory-files/chrome.sh) starts Chromium under it on the desktop-check disk, in 35 s, and [counted.py](memory-files/counted.py) names what was counted. `changed.sh`, `races.sh` and `build.sh` with a change refuse a tree with edits and put it back at the end.
