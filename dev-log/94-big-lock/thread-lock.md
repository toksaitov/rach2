# A lock for each thread

The first step of 94-11 in [plan.md](plan.md), Linux's `pi_lock`. Written on 23 December 2026 on `later/run-queues`: three commits over 4b23a5c71 of `later/sleepers` up to 2c73c6b91, then the seventh system, `later/seventh` 39723e030, merged into them. Its head is 0f16aed9b. It is not installed, no suite has run on it, and it has not run on the LENOVO. A Linux line is of 6.18.67. What the run queues' one lock costs is in [run-queues.md](run-queues.md). The programs are in `thread-lock/`; `descriptors/build.sh` builds them and `descriptors/guest.sh` runs them.

* **A wake tests the thread under the thread's own lock,** and takes the run queues' lock only for a thread that it makes ready. A timed wait is set, judged and ended under the thread's lock.
* **A sleep with a time takes the shared lock 5 times in place of 7, a signal to a running thread no longer.** A wake that makes a thread ready takes it as often as before, so processes that only wake each other gain nothing yet.
* **Two faults went with it, both in master's code too.** A wake that came late could undo a stop, and the tracer's next request failed. And two that ended one stop at once could both put the thread on a queue.
* **Two processors' queues still wait for each other,** since `sched_lock` is still one. What that needs is at the end.

## What is under which lock

| | Lock | Linux |
|---|---|---|
| the test of a thread's state before a wake | the thread's, then again under `sched_lock` | `try_to_wake_up`, `kernel/sched/core.c:4175`, and `ttwu_runnable`, 3753 |
| a timed wait: its tick, its time, the step of the clock it counts from, the record that it expired; the counter of a counted wait | the thread's | the sleeper's own `hrtimer` |
| policy, priorities, nice value, slice, affinity, groups | changed under both, so read under either | `task_rq_lock`, 744, and the rules at 576-592 |
| stopped, ended | set by the thread under its own | `set_special_state`, `include/linux/sched.h:258` |
| blocked, running | set by the thread under neither | `set_current_state` |

The order is a wait queue's lock, the signals' or the timers', then the thread's, then `sched_lock`. Nobody holds two threads' locks.

**A wake may return without the queues' lock,** because one side always sees the other. The waker changes the condition, takes the thread's lock, which is a full barrier, and reads the state. The sleeper marks itself blocked, passes a full barrier, and reads the condition.

**The state is tested twice,** because a thread leaves its wait by itself with neither lock. Between the waker's two takes it can run on, be preempted and stand ready on a queue. Forced (`twice.py`, `twice.c`): with the second test the wake finds the thread ready on the queue of processor 1 and leaves it. Without the test the thread is on the queue of processor 1 and counted on processor 3, and the guest stands still.

## The faults

* **A late wake over a stop.** A child's end wakes its parent by the queue and once more by the parent's state (`proc_exit_cleanup`, `exit.c`). The parent can leave its wait by itself before the second wake is through, return from `wait4`, and stop there for its tracer. The wake then stored "ready" over the stop. The tracer had been told of the stop, asked for the registers and got `ESRCH`. Forced (`late.py`, `late.c`), 5 rounds: 3 requests refused before, none after. A thread now stops and ends under its own lock, which the waker holds until it is through.
* **Two that end one stop at once.** An attach, a tracer's request and a SIGCONT looked at the state under no lock that a SIGKILL takes, and then made the thread ready without a second look. All of them call `sched_wake_stopped` now, which looks under the thread's lock. This path is by reading; what a second queueing does is the forced case above.

## The counts

Takes of `sched_lock` for one call: a guest with 4 processors, 2,000 calls of each kind, less what the system takes at rest (`count.py`, `takes.c`).

| | Before | After |
|---|---:|---:|
| `nanosleep` of 50 us | 7.1 | 5.1 |
| `ppoll` that ends after 50 us | 7.1 | 5.1 |
| a futex wait that ends after 50 us | 7.1 | 5.1 |
| a futex wait with a timeout, woken; its waker sleeps once | 14.3 | 10.3 |
| a byte to a thread and back, one timed wait on each side | 19.3 | 15.2 |
| a signal to a thread that runs | 1.0 | 0.0 |

The five that are left are two switches with two takes each (`schedule`, `sched_slice_rearm`), and the wake. On `later/futex-switch` a switch takes it once, so three are left ([switch.md](switch.md)).

**What the second lock costs a plain wake is less than the difference between two boots.** A pair on one processor, four boots of each kernel in turn, ten runs a boot: the middle run of a boot took 5.2 to 6.7 us a round before and 5.4 to 5.9 after, the best run of all 4.99 and 5.14. Other builds ran on the host meanwhile. An earlier single boot of the new kernel read 7.2 where the old one read 5.5; in turn with the old one it did not come again.

## The takes outside `sched.c`

At 4b23a5c71 they are 27 in 10 files. 21 in 8 files are left.

| What they guard | Takes | Where | What a lock for each queue asks of them |
|---|---:|---|---|
| a thread's timed wait and its counter | 4 | `sleep_timer_run`, `proc_clock_look`, `proc_wait_set`, `wq_wait_state` | done: the thread's lock |
| a thread's group | 2 | `tg_move_task`, `tg_set_cgroup` | done: both locks |
| one queue, or a thread on it, for a reader | 4 | `procfs_gen_schedstat`, `procfs_gen_sched`, `procfs_sched_clear`, `debug_show` | the thread's lock and its queue's, or each queue's in turn |
| the record of a timed wake, which a switch moves | 1 | `timerfd_wake_record` | the lock of the queue the thread is on |
| a thread's cgroups, which the charge of its run time reads | 2 | `membership_set`, `move_threads` | both locks, or RCU as Linux's `task_css` |
| a group's entities on all processors | 3 | `tg_create`, `tg_free`, `tg_set_shares` | each queue's in turn |
| a group's quota and use | 4 | `cpu_park`, `max_write`, `cpu_bandwidth_stat`, `usage_usec` | a lock in the group, as Linux's `cfs_b->lock` |
| a setting | 7 | `cgroup_set_subtree`, `smp_calls_store`, five in `sched_debug.c` | none, or a lock of its own |

## What is left for a lock in each queue

* **A wake chooses the processor before it takes a queue's lock,** and first waits until the thread has left its old one (`try_to_wake_up`, 4273-4275). Here the choice is made under `sched_lock`, and it is the switch to the thread that waits (`sched_wait_off_cpu`).
* **The search for a real-time thread** goes over the lists of all processors (`sched_find_rt`). Linux moves such a thread between two queues, with both locks in the order of the processors (`double_rq_lock`, 703).
* **The balance** moves threads between two queues the same way.
* **The groups, the quota and the readers** of the table above.
* When it is due stays as [run-queues.md](run-queues.md) says: when forks have left the big lock, or for a machine with more processors.

## What ran, and the neighbours

* **The lock checker's kernel, once:** 85 classes, 244 chains, no report. Its load goes over every path that takes the new lock (`load.c`): timed waits beside wakes, signals and changes of affinity; policies and nice values; priority inheritance; stops with a tracer and without; timers; a step of the clock; moves between cgroups; ends. Every part of it passes on the kernel before, on this one and on the checker's.
* **Once more on the seventh system, 0f16aed9b.** Both kernels and the checker's link. The late wake refuses none of 145 requests, and the second queueing goes its 8 rounds. All nine parts of the load pass: on x86-64; on the checker's kernel, with 88 classes, 245 chains and no report; on i686; and as an i386 program on x86-64, the checker's too.
* **The host tests whose models changed link.** None has run. Of those that include the changed files two do not link on the seventh system, for reasons of their own: `rwsem_kill` and `poll_deadline`. `later/thread-end` has both repairs (4d9d4120b, 0094f6f52).
* **Merges, tried from 0f16aed9b at 21:44 and not made.** `later/unix-sockets` meets it without a conflict. `later/eighth`, `later/timer-lists`, `later/net-paths`, `later/tty-lock`, `later/input-lock` and `later/file-ops` conflict only in Readmes and in one comment of `process_timer_hosttest.c`. `later/thread-end` has yet to meet the seventh system. Beside what that asks, both sides stay in `process.h`, `smp.c` and `autogroup_hosttest.c`, and in the comment of `autogroup.h` the thread's lock comes after the signal state's and before `sched_lock`.
* **What those branches add keeps the lock's rule,** read in their code at the same time. They wake a thread only by the calls that take the lock themselves, and the one state they set, `PROC_UNUSED`, is a zombie's, which no wake looks for.
* **Read by a second loop,** a, at 0f16aed9b, its own part whole: yes, with no fault found. What it looked for is on #6912, 23 December, 23:06 UTC+6.
* **With the eighth system at 220d4bf83 there is one conflict in code, and there both sides must not stay.** In `process_alloc` the two `spin_lock_init` stay and this branch's `k_memset` of the record goes: there `kzalloc` clears the record and `process_parts` has filled it by then, so the line would wipe it. Loop a found it. In `process.h` and `smp.c` both sides stay. With `later/sleeps-signals` 219e1fc16 the code merges by itself, and at `syscall.c:4053` of that join the words "under the run queues' lock" become "under its own lock".
* **Not known:** its times on the LENOVO.
