# Mounts, unmounts and namespaces without the big lock

The rest of 94-5.3 and step 94-9.8 of [the plan](plan.md) (#6930), written on 24 December 2026 and read beside Linux 6.18.67, whose lines are of `fs/namespace.c`. The code is on `later/mounts`, be1c2e29e, over the fourteenth system, 6f41557f5, and joined with the seventeenth system, 442ca3d0d, by way of `later/mounts-seventeenth`, ea456ed90 ([below](#over-the-seventeenth-system)).

* **`mount`, `umount2`, `pivot_root`, `unshare`, `setns` and a `clone` with new namespaces run without the big lock**, native and i386. A start of a sandbox took it 54 times in the first four, for 177 us; now it takes it 8 times, for 2 us, all for names inside `/proc`.
* **The tree of mounts has a lock of its own**, as Linux's has: a mutex that a change holds from its checks to its end, and a spinlock under it for what a reader follows.
* **A start is not faster for it.** It holds the big lock less, so what gains is another program that waits for the lock.
* **Three races were forced**, on x86-64 and i686, with the protection and without it. Without it two of them stop the kernel, hang it or give a program a namespace without its mounts, and the third leaves two mounts side by side at one place. With it nothing was wrong.

## The count

Holds of the big lock in one start of a sandbox of bubblewrap's shape (`sandbox` in [stress.c](mounts/stress.c)): a new namespace, a root of tmpfs, the system's directories bound into it read-only, `/proc` and `/dev`, two `pivot_root` and the unmount of the old root. A mean of 200 starts in a guest of four processors.

| Call | Calls | Before | After |
|---|---:|---:|---:|
| `mount` | 49 | 49, 128.9 us | 8, 2.0 us |
| `pivot_root` | 2 | 2, 23.8 us | 0 |
| `umount2` | 2 | 2, 10.2 us | 0 |
| `unshare` | 1 | 1, 13.8 us | 0 |
| `chdir` | 4 | 4, 5.2 us | 4, 5.8 us |

The 8 are the walks to names inside `/proc`, such as `/proc/sys`, which a sandbox binds over itself. A walk that ends without the big lock on such a name needs a new step in the walker, for a quarter of a microsecond each. `chdir` was not part of the task.

On the fourteenth a start alone took 394, 410 and 416 us before and 379, 394 and 412 after, in three rounds in turn. Four at once took 377, 395 and 395 us a start before and 321, 357 and 324 after. Over the sixteenth system, in four rounds in turn on a busy host, loop s measured 341 us before and 344 after for one alone, and 362 and 320 for four at once with a wide spread. So neither shows a faster start.

## What each lock guards

| What | Linux | Ours |
|---|---|---|
| the tree: which mounts there are, their parents and places, their peers, who sees them | `namespace_sem` (89), held to write | the tree lock, a mutex (`vfs_tree_lock`) |
| what a reader follows: the hash, the lists of children, the flags, the covered path | `mount_lock`, a spinlock with a sequence | `mount_table_lock`, a spinlock taken under the tree lock |
| a walk's step from a covered node to the mount on it | RCU and `mount_lock`'s sequence (`lookup_mnt`) | RCU and the walk sequence |
| the target from the check for a mount there to the new mount | the inode's lock (`do_lock_mount`, 2776) | the directory's lock (`vfs_cover_lock`) |
| a remount from its checks to its flags | `s_umount` and `mount_lock` (3293) | one lock for all remounts (`vfs_mntns_hold`), then the tree lock |
| whether an unmount may go on | the mount's counts, under both locks | the counts, under the tree lock, after the operations on it have ended |
| the list of namespaces | `ns_tree_lock` of `mnt_ns_tree` (`kernel/nstree.c`) | `mnt_list` |
| the root and the working directory of a process | `fs->lock` | the same |
| host and domain names | `uts_sem` | `uts`, a spinlock |
| the instances of devpts | the superblock's count | `pts_lock` |

**The order.** The tree lock comes after the lock of a node, of a rename and of a file system's names. Whoever holds it walks no path, waits for no file system and gives back no node's last hold. So a call walks first, takes the lock, checks what it found, changes the tree, lets go, and only then puts what it took off.

**What a walk found may be old by then.** Before, any change of any mount or name sent the call to walk again, and beside other mounts that happened 235 times in one start. Linux asks less once it has the lock: whether the mount is still in the caller's tree (`check_mnt`, 965). `mount_still` and `place_still` ask that, and whether a directory was renamed when a path is used. 15 repeated walks a start are left under the same load.

**Two mounts at one place.** Linux puts the later on the earlier. Ours may find the earlier still being made, since a constructor may sleep on its disk. The later one waits for it and walks again (`walk_again`). Without that wait it would answer `EBUSY`.

**An unmount lets go of the lock while the operations on its mount end.** A walk that comes meanwhile still enters, for up to a second, and a copy of the namespace waits until the unmount has decided (`vfs_tree_settle`).

**What still takes the big lock:** the making and the end of any file system but tmpfs, `proc`, `sysfs`, `devtmpfs` and `devpts`, a volume's above all, so that writing one out at its unmount is as it was; the bytes of a tmpfs file when they are freed; the interfaces and queues of a network or IPC namespace; everything while a KRFFS is mounted, since its nodes move under that lock. The calls that make a mount in steps, `fsopen`, `fsconfig`, `fsmount`, `fspick`, `open_tree`, `move_mount` and `mount_setattr`, are read against the new rules but ran under the big lock here; `later/lock-out` has them without it, and an overlay and a FUSE too ([other-volumes.md](other-volumes.md#the-calls-that-make-a-mount-in-steps)).

## The races, forced once

[windows.py](mounts/windows.py) puts a wait into the window, of 300 us in these runs, and a word that leaves the protection out, and [race.c](mounts/race.c) runs the load for some seconds, once for each cell.

| Race | With the protection | Without it, x86-64 | Without it, i686 |
|---|---|---|---|
| a walk finds a mount that an unmount then ends | 1437 and 1461 mounts, 0 wrong; the walks in the window are refused | the kernel stops on a bad address after 0.9 s | a processor hangs, which the watchdog reports |
| two mounts at one place | 1192 and 1190 rounds, each time one on the other | 1209 of 1392 rounds leave both on one parent | 1210 of 1366 |
| a `setns` into the namespace of a process that ends | 1256 and 3423 rounds, joined or too late, 0 wrong | the kernel stops after 0.4 s | 1302 of 3718 rounds go wrong: `setns` fails with an error of its own, or the namespace it joins has not its mounts |

The first figure of the second column is x86-64's, the other i686's.

## Faults the big lock had hidden

* **The files of a tmpfs that ends** were taken off the list of files whose pages may go to swap, and the list is under the big lock. Four processes that mount, fill and unmount a tmpfs each stopped the kernel after 0.5 s ([swaplist.c](mounts/swaplist.c)). `bytes_free` takes the lock for the bytes alone, and 168,307 rounds pass.
* **The table of names of all tmpfs** is sized at the first mount. Two first mounts at once could have lost a name of the first (`names_init`). Found by reading.
* **A process chosen for want of memory** could be put on the list of victims after its pages were already back, since the end of its address space no longer holds the big lock for the files. The mark now goes to its last value in one step (`mm_end_files`). Found by reading.

## Over the seventeenth system

`later/mounts-seventeenth` joins the branch with `later/seventeenth` 3143f4f6e. Fifteen places in nine files met, most of them comments and pages. Two were more:

* **A tmpfs has locks of its own there**, and the list of files that may go to swap has a spinlock. So a file's bytes need the big lock no more at the end of a tmpfs, and `bytes_free` is gone.
* **A mount's target on a tmpfs** is held by its directory's lock, as on ext2, where it was held by the mount's namespace lock.

The 407 answers are the same on x86-64, i686 and the lock checker's kernel, and `stress.c` ran once on each: no wrong answer, no report. One run of each kernel after the other gave a start of a sandbox 223 us in place of 410; four rounds in turn did not bear that out ([above](#the-count)).

**Three places still counted on the big lock**, which loop s found as the second reader and repaired in 442ca3d0d. The look-up of a bind's or a mount's place in `/dev` and `/sys`, forced for `/dev`, read an entry that root had just removed and stopped the kernel within 0.1 s. The attributes of a device, a terminal and an entry made under `/dev` were read without the lock of their tables. A bind made in two holds of the tree lock, beside a KRFFS, could go on a mount that a lazy unmount had just taken off.

**The three races, forced again.** With the locks nothing was wrong, on x86-64 and i686. Without them two mounts at one place and the `setns` went wrong as before (loop s, on 442ca3d0d). The walk beside an unmount did not, in the first 5 s. That was chance: a second run stopped the kernel after 0.5 s, and one on the closed system, 7a1407dea, after 0.46 s. What is rarer is a walk that goes on into the mount: 17 in 4,500 unmounts, where the mounts over the fourteenth had 180 in 200. Of the 87 walks that came late in that run, `tmpfs_hold_unless_gone` refused 70, whose node the unmount had freed already. It cannot refuse one that comes while the unmount goes on, so the check of `vfs_enter` is still what protects, in `walk_grab` and in `covering_enter`.

So the window now waits for the unmount itself, 2 ms at most, and nearly every walk in it comes late. On 7a1407dea, x86-64, once each:

| | Result |
|---|---|
| with the checks | 15,632 mounts, 0 wrong; of 10,847 walks counted, 10,443 came late, of which 10,381 were refused and 62 were waited for by the unmount |
| without the check in `walk_grab` (`race.nograb`) | the kernel stops after 0.76 s on the memory of a freed node |
| without it in `covering_enter` too (`race.nowalk`) | the kernel stops after 0.70 s in the heap |

The walks of this case begin at a path. One that begins at an open directory enters its mount by another step, which the case does not reach ([below](#a-call-refused-while-an-unmount-decides)).

**A bind waits for a rename of a directory** on its source's file system (`vfs_rename_settle`), and a rename above a mount waits for the tree lock. The seventeenth brings tmpfs under that rule. A bind beside a program that renames such a directory without a pause, and others that mount as fast as they can, takes 865 us on average, and 88 without the renames. Nothing we know does that. Linux's bind waits for no rename.

## A call refused while an unmount decides

The checks of the seventeenth system as first closed, 7a1407dea, found one fault more: `fstatat(fd, "x")` answered `EBUSY`, once in 65,680 walks, while another process unmounted the mount of the open directory `fd`. e05b1320c repairs it. The sixteenth does not have it.

**The cause.** An unmount waits for the operations on its mount to end, takes the tree lock and looks once more whether something uses the mount. From just before that look to the decision it lets nobody enter. An open directory keeps its mount, so the look finds it, the unmount is refused, and the mount stays; but a call that came in that moment had its answer already. Under the big lock no call could come then. A walk for the mount over a node looked again under the tree lock (`covering_enter`), and no other caller did.

**The repair.** Whoever is refused asks again under the tree lock, where every unmount has decided or still waits. A walk begins again (`walk_go`, `cwd_take`), and a call that holds the mount by an open file, a root or a working directory enters (`vfs_enter_held`, `own_dir_take`). Linux has no such moment: a reference to the mount is enough to use it, and `umount` decides on the count of references under `mount_lock`.

**Forced once.** [undecided.c](mounts/undecided.c) makes each call without a pause from three processes, at a directory they hold open, while a fourth binds and unmounts. The word `race.decide` of [windows.py](mounts/windows.py) stretches the moment to 300 us. A row lasts a second and makes 16,000 to 3.5 million calls.

| Call | `EBUSY` at 7a1407dea, ext2 | tmpfs | With the repair |
|---|---:|---:|---:|
| `fstatat(fd, "x")` | 411 | 423 | 0 |
| `openat(fd, "x")` | 320 | 298 | 0 |
| `fgetxattr(fd)` | 69 | 99 | 0 |
| `fchdir(fd)`, `stat("x")` | 48 | 37 | 0 |
| `chroot`, `stat("/x")` | 12 | 28 | 0 |
| `stat("/proc/self/fd/N/x")` | 4 | 0 | 0 |

The old kernel is x86-64's. The repaired ones are x86-64's on both file systems, and i686's and the lock checker's on ext2, which reported nothing. An open of `/proc/self/fd/N`, `readlink` there and `getcwd` after `fchdir` failed on none. Without the word, 7a1407dea gave 13 to 17 `EBUSY` in 2 to 3.5 million `fstatat` on ext2.

## A sync beside an unmount

`sync(2)` passed over a mount that was not active, and returned while an unmount that decided or wrote still had the mount's data in memory. A power off passed over it too, and stopped the machine in the middle of the unmount's writes. That an unmount writes was so on the sixteenth; the moment of the decision came with the lock of the mounts. Found by reading beside the fault above, and repaired in 9a5f39c04.

**What each does now.** A mount whose unmount waits for its operations is entered and written, however long it has waited, and the unmount waits for that visit too (`vfs_enter_sync`). One whose unmount decides or writes is waited for, and its place in the table is looked at again (`vfs_ending_wait`), as Linux's `sync` waits for the `s_umount` of a superblock that is shut down.

| Who | An unmount decides or writes |
|---|---|
| `sync(2)`, `syncfs(2)`, a removal that waits for another volume | waits for its end; a SIGKILL ends the wait |
| the flusher | goes on; what it left is written by the unmount, or, if the mount stays, at its next turn |
| a power off | waits for the unmounts of disks, for ten seconds at most, and then writes what stayed |

**Why the wait is safe.** An unmount may need any lock, memory, and the end of every operation on its mount. `sync` and `syncfs` hold only the big lock when they wait, which the sleep gives back, and `syncfs` its open file, whose mount no unmount can end. They are on no mount and have let go of the record of the mapping they were at. The flusher does not wait, since an unmount may wait for memory that only the flusher frees. A server of a `fuseblk` volume that calls `sync` while its own volume is unmounted waits for itself, as on Linux.

**Forced once.** [syncgate.py](mounts/syncgate.py) holds the unmount for half a second, and [syncgate.c](mounts/syncgate.c) calls `sync` or powers off beside it. The machine stops when `sync` returns, and [syncgate_guest.py](mounts/syncgate_guest.py) counts only the writes that a flush followed. Of three files of 64 KiB one was written by `write`, one by a shared mapping that had ended, and one by a mapping whose release could not write its pages, for which the kernel needed a hook.

| The unmount is held | It then | New bytes on the medium at e05b1320c | At 9a5f39c04 |
|---|---|---:|---:|
| as it decides | is refused | 0, 0, 0 | all |
| as it decides | goes through | 0, 0, 0 | all |
| as it writes | goes through | 0, 0, 0 | all |

The same three rows came with a power off in place of the `sync`, after which the volume was marked in use before the repair and clean after it. The old kernel is x86-64's; the new ones are x86-64's, i686's and the lock checker's, which reported nothing.

## An unmount that answered 0 with a file open

Loop d found this one as the reader of the two repairs above, and repaired it in ed488e602. With 4df834386, which takes a root and a mount found by its number in the same careful way, it is in the seventeenth system.

**The fault.** An unmount looked whether anybody uses the mount, found nobody, and then read the count of references, in which it expected binds alone. An open that came between the two readings was taken for a bind: the mount left the view, `umount` answered 0, and the volume stayed mounted, out of sight, until that file was closed. Whoever pulls a stick after such an answer loses what was not yet written. The sixteenth has the fault, but read the two in the other order, so that it is rare there.

**The repair.** Binds, mounts on the mount and the picks of `fspick` change under the tree lock alone, which the unmount has. So it asks for these (`vfs_mount_others`), and any other holder is a user: the unmount waits, looks again, and answers `EBUSY`.

[opened.c](mounts/opened.c), two seconds each: three processes open a directory of a disk's volume and reach a file below it by its path, while a fourth unmounts the volume and mounts it again.

| Kernel | Unmounts that answered 0 | with the volume still in use | Paths lost under an open directory |
|---|---:|---:|---:|
| the sixteenth, x86-64 | 53 | 0 | 0 of 623,161 |
| e05b1320c, x86-64 | 64 | 25 | 59 of 504,349 |
| 4df834386, x86-64 | 43 | 0 | 0 of 562,277 |
| 4df834386, i686 | 473 | 0 | 0 of 103,088 |
| 4df834386, the lock checker's | 52 | 0 | 0 of 522,041 |

Loop d's own program met it on the sixteenth as well: 5 of 526 unmounts in two runs, and 87 lost paths of 970,174.

**The same with a copy in another namespace.** The manager saw by reading that this repair did not reach a mount that a bind or a copy keeps: such a mount left the view at once, with no wait. On the LENOVO that is the usual case, since its mounts are shared and several services have a namespace of their own that receives from them. 5c358cd65, by loop d, has every unmount but a permanent mount's wait for the operations, on the copies that go with it as well. While it decides, in one hold of the tree lock, nobody enters a copy (`shut`), whose state does not change. A walk that found the mount before it left the view looks once more after it has entered. An operation on a copy, or on a mount with no device that has one, is waited for two seconds at most, and then the answer is `EBUSY`, as Linux's is at once.

Loop d's program, two seconds a row: three processes open the root of a disk's volume while a fourth unmounts it and mounts it again, and a fifth has the namespace that receives. Each cell has the unmounts that answered 0 and those of them after which the volume was still in use. The first two columns are loop d's runs on x86-64, one guest at a time; the others ran three guests side by side.

| Who uses the volume | Sixteenth | 4df834386 | 5c358cd65, x86-64 | i686 | Lock checker's |
|---|---:|---:|---:|---:|---:|
| no copy | 334, 9 | 319, 0 | 29, 0 | 54, 0 | 32, 0 |
| a copy, users on the mount in view | 359, 141 | 369, 192 | 60, 0 | 58, 0 | 26, 0 |
| a copy, users on the copy | 348, 240 | 377, 215 | 56, 0 | 27, 0 | 38, 0 |
| a copy, users on both | 354, 235 | 369, 253 | 22, 0 | 52, 0 | 46, 0 |

`opened.c`, `undecided.c` and `syncgate.c` gave what they gave before, on 5c358cd65.

`syncgate_guest.py` has the six rows of the `sync` and the power off with a copy too: a process in another namespace, which receives from the first, opens a file of the copy without a pause, and the unmount is tried again while the answer is `EBUSY`. On 5c358cd65, x86-64, once each, all new bytes of the three files were on the medium in the six rows, with the unmount held when the `sync` or the power off came.

**What is left, by reading.** An unmount of a volume with copies opens the mount again once it is out of view, and the reaper then ends the copies and the volume. A `sync` or the flusher that enters in between is waited for one second, after which `umount` answers 0 while the volume is still written. Two unmounts at the same moment, of a mount and of its copy, decide apart from each other. A mount made on a peer of a mount that drains does not reach that one if it then stays.

## An unmount beside a mount taken off lazily

A mount on a volume that `umount2` with `MNT_DETACH` has taken from view, and that an open file or a working directory still holds, keeps its count on the volume's mount. An unmount of the volume takes such a count for no user, answers 0 and leaves the volume mounted and out of sight, unwritten, until the holder lets go. No race and no second namespace is needed. Linux takes the child off its parent at the lazy unmount (`disconnect_mount`, fs/namespace.c:1762 in 6.18.67), so the volume ends and is written.

[child.c](mounts/child.c) mounts a tmpfs on a disk's volume, holds it, takes it off lazily, writes 4 MiB to the volume and unmounts it. The guest is killed at the answer and the host reads the disk.

| Kernel | Held by an open file | by a working directory | by nothing |
|---|---|---|---|
| the eleventh, fifteenth and sixteenth, x86-64 | lost | not run | not run |
| the seventeenth, x86-64 | lost | lost | whole |
| 139556c83, x86-64 | lost | lost | whole |
| 139556c83, i686 | lost | not run | not run |

The repair, `later/umount-wait` ee30cffc6 by loop d, is not in the eighteenth.

## Two unmounts of one disk

An unmount waits until the disk is written when nothing keeps it any more. The disk's mount has the number of the unmount that took the last mount of it from view, and that one waits. c8403d599 wrote the number when `umount` had found its mount, before the wait for the operations on it. Of two programs that unmount two mounts of a disk, the one that begins first may end last. It then found the other's number, waited for nobody, and answered 0 with the disk unwritten when the flusher was on it. 445258f5e writes the number in the hold of the tree lock that takes the mount from view.

[order.c](mounts/order.c) unmounts a bind, whose unmount [holds.py](mounts/holds.py) holds for 1.5 s, and 0.3 s later the disk's first mount, with `umount2` or with `MNT_DETACH`; the flusher then stays on the disk for 3 s. [cut.sh](mounts/cut.sh) kills the guest at the answer and reads the disk on the host.

| Kernel | x86-64 | i686 |
|---|---|---|
| c8403d599 | lost, answer after 2.5 s | lost, 2.5 s |
| 445258f5e | whole and clean, 3.4 s | whole and clean, 3.4 s |

## A program that sleeps for good beside an unmount

c8403d599 waits for the operations on the disk without a limit, and an operation of a program may last as long as a server that is gone: a rename from the disk into a FUSE mount whose server never answers holds the disk's mount until the program is killed. So long did `umount2` with `MNT_DETACH` wait, where the seventeenth answered after a second. `umount2` without it waited on the seventeenth as well. On Linux, by reading, each path in use is a hold on its mount: the first answers 0 at once, the second `EBUSY`.

db89c1dbd, by loop d, counts the kernel's own operations apart from those of programs: the flusher's, a `sync`'s, the write of shared mappings and the put of a node that nobody names any more. Those are waited for however long the disk takes. A program's that is there still after two seconds is a user, and the answer is `EBUSY`; after `MNT_DETACH`, or when the last copy has gone, it ends the wait after a second, and the answer is 0. 61931746b takes back only the caller's own number then, since a later unmount of the same disk may have written its own meanwhile.

[block.c](mounts/block.c) has fourteen rows, each with a program that sleeps for good while the disk is unmounted. On bdadfd8c1, once each on x86-64 and i686, no row waits:

| The program sleeps in | `MNT_DETACH` | `umount2` |
|---|---|---|
| a rename into a FUSE mount elsewhere | 0 after 2.0 s | `EBUSY` after 2.0 s |
| a rename into one on the disk | 0 after 1.0 s | `EBUSY` at once |
| a link or a bind mount into one on the disk | 0 after 1.0 s | not run |
| a look-up in one on the disk | 0 after 1.0 s | `EBUSY` at once |
| the open of a FIFO on the disk | 0 at once | `EBUSY` at once |
| a connect to a full socket there | 0 at once | not run |
| nothing, a FUSE mount on the disk detached before | 0 at once | 0 at once |

The other side of the rule was forced with loop d's program, which holds the flusher, a `sync`, or another thread's end of the disk or of its copy for 3 s, and a `sync` on a mount still in view. The guest is killed at the answer. In 20 rows and the 4 of `order.c`, plain and lazy, on x86-64 and i686, the file was whole and the volume clean.

**What was left** at bdadfd8c1: after such a 0 the disk ended only at the next change of the mounts, and a `sync` asleep in a FUSE mount whose server is gone counted as the kernel's own, so that `umount2` of that mount waited for good. 03df35fb75 ends both.

* **The disk goes with the last call on it.** An unmount that gives up its wait marks the mount. Whoever leaves a marked mount last has it unmounted, a program at the end of its system call, as Linux's `mntput_no_expire` does by `task_work_add`. The mark is counted before the visits are read once more, and a leave counts itself before it looks for the mark, so one of the two always sees the other. What is written, and in which order, is the same unmount's as before; only its moment is new.
* **What of a `sync` waits for a server on Linux** (6.18.67, read). A plain `fuse` mount's waits for nothing, since every FUSE superblock has `SB_I_NO_DATA_INTEGRITY`. On `fuseblk` and virtiofs `fuse_sync_fs` waits for the WRITEs in flight and then for the answer to SYNCFS. The answer or the end of the connection ends the wait, and SIGKILL only until the server has read the request. The `sync` holds `s_umount` and no mount: an `umount` that a bind outlives answers 0 at once, and the last one waits behind it without end.
* **Ours** passes the `sync` by in the first case too. In the second it waits for two seconds and answers `EBUSY`, so that a server that is gone holds nobody, and a 0 still says that the volume is written. A `sync` that comes in the moment after the mount has left the view is waited for to its end, as on Linux, since `EBUSY` is no longer possible then.

[asleep.c](mounts/asleep.c) forces each case, with a FUSE server of its own that keeps back one kind of answer, on kernels with the edit of [asleep.py](mounts/asleep.py). Once each, f2f595948a on x86-64 and the repair on x86-64, i686 and the lock checker's kernel, which reported nothing:

| Case | Before | With the repair |
|---|---|---|
| a rename into FUSE, or one that is killed, after `umount -l` | the disk is not free 3 s after the call's end | free after 3 to 8 ms |
| the same, the disk's last bind unmounted meanwhile | not free after 3 s | free after 4 ms |
| the last file closed while the flusher is on the disk | not free after 3 s | free once the flusher has left |
| the call ends as the unmount gives up | free after 0.3 s | free after 0.3 s |
| a file of 4 MiB, the guest killed 0.3 s after the call's end | file empty, volume not clean | file whole, volume clean |
| `umount` beside a `sync`, the only mount | no answer in 6 s | `EBUSY` after 2.0 s, and 0 once the server has answered |
| the same, a bind stays | no answer in 6 s | 0 at once |
| then the bind | 0 at once, the first still waiting | `EBUSY` after 2.0 s; `umount -l` 0 after 1.0 s |
| the same, a program's look-up there too | `EBUSY` after 2.0 s | the same |
| `umount -f` beside a `sync` | 0 at once | the same |

The `sync` of these rows asks a `fuseblk` server for SYNCFS by the edit alone, as Linux's does; ours sends it for virtiofs only. A `syncfs` on a plain `fuse` mount with a bind needs no edit: no answer in 6 s before, 0 at once with the repair. `umount -l` answers after a second for any mount with a server, as it did before; Linux's waits for the `sync` there too.

Loop d read the first version and found two faults in it: a file that closed between the unmount's two looks at the references let it end a file system with a `sync` on it, and a `sync` that came after the mount had left the view was given up on, so that the 0 came before the write. The host fixture `vfs_unmount` has a check for each, which fails without its repair.

## The walks by rule in the eighteenth

`openat2` with rules, `chdir`, `fchdir` and `chroot` run without the big lock from the eighteenth system on (`later/names-left`). Two programs ran on the join, 6715f4e2d, once on each kernel.

* [rules.c](mounts/rules.c) opens 12,480 combinations of a path, a set of rules and a way to open. The answers are those of the seventeenth on x86-64, i686 and the lock checker's kernel. Linux 6.18.67 refuses one that Rach2 opens, `O_DIRECTORY` on `/proc/self/ns/mnt`, and gives another error number for some paths in `/proc`. Then two threads open by `..` under a directory that a third moves out of the anchor and back: of 4,214,385 opens on x86-64, 4,542,378 on i686 and 1,999,894 on the lock checker's kernel none came out of the anchor, nor did one of 1,427,183 on Linux.
* [dirs.c](mounts/dirs.c) enters directories beside a mount that moves, a rename above and a `pivot_root` and the one back, two seconds each. No process got a wrong path from `getcwd`.

## The checks

* [stress.c](mounts/stress.c), 10 s on four processors: four sandboxes being made, with and without new UTS, IPC, network and PID namespaces, beside walks, mounts at one place, renames above a mount, `setns` into namespaces that end, readers of their tables and a volume's mounts. Once each on the fourteenth, the new x86-64 kernel, the lock checker's and i686: no wrong answer, the table at the end as at the start, no stop, no report of the lock checker.
* [mnt.c](mounts/mnt.c), 407 answers of these calls: the same on the fourteenth, on x86-64, on the lock checker's kernel, on i686 and as an i386 program. One pair of lines changes places, since a parent and its child write them.
* Under the load of `stress.c` one call takes longer than on the fourteenth, where nothing ran beside it. That is about what Linux 6.18.67 takes in the same guest:

| Mean of a call under the load, us | Fourteenth | New | Linux |
|---|---:|---:|---:|
| `clone` with new namespaces | 489 | 1066 | 1260 |
| `unshare` | 829 | 1728 | 1434 |
| `umount2` with `MNT_DETACH` | 681 | 1805 | 859 |
| `umount2` | 545 | 1131 | 792 |

* The host tests `ns_limits` and `syscall` are linked with the new locks and pass, as do `tmpfs` and `mm`.
* **Not checked:** the suites, a start of Steam, a desktop, and the LENOVO. The kernel that ran these checks is 866961682; what came after it on `later/mounts` are the host tests, the pages and comments.

## Where the answers differ from Linux

All were so on the fourteenth. None stops a program we know, and none has a task.

* A second mount of debugfs, cgroup2 or mqueue on its own root succeeds; Linux answers `EBUSY`.
* A mount on `.` in a working directory that is gone is `EINVAL`, not `ENOENT`, and `getcwd` there still gives a path.
* `getcwd` after an `fchdir` outside the root is `ENOENT`; Linux answers `/`.
* A second `umount2(".", MNT_DETACH)` succeeds; Linux answers `EINVAL`.
* The root of cgroup2 has mode 0755, not 0555.
* A mount at a place whose peer is full is refused while an unmount of ours still drains, though the room would be there a moment later.
* A process that stands in the old root at a `pivot_root` has no path after it, so its `getcwd` is `ENOENT`; Linux gives the place below `put_old`. The mounts of the old root are shown there by binds and not moved.

## Running the programs

Build each with [build.sh](unix-sockets/build.sh). [guest.sh](mounts/guest.sh) runs one as process 1 of a guest on a kernel of ours, with a small ext2 image `img` beside it for the rows of a volume, and [linux.sh](mounts/linux.sh) does the same on a Linux kernel, by way of [lx.c](mounts/lx.c). With `QUIET=1` and the word `tofile=1` the answers go to a file on the guest's disk, since the serial port is slow and changes the times. [asleep.sh](mounts/asleep.sh) runs `asleep.c`, whose head names its rows and their words. For a race, run `windows.py` in a clean checkout, build, and start `race.c`, or `undecided.c` for `race.decide`, with the words that its head names. For a `sync` beside an unmount, run `syncgate.py` in place of `windows.py`, and then `syncgate_guest.py`. For two unmounts of one disk, run `holds.py`, build, and start `order.c` with `INIT=order cut.sh KERNEL vt=order LOG`. `undecided.c` takes its directories from the root, or with `on=tmpfs` from a tmpfs; `opened.c`, `syncgate.c`, `child.c`, `order.c` and `block.c` need a second disk with an empty ext2, which is `/dev/disk1`, and `cut.sh` makes one.
