# The start, the end and the wait without the big lock

Step 94-5.3 of [the plan](plan.md). A process or a thread is made, ends and is waited for without the big lock, in the order of Linux's `copy_process`, `do_exit`, `release_task` and `do_wait`. The wait and the end are in the ninth system. The start is on `later/fork` 2738db8e0, over it, read by nobody else yet and not installed.

## What it saves

`bkl/calls` counts the holds of the big lock by call, in a guest of four processors:

| Call | Calls | Holds before | Holds now |
|---|---:|---:|---:|
| `wait4` | 11,743 | not counted | 0 |
| `exit_group` | 9,101 before, 8,867 now | 27,294 | 0 |
| `fork` | 10,662 before, 13,866 now | 21,324 | 0 |

One hold of about 0.8 us is left for each process that ends, in `mm_end_files` (`mm/mm.c`), which closes the program's file.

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
* A start still takes the big lock for a new namespace, for `CLONE_INTO_CGROUP`, for a region that maps a device, for a directory on a type whose references it counts, such as a tmpfs, and for a local descriptor table. A fork of a process with several threads takes it for a moment, before it makes the pages read-only, since a thread under it may have found a page writable and not have written yet (`fork_settle`).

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

The lock on the copy's regions, which a fork holds under the parent's as Linux does, was not forced. Reclaim never met a copy without regions in two loads that watched for it, the second with the swap full.

## Older faults found on the way

All are repaired in the ninth system, but for the last.

* Of a tracer's threads that wait, one took the end of a process and the others slept for ever.
* A tracer's waits slept for ever when a thread that is not the first ran a new program and the first was traced.
* A name looked up in a removed directory kept the directory's inode in use, until memory ran short.
* A close beside a walk through `/proc/PID/fd/N` could free the inode record of a removed file twice.
* A traced program that forks while its tracer ends could leave the child attached to nobody. Found by reading and not forced; the attach in one hold on `later/fork` repairs it.

## The checks

Twenty-five races of a start and an end, once each on x86-64, i686 and the kernel with the lock checker, with waits in the windows: waiting threads, tracers, descriptors of processes, timers of threads and of processor time, robust and priority-inheriting futexes, orphans, control groups, set-user-ID programs, and threads that store, map and read while another forks. No fault and no report on 2738db8e0. Not checked: the suites, a desktop, and `later/fork` on the LENOVO.

## What is left

* `mm_end_files`, whose list has a lock of its own on `later/fork` (`exe_lock`).
* `execve` from the moment it ends the other threads, below.
* A POSIX timer aimed at one thread goes on after that thread has ended and signals the process. Linux sends nothing then.
* A signal of `ITIMER_PROF` or `ITIMER_VIRTUAL` that the clock's tick leaves for its thread to post is dropped when that thread ends first.

## The commit of an execve

`later/exec-commit` begins it, over `later/fork`. The commit still holds the big lock there.

* **Done: one end of the other threads at a time.** `exec_one_thread` asks whether the process ends or another thread runs a new program, and marks its own, in one hold of the signal state's lock, as Linux's `de_thread`. Two threads that ran a program beside an `exit_group` or a SIGTERM: 31,587 programs ran and 18,037 processes ended in three guests, each with the status of one of the two.
* **Done: `exec_update_lock`.** The commit holds it to write from the new credentials to the new address space. `process_vm_readv`, `process_vm_writev`, `process_madvise`, `kcmp`, `pidfd_getfd` and `get_robust_list` hold it to read from their look at the rights until they have what they asked for. None of them waits for a user's memory with it.
* **Done: a socket held for a look from outside,** `later/peek-socket`. `fd_peek` took the description's reference under the table's lock and the socket's after it. Nothing meets that today, since a socket ends under the big lock and so do the looks. With sockets that end without it the kernel stopped after half a second, and with the repair it did not.
* **Left: the readers of `/proc`.** Linux holds the lock to read for `maps`, `mem`, `environ`, `auxv`, `exe`, `cwd`, `root`, `fd`, `ns`, `stat`, `wchan`, `stack`, `syscall` and `io`. In `procfs.c` each judges by `procfs_may_trace` or `procfs_may_read_mem` and takes the address space before or after it. They have to change before either side leaves the big lock.
* **Left: `cred_guard_mutex`,** which Linux holds from the first look at the program to the end of the call. It keeps out `PTRACE_ATTACH`, a filter for all threads (`SECCOMP_FILTER_FLAG_TSYNC`) and a second thread's `execve`. Today an attach is refused while `exec_ws` is set, and `exec_gain_lost` asks again about the filter.
* **Left: `proc_alarm_take`,** which counts on the big lock against the clock's tick between the alarm's move and the exchange of the ids.
* `sig_group_stop` reads the leader after it has let go of the signal state's lock. That needs no change: it runs in a live thread of the process, and an `execve` takes the leader's place only once every other thread has ended.
