# The timer, the graphics, and the answers that differ from Linux's

What the starts of six programs showed of three parts of the kernel, read on 23 December 2026 at f35a128555 beside Linux 6.18.67: a chapter for each fault of design, with what Linux has in its place, what suffers from it, the cure in steps and the proof. The programs that measured it are in `timers-graphics/`. [plan.md](plan.md) is the plan for the big lock, which these chapters join.

* **Four faults of design. Three of them are one gap: no part of our kernel can own a timer or a piece of work for later.** So one interrupt asks everybody, all sleepers stand in one list, and one thread does all the late work of the display.
* **Chapter 1 is cured but for its step e, on `later/timers`.** Each part of the kernel that has something to do later owns a timer, and work that may sleep has its queue. An idle guest without a USB controller asks no service and takes the big lock at no tick. Its steps c and d run on the LENOVO since 23 December in 50164a188; the queue does not yet.
* **Chapter 2 is cured but for the lock of the run queues, on `later/sleepers` and `later/timer-lists`:** each sleeping thread, timer descriptor, alarm and POSIX timer has a timer of its own, so no tick and no interrupt walks a list. A short sleep ends as late beside 3,000 sleepers, or 16,000 timers that wait, as beside none. On `later/sleeps` it also ends on time while another processor holds the big lock. The lock has [a page of its own](run-queues.md).
* **The worst case was a machine without a serial port.** It asked for a poll of that port every millisecond, for ever. In an idle guest that is 3,891 timer interrupts in 4 s; with the repair it is 92.
* **Chapter 4 is cured but for the probe of a monitor, on `later/drm-queues`:** a picture has a queue of its own that runs ahead of the programs, and neither its call nor its end waits for the big lock on the i915.
* **The two faults of the graphics show in no start.** The gap of Firefox and Chromium lies in the kernel's work before the window, not in the way to the graphics (chapter 3).

**About the figures.** "LENOVO" is `bkl/tick` over 23 to 24 s with one start in it, and the three starts of `out.33-f35a12855`. The profile was on, and its share is not taken out of the price of an interrupt. Steam's start takes 2.67 s more of the kernel's time than on Linux, counted without the timer's interrupts, so chapters 1 and 2 come on top of that. All seconds here are processor time over four processors, not seconds until the picture.

## 1. No part of the kernel can own a timer

**Ours, at f35a128555.** A service has no timer. It has a function that is asked "in how many ticks do you need me?".

* `timer_service_ticks` (`kernel.c:710`) asks all 27 (`service_queries`) and keeps the smallest answer. An answer of 1 means "poll me in a millisecond".
* The boot processor alone does this. When the time comes it does the clock's pass, wakes sleepers, runs the services with locks of their own (`timer_own_work`, 488), tries the big lock, runs the services under it (537) and asks all 27 again (`timer_hr_pass`, 371; `timer_service_event`, 754). If the lock is busy, it comes back in 1 ms.
* So the time of one is the time of all, in whole ticks. Who asked is known only since e76ef18e8, which runs the polled services alone but still asks everybody.
* TCP answers by walking all its connections (`tcp.c:6155`), at each question.

**Why it was built so.** The kernel had only a 1 kHz tick under the big lock. fea4c5f76 (12 November) took the lock from the tick, 84e65a0b8 (13 November) stopped the tick on an idle processor and added the questions, so that the old services could stay as they were.

**Linux.** A timer is an object with a time, a function and a processor.

* Each processor has its own tree of them under its own lock (`hrtimer.c:72`, `enqueue_hrtimer` 1071). The interrupt runs what is due, lets the lock go for each function, and sets the hardware to the next (1739 to 1935). Coarse timers have a wheel for each processor (`timer.c:251`).
* **The tick is one of these timers** (`tick-sched.c:284`). Linux stops it only on an idle processor (`tick_nohz_stop_tick`, 982). A busy one ticks there as here, and on the LENOVO faster, about 1,000 a second against our 250.
* A driver has a timer only if it has a device: `8250_core.c:260`. A TCP connection has its own (`tcp_timer.c:902`). The averages of memory pressure run every 2 s as late work (`psi.c:161`, 606), the load every 5 s.

**The case that shows it.** `tty_idle_ticks` (`tty.c:1651`) answers 1 while the port's receive interrupt is off. Without a port it is never on. On the LENOVO the console was served 33,399 and 32,247 times in 23 s, about 27,000 of them between ticks. That the LENOVO has no port is concluded from this count. All our guests have a port, so none showed it. Forced in guests, KVM, 4 processors, 4 s, once each:

| Timer interrupts | Idle | Beside one busy thread |
|---|---:|---:|
| f35a12855, with a port | 109 | 1,203 |
| f35a12855, without | **3,891** | **5,021** |
| 10d3c3fe2, with a port | 117 | 1,207 |
| 10d3c3fe2, without | **92** | **1,204** |

**What it costs.** Interrupts in a start times their price (28 to 36 us, LENOVO), against all of Linux's interrupts, the devices' too:

| | Ours | Seconds | Linux, seconds |
|---|---:|---:|---:|
| Steam | 24,411 | 0.69 to 0.87 | 0.30 |
| IDEA | 30,195 | 0.85 to 1.08 | 0.44 |
| VS Code | 10,120 | 0.29 to 0.36 | 0.17 |
| Firefox | 6,244 | 0.18 to 0.22 | 0.10 |
| Chromium | 4,059 | 0.11 to 0.14 | 0.06 |
| Blender | 3,008 | 0.09 to 0.11 | 0.04 |

Of an interrupt's time in Steam's run, 35% is the walk over sleepers (chapter 2), 25% the services under the big lock with the questions, 19% the clock, 12% the scheduler, 5% the entry, 3% the services with their own locks. In IDEA's: 30, 24, 13, 18, 5 and 3%; the rest is mostly the end of slices.

**What else suffers.** An idle laptop: its boot processor is woken a thousand times a second and can hardly rest; what that takes from the battery is not measured. Whatever runs on the boot processor, a game's main thread too, is interrupted for everybody's work. TCP's timers wait while the big lock is busy, so the remote desktop does. The reader: to know when a service runs, one must read all 27.

**The cure, each step installable alone.** It is step 8 of [the big lock's plan](plan.md), whose fault 3 is this one seen from the lock. Steps c and d need nothing of the plan's other steps, except where a service still needs the big lock.

| Step | What | Expected in Steam's start, IDEA's |
|---|---|---|
| a | **Done, 10d3c3fe2.** No poll of a port that is not there. Stays right after the cure | 0.25 to 0.3 s, 0.3 to 0.4 s: polls a second times the price |
| b | **Done, ef0b3fc2b.** The clock's pass only when a tick may have gone by. It stays, by e | under 0.1 s, a guess |
| c | **Done, d8e0766c5.** The timer object: a time in ns, a function, a processor; one tree for each processor with its own lock. `sys/lib/rbtree.c` is there, the scheduler uses it. Its first user is the old question to all, so no program sees a change | none |
| d | **Done but for three, 6bc9ebb75 to 332a51766.** The services move one by one, the busiest first: load and pressure, netlink, TCP with a timer for each connection, sound, then the rest. One that still needs the big lock gets a timer that wakes a thread | 0.1 s, 0.15 s, a guess: their 25% of what a leaves |
| e | **Nothing left to do, by step b.** The plan was to give the clock's pass to the tick alone. Linux does not either: an interrupt that finds its processor's tick stopped makes the pass too (`tick_nohz_irq_enter`, `kernel/time/tick-sched.c:1518`), or the count of ticks would stand while all are idle. Ours runs once a tick by now: 3,010 times in 12 s with 15,344 interrupts, 3.9 ms in all, in a guest at 1ed3f2ed4 | none |
| f | **Done, 5278c0b36.** Its first user is the timers that wait for the big lock, 1ed3f2ed4. A queue for work that may sleep, as Linux's `workqueue.c`. Chapter 4 and the kernel's threads need the same one, so it is written once | none |

**What could break.** A timer set just as the interrupt reads the tree and lost; a function that runs while its owner is freed; a processor that goes idle with a timer in its tree; a step of the clock. **Proof,** minutes each in a guest: kernels with each of these faults put in on purpose, which the test must catch; the lock checker without a new report; the table above again. On the LENOVO, `bkl/tick` over one idle minute.

### What the steps gave

One guest each, KVM, 2 processors, once. Before is 05bfba52e, with the load, the network, the console and the small devices moved, and after is 2fd003c07, with all of them:

| | Before | After |
|---|---:|---:|
| Idle, 5 s: runs of each service asked in turn | 99 | 0 |
| Idle, 5 s: the big lock taken by a tick | 2 | 0 |
| 2 s of sound: timer interrupts | 1,829 | 182 |
| 2 s of sound: runs of its service | 3,411 | 120 |
| 2 s of sound: played, ms | 1,978 | 1,978 |
| 120 vblanks at 75 Hz: one each, ms | 13.314 | 13.334 |
| 120 vblanks at 60 Hz: one each, ms | 16.663 | 16.664 |
| A log line to a reader on another processor, ms | 0.471 | 0.667 |

**The LENOVO before,** the installed f35a128555, one minute in which nobody used it: 71,557 timer interrupts, 68,447 of them between two ticks, and 1.8 s of processor time. On 50164a188 the manager read 171 timer interrupts a second at the idle login window, against these 1,193.

**What is still asked in turn:** the ATA drives' look, and the two services that look at the disk's requests, `block_lag` and `block_request`. They wait for a decision, since they stand beside the way to the disk. USB's look needs no big lock once `later/usb-lock` is joined.

**Three faults of the new design, found by reading and forced once without the repair and with it:**

| Fault | Without | With |
|---|---|---|
| The kernel heap runs short on i686, and its watch, now once a second, sees it late: TCP connections until one is refused, 10 ms apart (4fd176c37) | 73, with 128 MiB still in the cache | 132, the cache down to the 64 MiB it keeps |
| The boot processor stands for 1 s, in a test kernel, while another's timers move the tick count: a sleep of 300 ms ends late by (c8eb2d677) | 763 ms | 11 ms |
| A SACK range on a segment with data, whose answer waited for TCP's look at each tick, host test (2fd003c07) | nothing sent | the next hole sent at once |

**The queue for work that may sleep,** by a self-test in a throwaway kernel, 4 processors, x86-64 and i686: from the queueing to the run 56 and 64 us; 16 works that sleep 100 ms each, all done after 101 and 102 ms; four threads that queue, delay, stop and free works for 3 s, 1.2 and 0.9 million turns, no work lost and none run twice at once. The lock checker reported the one fault made on purpose, a stop under a mutex that the work takes, and nothing else. `rach2/sys/proc/work.h` has the contract. In three respects it is less than Linux's: a queue has at most 16 threads, no thread is kept for work that memory waits for, and a work cannot be sent to a processor.

### What wakes an idle machine

On 7c5becf93 the manager read 209 timer interrupts a second on the LENOVO at the idle login window. A guest of 4 processors with one program that sleeps, at b0abb88ae, once, 5 s a phase, on a throwaway kernel that counts every timer by its function:

| | Timer interrupts a second |
|---|---:|
| Idle | 14 |
| With one program that listens for changes of the network | 22 |
| With one program that sleeps 20 ms at a time, 50 wakes a second | 62 |

* **The kernel itself makes 14, and 10 of them are one thread.** `kueventd` compares the tables of devices with `/sys` every 100 ms, 14 to 24 us a pass in the guest, under the big lock. The other 4 are the watch over the free memory, once a second, each processor's watchdog, the average load and the disk's writer.
* **A listener adds 8 to 10.** While a program listens on a route socket, `watch_run` (`netlink.c`) compares every address and route with the last state, ten times a second.
* **One wake of a sleeping program costs one interrupt,** no more: the tick that an idle processor may keep after a short sleep adds none.
* **So the kernel's part of the 209 is some 20 to 30,** and the rest is programs that sleep and wake, and drivers' timers that the guest has not.

**On the LENOVO the wired card makes half of them.** The manager read `bkl/tick` over 60 s of the idle login window, 262 timer interrupts a second. A row counts a function's runs, and one interrupt may run several:

| Function | Runs a second |
|---|---:|
| The wired card's look for a missed message (`netdev`) | 131 |
| USB | 46 |
| Deadlines of threads and descriptors (`event`) | 45 |
| Processor time | 27 |
| `ath9k` | 20 |
| `netlink` | 11 |

All threads together wake 58 times a second, `kwlan` 15 and `kueventd` 10 of them. The card's look counts every bit of the status register as a missed message (`r8168_look`, `rtl8168.c:1643`), also those the driver has not enabled. One of these, that no descriptor is left to send, stands after each frame sent, and the look then comes back each millisecond until the next frame arrives. Its repair is #6915.

**Linux has neither of the two comparisons.** Its driver core sends the event as a device comes or goes (`device_add`, `drivers/base/core.c`), and each change of a link, an address or a route tells its listeners itself (`rtmsg_ifinfo`, `net/core/rtnetlink.c`). **The cure for `kueventd`** is a kick, which it has already (`sysfs_dev_kick`), from each place that changes a table: the disks and their sizes, the interfaces and their names, the radio switches and the backlights. A place forgotten would leave a device without its event, so the pass stays at first, once in some seconds, and logs what it finds that no kick told of. The network's comparison has many more such places, the timers of addresses among them, and is a step of its own. The first is built since, on `later/kernel-threads`: the thread sleeps until a kick, and a test kernel that still passes found no change without one ([kernel-threads.md](kernel-threads.md)). The second is not. Together they are 20 wakes a second; `kueventd` takes a quarter of a millisecond of each second in the guest, and what the network's comparison takes is not measured.

**`sleep 0.5` takes 510 ms on the LENOVO; the timer is not the reason.** In the guest a sleep of 500 ms takes 500.12 to 500.20 ms, and a static program started for that sleep 500.4 to 500.5, from its start to the end of the wait for it. The 10 ms are the start of the dynamic program: `sleep 0` takes 9.4 ms there, and `sleep 0.5` 509.4.

## 2. All sleepers stand in one list, under the one lock of all run queues

**Ours, at f35a128555.** Every thread that sleeps with a deadline is in the list `timers`, unsorted (`process.c:82`). Each tick and each timer interrupt on each processor walks all of it (`timer_pass`, 1483), holding `sched_lock` and the list's lock with interrupts off. `sched_lock` is one lock for the run queues of **all** processors (`sched.c:41`), so nobody else can wake or switch meanwhile. The timer descriptors have a second list of the same kind, walked twice at an interrupt and once more for each that is due (`timerfd.c:962`, 1007).

**Why.** Since the first timed sleep (0ec17040a, 14 June) a tick looks at each sleeper. 14ee725fb (1 November) put them in a list, so that it need not look at every process; the list never got an order.

**Linux.** A sleeper is a timer in its processor's tree (`hrtimer.c:2031`), so finding the next one costs nothing. Each run queue has its own lock (`kernel/sched/sched.h:1120`).

**What it costs.** On the LENOVO each interrupt passes 60 sleepers in Steam's run and 69 in IDEA's: 0.46 and 0.54 s in 23 s. How long others wait for `sched_lock` is not measured. How late a sleep of 200 us ends beside N sleeping threads, middle of 100, in a guest, once, in us:

| N | 0 | 250 | 1,000 | 3,000 |
|---|---:|---:|---:|---:|
| Rach2 | 96 | 99 | 116 | 146 |
| Linux | 87 | 86 | 90 | 85 |

**What else suffers.** Everybody pays for everybody: a program with a thousand sleeping threads makes the wakes of a game, of the sound and of the remote desktop later, though they share nothing with it. More processors make it worse.

**The cure,** after 1c: (a) **done, 1b5bbfe59 on `later/sleepers`:** sleepers go into the tree of their processor, which ends the walk under `sched_lock`; (b) **done, c39a6ee83 to db47e4d2a on `later/timer-lists`:** the timer descriptors, alarms and POSIX timers do too, and both lists go. Expected: some 0.1 s in Steam's start and 0.2 s in IDEA's, a guess from the walk's share after 1a. **The one lock for all run queues is a fault of its own** and gets its own step, (c), after (a): a lock for each run queue, two of them taken in the order of their processors, as Linux's `double_rq_lock` does. It is 94-11 in [the big lock's plan](plan.md).

**What could break.** A wake that is lost, or comes twice, when a signal and the deadline meet. **Proof:** the races of signal against deadline with a kernel that loses one on purpose; the table above, which must be flat.

### What step a gave

The table again, two boots of each kernel, x86-64, 4 processors. Before is 5278c0b36. An interrupt passes no sleeper now; before it passed all 3,002.

| N | 0 | 250 | 1,000 | 3,000 |
|---|---:|---:|---:|---:|
| Before | 94, 94 | 97, 104 | 110, 117 | 145, 143 |
| After | 93, 94 | 92, 100 | 101, 101 | 92, 99 |

**The races, forced.** Three threads sleep 20 to 140 us at a time, in `nanosleep`, in a futex and in `ppoll`. A fourth wakes them by a signal, a futex or a write in the 56 us around their deadline, half the time on another processor, where the thread may begin its next wait while the function of its old timer still runs. The test kernel holds that function for 80 us.

| | Wakes sent | Threads that slept on |
|---|---:|---:|
| With two faults put in: a timer not started while its function runs, and none started again when the function finds a later deadline | 918 | 57 |
| Without them, the same hold | 52,352 | 0 |
| The plain kernel, x86-64 | 77,620 | 0 |
| The plain kernel, i686 | 73,489 | 0 |
| The lock checker's kernel, no report | 65,434 | 0 |

No wait ended early. The first form of this load lost nothing in the faulty kernel either, since it woke a lost thread again at once; now each wait gets one wake at most, and the wait after it none. In each run 1,500 processes with nine sleepers each were killed while their timers ran.

**A step of real time wakes its sleepers at once,** no longer at the next tick: 7 us after the setting, the middle of 3,000, against 3,968. A sleep of 200 ms whose clock was set back and then right again ended 7 us after that, before 86 ms. A kernel whose walk passes over a thread that has not switched away yet left 1 or 2 of the 3,000 asleep, one without the fault none.

**What it costs.** Two threads on one processor that wake each other by a futex, for each wait: 0.24 us more with a timeout of 5 s than without one, before 0.17. With one of 2 ms it is 1.0 us, before 0.2, since such a deadline comes before the next tick and each start sets the timer's chip, which leaves the guest. The list set the chip once and let its interrupt come for nothing. Linux sets it at the start and at the removal too (`hrtimer.c:1118`, 1293). Not measured on the LENOVO, where setting it leaves no guest. 500 threads due at one time wake 3.1 and 3.5 ms late in the middle and the last after 6.0 and 6.1, in two boots; before 2.8 and 5.6, in one. Each now takes the run queues' lock for itself, where the list woke sixteen in one hold.

**What it changes besides.** A processor that keeps its interrupts off now holds up the sleeps that began on it, and no other processor ends them, as in Linux. The passes over the list are left for the alarms, the timer descriptors and the POSIX timers.

### What step b gave

Before is 4b23a5c71, with step a; after is db47e4d2a. Two boots of each kernel, x86-64, 4 processors. N timer descriptors wait for an hour, and a thread sleeps 200 us, 3,000 times. How late the sleep ends for 99 of 100, in us:

| N | 0 | 1,000 | 4,000 | 16,000 |
|---|---:|---:|---:|---:|
| Before | 311, 146 | 1,457, 275 | 169, 155 | 1,894, 841 |
| After | 153, 286 | 139, 133 | 146, 131 | 143, 133 |

In the middle it is 89 to 99 us in all of them, since the interrupt that ended a sleep passed the list only when a program's timer was due, and the tick did so each time. The timer's interrupts of one such run took 405 and 149 ms before and 49 and 46 ms after, the longest 3.1 and 2.6 ms before and 0.5 and 0.2 ms after. A setting of a timer costs what it did: 0.2 to 0.4 us for a timer descriptor and 0.3 for an alarm, and 0.18 in place of 0.26 for a POSIX timer.

**The races, forced.** One processor sets a timer 60 to 80 us ahead, and another sets it anew or closes it from 10 us before that time to 50 us after it. The test kernel holds each timer's function for 30 us before it takes the lock.

| Rounds, lost or early | With faults put in, held | Held | Plain, x86-64 | Plain, i686 | The checker's, no report |
|---|---:|---:|---:|---:|---:|
| A descriptor set anew, 1,500 | 762 early | 0 | 0 | 0 | 0 |
| An alarm set anew, 1,500 | 9 lost, 698 early | 0 | 0 | 0 | 0 |
| A POSIX timer whose signal is ignored for a while, 300 | 299 lost | 0 | 0 | 0 | 0 |
| A descriptor's count, 3,000; a periodic alarm, 3,000; a POSIX timer's count, 3,000, and set anew beside its signals, 300 | 0 | 0 | 0 | 0 | 0 |
| An alarm over another thread's exec, 400; real time set back and forth, 1,020; a close and a deletion, 1,500; the end of the process, 1,000 | not reached | 0 | 0 | 0 | 0 |

The faults are a function that expires its timer without a look at the time it has now, and a timer that is not started again when its signal is ignored. One more, a record freed while its function may run, showed in no guest, since the function then does nothing with what it finds. `hrtimer_hosttest.c` proves the wait for the function; that each free makes that wait is by reading.

**What it changes besides.**

* **A POSIX timer stands while its signal is pending,** as in Linux. Before, the ticks went on counting it.
* **A fault found by reading:** another processor posts a signal of the same number just between the timer's look and its post. The timer's own signal was then lost. It waits now and comes after the other; the host test forces it.
* **The second kind of interrupt between ticks is gone,** with its pass over everything that had asked. The signals that wait for the big lock, an idle processor's watchdog and a virtual machine's timers ask by one timer for each processor. `bkl/tick` loses six rows and `/proc/stat` two counts, which counted that walk.
* An alarm set on a processor that then keeps its interrupts off waits for it, as a sleep does since step a.

`rach2/` is 554 lines shorter by it, its Readmes among them. Not measured: the LENOVO, where none of chapter 2 has run.

### Three interrupts less

Written on `later/timer-lists`, after a reading of the LENOVO's counters showed the first two. No write, flush or order of writes changes.

**The vblank of the i915 goes off when nobody waits for it, 9566f3ac0.** It went off at the first one 5 s after the last program had let go, so whatever draws once in 5 s kept it on for good: 44,087 interrupts in some 12 minutes on the LENOVO, 60 a second. Linux's i915 turns it off at the first vblank with no holder (`vblank_disable_immediate`, `display/intel_display_irq.c`), since the chip counts its frames itself. Ours does now. The vblank that sends a flip's event leaves it on for the next, so a program that draws every frame turns it on once. No frame's time changes. Proved in the host tests alone; the LENOVO's count waits for a trial there.

**A timer whose work needs the big lock no longer waits for it in its interrupt, 1ed3f2ed4.** It tries 16 times, a millisecond apart. It then waited with interrupts off, as `bkl_enter` does for every caller, a thread too. Now a thread of its own, `kbkltimer`, waits with interrupts on (`bkl_enter_open`). The forced case holds the lock 60 ms at a time for 12 s beside three processors that compute, once on each kernel:

| The longest, in us | Before | After |
|---|---:|---:|
| Any interrupt | 52,353 | 484 |
| The timers of TCP | 52,343 | 17 |
| The loopback's | 44,810 | 2 |
| The watch over memory | 38,253 | 38 |

What it does not give: the thread spins while it waits, so a program that computes on that processor still stands as long, 53 to 56 ms before and 52 to 58 after. That ends when the work leaves the big lock.

**The end of a slice stays, and a switch no longer writes the timer for it, 7c5becf93.** Linux has no interrupt for it and ends a slice at a tick. The plan was to do the same if a thread that wakes waits no longer by it. It does wait longer:

| 4 processors, one boot each | As it was | No interrupt for the slice | Now | Linux 6.18.67, 1,000 ticks a second |
|---|---:|---:|---:|---:|
| Two processes pass a byte to and fro on one processor, us a round | 6.3 | 4.2 | 3.0 | 4.4 |
| A thread wakes beside one that computes: late by, us, 9 of 10 | 85 | 129 | 77 | 68 |
| The same, and it computes 2 ms itself | 80 | 3,959 | 76 | 702 |
| It wakes beside three that compute | 104 | 3,815 | 79 | 71 |
| The same, and it computes 2 ms itself | 4,076 | 6,707 | 3,946 | 1,707 |

So the interrupt stays. What cost was the write of the timer at every switch, which leaves a guest: the end of the slice moves on each time. The timer now stays at the earlier time, and its interrupt then finds nothing due and sets it anew, at most once for each slice. On the LENOVO the write leaves no guest, so expect less there; not measured.

The last row says nothing by itself: with a sleep of always 7.3 ms it depends on how the sleep falls among the slices, and a second boot of the same two kernels gave 6,095 and 4,756. With sleeps of 4.3 to 10.3 ms at random, twice each, it is 4,386 and 5,173 here, 5,848 and 5,829 on Linux.

### The sleeps without the big lock

Written on `later/sleeps-signals`, 219e1fc16, over `later/drm-queues` and the seventh system: 2c25907d2, 3723e79f2, a168b00f7 and f75063023, with the repair 74ed61a0d, its test and its assertion. It is a part of 94-9.4 and touches no write to a disk.

The timer of a sleep went off on time, but the thread had to take the big lock again before its call could return. So it waited for whoever held that lock, spinning. Now `nanosleep` and `clock_nanosleep` run without it, native and i386, and so do the read, the setting, the asking and the last close of a timer descriptor. Linux takes no lock of the whole kernel in any of them (`hrtimer_nanosleep`, `kernel/time/hrtimer.c`; `timerfd_read_iter`, `fs/timerfd.c`). A sleep on a clock of processor time still takes it, since that clock's process is found under it.

A guest of 4 processors, one boot each: a sleep of 1 ms while another processor holds the lock 60 ms at a time. All were measured over `later/drm-queues` but the read after, on `later/sleeps` itself. Late by, us:

| | Before, mean and longest | After, mean and longest |
|---|---:|---:|
| `nanosleep` | 59,358, 59,479 | 193, 23,845 |
| `clock_nanosleep` to a time | 59,355, 59,388 | 101, 261 |
| The read of a timer descriptor | 55,737, 55,824 | 77, 139 |
| A timed futex, without the lock for long | 52, 179 | 50, 203 |

A setting call beside that held lock takes 1 us in the mean and 3 at the longest; before, 25 and 47. An old setting is told once and never twice, in 300,000 settings by three threads.

**The first form could stop the whole machine.** `sleep_until` asked `signal_pending` without the big lock. With an ignored signal at the thread that call drops the signal, and the drop of a timer's signal takes `timer_lock` under `sig_lock`; a timer's post takes the two the other way round (`ptimer_post_due`), and only the big lock keeps them apart. The comment at `sig_lock` says so, and it was missed when the call left the lock. Loop m found it by reading and forced it: the guest stops within a second. Now a sleep looks at the thread's signal flag alone and judges a raised one under the big lock (74ed61a0d). The host test fails without that, and the lock checker states the order in `ptimer_rearm` and `ptimer_discard` (219e1fc16), where the first form panics at its first such signal. No test had an ignored signal of a timer beside a sleep, so none had seen it. No installed system had the fault.

With nobody at the lock the sleeps end some 100 us late on both kernels, 50 of them the slack that Linux gives too.

* **Where it shows:** only where somebody holds the big lock long. `wakelatmusl` with a computing and a calling thread on each processor has none of 384 waits more than 10 ms late, before and after; the longest is 8.68 and 4.16 ms. In November it had 158, the longest 80.92.
* **The few that were up to 24 ms late waited behind a kernel thread.** `kueventd` spins for the big lock on the processor where the sleeper woke, and a kernel thread is not preempted. With it kept on that processor 41 of 3,896 sleeps were over 5 ms late, the longest 24,121 us; with no kernel thread there, none of 4,736; let go again, none of 4,743 (`kernel-thread-pin.c`).
* **The answers stay,** over `later/drm-queues` but for the timer descriptor's: 18 rows of whole, cut, stopped, killed, absolute and refused sleeps, and the three i386 calls. On the lock checker's kernel the races of the sleeps, 78,689 wakes, and of a timer descriptor read by two threads, set, closed and made anew, 455,012 reads: none lost, early or doubled, and no report.
* **Not checked:** a desktop, the LENOVO and the suites.
* **What still takes the lock:** the making of a timer descriptor, all calls of the POSIX timers, `sigtimedwait`, `semtimedop`, and `restart_syscall`, so a sleep that goes on after a stop waits for the lock at its end.

## 3. One lock for every buffer of the graphics

**How a buffer gets its memory and its place, and who may submit.**

| | Ours, all under the GEM lock (`i915.h:32`) | Linux |
|---|---|---|
| Memory of a buffer | `i915_gem_execbuffer.c:1571`, a fault at `i915_gem_mman.c:153` | The buffer's own lock (`gem/i915_gem_pages.c:29`, `gem/i915_gem_mman.c:265`) |
| Its place in the address space | The same lock | The lock of that address space (`i915_vma.c:1524`) |
| A submission | The same lock from placement to the end (`i915_gem_execbuffer.c:1701`) | The locks of the buffers it names, in an order that cannot block for ever (`gem/i915_gem_execbuffer.c:996`), and the lock of its context's timeline (2512) |
| The display's hold on a picture | The same lock (`intel_plane.c:198`, `intel_display.c:294`) | The buffer's lock, then the address space's |

Every wait for the graphics lets the GEM lock go, and reclaim only tries it, so it cannot hang the machine.

**Why.** efaf4fc26 and 7cc2e2762 (12 November) took the driver out of the big lock and chose Linux's older form, `struct_mutex`, on purpose. Linux has since removed it.

**What it costs in the starts: nothing that shows.** Samples of 4 ms inside graphics calls, three starts each; Linux's column counts every `ioctl`, not the graphics' alone:

| | Calls | Rach2 | Linux |
|---|---:|---|---|
| Firefox | 923 to 954 | 8, 9, 4 | 16, 15, 14 |
| Chromium | 956 to 1,183 | 3, 2, 6 | 7, 7, 7 |
| Blender | 3,637 to 3,910 | 18, 12, 12 | 24, 19, 19 |
| Steam | 5,000 to 5,400 | 13, 15, 13 | 15, 13, 11 |

No wait for a graphics lock or fence shows in the records. **The browsers' gap is mostly there before the window is:** Firefox's window comes after 1.94 to 2.03 s against 1.44 to 1.52, Chromium's after 1.60 to 1.77 against 1.17 to 1.25. Chromium then draws within 0.015 s; Firefox needs 0.71 to 0.97 s against 0.63 to 0.68. Firefox's first thread is ready or running for 2.22 s against 1.79, and waits as long as on Linux.

**It is the kernel's work, by the processor's counters (`run.sh own` of [start-profile.md](../92-apps/start-profile.md))**. Firefox's own code takes 4.13 s on Rach2 and 4.10 on Linux, for as many instructions. The kernel takes 1.70 s against 1.11, with 2.7 times the instructions. The timer is some 0.1 s of these 0.6, by chapter 1; the rest is not yet divided. Rach2's figures there are of the kernel before today's repairs of the page faults.

**What else suffers, by reading and not measured.** While a game gets memory for a large texture, the compositor cannot place its next picture and no other program can submit. Two programs that draw can never prepare their work side by side.

**The cure.** (a) A buffer's memory under the buffer's own lock; this takes the longest work out of the GEM lock, and most of the gain is expected here, a guess. (b) A lock for each address space, for places and eviction. (c) Submissions lock the buffers they name in Linux's order with its way of backing off; ours has a plain mutex there now (`drm.h`, `struct dma_resv`). (d) A lock for each timeline. (e) The GEM lock goes. Steps a and b are useful alone; c and d belong together.

**What could break.** A buffer evicted while another submission uses it; two submissions that wait for each other; the reset after a hang. That is a wrong picture or a hung GPU, so each step needs a trial boot on the LENOVO. **Measure it first:** the frame times of one program while a second fills textures, ours against Linux. If they do not differ, this chapter waits behind the others.

## 4. One thread for pictures, probes and events of the display

**How a finished picture reaches the display.** If all is drawn when the compositor hands it over, the call does it itself. If not, or if it changes the mode without waiting, it goes to one thread, `kdrm`. Each round, that thread first runs the drivers' late work, a probe of a new cable among it, **under the big lock** (`drm_atomic.c`, `dev_work_run`), then reports the changes, and only then does the pictures (`drm_atomic_commit_work`).

**Why.** f805fc345 (10 November): the kernel has no queue for late work, so the one thread that was there took it all.

**Linux.** Separate queues for pictures, for changes of the mode, for cleaning up and for probes, the pictures' with high priority (`display/intel_display_driver.c:241-266`, `display/intel_display.c:7704`).

**What it costs in the starts:** nothing that shows. **What else suffers, by reading:** a picture that waits for its drawing stands still while a monitor is plugged in and read, or while another program holds the big lock and a probe waits for it.

**The cure.** After 1f: pictures in a queue of their own; then the probe out of the big lock, with step 9 of the big lock's plan. A second thread for the probes alone would do the first half at once, but **only makes the fault cheaper.** **What could break:** a probe that changes the outputs while a picture is on its way; Linux's order of the mode's locks covers it. **Proof:** a virtual monitor plugged in and out in a guest while a program draws; the longest gap between two pictures.

### What it gave

Written on `later/drm-queues`, over `later/timer-lists`: b811a9e6d and a7a3f8a5c. A picture waited for the big lock in three places. Two are gone, and the third concerns only the displays of a guest.

* **Behind the late works, in the one thread.** `kdrm` is gone. Each queued picture is a work of the queue `kdrm_flip`, whose threads run ahead of the programs, and each queued mode set one of `kdrm_modeset`, one after the other: Linux's two queues. The drivers' works and the events of the monitors are one work of the shared queue.
* **At the start of every call that hands over a picture,** only to ask whether the caller is the display's master. This one the reading had missed, and it touches every frame of a compositor. The device now keeps the number of the master's record beside the master, so the question reads two words and takes no lock. Linux takes a small lock of its own there (`drm_is_current_master`, `drm_auth.c`).
* **In the drivers of vkms, virtio-gpu and bochs,** whose display calls still need the big lock. The i915 and the loader's screen (`fbdrm`) do not.

`pictures.c` hands over pictures whose drawing ends 3 ms later, at 60 a second, on a guest with 4 processors. Both kernels are test kernels: vkms does without the big lock as the i915 does, and one thread holds the lock 60 ms at a time while 900 late works come due. 60 pictures, one boot each:

| | Before, 7c5becf93 | After |
|---|---:|---:|
| From picture to picture, ms, mean | 72.8 | 20.8 |
| Median | 66.7 | 16.7 |
| 9 of 10 | 116.7 | 33.3 |
| Longest | 133.3 | 66.7 |
| Pictures later than their frame | 60 | 9 |
| The call that hands one over, ms, mean and longest | 48.45, 59.9 | 0.03, 0.1 |

Alone, beside the late works without the held lock, and beside 12 threads that compute, both show a picture every 16.7 ms, but for one late picture of the old kernel beside the 12. So the gain is only where somebody holds the big lock long.

**Not explained: the 9 late pictures that are left.** The holder keeps its processor for the whole 60 ms, since a thread inside the kernel is not switched, so whatever was to run there next waits. That is by reading; no trace was taken.

**What stays: the probe of a monitor.** It holds the display's own lock, `mode_lock`, while it reads the monitor's data, and a picture needs that lock too. On Linux a picture of wlroots waits for a probe as well, since it names the connector and so takes `connection_mutex`. Only the master's own question probes, or a plug. No change is planned.

**The case that could break** is a call that waits, finds a queued picture before its own and finishes it itself, while that picture's work waits for the lock. The same program built with `-DRACE` makes it 300 times, every fifth with a mode set. On the lock checker's kernel, x86-64, once: 564 runs of a work found their picture finished by the call, all 300 records were freed once, the free memory stayed, and the checker reported nothing.

**Not checked:** i686 in a guest, a desktop, the i915 itself, a real monitor plugged in and out, and the suites. The host tests of the display pass.

## The same design as Linux's

* **The wait for the graphics:** a short look, 8 us at most, then a sleep that the interrupt ends (`i915_request.c:1701`; Linux 1901 to 2050). Ours lacks Linux's test in the short look for a signal or another thread that wants the processor. At 8 us that hardly matters.
* **The kind of memory a buffer gets:** single pages. Linux has no large ones on this graphics either (`gem/i915_gemfs.c`).

## Answers that differ from Linux's

From traces of one warm start each of Firefox (40,088 calls on Linux, 40,987 here) and Chromium (21,883 and 22,743) in guests. **None of them is seen to make a start slower.** Those that could cost time come first; what follows from each is by reading.

| Question | Ours | Linux | What follows |
|---|---|---|---|
| Random bytes without a call to the kernel | Not in our vDSO | `vdso.lds.S:33` | More calls: Firefox 2,210 against 1,719, Chromium 1,087 against 514. Under 1 ms, a guess |
| `TCP_NOTSENT_LOWAT` | ENOPROTOOPT, 127 times in Firefox | Accepted | Not the start: a browser cannot keep its queue in the socket short, so a new request waits behind old data |
| `/proc/self/smaps_rollup` | Missing | There | A program that wants the sum must read all of `smaps` |
| `cpu0/cpu_capacity` in `/sys` | Missing | There | None seen |
| `landlock_create_ruleset` | ENOSYS | There | **Chromium's sandbox has one wall less** |
| `prctl(PR_SET_PTRACER)` | EINVAL, 8 times | Accepted | A crash reporter may not be able to read the crashed program |
| `/proc/N/clear_refs`, `tty0/active` | Missing | There | None seen |
| `quotactl` | ENOSYS | ENOENT | None seen |
| `TCP_NODELAY` on a socket that is not TCP | ENOPROTOOPT | EOPNOTSUPP | None seen |
| `mkdir` in the read-only store | EACCES | EROFS | None seen |
| `PR_SET_MM` | EINVAL | EPERM | None seen |
| `fallocate` in one place | Works | EOPNOTSUPP | None; the guests' file systems differ |

The names of the machine under `/sys/devices/virtual/dmi/id` were missing in our guest too; whether the LENOVO has them is not known. VS Code and IDEA are read apart (#6906).

## The programs

`build.sh OUT SOURCE` links one with the tree's musl, and `guest.sh KERNEL PROGRAM OUT com1` or `none` runs it as process 1 of a guest with a serial port or without.

* `port-poll.c` counts the timer's interrupts over 4 s, idle and beside one busy thread. At ef0b3fc2b, 10d3c3fe2 with 455c4af5b, a guest without a port makes 94 and 1,207, one with a port 139 and 1,209.
* `idle-wakes.c` counts how often each thread ran and for how long, over 5 s each: idle, beside a listener for the network's changes and beside a program that sleeps 20 ms at a time; then it times a sleep of 500 ms, in the program and in one started for it. The count of the timers by function was in a throwaway kernel, in no commit.
* `sleepers.c` times a sleep of 200 us and a byte's way between two processors beside 0 to 3,000 threads asleep.
* `sleep-races.c` is the races of a deadline with a signal, a wake, a step of real time and the end of the process. The hold and the faults are in no commit: 80 us of spinning at the start of `sleep_timer_run`, and 20 us before the `schedule` of a sleep on real time (`sleep_until`).
* `sleep-held.c` times sleeps of 1 ms, alone and while the thread named `holdbkl` holds the big lock, on the test kernel that `look.c` needs. `sleep-answers.c` is each answer of the two calls, and `sleep-i386.c` those of the three i386 calls, by `int 0x80` and without a library; its first lines say how to build it.
* `timerfd-read.c` times the reads of a timer descriptor in the same way, counts that two readers and a poller take each expiration once, times the setting call, counts that each old setting is told once, and races the reads against settings, closes and new descriptors of the same number. All but the timed parts run on any kernel.
* `kernel-thread-pin.c` times sleeps on one processor beside the held lock with every kernel thread kept off it, and with one kept on it. It needs the same test kernel.
* `timer-races.c` is the races of a program's timers with a new setting, a close, an exec, a step of real time and the end of the process. The hold is 30 us of spinning at the start of `ktimer_run` and `alarm_run`, before the lock, in no commit. Three of its rows once counted a stall of the host as a fault ([eighth.md](eighth.md)).
* `timer-heap.c` times a sleep of 200 us and the settings beside 0 to 16,000 timer descriptors that wait for an hour.
* `wait-cost.c` is the price of a timeout that does not run out. Both threads run under `SCHED_FIFO`, so that each round has two sleeps.
* `services.c` goes through the services one stage at a time: an idle machine, 2 s of sound, the vblanks of two displays, POSIX timers and a reader of the kernel's log, with the rows of `bkl/tick` for each. Its guest has two processors, a second display (`rach2.vkms`) and an HD Audio codec that plays to nobody.
* `short-heap.c` is the kernel heap that runs short, on i686 with 2 GiB and a read-only ext2 disk that holds `holes`, a file of 133 GiB with nothing in it.
* `look.c` is the timers under the big lock while another processor holds it. It needs a test kernel, in no commit, in which `sched_yield` of the thread named `holdbkl` holds the lock for 60 ms.
* `pictures.c` times the pictures of vkms (`rach2.vkms` on the kernel's command line) whose drawing ends 3 ms after the call, alone, beside threads that compute and beside late works. With `-DRACE` it is the race of a call that finishes a queued picture. It needs the kernel's headers for programs (`-D__linux__ -idirafter` a directory with `drm`, `linux`, `asm` and `asm-generic`), and for its last part a test kernel, in no commit, in which vkms's flags have `DRIVER_KMS_UNLOCKED` and `sched_yield` of the thread named `holdbkl` holds the big lock for 60 ms.
* `slice.c` times a switch between two processes on one processor, and how late a thread wakes beside one or three that compute, after a sleep of 7.3 ms or of a random length.
* `late.c` is the sleep beside a boot processor that stands. It needs a test kernel in which the tick of the thread named `stand` spins for a second, once, with interrupts off.
* `lock-loads/` holds the guest of the lock checker's run. `guest.py KERNEL PROGRAMS LOG LOADS` boots a kernel of `make ARCH=x86_64 rach2-lockdep`; `init.c` runs the loads and prints the checker's state after each, and `merge.py LOG...` joins the orders of several guests in one graph and looks for a cycle. `netusb.c` talks TCP over three network cards and reads a USB stick that the host takes away and gives back. The other loads are `missing-pages.c` and `heap-cross.c` of `92-apps/start-faults/` on `task/6898`, `race.c`, `protect.c` and `short.c` of `92-apps/open-start/` on `task/6899`, each linked with `wraps.c` and `-Wl,--wrap=mount -Wl,--wrap=reboot`, and `swapvmamusl`.

The checker's run on f35a12855 on x86-64, each load once in five guests: 127 classes, 355 orders, no cycle, and one report, `sleeping lock bcache_wb ... with interrupts off`, when the stick is pulled, which `later/usb-gone` cures. It did not cover writes to the stick, i686, the LENOVO's own drivers or a desktop.
