# Signals, ids and limits without the big lock

Task #6922, steps 94-9.1 and 94-9.2 of [plan.md](plan.md). Sending, taking and asking about signals, and the calls that read or change ids, credentials, sessions and limits, no longer take the big lock. The code is on `later/signals`, 958060fe0, over the closed eleventh system, 216144a3e. Nobody else has read it, and it is not installed. Linux's lines are 6.18.67's.

## What it saves

[callholds.c](signals/callholds.c) makes each call 100 times and reads `bkl/calls`, which counts the holds of the big lock by call. On the base, fa4a11d35d, a call that took it took it every time.

| Programs and kernel | Calls asked | Took the big lock before | Now |
|---|---:|---:|---:|
| x86-64 on x86-64 | 39 | 28 | 0 |
| i386 on x86-64 | 58 | 47 | 0 |
| i386 on i686 | 58 | 49 | 0 |

Besides the calls, these work without it now: the delivery of a signal at the return to user mode, the signal of a fault, the update of a thread's rseq area, the signals of alarms, POSIX timers and timers of processor time, and the check that stops a background process on its terminal. A call whose number has no handler is refused without it too. That one counts: musl asks for `rt_sigtimedwait_time64`, which i686 lacks, before each timed wait for a signal.

How much faster a program runs has not been measured.

## What stands in its place

`sig_lock` stands for Linux's `siglock`, one for all processes. The order is the process list's lock, the timers', the signals', then the alarms', the wait queues' and the run queues'. Limits, sessions and process groups are under the process list's lock, credentials are records read under RCU, and the maps of a user namespace have a mutex.

| Commit | What it does |
|---|---|
| cf6132603e, e7db7d11bd, 0858f676c8, 118b1fcb60 | posts, takes, waits and stops under the signals' lock |
| 46920f1cf4, 06182c673c, eb57a3ee9c | the end of a tracer, the user namespaces' maps, a sender's rights |
| 8d25d89359 | a timer posts its signal where it expires, not at the end of a tick that must first get the big lock |
| 1d026bf58c | limits and `umask` |
| 66c73146f7 | the look-up of a process, a group or all of them, `ptrace` stops, `prctl`, passed credentials |
| b657e86849 | delivery, faults, the choice of the thread that writes a core, the terminal's check |
| f43a4576c6 | the calls themselves, native and i386 |
| 97c6bf9479, 958060fe03 | the eleventh system, and `getsid` beside an execve |

## Faults found

| Fault on the base | What a user could see | Repair |
|---|---|---|
| A SIGCONT between the take of a stop signal and the stop was lost | a job that stays stopped | cf6132603e |
| A signal sent to a process whose only thread its tracer held stopped marked no thread | the signal waits unseen; `ptracemusl` fails at `stop-process-signal` | 0858f676c8 |
| fbdev gave the keyboard back under the console's lock, which stands before the terminal's | two processors could wait for each other; the lock checker reported it | c8818cbeca |
| `rt_sigprocmask` with one set for the new mask and the old changed nothing | a program that swaps its mask in place keeps the old one | 118b1fcb60 |
| A signal's action was read apart from its take | a handler with SA_RESETHAND could run for two threads | 118b1fcb60 |
| A tracee read its flags and its tracer's options apart, and one whose tracer was ending let itself go | killing `strace` could end the traced program by SIGTRAP, and one with PTRACE_O_EXITKILL escaped the kill | 46920f1cf4 |
| `setgroups` was allowed in a user namespace before its group map was written | any user could drop a group there and open a file whose mode shuts that group out, Linux's CVE-2014-8989 | 06182c673c, in the eleventh as 77c4dbf79e |
| `setitimer` and `alarm` read the old setting before the timer was stopped | time left for a timer whose SIGALRM was sent, or none for one whose SIGALRM was not: 3 of 17,372 stopped timers | 8d25d89359 |
| `getpgid` of a child that is being reaped, in a PID namespace | 0 in place of ESRCH, 1 and 3 times in two runs | 66c73146f7 |

Two more could happen only once the big lock was gone, and are repaired where it went. Two threads that fault at once each waited for the other to stop before writing the core (b657e86849). `getsid` in a PID namespace answered ESRCH for a live process whose leader another thread's execve had just replaced, 4,314 times in 10 million calls (958060fe03).

## The races, forced

Each ran on x86-64 with a hold in the race's window ([undo.py](signals/undo.py)), once with the repair undone and once with it.

| Race | Without the repair | With it |
|---|---|---|
| A SIGCONT between a stop signal's take and the stop | 66 of 100 processes stayed stopped | 0 of 1,000 |
| A post while a thread works out whether a signal waits for it | 2 signals unseen in 16 rounds, and the next round never ended | 0 of 5,000 |
| Two threads that take one signal whose handler has SA_RESETHAND | the handler ran twice in 1,938 of 2,000 | 0 of 2,000 |
| A timer's post beside the discard of a wait | `sigwakemusl` hangs at its fifth row | it passes |
| Two threads that fault at once | hung in the first round | 100 of 100 cores whole, with the right status |
| The end of a tracer beside its tracee's stop ([hold.py](signals/hold.py)) | 130 of 200 children died by SIGTRAP | 0 of 200 |

The mutex over the writers of one `uid_map` is not proved by a race: 1,000 rounds of two writers found no fault on the base either.

## The checks

[all.sh](signals/all.sh) runs 18 tests of the suites and the programs below, 32 runs in all, in guests of 4 processors on five pairs: the x86-64 and i686 kernels, the lock checker's kernel of each, and i386 programs on x86-64. Each has passed on each pair with the kernel of 958060fe0, and the checker reported nothing. `threadmusl` passes on the five too, but for its row `udp-queued`, which fails on the base as well.

* `timersig` failed twice by faults of its own, mended since. On i686 its virtual row spent no user time. Its row of an alarm across an execve could run the new program before the alarm was set; with that mended, none of 50,000 alarms was lost.
* [execfind.c](signals/execfind.c) finds a process by its number while its second thread runs a new program again and again: no wrong answer in 468 million calls, and none of 27,494 SIGTERMs lost. On the base 21 of 36 million calls were wrong and 4 of 661 SIGTERMs were lost, which the eleventh's de5411d66 repairs.
* No suite and no host test has run. The host tests that the change touches link on both architectures. By reading, none of them expects the big lock where it is gone.
* Nothing has run on the Lenovo.

## What still takes the big lock

* `setitimer`, `getitimer` and `alarm`, which are step 94-9.4. Their timer has a lock of its own, so the marks are all they lack.
* `seccomp`, `PR_SET_SECCOMP`, and `ptrace`'s TRACEME, ATTACH, SEIZE, DETACH and KILL.
* The end of a session's leader, for its terminals and the owner of the frame buffer (`proc_session_end`), the wait of a thread past `memory.high`, and the kill for want of memory (`fault_oom`).

## Joining it

* **`later/exec-commit`, e5e9f426a:** conflicts in `syscall.c` and `syscall_proc.c`. Its `exec_take_leader` takes the big lock so that no SIGALRM comes between the move of the alarm and the exchange of the ids. That reason is gone here: the alarm's function posts to whoever leads under the signals' lock (`alarm_run`). Its second reason, a call that found the old leader under the big lock, has to be checked against the calls that still take it.
* **`later/twelfth`, c1c3c670b:** conflicts in `kernel.c`, `syscall.c`, `syscall_proc.c`, `proc/smp.h`, three Readmes and `debugfs.5`. In a conflict over how a signal's target is found, keep `sig_target`, which looks in every namespace without the big lock, and the eleventh's test `proc_pid_gone`.
* **`later/net-split`, 6eb875237:** a conflict in `proc/Readme.md` alone.

## Differences from Linux, met and left

* A thread may not signal another thread of its own process when their ids differ; Linux allows it (`check_kill_permission`).
* `/proc/PID/setgroups` refuses "allow" once the group map is written, though setgroups was never denied.
* CLONE_SIGHAND without CLONE_THREAD copies the dispositions, where Linux shares them.
* An execve goes on once a traced thread has ended. Linux's waits until the tracer has reaped it, so there the tracer never reads the new program's status for the old thread.

## The programs

`kb.sh` builds the kernels of `/tmp/6922/src` on the testing host, `undo.sh` those with a race opened, `progs.sh` the programs, and `hc.sh` links host tests without running them. `guest.sh` boots one guest that runs a list of programs and powers off. The other scripts look for `progs.sh`, `guest.sh` and the programs in `/tmp/6922/g`. A copy sent there keeps its times, so a file older than its object is not compiled again: `touch` it after a test kernel.

| Program | What it checks |
|---|---|
| [sigrace.c](signals/sigrace.c) | the races `cont`, `mark`, `reset` and `core` above |
| [idrace.c](signals/idrace.c) | `umask`, limits, credentials and groups read while another thread changes them |
| [timersig.c](signals/timersig.c) | a stopped timer has either time left or its signal sent, and an alarm outlives a thread's execve |
| [execfind.c](signals/execfind.c) | a process is found, and a signal reaches it, beside its thread's execve |
| [tracerend.c](signals/tracerend.c) | a tracer killed beside its tracee's stops |
| [cgpark.c](signals/cgpark.c) | threads of a frozen group and of a throttled one stop and go on |
| [ptyjob.c](signals/ptyjob.c) | a background process stops on its terminal |
| [markmusl.c](signals/markmusl.c) | who is woken for a signal |
| [usermap.c](signals/usermap.c) | a group dropped in a user namespace, and two writers of one map |
| [callholds.c](signals/callholds.c) | the holds of the big lock by call |
