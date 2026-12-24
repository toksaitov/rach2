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

**What still takes the big lock:** the making and the end of any file system but tmpfs, `proc`, `sysfs`, `devtmpfs` and `devpts`, a volume's above all, so that writing one out at its unmount is as it was; the bytes of a tmpfs file when they are freed; the interfaces and queues of a network or IPC namespace; everything while a KRFFS is mounted, since its nodes move under that lock. The calls that make a mount in steps, `fsopen`, `fsconfig`, `fsmount`, `fspick`, `open_tree`, `move_mount` and `mount_setattr`, are read against the new rules but still run under the big lock.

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

The walks of this case begin at a path. One that begins at an open directory enters its mount by another step, which the case does not reach.

**A bind waits for a rename of a directory** on its source's file system (`vfs_rename_settle`), and a rename above a mount waits for the tree lock. The seventeenth brings tmpfs under that rule. A bind beside a program that renames such a directory without a pause, and others that mount as fast as they can, takes 865 us on average, and 88 without the renames. Nothing we know does that. Linux's bind waits for no rename.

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

## Running the programs

Build each with [build.sh](unix-sockets/build.sh). [guest.sh](mounts/guest.sh) runs one as process 1 of a guest on a kernel of ours, with a small ext2 image `img` beside it for the rows of a volume, and [linux.sh](mounts/linux.sh) does the same on a Linux kernel, by way of [lx.c](mounts/lx.c). With `QUIET=1` and the word `tofile=1` the answers go to a file on the guest's disk, since the serial port is slow and changes the times. For a race, run `windows.py` in a clean checkout, build, and start `race.c` with the words that its head names.
