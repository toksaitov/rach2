# The file systems, the block cache and the calls on files without the big lock

Task #6958, a third of the removal of #6944. Written on 24 December 2026 and read beside Linux 6.18. The code is on `later/lock-out` up to 84bf11d566, with 80dd7de2c3 after it. The marks go in 3fd3e8215f, which #6944's last part takes in. Nothing of it is installed, nothing has run on the LENOVO, and no suite has run.

* **No file in `fs`, `io` or `block` takes the big lock, nor does `syscall_fs.c`.** `procfs.c`, `epoll.c`, `sysfs.c`, `loop.c` and `usbdisk.c` are the work of #6944 and #6959 ([last-uses.md](last-uses.md)).
* **The marks are gone:** the seven `FILE_OPS_` marks from 87 tables, and `reads_unlocked`, `writes_unlocked` and `ends_unlocked` from `struct vfs_type`. Everything had them. `fs/file.h` and `fs/vfs.h` now say once that the operations run beside any other call.
* **Six protections were forced,** each left out and each in place, on x86-64, i686 and the lock checker's kernel.
* **One choice of the block cache changed,** below. No order between two writes did. The requests to a disk were not recorded and compared.

## What each place guarded

| Place | What does so now |
|---|---|
| a mount of mqueue | nothing to guard: the root is made with its namespace, the first at the start |
| a first mount of pstore, of nsfs, of cgroup2 | `pstore_making`; `nsfs_making`, with mount(2) refused; `cgroup_lock`, with the first made by the kernel at the start |
| fusectl: a look-up, a listing, a read of a file | `list_lock`, a count on each connection's record, the connection's own lock |
| the terminals in `/dev/pts`, their attributes and their listing | RCU (`pts_nth`, `pts_node_read`) |
| `F_SETPIPE_SZ` | the pipe's lock, and `pipes_lock` for the user's pages |
| the owner that `F_GETLK` names | RCU (`pid_seen_by`) |
| the affinity of an interrupt, and the listing of `/proc/irq` | `msi_lock`, taken for each vector |
| the open of a device | `disks_lock`, `tty_mutex`, `fb_lock`, `mouse_lock`, `vn_devs_lock`, a VFIO group's lock, the count of a driver's opens under way |
| the end of a description, a file behind a FUSE file | the locks of the file's own type |
| the names of ext2 | the locks of their directories |
| a rename across a place where a mount stands | the tree's lock, with the node held |
| the dirty buffers in a sync, a reserve and a search for a victim | `wb_lock` and `cache_spin` |
| the second try of a call | nothing: a call that a cached walk cannot finish walks again with references, under no lock |

No place was left without an answer.

## The block cache's victim

A miss that finds the cache full looks for a clean buffer among the 32 released longest ago, and takes `wb_lock` and writes a dirty one only when it finds none. A caller with the big lock went to the search under `wb_lock` at once, and so wrote the oldest dirty buffer. Now every caller looks for a clean one first. The callers that still held the lock, as far as was read, were the start of the system and a fault on a mapping of a disk's device file. For them a dirty block may now go to the disk later, with the next sync or writeback. The marks of order are kept as before.

## The flags of a file

`FS_IOC_SETFLAGS` stored through `vfs_setattr` alone, where the other changes of attributes enter the mount as a writer. It does so now (`attr_store`, 80dd7de2c3), as Linux's takes `mnt_want_write_file`, so a remount cannot make the mount read-only between the check and the store. The read-only mount is refused first: a user who does not own the file gets `EROFS`, where the answer was `EPERM`. A guest on x86-64 and one on i686 gave these answers. The remount in between was not forced.

## The races

Each ran once, with a window held open by [hold.py](last-calls/hold.py). [races.c](last-calls/races.c) starts the second thread only when the first stands in the window. The three kernels gave the same outcome, and the lock checker reported nothing.

| Race | With the protection | Without it |
|---|---|---|
| a FUSE connection is found in fusectl, and ends | its record is kept for the call | freed under the call |
| an open file of fusectl is read, and its connection ends | the same | freed under the call |
| a terminal is listed in `/dev/pts`, and closes | the same | freed under the call |
| two pipes of one user grow to one limit of 56 pages | 48 pages, and `EPERM` for the second | 64 pages |
| `F_GETLK` names the owner of a lock, which ends, in a PID namespace | the owner's number, 2 | its record is freed under the call, and the answer is 0 |
| two first mounts of pstore | made once, one device | made twice, two devices |

An RCU reader here emits no code, since the kernel is not preempted. What protects is the grace period, so "without" means that the record is taken for freed at once.

Not forced:

* **The first mount of cgroup2.** The kernel mounts it on `/sys/fs/cgroup` before the first program runs, so no program can be first.
* **The opens of devices.** They take the same path by a device node as by `/dev`, and #6955 forced those ([small-devices.md](small-devices.md)).
* **A listing of `/proc/irq` and asound's names.** The first looks at each vector under `msi_lock`. The second reads single words that are never freed.

## The answers

The programs of [places](places.md) and [attributes](attributes.md) ask each kernel the same questions. The kernel before is 4c218605cc.

| Program | Answers on x86-64 | On i686 | Different |
|---|---:|---:|---:|
| [opens.c](places/opens.c) | 7,070 | 7,070 | 0 |
| [tabs.c](places/tabs.c) | 23,075 | 23,065 | 0 |
| [changes.c](places/changes.c) | 2,285 | 2,285 | 0 |
| [dirs.c](places/dirs.c) | 29,408 | 29,399 | 0 |
| [answers.c](attributes/answers.c) | 9,927 | 13,900 | 0 |

The first four were asked again of 3fd3e8215f and of its parent, and gave no difference. On the lock checker's kernel only its own entry in debugfs, the numbers after it and the length of the kernel's log differ.

[race.c](places/race.c) opened, made and moved names for 2 s a phase on the three kernels: no open was wrong, and every mount went at the end.

## The desktop and the host tests

The installed desktop started at 84bf11d566 in QEMU, `test` logged in, the terminal and the file manager opened, no unit failed and the machine powered off.

The host tests that link the changed files were run by hand, one by one:

* **`bcache_hosttest`:** five rows expected a miss to write a dirty victim beside clean buffers, as only a caller with the big lock did. The rows now put 32 dirty buffers at the head of the release order.
* **`open_hosttest`:** two rows expected a descriptor to stay in its slot while its release sleeps. The slot is now empty by then for every kind of file, as in Linux, so a `dup2` onto the number takes the slot itself.
* **Fail, and failed before:** `drm_prime`, `drm_prime64`, `drm_vblank` and `drm_vblank64`, the same on 4c218605cc. They were compiled by hand and not by the runner, so the flags may be the cause. #6956 has them.

## To run it again

With W a directory in memory and TREE a clean built tree of the kernel, the races take six seconds once the kernels are built:

```
sh dev-log/94-big-lock/attributes/build.sh $TREE hold $PWD/dev-log/94-big-lock/last-calls/hold.py
sh dev-log/94-big-lock/last-calls/races.sh hold
```

[places.md](places.md) and [attributes.md](attributes.md) say how to ask two kernels the same questions.
