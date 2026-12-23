# A futex call and a switch between threads

What they cost beside Linux 6.18.67, and what was done about it. Written on 23 December 2026 on `later/futex-switch`, six commits over the ninth system at fc38ca48e with `later/idea-start` 4ca5040ba merged; they end at 6d0845a20, and the figures of a guest are from there. The head, cd3bacf4e, is their join with the ninth system at 4fd0b8778. It is not installed, no suite has run on it, and its kernel has not run on the LENOVO. The programs are in `switch/`; `descriptors/build.sh` builds the C ones. Linux ran without its mitigations, as ours has none of them. "Before" is 2edc484ec, the branch without those six, which reads the clock once a hold already.

* **On the LENOVO each futex wait, and each wake and switch, read the HPET.** Two thirds of the samples of IDEA's start stood where these two calls let interrupts in again. In a guest whose reference is an HPET a wait whose word differs took 34.4 us and takes 0.07, and a round of two threads 161 us and takes 12.5. A guest with KVM's clock never showed this.
* **A round of two threads on one processor costs 23% fewer cycles than before,** 6,552, and Linux's 4,983. A wait whose word differs costs less than Linux's. A yield is still 1.5 times Linux's.
* **The run queues' lock is taken 3 times a round in place of 5.** Pairs that do nothing but wake each other still wait for it: of four pairs at once each pays 2.3 times what one alone pays at the least, and 3.4 times in the middle of the rounds; on Linux 1.1 times.
* **A lock for each queue, 94-11's second task, is not due for the starts of programs, and was not begun.** What waited for the lock in a start on the LENOVO were the ticks, which came at the same moment on all processors. `later/idea-start` sets them apart, and those waits are gone there. For loads that only wake, the task is what is left.

## The reference counter

`timer_now_us` reads the reference counter, which is the HPET on the LENOVO: a read that leaves the processor. A futex wait read it to know when it began, though a wait without a deadline needs no time, and the pressure's bookkeeping (PSI) read it at each wake and switch, inside `sched_lock`. A round of two threads read it 3 times on the seventh system. It reads it no more: both take the clock that the TSC runs, and a wait without a deadline takes none.

In a guest whose reference is an HPET, which the host emulates, in nanoseconds, the seventh system beside the branch's first state:

| | Before | After |
|---|---:|---:|
| a wait whose word differs | 34,375 | 67 |
| a round of two threads, one processor | 161,381 | 12,534 |
| a yield to another thread | 6,834 | 4,758 |

An HPET without a host answers sooner than this one, so the gain on the LENOVO is smaller and is not known.

Others still read it often, and there it costs the same: `fs/sleeplock.c`, `block/request.c`, `usb/usb.c`, `latency.c` and `tcp.c`.

## The calls

Cycles of the kernel by the processor's own counter, the least of 7 rounds in which the kernels took turns on the same 4 processors of the host (`futexes.c`, `turns.py`). In brackets, the lines of memory that had to come from beyond the processor's second cache, where there were any.

| | Before | After | Linux |
|---|---:|---:|---:|
| `getppid` | 161 | 164 | 159 |
| a wake that finds nobody | 211 | 216 | 216 |
| a wait whose word differs | 670 | **291** | 362 |
| a yield to another thread | 5,422 | **4,181** | 2,870 |
| two threads by turns, one processor, a round | 8,529 | **6,552** | 4,983 |
| the same, each wait with a timeout | 10,033 | **8,056** | 5,410 |
| the same, 2 pairs at once | 8,967 | 9,744 (22) | 5,070 |
| the same, 4 pairs at once | 14,785 (26) | 15,166 (36) | 5,467 (3) |
| two threads by turns, two processors | 1,678 | 1,353 | 2,052 |
| two threads, one processor, cold caches | 22,376 (397) | 19,593 (359) | 18,445 (273) |
| two threads, two processors, cold caches | 124,766 | 133,108 | 75,023 |
| a wake of one on an idle processor | 14,325 | 15,017 | 12,678 |
| a wake of one on a busy processor | 21,247 | 19,080 | 130,768 |
| a wake of 15 on three busy processors | 48,918 | 44,825 | 85,761 |

With the threads five control groups deep, as a desktop's are:

| | Before | After | Linux |
|---|---:|---:|---:|
| a yield to another thread | 5,843 | 4,305 | 2,883 |
| two threads by turns, one processor | 8,996 | 6,705 | 5,326 |
| the same, 2 pairs at once | 15,740 (30) | 10,418 (32) | 5,366 (2) |
| the same, 4 pairs at once | 26,031 (76) | 22,777 (39) | 5,736 (3) |

**Rows with several processors say little.** An idle processor polls before it halts, and whether it still polls when the wake comes decides the figure: the middle of the 7 rounds is up to nine times the least. With 2 and 4 pairs at no depth the branch's least is above the least before, and its middle is below: 9,881 for 14,822, and 22,693 for 31,161. The lock's own counts, below, do not depend on that.

## A round by instructions

Counted in the emulator, where the counts are exact whatever the host does (`lines.py`, `lines.c`). A round is 3 calls and 2 switches.

| | Instructions | Lines of code | Lines of data |
|---|---:|---:|---:|
| the seventh system | 15,043 | 562 | 225 |
| before | 12,713 | 543 | 222 |
| after | **10,740** | 505 | 215 |
| Linux | 8,037 | 438 | 195 |

Two yields take 9,630, 7,286, **5,970** and 4,936 instructions.

Where the instructions of a round go:

| | After | Linux |
|---|---:|---:|
| the switch and the wake | 1,618 | 1,328 |
| the fair class | 1,568 | 2,014 |
| the clock | 1,266 | 405 |
| the futex and the wait | 1,265 | 1,333 |
| load averages | 1,077 | 974 |
| entry and exit | 1,028 | 820 |
| pressure (PSI) | 808 | 645 |
| locks and the interrupt flag | 727 | 139 |
| the timer of the slice and the sleep | 540 | 0 |
| control groups | 411 | 42 |
| other | 431 | 337 |

## What was changed

| | Before | Now, as Linux |
|---|---|---|
| the end of a slice, 28f7c02d3 | a second take of `sched_lock` after the switch | found in the hold that chooses the thread |
| a wait's time and PSI's, e934542e6 | the reference counter | the clock the TSC runs, `sched_clock` |
| a futex's wake, 53afab850 | made under the bucket's lock, over the wait queue's, the thread's and the run queues' | the woken go on a list, and are woken once the bucket's lock is given back: `wake_q_add`, `wake_up_q`. The sleeper is on no wait queue |
| the number of threads that can run, 522827314 | summed over all processors' queues at each wake and switch, for PSI | a count that a queue changes when it changes itself |
| a thread's run time, 3a29c58cd | written to each control group up to the root at each switch | written to its own group; a reader of `cpu.stat` sums those below, as rstat does |
| FS and GS bases, 6d0845a20 | two reads of model-specific registers at each switch | read only where the selector is not 0: `save_base_legacy` |

## A wake that comes late

A listed thread may leave its wait by itself, by a signal or its deadline, before the list wakes it. The wake then finds it in another call, stopped, or ended. Linux has the same window, and each sleeper there tests its condition again. `late-list.py` holds the window open for 2 ms in a test kernel, and `late-list.c` sends the signal into it.

* 50 late wakes found a blocked thread, 39 of them blocked in another call, and 4 to 8 found it stopped. No sleep, poll or stop ended early, and an ended thread's record was still there, since the list has a hold on it.
* A waiter of two futexes that two threads wake at once is on one list only.
* The count of the threads that can run was the sum over the queues at each of 1,500 switches.

## What is left, and why

* **The clock, 860 instructions more than Linux.** A round reads it 5 times: in the 3 holds of the run queues' lock, and twice for PSI, whose reading is its own, as Linux's is.
* **Locks and the interrupt flag, 590 more.** Ours are calls (`spin_lock`, `kirq_save`). Linux's are in line, or patched to nothing.
* **The timer of the slice, 540.** We set a timer for the end of each slice. Linux ends a slice at the next tick (`HRTICK` is off, `kernel/sched/features.h`). In a guest the write leaves to the host too. To follow Linux gives up slices shorter than a tick, so it is a decision of its own.
* **The control groups' charge, 370.** It goes over the controllers at each switch.
* **The FS and GS bases by instructions** (`rdfsbase`, `wrgsbase`) are not used. A program could then set its GS base itself, so every entry that tests the base's sign to know where it came from, the NMI's and the debug trap's, must be written again (`paranoid_entry`). The reads are gone without that. The write of the GS base stays, unless both threads have 0.
* **The wake through the other processor's list** (`ttwu_queue_wakelist`) is not made. It spares the waker the lock of another queue, and here all queues have one lock, so it would only move the same take to the other processor. It belongs with a lock for each queue.

## Is a lock for each queue due

Counted in a test kernel (`holds.py`, `holds.sh`), 4 processors, each pair on one:

| | Takes that waited | Cycles a wait | Cycles a hold | Of all processors' time |
|---|---:|---:|---:|---:|
| 2 pairs, before | 84% | 798 | 926 | 16% |
| 2 pairs, after | 64% | 536 | 1,155 | **10%** |
| 4 pairs, before | 97% | 4,033 | 1,299 | 65% |
| 4 pairs, after | 75% | 3,442 | 1,545 | **49%** |

A round of one pair holds the lock for some 3,840 cycles before and 3,090 after: fewer takes, each longer.

* **For the starts of programs, no.** The waits there were more than the few milliseconds that [run-queues.md](run-queues.md) reckoned from the switches, since it left out the ticks: all four processors took theirs at the same moment and waited for each other. `later/idea-start`, which this branch has in it, sets them 125 us apart. In IDEA's start on the LENOVO, the mean of four starts each, the scheduler's part of a tick went from 22.3 us to 7.6, and from 0.20 s of processor time in a start to 0.07. The records are the manager's, of 23 December. This branch's own commits, which make each switch take the lock once less, are not in them.
* **For loads that only wake each other, it is what is left.** Four pairs wait half their time.
* **To look again:** the stacks of one start of IDEA on the LENOVO with this branch, which show the waits for this lock by their callers. If they are still 50 ms or more, the task is due. If not, it waits for forks to leave the big lock, as before.

## Whether the clock runs back

Without a host the clock's readings need no floor when the counters are in order (`tsc_in_order`, `later/idea-start`). `clock-order.c` tests that on a machine: a thread on each processor reads the time another one handed on, then the clock. In a guest it finds the host's own disorder. Of the monotonic clock's readings by the system call, none ran back here, where a guest keeps the floor; 3,949 did in a test kernel without it, by 412 ns at most; 9,808 did on Linux, by 101 ns at most. By the vDSO all three run back, by up to 0.5 us. On the LENOVO the manager ran it on the ninth system with `later/idea-start`, and it ended with `CLOCK ORDER OK`: 742,316 readings by the system call after another processor's and 2.7 million by the vDSO, and none ran back.

## What ran, and what did not

* **Both kernels link** at 6d0845a20 and at the join.
* **On the join** the late wake and the threads' load pass once more on x86-64 and on i686, and a round is 10,735 instructions. The lock checker's kernel of the join, with loop a's sampler in it, reports nothing in either. One row of a Readme was all that conflicted. The host tests have not run on it.
* **The late wake,** once each: on x86-64, on i686, as an i386 program on x86-64, on Linux, in the kernel with the window held open, and on the lock checker's kernel with no report. The threads' load ([thread-lock.md](thread-lock.md), `load.c`) passes on the checker's kernel, with no report.
* **The host tests that model the changed files pass,** among them `sched`, `futex`, `futex_pi`, `wait_queue`, `fair`, `autogroup`, `balance`, `epoll`, `exit`, `ptrace`, `vclock` and `timerfd`. `sched` and `wait_queue` ran again at 6d0845a20, the others before the last changes.
* **The probes pass on both kernels:** `clonemusl`, `fsbaseprobe`, `futex2probe`, `futexvprobe`, `lockstressmusl`, `pifutexmusl`, `restartprobe`, `wchanmusl`; `tlsprobe` on i686; `mixprobe` and `ptracemusl` on x86-64. The control groups' check (`tests/system/limits`) passes whole on x86-64.
* **`wow64probe` did not go to its end:** in the bare guest it stops at its row on directories, on the seventh system too. Its futex row, before that, passes.
* **No suite has run, and on the LENOVO nothing but `clock-order`.** What IDEA's, Steam's and VS Code's starts now cost there is not known.
