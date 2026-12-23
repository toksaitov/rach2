# Signals, ids and limits without the big lock

Task #6922, steps 94-9.1 and 94-9.2 of [plan.md](plan.md), on the branch `later/signals`. This page is a draft: its first half says what is done at eb57a3ee9c, its second what is left and how it is to be done. Linux's lines are 6.18.67's.

## What is done

One lock, `sig_lock`, stands for Linux's `siglock`. The order is the process list's lock, the timers', the signals', then the alarms', the wait queues' and the run queues'. Posts, takes, waits and the question whether a signal waits use these and not the big lock. The calls themselves still take it: that is the last step.

| Fault or gap | What a user could see | Repair |
|---|---|---|
| A SIGCONT between the take of a stop signal and the stop was lost | a job that stays stopped | cf6132603e, the mark `stop_due` |
| Posts, takes and discards of one signal were kept apart by the big lock alone | | e7db7d11bd |
| A signal sent to a process whose only thread its tracer held stopped marked no thread | the signal waits unseen; `ptracemusl` fails at `stop-process-signal` on the base | 0858f676c8 |
| fbdev gave the keyboard back under the console's lock, which stands before the terminal's | two processors could wait for each other; the lock checker reported it | c8818cbeca |
| `rt_sigprocmask` with one set for the new mask and the old changed nothing | a program that swaps its mask in place keeps the old one; `sigmusl` fails at `mask-in-place` on the base | 118b1fcb60 |
| A signal's action was read apart from its take | a handler with SA_RESETHAND could run for two threads | 118b1fcb60 |
| A tracee read its flags and its tracer's options apart, and one whose tracer was ending let itself go | killing `strace` could end the traced program by SIGTRAP, and one with PTRACE_O_EXITKILL escaped the kill | 46920f1cf4 |
| `setgroups` was allowed in a user namespace before its group map was written | any user could drop a group there and open a file whose mode shuts that group out, Linux's CVE-2014-8989; `nsmusl` fails at `user-setgroups-early` on the base | 06182c673c |
| The writers of one `uid_map` were kept apart by the big lock alone | | 06182c673c, the mutex `userns_state` |
| A signal's sender was judged by two reads of the target's credentials | | eb57a3ee9c |

## How it was checked

The programs ran in guests of 4 processors on the testing host, on the x86-64 kernel, the i686 one and the x86-64 lock checker's. The i686 checker's kernel links and was not started. No suite and no host test has run; the host tests that a change touches compile and link.

* `markmusl`, `ptracemusl`, `sigmusl`, `sigframemusl`, `sigwakemusl`, `waitidmusl`, `timerfdmusl` and `threadmusl` without its UDP row pass once at eb57a3ee9c on the three kernels, and the checker reports nothing. `threadmusl`'s row `udp-queued` fails on the base too, since 08cd9ecbed. i386 programs on the x86-64 kernel have not run.
* `nsmusl` passes its new row. In the small image it then fails at `setid-runs-as-self`, whose program `suidhelper.suid` the image lacks.
* [tracerend.c](signals/tracerend.c) kills a tracer beside its tracee's system calls. Of 1,000 children 3 died by SIGTRAP at 118b1fcb60, 1 with the tracer's end repaired alone, none on Linux. With the hold of [hold.py](signals/hold.py) 130 of 200 died without the one look at flags and options and none with it. At eb57a3ee9c none of 300 died on each of the three kernels.
* [usermap.c](signals/usermap.c): on the base the dropped group opened the file; now the call is refused and the file stays shut, as on Linux. Its two writers of one map showed no fault in 1,000 rounds on the base either, so the mutex is not proved by a race.

## What is left

### 1. The posts from the tick

The branch is behind `later/tenth`, which is at 3fb7b9877: merge it first.

An alarm, a POSIX timer and a CPU timer now leave their signal to the end of the tick (`tick_sigs`, `ptimer_fire_later`, `timer_signals_post`), since a post once needed the big lock. It needs it no more, so each posts where it fires.

* `io/timerfd.c`: `expire` becomes `if (ptimer_fire(t, n)) ptimer_restart(t);`, `cpu_timer_charge` calls `ptimer_fire`, and `ktimer_run` and `ptimer_cpu_tick` hold `timer_lock` alone. `ptimer_fire_later`, `ptimer_fire_cancel`, `ptimer_post_one`, `ptimer_posts_due`, `ptimer_post_due` and the `fire_` lists go.
* `proc/sched.c`: `cpu_timer_tick` calls `signal_post` after `cpu_lock` is given back. Look first at what the other callers of `sched_account_tick` hold.
* `proc/process.c`: `alarm_run` clears `alarm_end` under `alarm_lock`, lets it go, and posts SIGALRM to `p->tg->leader` read under `sig_lock`, since an execve by a second thread retires the old leader's record. `proc_alarm_set_ns` first calls `hrtimer_cancel` with neither lock held, as `do_setitimer` waits for a function that runs. `alarm_unmark`, `alarm_stop`, `alarm_due`, `tick_sigs`, the `tick_post_` functions and `proc_tick_signal*` go.
* `rach2/kernel.c`: `timer_signals_due`, `post`, `retry` and `try` go, `timer_queue_pass` becomes `if (hrtimer_run() != 0) sched_slice_rearm();`, `timer_lock_take` counts only the boot processor's services. `arch/x86/leave.c` loses `proc_tick_signals_own` and its test of `tick_sigs`.

### 2. Limits, ids and the look-ups

* `kill_many` finds its group by one `pid_named`; `sig_target_get` becomes `proc_named_ref`; `sig_first_ns`, `ids_lock` and `ids_unlock` go, in `getpgid`, `getsid`, `pid_seen_free` and the sigqueueinfo calls too. Numbers kept for a group and PID namespaces are freed a grace period later already. Then `ptrace_stop`'s `big`, the namespaces' test in `syscall_stop_relock` and `get_cred`'s `locked` (`ipc/unix.c`) go.
* `rlimit_for` and `rlimit_set` become one step in one hold of the list lock that reads the old pair, checks and stores in each thread. `exec_privileges` writes `rlim[RLIM_STACK].cur` and needs the same hold.
* `umask` is an exchange of `fs->umask`; `personality` is the thread's own word; `capget` reads in a read section; the calls that set ids, `capset`, `setgroups` and prctl's credential options work on the caller's own copy. Of prctl's others, TIMERSLACK is two words on i686.

### 3. The races, and the calls

* Forced once each without the repair and with it: a SIGCONT between a stop signal's take and the stop; a post between `signal_recalc`'s look and its store; a timer's post beside a wait's discard; two threads' deliveries of one SA_RESETHAND signal. Then `sigmusl`, `sigwakemusl` and the checker's kernel once.
* Marked in `syscall.c` for both ABIs, with the i386 forms in `arch/x86_64/ia32_signal.c` and `ia32_systab.c`: `rt_sigaction`, `rt_sigpending`, `rt_sigsuspend`, `pause`, `rt_sigtimedwait`, `sigaltstack`, `rt_sigreturn`, `sigreturn`, `sigprocmask`, `pidfd_send_signal`, `setsid`, `setpgid`, `umask`, the calls that set ids, `setgroups`, the limits, `personality`, `capget`, `capset`. The ones marked already are the kill calls, `rt_sigprocmask` and the forks, ends and waits.
* Without the lock too: `deliver_signals` from `isr_leave_work` (`arch/x86/leave.c`), `fault_signal` in `mm/paging.c` (`fault_oom` keeps it), the exit event in `exit_current`, the terminal's part of `setsid` (`proc_session_end`, `tty_job_check`).
* Leave `exec_one_thread` alone: `later/exec-commit` a95a3c89e5 repairs its test of `exiting` and `exec_task`, and changes `syscall_proc.c`, `ptrace.c` and `process.c` besides.
* The proof is `bkl/calls` before (fa4a11d35d) and after, and i386 programs on the x86-64 kernel once.

### Pages, contracts and host tests that go with these

* `signal.Readme.md`: the timer's sentence at line 47, the alarm's fields, kill's paragraph, Delivery. `proc/Readme.md`: alarms at 96, the tick's signals at 241, "The big lock covers" at 271, row 12 of the lock table, limits. `io/Readme.md`: 51, 93, 95, 103.
* Contracts that still say the caller holds the big lock: `proc_alarm_set_ns`, `proc_alarm_take`, `proc_alarm_taken`, `proc_tick_signals_*`, `deliver_signals`, `signal_set_park`, `alloc_process_fork`, `free_process`, `clock_cpu_sample`, `fork_delay_end`, `signal_restart`, `syscall_signal_unlock`, `fault_signal`.
* Host tests: `process_timer`, `timerfd`, `timerfd250`, `leave`, `leave64`, `sched`, `usbstamp`, `proc_ref`, `syscall`, `ptrace`, `orphan`, `ia32_signal`, `bkltimer`, `fixtures/endothers.c`, and lines 314 and 340 of `tests/host/Readme.md`.

## Differences from Linux, met and left

* A thread may not signal another thread of its own process when their ids differ; Linux allows it (`check_kill_permission`).
* `/proc/PID/setgroups` refuses "allow" once the group map is written, though setgroups was never denied.
* CLONE_SIGHAND without CLONE_THREAD copies the dispositions, where Linux shares them.

## The programs

[kb.sh](signals/kb.sh) builds the kernels of `/tmp/6922/src` on the testing host, [progs.sh](signals/progs.sh) the programs, [guest.sh](signals/guest.sh) boots one guest that runs them and powers off, and [hc.sh](signals/hc.sh) links host tests without running them. A copy sent there keeps its times, so a file older than its object is not compiled again: `touch` it after a test kernel. [markmusl.c](signals/markmusl.c) checks who is woken for a signal, [twoexec.c](signals/twoexec.c) two execs of one process at once.
