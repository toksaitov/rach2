# The start, the end and the wait without the big lock

Step 94-5.3 of [the plan](plan.md). A process or a thread is made, ends and is waited for without the big lock, in the order of Linux's `copy_process`, `do_exit`, `release_task` and `do_wait`. The wait and the end are in the ninth system. The start is on `later/fork` 2738db8e0, over it, read by nobody else yet and not installed.

## What it saves

`bkl/calls` counts the holds of the big lock by call, in a guest of four processors:

| Call | Calls | Holds before | Holds now |
|---|---:|---:|---:|
| `wait4` | 11,743 | not counted | 0 |
| `exit_group` | 9,101 before, 8,867 now | 27,294 | 0 |
| `fork` | 10,662 before, 13,866 now | 21,324 | 0 |

One hold of about 0.8 us is left for each process that ends, in `mm_end_files` (`mm/mm.c`), which closes the program's file. `later/mounts` takes it away ([mounts.md](mounts.md)).

A round of a fork, an end and a wait, in us, for the step that frees `fork`, two runs of each kernel:

| Processes at once | Before | Now |
|---:|---:|---:|
| 1 | 28.8, 32.2 | 32.2, 33.6 |
| 2 | 44.5, 47.8 | 38.4, 41.8 |
| 4 | 71.7, 76.0 | 57.5, 58.0 |
| 4, each with an `execve` | 136.4 | 97.5 |

One process alone gains nothing: it takes more locks than before, each of them free. The gain is a program that starts several at once.

## What each part holds

* The wait looks at the children under the list lock, held to read, and at each child's stops under the signal state's lock. It marks the child it takes there, so that of two threads that wait one gets it, and takes the record off the list under the list lock held to write.
* The end lets go of what the thread has, one part after another, each under that part's own lock. It publishes the end in one hold of the list lock, held to write, and tells the parent in the same hold once every thread of the process has ended.
* The start copies each part under the lock that guards it, and makes the child one of its process in one hold of the list lock and the signal state's. An end, an `execve`, a stop or a tracer's end that comes later finds the child among the others.
* A start still takes the big lock for a new namespace (on `later/mounts` only for the queues of an IPC namespace, [mounts.md](mounts.md)), for `CLONE_INTO_CGROUP`, for a region that maps a device, for a directory on a type whose references it counts, such as a tmpfs, and for a local descriptor table. A fork of a process with several threads takes it for a moment, before it makes the pages read-only, since a thread under it may have found a page writable and not have written yet (`fork_settle`).

## The faults that only the big lock hid

Each was forced once in a test kernel that waits in the window, without the repair and with it. The kernel overwrites freed memory with a pattern.

| Without the repair | What happens |
|---|---|
| A copied descriptor's socket is held after the table's lock has gone | another thread closes it, and a processor stops on the lock of a freed socket |
| A child's directory, its path and its umask are copied one by one | 208 children had the path of one directory and the inode of another |
| An `execve` with set-user-ID counts who shares the directories, and refuses new sharers later | a process outside moved the directory of 5 programs that had root's rights |
| A fork makes pages read-only without the moment under the big lock | a direct read writes to such a page under a spinlock, and the kernel stops |
| The clock's tick leaves the signal of a CPU timer on a process that is freed | the kernel stops after 5 s; 1,661 rounds pass with the repair |
| A read of `/proc/PID/status` beside the reap of that process | the kernel stops |
| A fork looks at its user's count of processes, and charges the child later | four threads that forked at once passed `RLIMIT_NPROC` in 1,231 of 1,326 rounds, with no wait in the window |
| A fork reads the group of its process, and gives it to the child in a second step | 122 of 1,681 threads made beside a `setpgid` were left in the old group |

The last two were found by reading 2738db8e0, and [forkids.c](processes/forkids.c) forces them. `later/fork-ids` ece9da4cc repairs both: the child is charged before the limit is judged, and it takes the group, the session and the group's serial number in one hold of the list lock (`proc_share_group`). With the repair there are 0 of either on x86-64, i686 and the kernel with the lock checker. Without a wait the second is rare, 4 of 12,478.

The lock on the copy's regions, which a fork holds under the parent's as Linux does, was forced later. With swap in use and the lock taken away, reclaim met 639 pages of a copy whose regions were not built yet, in three guests of 64 and 80 MiB; with the lock, none. Two earlier loads had seemed to show that this never happens: the line that should have said so went to the guest's screen and not into its log.

## Older faults found on the way

All are repaired in the ninth system, but for the last three.

* Of a tracer's threads that wait, one took the end of a process and the others slept for ever.
* A tracer's waits slept for ever when a thread that is not the first ran a new program and the first was traced.
* A name looked up in a removed directory kept the directory's inode in use, until memory ran short.
* A close beside a walk through `/proc/PID/fd/N` could free the inode record of a removed file twice.
* A traced program that forks while its tracer ends could leave the child attached to nobody. Found by reading and not forced; the attach in one hold on `later/fork` repairs it.
* A tracer's attach looked whether a thread lives and linked it in a second step, so a thread that ended between the two stayed in the tracer's list after it was freed. `later/attach-once` b16d77947 repairs it.
* A read with `O_DIRECT` beside threads that fork and map answered `EFAULT` for memory that can be written, when ext2 had found its page not ready after eight tries. `later/read-copied` efa65a6f3 reads that piece by way of a kernel page.

## The checks

Twenty-five races of a start and an end, once each on x86-64, i686 and the kernel with the lock checker, with waits in the windows: waiting threads, tracers, descriptors of processes, timers of threads and of processor time, robust and priority-inheriting futexes, orphans, control groups, set-user-ID programs, and threads that store, map and read while another forks. No fault and no report on 2738db8e0. Not checked: the suites, a desktop, and `later/fork` on the LENOVO.

Two programs from the reading of `later/end` force what a run rarely meets. Each runs as process 1 of a guest whose kernel has the sleeps of its script, which changes a throwaway checkout by its text and still fits the twelfth system:

* [`ends.c`](processes/ends.c) with `ends-hold.py`: four races with the end of a process, twenty times each. It needs `abi.h` of `rach2/sys/io/uring` beside it.
* [`seen.c`](processes/seen.c) with `seen-hold.py`: the numbers of processes in a namespace while the kernel's index of processes grows, and while two threads exchange theirs.

## What is left

* `mm_end_files`, whose list has a lock of its own on `later/fork` (`exe_lock`). Done on `later/mounts`, but for a victim of the choice for want of memory.
* `execve` from the moment it ends the other threads, below.
* A POSIX timer aimed at one thread goes on after that thread has ended and signals the process. Linux sends nothing then.
* A signal of `ITIMER_PROF` or `ITIMER_VIRTUAL` that the clock's tick leaves for its thread to post is dropped when that thread ends first.

## The commit of an execve

`later/exec-commit` does it. The parts to `79d20cb5e` are in the eleventh system, and `e5e9f426a`, over that system, takes the commit out of the big lock.

* **Done: one end of the other threads at a time.** `exec_one_thread` asks whether the process ends or another thread runs a new program, and marks its own, in one hold of the signal state's lock, as Linux's `de_thread`. Two threads that ran a program beside an `exit_group` or a SIGTERM: 31,587 programs ran and 18,037 processes ended in three guests, each with the status of one of the two.
* **Done: `exec_update_lock`.** The commit holds it to write from the new credentials to the new address space. `process_vm_readv`, `process_vm_writev`, `process_madvise`, `kcmp`, `pidfd_getfd` and `get_robust_list` hold it to read from their look at the rights until they have what they asked for. None of them waits for a user's memory with it.
* **Done: a socket held for a look from outside,** `later/peek-socket`. `fd_peek` took the description's reference under the table's lock and the socket's after it. Nothing meets that today, since a socket ends under the big lock and so do the looks. With sockets that end without it the kernel stopped after half a second, and with the repair it did not.
* **Done: the readers of `/proc`,** 79d20cb5e. Each judges the reader and takes what it shows in one hold of `exec_update_lock`, as Linux does for these files. A process that turned into a set-user-ID root program and back, read by strangers through 18 kinds of file, gave 442 wrong answers in 17 s without the lock and none with it on x86-64, i686 and the kernel with the lock checker. `mem`, `auxv`, `wchan`, the open of `exe` and a file reached through `cwd` or `root` were not seen wrong without it either. An open through `/proc/PID/fd` compared the effective user alone and asks the whole ptrace check now.
* **Done: `cred_guard_mutex`,** 93ff6a417, which Linux holds from the first look at the program to the end of the call. It keeps out `PTRACE_ATTACH`, a filter for all threads (`SECCOMP_FILTER_FLAG_TSYNC`) and a second thread's `execve`. Without it 20 programs with set-user-ID ran as root under the filter or the tracer of their caller, with it none in 3,158 rounds.
* **The order of the locks:** `cred_guard_mutex` comes first and `exec_update_lock` last. A walk through `/proc` can come to a reader with a mount's namespace lock held, so who holds `exec_update_lock` takes no such lock, does not sleep and asks the heap for nothing: it takes references, and makes the text after it has let go.
* **Done: the commit without the big lock,** e5e9f426a. The call holds it from the path to the open program. After that three parts take it for themselves: the alarm's move with the exchange of the ids, in one hold, since the clock's signals are posted under it (`exec_take_leader`); a close whose file type needs it; and the end of the thread's io_uring requests, only when there are any.
* **Done: a process found by its number meanwhile,** de5411d66 with a30f05c8a, in the eleventh. A call that met the old leader's record just after the exchange answered `ESRCH` for a process that lives, and a `kill` was lost: 46 of 9.1 million forced calls on the tenth, 20 of 6.2 million on i686, none after. The first form of the repair took a thread that a `clone` still builds for such a leader, and lost signals to it; loop s found that by reading and repaired it.
* `sig_group_stop` reads the leader after it has let go of the signal state's lock. That needs no change: it runs in a live thread of the process, and an `execve` takes the leader's place only once every other thread has ended.

Measured on e5e9f426a against 216144a3e, the closed eleventh, which differ in the commit alone. Two guests of 4 processors ran side by side, each on 4 cores of its own, which they exchanged at each of 12 rounds, on a busy host:

| `execve` of a small program | Before, middle and least, us | After |
|---|---:|---:|
| 1 at once | 32.4, 26.1 | 31.1, 26.3 |
| 2 at once | 61.7, 39.5 | 65.9, 41.0 |
| 4 at once | 150.8, 127.2 | 117.2, 95.1 |

The same kernel run against itself differs in the middle by up to 16% in these rows, so only the last row shows a gain.

The loads ran once each on x86-64, i686, the kernel with the lock checker, and with an i386 program on x86-64: an `execve` beside a sharer of its descriptors, timers, io_uring, moves between control groups, `prlimit` and readers of `/proc`, 1,511 to 1,898 images, and all families together with swap and too little memory. 0 faults, no report. A debugger counted 109 io_uring requests that ended in the commit in 1,100 calls, so that path is met.
