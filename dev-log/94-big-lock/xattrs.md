# Extended attributes and file handles without the big lock

Task #6946, the rest of step 94-4.3 of [plan.md](plan.md). Written on 24 December 2026 and read beside Linux 6.18. The twelve `xattr` calls, `name_to_handle_at` and `open_by_handle_at` no longer take the big lock. The code is in `later/lock-out`, 76b8b78177. Nothing of it is installed, nothing has run on the LENOVO, no suite has run, and no second reader has read it.

* **In a start of the installed desktop in a guest** these calls took the lock 1,611 times for 1,590 calls. Now 1,584 calls take it 0 times.
* **A read takes the lock of the file's attributes alone.** A change counts as a writer of its mount and takes the file's lock, as in Linux.
* **13 protections were forced**, each with it and without it, on x86-64, i686, i386 programs on x86-64 and the lock checker's kernel. With all of them nothing went wrong. Without any one, the program goes wrong on all four.
* **Six faults were found and repaired**, one of them a use of freed memory by a path through an overlay on a tmpfs ([below](#faults)).
* **What is written to a disk, and in which order, has not changed.**
* **Some errors are others than before**, all as Linux has them ([below](#answers-that-changed)).

## The counts

[holds.c](xattrs/holds.c) makes 21 kinds of these calls 100 times each on every type and reads `bkl/calls`. The counts are the same for x86-64, i686 and i386 programs on x86-64.

| 2,100 calls on | Holds before | Now |
|---|---:|---:|
| ext2 | 2,405 | 0 |
| tmpfs | 2,100 | 0 |
| an overlay | 2,100 | 0 |
| a device of `/dev` | 2,100 | 0 |
| a KRFFS | 2,100 | 2,600 |

On a KRFFS a call by path takes the lock twice, for the walk that gives up and for the one that finishes, a call by descriptor once, and `open_by_handle_at` never. An installed system has no KRFFS, and these holds go with the type (#6945).

## What the lock guarded

The calls themselves share nothing. They copy their arguments, walk to the file and ask its type. What the big lock kept is the walk, the look at a read-only mount, and below them the data of each type:

| Data | Lock now | Linux 6.18 |
|---|---|---|
| the walk to the file | none; a change looks again under the file's lock that its path still leads there (`walk_handoff`), eight times at most | the reference on the dentry |
| the right to change a mount | a count of its writers, from the look at read-only to the store | `mnt_want_write` |
| a change of any attribute | the file's lock | `inode_lock` in `vfs_setxattr` |
| tmpfs: the list, the values, the ACLs | `attrs`, a spinlock of the node, for a read and for the store | the rwlock of `simple_xattrs`; RCU for an ACL |
| ext2: the attribute block, shared by files with the same attributes | `xattr_lock`, for a read by itself, for a change under the file's lock and the batch's admission | `xattr_sem` |
| an overlay | none of its own for a read, which asks the layer; its names' lock and the upper file's lock for its own marks | the same: `ovl_xattr_get` asks the layer, `ovl_setxattr` takes the upper inode's lock |
| a device's ACL | `devfs_owned_lock`, and a second look at who may change it | `inode_lock` |
| FUSE | none: each call is a request to the daemon | the same |
| KRFFS, FAT32, exFAT, `/proc`, `/sys`, debugfs, message queues, pstore, namespaces | nothing to guard: no attributes | |
| a handle's mount | the reference that the walk or the descriptor holds | the same |
| the file a handle names | a search by the inode's number, judged again by number and generation once it is open | the inode cache by number, `exportfs_decode_fh` |

* **A read on tmpfs copies the value under a spinlock**, 64 KiB at most. Linux does so under its rwlock. RCU would let freed values of that size pile up behind a reader.
* **ext2's reads no longer take the file's own lock.** A `getxattr` waited behind a long `write` or an `fsync` of the same file. Linux's waits for `xattr_sem` alone.
* **`open_by_handle_at` still searches the volume** for the inode's number, as it did. A rename that moves the file past the search makes it search again, eight times at most.

## Faults

On the shared branch before this, by the code, and all repaired in `later/lock-out`:

1. **An overlay read the attributes and ACLs of a tmpfs layer with no lock**, at a walk that looks for its marks and at an `execve` that looks for capabilities, neither of which takes the big lock. A change made directly in the layer at that moment freed what it was reading. 0037fac005.
2. **An overlay set its marks on directories of its upper layer without the file's lock.** On ext2 the operation locks the file itself. On tmpfs, of two changes at once, one could be lost. 9c2235a7b9.
3. **`listxattr` on an overlay could answer ERANGE to a question about the length**, when the list grew between its two readings of the layer. 9c2235a7b9.
4. **A former owner of a device could still set its ACL**, when a `chown` came between the look at the owner and the store. Another card met it at the same time, and its repair is the one kept. ba416b5fc8.
5. **`name_to_handle_at` asked what the mount was after it had let go of it**, by its number. After an unmount in between it answered EOPNOTSUPP, or judged another mount that had taken the number. 0ce42e34ef.
6. **ext2's reads waited for writes of the same file**, as above. 7f67ec4ca0.

Of the change alone, found before it was merged:

7. `open_by_handle_at` answered ESTALE for a file that exists when a rename overlapped its search. c080635ca3.
8. `fgetxattr` on a file of a KRFFS stopped the kernel, since the end of the hold called an operation that type lacks. 6801bc8012.

## Answers that changed

[answers.c](xattrs/answers.c) makes the calls with good and bad arguments for root and another user on every type, a read-only mount, a missing path and a closed descriptor, and prints each answer. 11,400 lines differ between the old kernel and the new, the same ones on x86-64, i686 and i386 programs on x86-64. Each is one of these:

* **An error of the arguments comes before one of the file.** Unknown flags are EINVAL, then a bad name is EFAULT or ERANGE, then a bad value E2BIG or EFAULT, and only then come the path, the descriptor, the type and the rights. Linux copies them before it looks up the path.
* **A read-only mount is EROFS before the rights are judged**, as `mnt_want_write` comes first.
* **`open_by_handle_at` takes a descriptor of a FIFO or a device as naming the mount it lies on.** It refused these. This is the only refusal that became a success.

## The races

[race.c](xattrs/race.c) is the init of a guest of [guest.sh](last-reads/guest.sh). The kernel that [raceoff.py](xattrs/raceoff.py) makes leaves out one protection by `off=BITS` on its line, holds the windows open and fills what is freed with a pattern. With `off=8192`, which leaves nothing out, all 13 rows had 0 wrong in 100 rounds on the four kinds of guest. The merged kernel, with no window held open, had 0 wrong in 150. The table gives the wrong lines of 100 rounds without the protection, the least and the most of the four.

| `off` | Left out | Row | What happens |
|---:|---|---|---|
| 1 | tmpfs's spinlock for a read of a value | get | a CPU exception, on i686 a page fault |
| 2 | the same for an ACL | acl | 354 to 399 torn ACLs |
| 4 | the second reading of a list that grew | list | 202 to 236 times ERANGE |
| 8 | the file's lock for the overlay's marks | opaque | the test's own check stops the kernel |
| 16 | the second look at a device's owner | owner | 144 to 160 ACLs by one who no longer owns it |
| 32 | the look at the walk | name | 177 to 193 changes of a file that had lost the name |
| 64 | the count as a writer of the mount | readonly | 102 to 104 changes after the remount answered 0 |
| 128 | the file's lock for a change | make | the test's own check stops the kernel |
| 256 | the question to the mount while the file holds it | mount | 3 or 4 times EOPNOTSUPP |
| 512 | the reference on the working directory's mount | leave | a CPU exception, on i686 a page fault |
| 1024 | the look at the file that a handle opened | swap | 81 to 87 times another file |
| 2048 | the second search | swap | 92 to 109 times ESTALE |
| 4096 | ext2's `xattr_lock` for a read | block | 38 to 53 times another file's attribute |

For 8 and 128 the kernel of the races asserts, in tmpfs, that the file's lock is held, and stops where it is not. What two changes at once then do, overwrite each other or free one value twice, was not brought about. `attrs` does not prevent it, since a change looks for its place in the list before it takes that lock.

Six rows passed with the protection off as first written, and were made sharper. In `owner` the other thread waited for the setter's lock. `readonly` met a second look below the first. `opaque` ran on ext2, whose operation locks the file itself. `leave` and `mount` need a window that sleeps, since the free waits for RCU. `block` needs a full disk, so that the freed block is taken again at once.

## The checks

* **The disk.** [writes.c](xattrs/writes.c) makes a fixed row of changes on ext2. Both kernels sent 1,793 writes and 1,571 flushes at the same places, of the same lengths and in the same order, twice each on x86-64 and i686.
* **The desktop.** The installed system's copy reaches `running` in a guest with no failed unit, on the old kernel and the new.
* **The kernels.** x86-64, i686 and the lock checker's link. The checker reported nothing in any run.
* **The host tests.** The 20 that name a changed file link. None was run.

After these the branch was merged with five commits of other cards. On the merged kernels the races and the counts were run again, and the host tests linked again. The answers, the disk's requests and the desktop's start were not run again.

## What is left

* **A KRFFS**, with #6945.
* **An open that `open_by_handle_at` hands to the common open** takes the lock where that open does for the type.
* **ACLs on ext2 were not exercised**, since the kernel's ext2 mounts keep none and answer EOPNOTSUPP.
* **A file renamed in each of eight searches** is ESTALE. Linux finds it in its cache by number and does not search.
* **How long a read of a value of 64 KiB holds `attrs`** was not measured.

## Running the programs

`W` is a scratch directory, `TREE` a built tree, `SRC` the kernel's tree and `PROGS` [this page's programs](xattrs).

    sh last-reads/build.sh SRC new
    sh last-reads/build.sh SRC race $PROGS/raceoff.py
    WORDS="rounds=100 off=8192" sh last-reads/guest.sh race race 64 32 mix dep
    BITS="1:get 2:acl 4:list" sh last-reads/offs.sh race race 64 32 dep mix
    sh attributes/guest.sh compare holds old new
    sh attributes/guest.sh compare answers old new
    sh attributes/guest.sh writes old new
