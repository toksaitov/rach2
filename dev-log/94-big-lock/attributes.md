# Attributes, sizes and listings without the big lock

Task #6928, step 94-4.3 of [plan.md](plan.md). On ext2, asking a file system for its state and changing a file's mode, owner, times or size no longer take the big lock. The code is on `later/file-attributes`, c195f6526b, over the fourteenth system's branch, 87a5a0ae49. Nobody else has read it, and it is not installed. Linux's lines are 6.18.67's.

What is written to the disk, when and in what order, is as before.

## What it saves

[holds.c](attributes/holds.c) makes each call 100 times and reads `bkl/calls`, which counts the holds of the big lock by call. The counts are the same for x86-64, i686 and i386 programs on x86-64.

| Calls on ext2, 100 of each | Holds before | Now |
|---|---:|---:|
| `statfs`, `fstatfs` | 100 | 0 |
| `chmod`, `fchmod`, `fchmodat`, `fchmodat2` | 100 | 0 |
| `chown`, `lchown`, `fchown`, `fchownat` | 100 | 0 |
| `utimensat` by path, of a link, by descriptor | 100 | 0 |
| `truncate` | 100 | 0 |
| `truncate` that clears set-id bits | 101 | 0 |
| `ftruncate`, in a watched directory | 0, 100 | 0, 0 |
| `ftruncate` that clears set-id bits, in a watched directory | 100, 200 | 0, 0 |
| `fallocate` that allocates | 4 | 0 |
| `getdents64`, `readlinkat`, `access` | 0 | 0 |
| `truncate` and `ftruncate` of a mapped file | 100 | 100 |

But for `ftruncate`, a watch by inotify changes none of these counts. The last row waits for #6927. On tmpfs nothing changed.

The task's figures from a start of Steam, about 200 ms in all, also name `readlink` (53 ms), `getdents64` (38), `stat` and `access`. On ext2 these were free before this change, so their time comes from other types and from walks that miss the cache of names, and this change does not remove it. What a start of Steam gains is not measured: the manager reads it at a trial start on the LENOVO.

## What each call reads and writes

`i_rwsem` is the inode's lock in Linux; the file's lock here is ext2's lock of the node, which stands for it.

| Call | Reads and writes | Lock here | Linux |
|---|---|---|---|
| `getdents64`, `getdents`, `readdir` | the description's position; the directory's blocks | the description's lock, then the directory's | `iterate_dir`: `i_rwsem` shared, fs/readdir.c:85-116 |
| `statfs`, `fstatfs` | the volume's counts; the mount's flags | none: each count is one word | `ext2_statfs`: `s_lock`, fs/ext2/super.c:1446-1505 |
| `chmod` and its kin | owner and group for the check; mode, change time | the file's | `chmod_common`: `mnt_want_write`, `i_rwsem`, fs/open.c:631-662 |
| `chown` and its kin | mode, owner and group for the plan; all three, the file's capabilities, change time | the file's | `chown_common`: `i_rwsem`, fs/open.c:754-800; `mnt_want_write`, 819 |
| `utimensat` and its kin | owner, and mode for "now"; the times | the file's | `vfs_utimes`: `mnt_want_write`, `i_rwsem`, fs/utimes.c:20-78 |
| `truncate`, `ftruncate` | the size, blocks, times, set-id bits; the pages of mappings past the new end | the description's, then the file's; the big lock for a mapped file | `vfs_truncate`, `do_truncate`: `mnt_want_write`, `i_rwsem`, fs/open.c:39-126 |
| `fallocate` | the blocks and the size | the description's, then the file's | its ext2 has none |
| `stat`, `access`, the walk | mode, owner, group, size | none: `seq` | none |
| `execve` of a set-id program | mode, owner, group | none: `seq` | `bprm_fill_uid`: `i_rwsem`, fs/exec.c:1560-1610 |
| the notes to inotify | the watches | the watches' own | the marks' own |

In the layer above ext2, the description's position has the description's lock, the checks of rights run under the file's lock beside the change they allow, and inotify's watches have a lock of their own. tmpfs, the KRFFS root, FAT32, exFAT, `/dev`, `/proc` and `/sys` go on under the big lock, which each call takes once it knows the type.

## What stands in its place

| Commit | What it does |
|---|---|
| b09972e76a | ext2 stores the mode, owner and group as one change. The node's count `seq`, which was for the size alone, is odd meanwhile, and a reader without the lock reads the three again when it moved |
| fcda89181c | `fallocate` copies its zeros into the batch without the big lock |
| 1109a0093d | reports to inotify, and the clearing of set-id bits in `ftruncate`; an open stores the name that its directory's watches read last |
| 1f574e5e99 | `statfs`, `fstatfs` and the i386 listings |
| c4c889ad7d | `chmod`, `chown`, `utimensat` and `truncate`, by path and by descriptor |
| e074081689 | the merge of the fourteenth, in which an overlay asks a layer on tmpfs for its `statfs` under that layer's locks |
| bae76cdf0f | two host tests link again |
| c195f6526b | a change of mode, owner or times counts as a writer of its mount while it is stored (`fd_mount_write_begin`), as with Linux's `mnt_want_write` |

A call by path walks without the big lock, takes the file's lock, and checks there that nothing on its path has changed since the walk (`walk_handoff`). If something has, it walks again, eight times at most, and then goes under the big lock as before.

## Faults found

| Fault | What a user could see | Where it was | Repair |
|---|---|---|---|
| An open read a file's mode and its owner on two sides of a `chown` | a file opened that neither the old rights nor the new allow | on the base, whose opens take no big lock, by reading | b09972e76a |
| An `execve` read them so too | a set-id program of one user run as root | would have come with this change | b09972e76a |
| A `chown` that had passed the check of a read-only mount stored after the remount of a bind had answered 0 | a change through a mount that is read-only | on the base only where the store sleeps, by reading | c195f6526b |
| An overlay's `statfs` read a tmpfs below it with no lock | wrong counts | would have come with the merge, by reading | e074081689 |

## The races, forced

[hold.py](attributes/hold.py) puts a hold in each race's window and a switch over each protection; [races.c](attributes/races.c) starts the rival while the first call is held. Each row ran on x86-64, on i686 and on the lock checker's kernel, with the same outcome on the three: 38 rows, 8 wrong with the protections off and none with them on.

| Race | Protection off | On |
|---|---|---|
| A listing beside a removal and a create | the listing fails with an I/O error | the names that are there |
| `truncate`, and `ftruncate`, beside a store to a mapping, two rows | the page grown again shows the old bytes, and a store to it is lost | zeros, and the store is in the file |
| `chown` to root beside the owner's `chmod` 4755 | a set-id file of root | `chmod` is refused, 755 |
| `chown` beside an `execve` of the file | a program of user 1000 that 2000 starts runs as root | as 2000, or as 1000 |
| `chown` beside an open | granted, though refused before and after | refused |
| `chmod` beside a rename over the file | the file replaced is changed | the one there now is changed |
| `chown` beside a bind's remount read-only | changed after the remount answered 0 | the remount is EBUSY |

The `execve` was held at each of its ten looks at the file, and only the fifth went wrong. The remount of a whole volume was safe with the protection off too, since ext2 looks again itself and answers EROFS.

## The checks

All ran in guests under KVM, on c195f6526b beside 87a5a0ae49, on x86-64 and i686.

* Both kernels and the lock checker's link with no warning.
* **Answers.** [answers.c](attributes/answers.c) prints what each call answers, the file's state after it and inotify's events, for root, two users and one with a limit on a file's size. The 9,769 lines of x86-64 and the 13,729 of i686, and of i386 programs on x86-64, are the same on both kernels.
* **Load.** [load.c](attributes/load.c) runs all the calls at once in 12 processes for 15 s, on ext2, tmpfs and an overlay over each, with watches. The runs ended clean, `e2fsck -fn` found nothing, and the lock checker reported nothing. The rate is the base's: 125,618 calls against 120,181, one run each.
* **The disk.** Under [writes.c](attributes/writes.c), a fixed row of changes, the disk got 617 writes and 224 flushes at the same places, of the same lengths and in the same order from both kernels, twice on each architecture.

Not checked:

* No suite and no host test has run, `ext2cut` among them. The host tests that the change touches link on both architectures.
* Nothing has run on the LENOVO.
* The load has no `execve` in it.
* The order in which an open stores its name for the watches was not forced.
* The time of a single call was not measured.

## What still takes the big lock

* `truncate` and `ftruncate` of a mapped file, for the record of shared mappings (`filemap_file_truncated`), which is #6927's.
* The same calls on tmpfs (#6929), and the lists of `/proc` and `/sys` (#6931).
* `ustat`, `mknod`, the extended attributes, which left it since ([xattrs.md](xattrs.md)), and the flags of `chattr`.

Left open, older than this change and found by reading: a call that makes, renames or removes a name only looks at whether its mount is read-only, so one past that look can end after a bind's remount read-only has answered. `fd_mount_write_begin` would close it as it does for the attributes; Linux takes `mnt_want_write` there too.

## Joining it

* **`later/mappings`, fd2da4c2e6 (#6927):** conflicts in `ext2.c`, `ext2_internal.h` and `vfs.h`, in comments alone, where both statements stay; in `ext2_batch.c`, where its `writeback_take` replaces the line that takes the big lock here; and in the Readmes of `fs`, `ext2`, `vfs` and `proc`. Its `filemap_file_truncated` still asserts the big lock, so `file_cut_mapped` goes on taking it until that changes.
* **`later/sync-set`, 6063e3b7f4:** conflicts in the same files as with the fourteenth alone.
* **`later/removals-alone`, `later/net-join-ports`, `later/overlay-join`, `later/sysfs-lists`:** no conflict.

## The programs

[build.sh](attributes/build.sh) builds the three kernels of a commit, with `hold.py` applied when it is named. [guest.sh](attributes/guest.sh) builds a program, boots it as the init of a guest with an empty ext2, and compares two kernels or runs one.

```
build.sh TREE old; build.sh TREE new; build.sh TREE race hold.py
guest.sh compare holds old new
guest.sh compare answers old new
guest.sh each races race
guest.sh each load new
guest.sh writes old new
```

`TREE` stands at the commit to build. `hold.py` is given by its full path, since `build.sh` changes to `TREE`.
