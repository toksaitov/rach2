# Descriptors: which kinds and calls still need the big lock

Step 94-6.2 of [plan.md](plan.md), with what of 94-6.1 and 94-6.3 stands in the same code. Written on 23 December 2026 on `later/file-ops`: eleven commits over master 12771561b up to 3e61c12fc, then the seventh system, `later/seventh` 39723e030, merged into them, repairs of four host tests and two steps more. Its head is a3abab036. It is not installed, no suite has run on it, and it has not run on the LENOVO. A Linux line is of 6.18.67. The programs are in `descriptors/`.

* **A signalfd, an inotify instance and a pidfd leave the big lock.** Before, each making, read, poll and close of one took it. One thing is left, the taking of a signal by a signalfd's read.
* **So do the buffers that programs share with the compositor,** dma-bufs, and the sync files that say when their contents are ready: poll, close and every request. Two polls of one buffer could lose a wake, on master too; that is repaired with it.
* **The calls around them are free as well:** making a pipe, an epoll set or an eventfd, copying a descriptor, `select` and `pselect6`, the signal mask of a call that waits, the question whether a file is a terminal, and a seek to a place in a file of a tmpfs.
* **In a start the calls freed here waited 120 of the 886 ms** that all calls waited for the big lock. 116 of the 120 are `getrandom`, `getcwd`, `eventfd2` and `prctl`, which loop s freed and this branch takes in. The signalfds, inotify instances and pidfds are few in a start. They matter to a program that is up, whose loop over its events no longer waits for another program's call.
* **A memfd still takes it,** since its file is a file of a tmpfs.
* **Nothing here touches a disk.**

## The count

**What a start asks.** Two warm starts of a large program on the LENOVO, recorded today by another loop on a kernel its record does not name; the mean of the two. The last column says what the branch leaves.

| Call | Calls | Holds | Held, ms | Waited, ms | On the branch |
|---|---:|---:|---:|---:|---|
| `getrandom` | 55,962 | 55,964 | 29.3 | 63.0 | none |
| `getcwd` | 27,588 | 27,588 | 13.7 | 20.6 | none |
| `close` | 100,789 | 14,700 | 89.3 | 31.2 | by the kind |
| `read` | 46,531 | 9,136 | 67.4 | 42.9 | by the kind |
| `fstat` | 19,707 | 3,660 | 7.6 | 10.8 | by the kind |
| `pread64` | 1,126 | 3,538 | 4.9 | 3.5 | as before |
| `lseek` | 10,322 | 2,702 | 1.2 | 6.8 | by the kind |
| `poll`, `ppoll` | 353,996 | 2,378 | 1.9 | 17.5 | by the kind |
| `ioctl` | 15,248 | 1,894 | 6.7 | 9.7 | up to 1,219 holds and 4.7 ms of waiting fewer |
| `write` | 9,322 | 1,669 | 9.8 | 12.0 | by the kind |
| `dup`, `dup2` | 1,317 | 1,151 | 3.1 | 1.4 | none |
| `timerfd_settime` | 1,072 | 1,072 | 4.9 | 12.3 | as before; loop a's |
| `prctl` | 670 | 670 | 0.8 | 15.7 | none, but for the options that change more than the thread |
| `pipe2`, `pipe` | 370 | 370 | 1.9 | 0.4 | none |
| `eventfd2` | 254 | 254 | 1.0 | 16.4 | none |
| `epoll_create`, `epoll_create1` | 204 | 204 | 0.8 | 1.5 | none |
| `epoll_wait`, `epoll_pwait` | 24,998 | 203 | 0.8 | 13.6 | by the kind |
| `memfd_create` | 170 | 170 | 1.1 | 0.3 | as before |
| `inotify_add_watch` | 142 | 142 | 2.2 | 1.8 | as before, since it walks a path |
| `pidfd_open`, `pselect6`, `signalfd4` | 139 | 140 | 1.3 | 0.7 | none |
| all calls | 1,728,999 | 492,350 | 3,224 | 886 | |

**Which kinds take it.** `kinds.c` makes 100 calls of each operation on each kind with nobody beside it, and reads the holds that the kernel charges to that call. Holds for one call, on master and, where the branch changed them, now.

| Kind | Made | Read | Write | Poll | Seek | Closed | What is left waits for |
|---|---|---|---|---|---|---|---|
| signalfd, inotify, pidfd | 1, now 0 | 1, now 0 | | 1, now 0 | | 1, now 0 | |
| dma-buf | 1 | | | 1, now 0 | 0 | 1, now 0 | the device that makes it, `/dev/udmabuf` or a graphics node |
| sync file | 1, now 0 | | | 0 | | 1, now 0 | |
| eventfd, epoll, pipe | 1, now 0 | 0 | 0 | 0 | | 0 | |
| memfd | 1 | 1 | 1 | 1, now 0 | 1, now 0 | 1 | tmpfs, 94-4.4 |
| file of a tmpfs | 1 | 1 | 1 | 1, now 0 | 1, now 0 | 1 | the same |
| file of ext2 | 0 | 0 | 1 | 1, now 0 | 0 | 0 | ext2's writes, 94-4 |
| `/dev/null` | 1 | 0 | 0 | 1, now 0 | 1, now 0 | 1 | the hold on the mount of `/dev` (`fs/fd.c`) |
| `/dev/urandom` | 1 | 1, now 0 | | 1, now 0 | 1 | 1 | the same |
| timerfd | 1 | 1 | | 0 | | 1 | its settings and its read, #6898 |
| Unix socket | 2 | 0 | 0 | 0 | | 0 | #6913 |
| TCP socket | 1 | 1 | 1 | 0 | | 1 | #6911 |
| UDP, netlink | 1 | 1 | 1 | 1 | | 1 | 94-7 |
| terminal | 1 | 1 | 1 | 1 | | 1 | #6914 |
| event device | 1 | 1 | | 1 | 1 | 1 | read and poll are free on `later/input-lock` |
| file of `/proc`, `/dev/kmsg` | 1 | 1 | | 1 | 1 | 1 | 94-4 and 94-9 |

The `TCGETS` by which a C library asks of each file whether it is a terminal took it for every kind but pipes, eventfds and epoll sets. On the branch a file or a directory answers it without. A wait with a signal mask took it once in `pselect6` and twice in `ppoll` and `epoll_pwait`, now not at all. Of the 87 tables of operations 18 run without it, where 11 did.

**The graphics' own requests stay.** Of the some 675 holds that `ioctl` keeps in a start, 338 are `GEM_CLOSE` and 177 the export and import of a buffer (`PRIME`). They hold the lock for 6.2 of the 6.7 ms. They are the graphics node's, 94-9.11.

## Whose lock guards what

| | Ours now | Linux 6.18.67 |
|---|---|---|
| a signalfd's mask, and whether a signal of it waits | the signal state's lock, both in one hold (`sigfd_pending`) | `siglock` (`fs/signalfd.c:71-76`, `311-314`) |
| the taking of a signal | the same with the big lock around it, since a POSIX timer's signal starts its timer again (`sigfd_take`) | `siglock` (`fs/signalfd.c:167-210`) |
| an inotify instance's events | `watch_lock`, one for all instances and their watches, by loop v | a lock for each instance (`fs/notify/inotify/inotify_user.c:139-151`) |
| how many instances a user has | `watch_lock`, in the hold that enters the new one (`enlist`) | a count that is raised only below its limit (`inotify_user.c:668-675`) |
| the pidfds of a process | `pidfd_lock` in each process | the queue's lock in the `struct pid` (`kernel/signal.c:2238-2246`) |
| whether a pidfd's process has ended | `tasklist_lock`, to read (`pidfd_poll`) | RCU (`fs/pidfs.c:252-275`) |
| what the polls of a dma-buf listen on, one callback for all of them | the reservation's lock, held through the poll (`buf_poll`) | the same, and the queue's lock for the callback's mark (`drivers/dma-buf/dma-buf.c:312-380`) |
| a dma-buf's name | a spinlock of its own | the same (`dma-buf.c:402-405`) |
| a sync file, and the file of a syncobj | nothing: neither changes once made, and a fence has its own lock | the same (`drivers/dma-buf/sync_file.c:185-211`) |
| the place in a file | the description's lock | `f_pos_lock` or `f_lock` (`fs/read_write.c:159-185`) |
| `O_NONBLOCK` by `FIONBIO` | one atomic step | `f_lock` (`fs/ioctl.c:340-361`) |
| the mask of a call that waits | the signal state's lock; the big lock only to hand a signal that waits to another thread | `siglock` (`kernel/signal.c:3269-3308`, `3355-3371`) |
| a file with no poll or no such request | nothing is read but the descriptor | the same (`include/linux/poll.h:78-81`, `fs/ioctl.c:44-57`) |

A close needs no lock against a read or a poll beside it. The call holds its descriptor, and whoever lets go last releases it, as Linux's `fput`. A set that watches the descriptor lets it go before the kind's own close.

## The steps

Each stands alone. The first two are other loops' commits, taken over whole.

| Commit | What it does |
|---|---|
| 47ecc9c2b | the random generator's lock; `getrandom`, `getcwd`, `eventfd`, `prctl` (loop s, 847c55913) |
| 9a0ee9164 | a lock for inotify's watches and events (loop v, a95b72000) |
| a08c01cb8 | the poll of a file or a directory, and a request that no file system answers |
| df7520259 | the null, zero, full and random devices |
| 4ba274ce5 | signalfd |
| ef17bc9a8 | inotify |
| 262cd2717 | pidfd |
| f1be2759d | the calls that make or copy a descriptor |
| 70538debf | a seek to a place in a file of a tmpfs, a memfd among them |
| 5a44c7697 | `select`, `pselect6` and the masks of the calls that wait |
| 3e61c12fc | dma-bufs, sync files and the files of syncobjs |
| be00c8b12 | a seek from the end of a file of a tmpfs, a memfd among them, and to its data or a hole: it asks the size alone, which `fstat` reads without the lock since the seventh system |
| c57c1f6db, a3abab036 | an inotify watch does not outlive its file on ext2, below |

## The races

`races.c`, on two test kernels that `hold.py` makes of the branch: both wait 3 ms at each race, and one has the repairs taken out. One run of each, 4 processors.

| Race | Without the repair | With it |
|---|---|---|
| the mask of a signalfd changes under a read that sleeps | the read sleeps on, though a signal of the new mask waits | it ends |
| two reads of a signalfd, one signal | the second gets a record with no signal in it | it sleeps on |
| two reads of an inotify instance, one event | the second fails with `EINVAL` | it sleeps on |
| two threads make the last instance that a user may have | both have one | one has |
| an event comes while the last holder closes the instance | the kernel stands on freed memory | the close waits |
| a process ends while the last holder closes its pidfd | the same | the close waits |
| a poll says that a process has ended, and its parent asks without sleeping | the parent finds no child that ended | it finds it |
| one poll sleeps on a dma-buf, and its fence signals while another poll looks | the first sleeps on, though the buffer is ready | it ends |
| the same, and the other looks between the signal and the wake | the same | it ends |
| two polls of a dma-buf at once, after its fence has signalled | the fence is let go twice, and freed while a sync file holds it | once |
| a fence's wake comes while the last holder closes the dma-buf | the wake stands on freed memory | the close waits, as it did on master |

**Three are faults of master too.** Linux wakes the readers when a signalfd's mask changes (`fs/signalfd.c:316`), and we did not. And a poll of a dma-buf took the callback of the poll before it off the fence and put it on again: a fence that signalled in between woke nobody. That needs a fence whose maker runs without the big lock, as the graphics chip's interrupt does. It is read in master's code and forced only on the test kernel, which has that code without the lock. Linux leaves the callback where it is, and wakes the others when a poll finds the work done (`drivers/dma-buf/dma-buf.c:336-374`).

Six more cases, a close beside a sleeping read or poll of each kind, went well without the repairs too, since the call holds the descriptor.

**An inotify watch could pass to another file. The seventh system has this fault, and so the LENOVO.** A watch names its file by the inode number, and the removal of the last name ends the watches it finds. ext2 gives a freed number to the next file. A watch that came after the removal stayed on the number, and its owner never heard that the file had gone. `stale.c` shows three ways there, each once, on ext2:

| Case | Before | Now |
|---|---|---|
| a file is removed while it is open, watched through `/proc/self/fd/N`, then closed | no end; then `IN_OPEN` and `IN_MODIFY` of the file made next | `IN_DELETE_SELF` and `IN_IGNORED` at the close, then nothing |
| the same of a directory | no end; then the name of a file made in the directory that got the number, one for its owner alone | the same |
| a file is removed while `inotify_add_watch` stands between its walk and its watch, 10 ms on a test kernel (`hold.py watch`) | as the first | the same |

So a program could hear the names of files in a directory it may not read: the watch asks for permission once, when it is made, and an event asks for none. That is read in the code; `stale.c` runs as root. The first two ways are on master from before; the third came with the seventh system, whose removals on ext2 take no big lock. ext2 now ends the watches left on a number as it frees it (`vfs_ino_forget`). Nobody can add one then, since who adds one holds the file. Linux does it at the same place, a file's last put (`fs/dcache.c:460-480`).

## What ran

* Both kernels and the lock checker's link at the last commit.
* **The lock checker's kernel,** once with the races, waits through an epoll set and the four cases of a signal mask, and once with the count: 95 classes, 89 direct orders, no report.
* The count on master's kernel and on the branch's.
* **Once more on the seventh system.** At 41373efde the two test kernels answer as the table above says, each repair needed. At be00c8b12 both kernels and the checker's link, and all 27 cases of `races.c` pass: on x86-64; on the checker's kernel, with no report; on i686; and as an i386 program on x86-64, the checker's too. The last two cases seek from the end of a memfd and of a file of a tmpfs beside a thread that cuts it to a page and grows it past 4 GiB. Each seek gives one of the two sizes, on i686 too, where a size is two words. 100 such seeks took the lock 100 times before and never now.
* **At c57c1f6db** the three link again. The 27 cases and the three of `stale.c` pass on x86-64, on i686 and on the checker's kernel, with no report. a3abab036 changes two documents only.

**Not run:** the suites and the host tests. Those that include the changed files link by hand. Four did not on the seventh system: `vgpublob` and `vgpublob64` lacked the model of the timers that a display's vertical blank starts there, and `unix` had `kirq_enabled` twice, from two loops' repairs of one fault. These are repaired here; for `poll_deadline` the branch has the commit of another loop. The ext2 tests and the ext2 fuzzer link with the new name. The buffers were tried with those of `/dev/udmabuf` and the kernel's own test fences, not with the graphics chip's.

**Read by a second loop,** m3, at a3abab036 against the seventh system: yes, with no fault found. What it looked for is on #6912, 23 December, 22:59 UTC+6.

## Beside the other branches

Tried by `git merge-tree` at 21:44 from the head on the seventh system, with nothing written. Most branches meet it in `rach2/sys/proc/Readme.md` and `later/one-walk` in `rach2/sys/fs/Readme.md`, where additions stand side by side. In code:

* **`later/net-paths`, `rach2/sys/syscall.c`:** in `sys_ioctl` both sides stay, `fs_ioctl_none` first. **`rach2/sys/syscall_fs.c`:** `file_poll_unlocked` stays as here, and its line for a socket becomes `return fd_is_stream(e);`.
* **`later/tty-lock`, `rach2/sys/syscall.c`:** a comment, whose words of both sides stay. The code merges by itself, that of its repair `later/tty-lock-stat` c4eb4bd24 too.
* **`later/thread-end`, `rach2/sys/proc/pidfd.c` and `tgroup.h`,** as `later/process-list` before it: its side is right in each place. It finds a process by `proc_named_ref`, and RCU keeps the record. Its `pidfd_new` then reads the thread's number and serial under the list lock, as `ref_of_task` does here, since an exec changes both. It has yet to meet the seventh system, with which 19 other files conflict. Of those, `rach2/sys/io/inotify.c` is right as here, with `current_proc->cred->ruid` where `inotify_open` reads the user's number.
* **`later/eighth`,** still being made at 21:32, `later/input-lock`, `later/unix-sockets` and `later/run-queues`: none in code.

## Left

* **A memfd and every file of a tmpfs:** read, write, making and close. Making one changes the mount's space and next number (`new_node`).
* **The close of `/dev/null` and its like** takes it to let go of the mount of `/dev` (`ofd_end_big`, `fs/fd.c`).
* **`inotify_add_watch`** walks a path. The walk without the lock is in the seventh system; 142 holds of a start and 1.8 ms of waiting would go with it, so it can wait. Before a tmpfs changes its names without the lock, it must end the watches of a node as it frees it (`settle`, `rach2/sys/fs/tmpfs.c`), as ext2 does now: until then the lock keeps the removal out of the call.
* **A signalfd's taking of a signal** follows the signals, 94-9.1.
* **`GEM_CLOSE` and `PRIME`,** 94-9.11. The i915's objects have their lock, and what these calls do to them runs without the big lock on other ways already. An import first needs a lock in the open file around its search for the buffer's handle and the making of one, Linux's `prime.lock` (`drivers/gpu/drm/drm_prime.c:303-336`): without it two imports at once give one buffer two handles. The chip's part can be tried on the LENOVO alone.
* `/dev/udmabuf` and the software timelines still take it.
* **`close_range`** is on `later/close-range-mark`.
* Two takes in `ipc/unix.c` around `pidfd_of_ref` and `pidfd_free` have no use after this; #6913 has the file.

## Where Linux answers otherwise

Seen while reading, and left as they are:

* `pidfd_open` of a thread that leads no process, without `PIDFD_THREAD`: `EINVAL` here, `ENOENT` in 6.18 (`kernel/fork.c:1868`).
* A pidfd of a process whose first thread ended before the others, made with `PIDFD_THREAD`: readable at once here, on Linux when the last thread ends (`fs/pidfs.c:269`, `include/linux/sched/signal.h:757`).
* `select` of a number that another thread closes during the wait: `EBADF` here, ready on Linux (`fs/select.c:459-463`).
* `FIONREAD` of a file: `ENOTTY` here, the bytes to its end on Linux (`fs/ioctl.c:549-554`).
* A read of an inotify instance whose buffer ends in memory it may not write: the events copied before it here, `EFAULT` on Linux.

## Not known

* **Which kinds stand behind the holds of `close`, `read`, `ppoll` and `write` in a start.** The record counts by call, and the count by kind is of single calls. A kernel that counts by kind in a start would say it.
* What the branch gives on the LENOVO. The waits above are those of the calls it frees; what still takes the lock may then wait less or more.

## The programs

* `kinds.c` is the count, `races.c` the races and `stale.c` the watch of a removed file. Each runs as process 1 and turns the guest off at its end.
* `build.sh OUT SOURCE` builds one for Rach2, for i686 with `ARCH=i686`, and `guest.sh KERNEL PROGRAM OUT com1` boots it on 4 processors with its disk in `TMPDIR`.
* `hold.py with` and `hold.py without`, run at the top of a copy of the tree at 3e61c12fc or later, make the sources of the two test kernels, and `hold.py watch` those of the one for `stale.c`. They are never committed.
