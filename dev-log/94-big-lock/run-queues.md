# The one lock of all run queues

What `sched_lock` costs, measured on 23 December 2026 at 4b23a5c71 (`later/sleepers`) beside Linux 6.18.67, before any code of 94-11 in [plan.md](plan.md). The program is `run-queues/wakes.c`. The counts since the futex calls and the switch were shortened are in [switch.md](switch.md).

* **It is a fault of design, and today it costs little.** That was reckoned without the ticks, whose waits took some 0.14 s of processor time in a start of IDEA on the LENOVO until `later/idea-start` set them apart ([switch.md](switch.md)). In the starts of real programs on the LENOVO everything the scheduler does with interrupts off, the waits for this lock among it, is 3 to 7 of 100 samples of the kernel. The step waits.
* **Where processes do nothing but wake each other it costs much.** Four pairs, each on a processor of its own, wait for it in a third of their time.
* **The same program shows two larger things:** forks do not scale, which is the big lock, and in a guest a third of a switch is a write to the timer's chip.

## The fault

`sched_lock` (`rach2/sys/proc/sched.c:41`) covers the run queues of all processors, the state of each thread, and the groups. For a switch it is taken twice, to choose the next thread (`schedule`) and to set the end of its slice (`sched_slice_rearm`), and once more for each wake (`sched_wake_blocked`). On `later/futex-switch` a switch takes it once (28f7c02d3). A processor that goes idle takes it again to look for work (`sched_idle_balance`).

Linux has a lock in each queue (`struct rq`, `kernel/sched/sched.h:1120`) and one in each thread, `pi_lock`, for a wake. A switch takes its own processor's lock once (`__schedule`). A wake takes the thread's, waits until the thread has left its processor, and then takes the lock of the queue it chose (`try_to_wake_up`, `kernel/sched/core.c:4137`).

## What it costs

**Under a load that only switches.** A guest with 4 processors, a round in microseconds. A pair hands a byte to and fro through two pipes on one processor, so nothing is shared between two pairs but the kernel.

| | Rach2, 1 at once | 2 | 4 | Linux, 1 | 2 | 4 |
|---|---:|---:|---:|---:|---:|---:|
| a byte there and back, one processor | 5.4 | 6.7 | **10.9** | 1.5 | 1.5 | 1.5 |
| fork, exit, wait | 34 | 59 | **105** | 38 | 34 | 25 |

A kernel that counts this lock's takes, waits and holds, thrown away after, in the same 0.7 s:

| | Takes, 1000 | Of them waited | Waited, ms | Of all processors' time | Held, ms |
|---|---:|---:|---:|---:|---:|
| one pair | 623 | 94 | 0.1 | 0 | 204 |
| two pairs | 978 | 460,000 | 137 | 10% | 349 |
| four pairs | 1,186 | 976,000 | 970 | 35% | 530 |
| four that fork | 432 | 76,000 | 39 | 1.4% | 176 |

So a switch with its wake holds the lock for 0.8 us, the counting included.

**In a start on the LENOVO,** four processors, by the samples of task 6901 at f35a12855. The profile's interrupt comes only where interrupts are on again, so a wait for this lock shows in the scheduler's function that took it, with the holds and the switch itself. The numbers are all of that together:

| | Samples of the kernel | In the scheduler | |
|---|---:|---:|---:|
| Steam, 2 starts | 3,331 | 91 | 2.7% |
| IDEA, 3 starts | 2,381 | 171 | 7.2% |
| Firefox, 3 starts | 1,560 | 62 | 4.0% |

For Steam that is some 0.18 s a start, over four processors. Its start switches 84,300 times in 11.3 s, so the lock is held for some 70 ms of them, 0.6% of the time. Few takes can meet another then: **the waits are a few milliseconds at most,** reckoned from the counts above and not measured there. The ticks, which take the lock on all processors at the same moment, are not in it. At f35a12855 the walk over all sleepers was still under this lock; it is gone since.

Two pairs across two processors each made 250,000 wakes a second in the counting kernel and waited 6% of the time. That is some thirty times as many as Steam's start makes.

## When the step is due

* When forks have left the big lock (94-2 to 94-5): `wakes.c` again, and the counts. Four that fork will then take this lock more often.
* On a machine with more processors than the LENOVO's four, since each one adds takes to the one lock.
* The two tasks in plan.md stay as they are. The takes outside `sched.c`, 28 in 11 files, are best sorted when the step begins, since 94-2 and 94-5 change the threads' list and the groups they are about.

## What else the program shows

* **Forks do not scale.** Four processes that fork do 1.3 times the work of one, on Linux 6. The big lock is it: 37 of 100 samples of four wait for it, at the entry of the calls and in `wait4`. A shell script, `configure` and `make` are such loads.
* **A switch in a guest is dear.** One pair alone takes 5.4 us a round, Linux 1.5. A third of its busy samples are the write of the timer's chip (`hr_program`), since each switch sets the end of the slice there, and in a guest that write leaves to the host. Linux ends a slice at the next tick (`HRTICK` is off, `kernel/sched/features.h:66`). On a machine without a host the write is cheap; it was not measured there.
* **Across two processors** a round in a guest took 1.0 to 1.5 us in three boots and 13 to 33 in four, on kernels that differ in nothing but the counting. An idle processor polls before it halts, for a time that adapts (`sched.c:3581`), and whether it settles decides. So this row says nothing about the lock, and the table leaves it out.

## Not known

* The waits on the LENOVO by a count of their own, and games there. IDEA's start there with `later/futex-switch` is the next figure to have.
* The host was shared: other loops' builds ran beside some of these runs. The counts do not depend on that, the times do.
* The longest hold: 52 to 80 us in the counting kernel, where the host may have taken the processor away in the middle.
