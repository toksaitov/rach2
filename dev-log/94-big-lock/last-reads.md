# System V, the message queues, scheduling, io_uring and the last reads without the big lock

Task #6938, steps 94-9.3, 9.5 and 9.6 of [plan.md](plan.md), and what 94-3 left of the reads. Written on 24 December 2026 and read beside Linux 6.18. The code is on `later/last-reads`, over the eighteenth system, and in `later/lock-out` since 5877dfae50, with the last repair since ea58d09b3f. Nothing of it is installed, nothing has run on the LENOVO, and no second reader has read it.

* **All calls on System V's objects, on POSIX message queues, on a thread's scheduling and on an io_uring run without the big lock.** Two processes that use a semaphore each at once take 0.39 us a turn in place of 1.23, four 0.75 in place of 2.40.
* **The reads that were left were not reads of files.** `read` still took the lock for `/dev/kmsg` and `/dev/fuse`, `statx` and `lseek` for open files of `/proc`, `ioctl` for the question whether a file of `/proc` is a terminal. All but `/dev/fuse` are out.
* **35 races were forced**, on x86-64, i686, i386 programs on x86-64 and the lock checker's kernel, 0 wrong. Of 28 protections, 26 were seen to matter: without each, the same programs go wrong. The other two are [named below](#the-races).
* **Six faults went with it**, five of them older than this work and one of them mine ([below](#faults)).
* **What is written to a disk, and when, has not changed.** Nothing here writes to one but io_uring's `write` and `fsync`, which go the way of `write(2)` and `fsync(2)` as before, and those of a type that needs the big lock still take it.

## Which reads were left

The card's table is of the seventeenth, on the LENOVO: 313 holds in 39,459 calls of `read` in a later start of VS Code. `/proc` and `/sys` have left the lock since, with aff4213b9 ([proc-files.md](proc-files.md)). What the eighteenth still counts was read in a guest, with [sites.py](last-reads/sites.py), which names the thread, the kind of file and the callers of each hold, and [app.sh](last-reads/app.sh), one start each:

| Holds in one start | VS Code, before | now | Chromium, before | now |
|---|---:|---:|---:|---:|
| `read` | 26 | 6 | the same kinds | 6 |
| `statx` | 2,886 | 443 | 2,901 | 487 |
| `lseek` | 1,033 | 1 | 1,380 | 0 |
| `ioctl` | 2,650 | 634 | 2,410 | 172 |
| `fstat` | 85 | 83 | 77 | 80 |
| `getdents64` | 12 | 12 | 14 | 14 |
| `newfstatat` | about 40 | 43 | about 200 | 201 |

* **`read`:** 22 were of `/dev/kmsg`, by the journal, and 4 of `/dev/fuse`. Of the 6 now, 4 or 5 are of `/dev/fuse`; the others are of threads that were switched to in the middle of a call that had the lock.
* **`preadv`** held the lock in every call, and `readv` for every file of a disk, though `read` of the same file did not. d73a26f05f has the vector calls ask what `read` and `write` ask.
* **Part of the card's table is of other calls.** `bkl/calls` counted by number alone, and an i386 number names another call. Steam's 32-bit `openat`, `getdents64` and `fstatat64` read as `preadv`, `semtimedop` and call 300. 9f9abfde05 prints the i386 share beside each line. So the 1,136 holds of `semtimedop` were Steam's `getdents64`, or part of them were; the counter of the seventeenth cannot say how many.
* **`statx`:** the bind mounts that systemd makes over files of `/proc` and `/sys` for a service. Whether an open file is its mount's root was answered without the lock only where no bind was.
* **`lseek` and `ioctl`** of a file of `/proc` never needed it: the one changes the open's offset, under the open's lock, and the other says ENOTTY. The i386 `ioctl` of x86-64 has a dispatcher of its own, which kept the lock until 9568527b44; the count below found it.

With the word `count`, [rows.c](last-reads/rows.c) counts the holds of the calls themselves: 100 turns of each row of the table [below](#what-it-takes) took the lock 100 or 200 times before on x86-64, and take it 0 times now there, on i686 and from an i386 program on x86-64. Only the records of `/dev/kmsg` count 100 in place of 1,700, one for each `lseek` to the log's start.

[kinds.c](last-reads/kinds.c) makes each call on each file of a guest, 1,206 of them, and prints those that took the lock: 3,103 pairs of a file and a call before the last step, 1,290 after it. The rest is in [What is left](#what-is-left).

## The locks

| Data | Lock | Linux 6.18 |
|---|---|---|
| the tables of sets, queues and segments, by key and id | `ids_lock`, a mutex | `ids->rwsem`, `ipc/util.c` |
| a set, a queue, a segment | its own spinlock, with `removed` under it; the record goes after a grace period | `kern_ipc_perm.lock`, `ipc_rcu_putref` |
| a process's SEM_UNDO records | `sem_undo_lock`, in its thread group | `undo_list->lock`, `ipc/sem.c` |
| a POSIX queue | its own spinlock | `info->lock`, `ipc/mqueue.c` |
| the queues' names, inode numbers and directories | `mq_names` | `mq_lock` and the directory's lock |
| a thread's policy, nice value, slice and slack | its `pi_lock` and `sched_lock`, one hold | `task_rq_lock` |
| a ring's indices and counts | `lock` of the ring | `uring_lock`, `completion_lock` |
| the requests that wait | `pending_lock`, one for all rings | `timeout_lock` and `cancel_table`, for each ring |
| what a ring has registered | `registering`, a mutex, and a spinlock over the three pointers | `uring_lock` |
| the reader of an open of `/dev/kmsg` | a mutex of the open | `user->lock`, `devkmsg_read` |
| the place of such an open, and the number of opens | `kmsg_lock` | `atomic64_t seq` |

* **A copy to or from a program, an allocation, a sleep and a wake are made under none of the spinlocks.** So a message leaves its queue before it is copied out. When the program's buffer cannot be written, `msgrcv` and `mq_receive` answer EFAULT and the message is gone, as on Linux. Before, it stayed.
* **A change of a policy is judged with no lock and stored under two.** `sched_setparam` keeps the policy it read, so it looks again when it stores, and starts anew if another call has changed it: Linux's `recheck`.
* **A priority-inheriting futex still has its donations rebuilt under the big lock**, only when there is such a futex. The change is stored first and the futexes looked at after, with a barrier between.
* **A completion is shown to the program before the kernel's own count of it**, since a waiter reads that count with no lock and returns to look for its completion.

## Faults

1. **A request of an io_uring outlived its thread.** c261fdb357, in the eighteenth, had left out the call at a thread's end. The request never completed, so a waiter stood for ever, and a later thread that got the same record cancelled it. This was the card of the later list. The ring's own test, `tests/system/uring`, hangs on the kernel before and passes now. 5289095f2b.
2. **`statx` of an open `/proc`, `/sys` or `/dev` left out STATX_ATTR_MOUNT_ROOT**, though `statx` of its path set it. In the eighteenth, since directories go without the lock. ab5520ff76.
3. **A read of a POSIX queue's status line lost its last byte** when the buffer was as long as the line. aac577e6e1.
4. **`bkl/calls` showed i386 calls under x86-64 names**, above. 9f9abfde05.
5. `preadv` and `readv` held the lock where `read` does not, above. d73a26f05f.
6. **Mine, found by the race and never pushed:** a ring's completion raised the kernel's count before the program's index. A wait then returned with its last completion not yet in sight.

## What it takes

[rows.c](last-reads/rows.c), microseconds a turn for one, two and four processes at once, each on a processor of its own, in a guest of four. The kernel before is that of 6e28cf0549, the eighteenth's before this work. The middle of five runs, each the middle of 25 rounds. x86-64:

| A turn | Before: 1 | 2 | 4 | Now: 1 | 2 | 4 |
|---|---:|---:|---:|---:|---:|---:|
| `semop` up and down, a set each | 0.46 | 1.23 | 2.40 | 0.32 | 0.39 | 0.75 |
| `semop` up and down, one set | 0.47 | 1.36 | 2.56 | 0.32 | 0.51 | 1.18 |
| `shmat` and `shmdt` | 0.62 | 1.71 | 3.27 | 0.49 | 0.63 | 0.99 |
| `msgsnd` and `msgrcv` | 0.41 | 1.16 | 2.12 | 0.27 | 0.32 | 0.58 |
| `mq_send` and `mq_receive` | 0.38 | 1.09 | 1.99 | 0.30 | 0.34 | 0.57 |
| `sched_setscheduler`, twice | 0.86 | 2.25 | 4.13 | 0.75 | 1.11 | 1.90 |
| `setpriority` | 0.27 | 0.77 | 1.48 | 0.24 | 0.46 | 0.87 |
| io_uring, 8 no-operations | 0.37 | 0.80 | 1.50 | 0.41 | 0.42 | 0.43 |
| io_uring, 8 reads of 512 bytes | 1.96 | 4.10 | 7.56 | 1.94 | 2.39 | 2.90 |
| `preadv` of 4 pieces, tmpfs | 0.92 | 2.09 | 3.92 | 0.79 | 0.99 | 1.46 |
| `lseek` in `/proc` | 0.10 | 0.27 | 0.52 | 0.06 | 0.06 | 0.06 |
| `statx` of an open bind mount | 0.28 | 0.51 | 1.03 | 0.13 | 0.15 | 0.17 |
| `ioctl` TCGETS on a file of `/proc` | 0.09 | 0.26 | 0.52 | 0.05 | 0.05 | 0.05 |
| 16 records of `/dev/kmsg` | 2.71 | 7.62 | 15.09 | 2.30 | 3.27 | 11.71 |

i686:

| A turn | Before: 1 | 2 | 4 | Now: 1 | 2 | 4 |
|---|---:|---:|---:|---:|---:|---:|
| `semop` up and down, a set each | 1.04 | 2.34 | 4.21 | 0.90 | 1.03 | 1.12 |
| `semop` up and down, one set | 1.04 | 2.36 | 4.17 | 0.90 | 1.13 | 2.06 |
| `shmat` and `shmdt` | 1.24 | 2.56 | 4.97 | 1.12 | 1.26 | 1.56 |
| `msgsnd` and `msgrcv` | 0.83 | 1.94 | 3.69 | 0.67 | 0.74 | 0.85 |
| `mq_send` and `mq_receive` | 0.82 | 1.82 | 3.29 | 0.70 | 0.77 | 0.87 |
| `sched_setscheduler`, twice | 1.89 | 4.11 | 7.32 | 1.64 | 2.52 | 5.01 |
| `setpriority` | 0.67 | 1.53 | 2.90 | 0.58 | 1.04 | 1.91 |
| io_uring, 8 no-operations | 0.68 | 1.26 | 2.24 | 0.82 | 0.82 | 0.83 |
| io_uring, 8 reads of 512 bytes | 4.67 | 12.69 | 19.36 | 4.59 | 5.78 | 6.72 |
| `preadv` of 4 pieces, tmpfs | 2.17 | 4.74 | 8.62 | 1.98 | 2.52 | 3.00 |
| `lseek` in `/proc` | 0.20 | 0.32 | 0.62 | 0.15 | 0.15 | 0.15 |
| `statx` of an open bind mount | 0.48 | 0.73 | 1.37 | 0.25 | 0.27 | 0.29 |
| `ioctl` TCGETS on a file of `/proc` | 0.20 | 0.39 | 0.62 | 0.14 | 0.14 | 0.14 |
| 16 records of `/dev/kmsg` | 4.57 | 8.63 | 17.28 | 4.36 | 5.08 | 5.67 |

* **One process alone is faster in every row but one.** Eight no-operations of an io_uring take 11% longer on x86-64 and 21% on i686: the ring's lock is taken for each entry and each completion, where the big lock was taken once for the call.
* **The scheduling calls still double with each doubling of the processes.** They share `sched_lock`, which is 94-11's.
* **Four readers of the log** wait for the log's own lock, which holds interrupts off for a record's copy.

## The races

Four programs, each the init of a guest of [guest.sh](last-reads/guest.sh), force them: [ipcrace.c](last-reads/ipcrace.c), [schedrace.c](last-reads/schedrace.c), [uringrace.c](last-reads/uringrace.c) and [filerace.c](last-reads/filerace.c). The last runs, on ea58d09b3f: 0 wrong on all four kinds and no report of the lock checker. The heap was back where it began after a grace period, within 1.2 KB, in the two programs that read it.

[ipcoff.py](last-reads/ipcoff.py), [schedoff.py](last-reads/schedoff.py), [uringoff.py](last-reads/uringoff.py) and [fileoff.py](last-reads/fileoff.py) make a kernel that leaves out one protection by a word on its line, and [offs.sh](last-reads/offs.sh) runs a program once for each. All but the first hold the window open as well, and with them `off=1024` does that and leaves nothing out: 0 wrong. What x86-64 shows; i686 and the checker's kernel go wrong at the same ones, in these or like ways:

| Left out | What happens |
|---|---|
| an object's lock | a semaphore at 1,598 after 1,600 ups; a message received twice |
| the tables' mutex | the program stands |
| the count of callers that attach | `shmdt` answers EINVAL for a segment just attached |
| the lock of the SEM_UNDO records | a page fault in the kernel |
| a POSIX queue's lock | a priority nobody sent, then a page fault |
| the names' lock | a queue of another namespace opened, then a page fault |
| the grace period of a record | the program stands beside a removal |
| the second look at a policy | `sched_setparam` puts back the policy another call had just changed: 1,432 times in 2,000 rounds |
| the one hold of a reading | `sched_getattr` gives one policy with another's nice value |
| the thread's lock over the slack | a real-time thread with a timer slack: 550 times |
| the hold in which `setpriority` takes what it keeps | a real-time thread is ordinary again: 1,457 times |
| the look at the futexes after the change | an owner without its waiter's priority: 1,626 times |
| the big lock over the donations | an owner at priority -256 |
| the lock of the list of processes in `setpriority` | nothing on x86-64 and i686; the checker names the walk |
| a ring's lock | the program stands; on the checker's kernel, a no-operation completed twice |
| the lock of the requests that wait | a page fault in the kernel |
| a request's reference to its ring | the program stands in `close` |
| the lock of what is registered | a page fault in the kernel |
| the mutex of a registration | files registered twice or not at all |
| a transfer's reference to its table | wrong bytes, then a page fault |
| a buffer's end | transfers through physical page 0: 3,837 times |
| the cancellation at a thread's end, and at an execve | the program stands |
| the order in which a completion is shown | a wait that returns too early: 12,860 times |
| the mutex of the readers of `/dev/kmsg` | 453 records given twice or lost |
| the lock over an open's place in the log | a record with another's number: 1,870 times |
| the open's lock over a seek in `/proc` | 2,705 of 8,000 steps left |
| the lock over the number of opens of `/dev/kmsg` | nothing: the open and the close still hold the big lock |

* **The walk of the processes shows nothing when it goes without its lock**, because the walk held interrupts off, and a grace period waits for that. The lock still keeps the list whole for the walk.
* **The count of opens** is under a lock of its own for the day `/dev` leaves the big lock (#6943).

Two of the programs had faults of their own, which are mended. `uringrace.c` filled every page with one byte, so that a transfer through page 0 showed once and then never again; each page has its own byte now. `filerace.c` took a record of an earlier family for one of its own.

Other checks:

* Both kernels and the checker's link with no warning.
* The ring's own test and FUSE's ring test, the second with two processors, pass on all four kinds, and so does `ipcmusl`, whose row for the heap now waits for the grace period.
* `filerace.c` asks 31 files and directories what `lseek`, `ioctl` and `statx` answer. The answers are the same before and after but for fault 2.
* Host tests, run alone: `ia32_ipc`, `exit`, `ns_limits`, `mqueue`, `mqueue250` and `sysv_detach` on the commits of System V and the queues, `open`, `corefile`, `filemap`, `pagecache`, `procfs`, `devfs` and `unix` on the last, and `ia32_ioctl` with the nine that share its stand-ins on the repair of the i386 `ioctl`.
* **Not checked:** no suite has run. The time of the calls on the LENOVO was not measured. No program of a desktop that uses an io_uring by itself has been watched; the starts of VS Code and Chromium are the only real load.

## What is left

For #6943, by name; all of it but `/dev/dri` and the disks is done, and [its page](last-places.md) has it:

* the texts of `/proc` that `procfs_plain[]` marks `big` (disks, partitions, `diskstats`, `vmstat`, `locks`, USB, loop devices, `devices`), with `swaps`, `asound`, `irq` and `fdinfo`; the texts and attributes of block devices and `rtc0` in `/sys`, and `resourceN` of a PCI function;
* the listing and the attributes of `/dev` and of `/dev/dri`, which are most of the `statx` and `fstat` left in a start, the write, open and close of `/dev/kmsg`, and the seeks of the framebuffer and the raw disks;
* `clock_gettime` of a processor-time clock: some 4,000 holds in a start, for 1.1 ms, by `dbus-broker`;
* the DRM's `ioctl`s: 634 holds for 7.6 ms in VS Code.

Others: `/dev/fuse` was #6939's; files of the KRFFS root keep the lock. FUSE's commands on a ring and the pins of an io_uring's registered buffers are out of it on `later/ring-entries`, [with the last places](last-places.md).

For the later list, differences from Linux that no program has asked about:

* Linux's waker completes a waiting `semop` itself, in the order of their coming. Ours are all woken and try again, so a later one can go first.
* `unshare(CLONE_NEWIPC)` does not apply the caller's SEM_UNDO.
* The ERANGE check of `semop` does not sum several SEM_UNDO operations on one semaphore.
* `get_robust_list` still takes the big lock.
* On Linux a poll of a thread that has ended is cancelled by its task work; ours is cancelled at the end itself.
