# What one operation costs, beside Linux

The kernel's instructions and cycles for one fault, switch, open or thread, on Rach2 and on Linux 6.18.67 in the same guest, and what was repaired by them. Written on 23 December 2026 for IDEA's start (#6918), where our kernel ran a third more instructions than Linux's and nobody knew for what. The code is on `later/idea-start`, eight commits over 219e1fc16 of the ninth system up to c4d24dd23. It is not installed, no suite has run on it, and it has not run on the LENOVO. The programs are in `operations/`.

* **Path walks, switches and the fault that maps 16 pages of a file** are where we need the most more. The walks are in [names.md](names.md) and the switches in [run-queues.md](run-queues.md).
* **A clock reading takes no shared lock where the processors' counters agree.** They did not agree in our guests, although KVM says so, and the first form of the repair let the kernel's clock run back there.
* **The end of a thread or process costs some 50 us less,** since its record waits for the next tick as Linux's does.
* **IDEA's program needs the same time on both systems.** The rest of the gap, 1.0 s of processor time a start on the LENOVO, is the kernel's.

## The table

One processor in a guest of 6 GiB, counted by the processor itself, one run of each. Ours is dcde799f9. Linux's cycles are its own with whatever its entry does for safety, so the instructions compare better than the cycles.

| | Ours, instructions | Linux | Ours, cycles | Linux |
|---|---:|---:|---:|---:|
| `getppid` | 388 | 343 | 160 | 1,378 |
| Fault on a new page, written | 2,986 | 3,545 | 2,752 | 6,245 |
| Fault on a new page, read | 2,918 | 1,566 | 3,560 | 2,834 |
| Fault that maps 16 pages of a file | 13,695 | 1,278 | 7,780 | 1,583 |
| Fault that copies a page of a file | 3,986 | 3,943 | 4,416 | 8,318 |
| Unmap of a page | 768 | 1,181 | 296 | 787 |
| `mmap` and `munmap` | 3,340 | 10,149 | 1,052 | 13,030 |
| `mprotect` | 2,495 | 5,961 | 834 | 7,929 |
| `open` and `close` | 15,804 | 8,423 | 5,361 | 12,007 |
| `stat` | 11,520 | 5,986 | 2,992 | 6,511 |
| `fstat` | 1,043 | 1,137 | 400 | 2,448 |
| `access` of a missing file | 2,941 | 4,560 | 807 | 8,252 |
| `readlink` of `/proc/self/exe` | 22,282 | 7,834 | 8,467 | 10,944 |
| `readlink` of what is no link | 11,119 | 5,093 | 2,753 | 5,292 |
| `pread` of 4 KiB | 1,679 | 1,387 | 868 | 2,681 |
| `pread` of 64 KiB | 16,860 | 5,656 | 10,480 | 10,893 |
| Futex wait that is refused | 1,850 | 797 | 640 | 1,750 |
| Two switches, by `sched_yield` | 14,640 | 6,045 | 6,916 | 11,345 |
| Futex round of two threads | 23,506 | 9,450 | 11,281 | 17,060 |
| Thread made and joined | 72,094 | 40,390 | 44,796 | 70,162 |
| `vfork`, exit, wait | 59,257 | 46,109 | 49,166 | 74,510 |
| `fork`, exit, wait | 731,030 | 388,512 | 304,477 | 418,839 |

A read of a new page gives our program a page of its own at once, where Linux maps its page of zeros; the write that follows is then free here and a second fault there.

**In a start of IDEA** we run 540 to 640 million instructions more than Linux. By the table and the start's counts the path walks are some 230 million of them, the switches and futexes some 130, and the 16-page faults some 115 before their repair. The number of those faults is an estimate, and the rest is not found.

## What was repaired

| | Commit | Before | After | Linux |
|---|---|---:|---:|---:|
| Each processor's tick comes 125 us after the last one's, so that they do not all wait for the run queues' lock at once: cycles of one tick | fed0edeac, 0ab0f0c47 | 61,359 to 67,889 | 34,783 to 39,242 | |
| The clock without its shared lock, and read once for each hold of the run queues' lock: two switches, instructions | fede605bb, 34aca0193, 4ca5040ba | 17,056 | 14,635 | 6,053 |
| The same, a futex round | | 26,110 | 23,515 | 9,459 |
| The 16 pages of a fault joined to the file's in one run, instructions | 29fad22e7 | 16,450 | 13,660 | 1,270 |
| The end of a thread, four processors, us | dcde799f9 | 63 to 75 | 16 to 19 | 26 to 29 |
| The same, `vfork` | | 72 | 19 to 23 | 21 to 25 |
| The same, `fork` | | 111 to 118 | 75 to 80 | 88 to 104 |

c4d24dd23 is a repair on the way: the boot's check of the tick counted five halts, which five other interrupts can end between two ticks.

**In a whole start in a guest none of this shows.** Two rounds of three warm starts each gave 4.30 and 3.87 thousand million cycles of the kernel before and 4.04 and 3.96 after: the rounds of one kernel differ more than the kernels do.

**The 16-page fault is still ten times Linux's.** The plugin below gives some 710 instructions for each page, in many small steps: the page's count, the record of its mapping, the group's charge, the list for reclaim. Linux does each once for a folio, a run of pages that lie together in memory. On the LENOVO the mapping of the pages around a fault (`share_around`) took 114 ms of processor time in a start of IDEA before 29fad22e7, by its stacks, so Linux's way is worth up to some 80 ms there.

**The end of a thread.** `proc_ref_put` freed the record by `call_rcu_hurry`, which wakes the thread of the grace periods at once, by an interrupt to another processor, for every record. It was kept when `call_rcu` was changed to wait for the tick, because `cowregrant` read the record of a dead process as a leak. That test waits until `RcuPending` is 0 since 958d3c4ad, as `ofdprobe` does. The other tests that fork and read the memory in use allow for a fall only, and a record that comes back late cannot cause one that counts.

## The order of the clock

**The fault, mine.** fede605bb took the clock's floor away wherever the vDSO's clock said that it was in order, which in a guest it takes from a bit of KVM's. The kernel's clock then ran back 38,864 times in 5 s between the processors of a guest on the testing PC. Its counters differ by up to half a microsecond, and its own Linux gives programs a clock that runs back as much. 4ca5040ba keeps the floor in every guest: `tsc_in_order` asks for a machine of its own, a measured rate and counters that the boot found in step. So fede605bb is never to be taken alone.

`operations/back.c` shows it: four threads read the clock in turn under one lock, by the system call, by the vDSO and by the counter itself, and count the readings that are below the one before. In a guest on dcde799f9 the counter ran back 17 times in 3 s and the system call never. On the LENOVO all three must be 0, or the three commits must not go there.

## What stands in the way of measuring

* **The host takes the processors away.** One interrupt that ends a slice took 191 ms in one guest, 40 times the longest of the others. It did not come again. A throwaway kernel then printed the time and KVM's count of stolen time for each such interrupt over 0.5 ms, in four guests, one of them beside a busy process of the host on each processor: of 23 the longest took 8.1 ms, and at most 0.22 ms of any was not stolen. So those were the host's, and that one probably too.
* **A sampler by NMI stretches what it samples.** In a guest the waits for spinlocks were ten times those without it. For exact counts inside one function the plugin is better.
* **A read of the sampler's table holds the big lock** for up to 0.8 s, so the script reads it once, after the start.
* **A profile by the clock's interrupt does not compare** between the two systems, since code with interrupts off holds the interrupt back.

## IDEA on the LENOVO

Seconds of processor time, warm, with no profile: the eighth system, the mean of eight starts, and Linux 6.18.67 over the same programs, one start.

| | The eighth | Linux |
|---|---:|---:|
| The program | 31.0 | 31.2 |
| The kernel with its interrupts | 2.8 | 1.6 |
| The window, s | 9.03 | 8.86 |

Our count of the program has some 0.4 s of interrupts in it, which are moved to the kernel here. The starts of the seventh that gave the card its 9.20 to 9.65 s were profiled, and so were Linux's 8.9 s, but the profile costs us some 0.4 s and Linux next to nothing.

**The processor runs at 1.8 GHz, not at its nominal 1.9, and Linux asks for no more.** In all 16 starts with counters it made 18 cycles where the nominal rate gives 19. Its registers, read by `operations/rates.py`, say why: the firmware asks for 18 (`PERF_CTL`), and nothing limits it. Our kernel never sets the rate. Linux's `intel_pstate` takes the activation ratio of turbo as the highest one when it is one below the nominal ratio, and here they are 18 and 19 (`core_get_max_pstate`, `drivers/cpufreq/intel_pstate.c:2219`). The firmware has turbo off (`MISC_ENABLE` bit 38), so the policy's limit is that ratio (`intel_pstate_update_perf_limits`). So the rate explains nothing of the gap. Our `cpuinfo_max_freq` says 1.9 GHz, where Linux by the same rule would say 1.8.

**The kernel's time by its stacks,** the ninth system, three starts, the sampler's own cost included: page faults 0.73 s, the timer's interrupts 0.47 s with 0.16 s of waits for spinlocks, `open` and its kin 0.32 s, futexes 0.29 s.

**The scheduler's step of a tick waits for the other three.** It takes 21.4 us each time on the eighth, 188 ms of a start, where the end of a slice, which does the second half of the same work, takes 4.9 us. By the stacks two thirds of it are waits for `sched_lock`: all four processors take their tick at the same moment, and each holds the lock twice. The ticks 125 us apart (0ab0f0c47) are meant for that. What they give on the LENOVO is not measured yet.

## The programs

* `kcost FILE [OPERATION [TIMES]]` makes the table. It needs a file of 80 MiB, and root and `/dev/cpu/N/msr` on an AMD processor for the counts; without them it gives the time alone. Built with `gcc -O2 -static -pthread`, it runs on both systems.
* `back` is the test of the clock's order, 9 s, no root.
* `rates.py` prints the rate of each processor of a Haswell and the registers that set or limit it. It writes none.
* `inside.c` is a QEMU plugin that counts what the kernel runs between the entry of one function and its return, and `inside.py` sums it by function. A run takes seconds and gives exact numbers. It is built with `gcc -O2 -shared -fPIC` against `qemu-plugin.h` of QEMU 11.1 and GLib's headers, and runs under `-accel tcg -smp 1`.
