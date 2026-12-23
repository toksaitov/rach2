# What one operation costs, beside Linux

The kernel's instructions and cycles for one fault, switch, open or thread, on Rach2 and on Linux 6.18.67 in the same guest, and what was repaired by them. Written on 23 and 24 December 2026 for IDEA's start (#6918), where our kernel ran a third more instructions than Linux's and nobody knew for what. The code is on `later/idea-start`, ten commits over 219e1fc16 of the ninth system up to c422971a4. The first eight, to c4d24dd23, are in the ninth and have run on the LENOVO. No suite has run on them. The programs are in `operations/`.

* **Path walks, switches and the fault that maps 16 pages of a file** are where we need the most more. The walks are in [names.md](names.md) and the switches in [run-queues.md](run-queues.md).
* **A clock reading takes no shared lock where the processors' counters agree.** They did not agree in our guests, although KVM says so, and the first form of the repair let the kernel's clock run back there.
* **The end of a thread or process costs some 50 us less,** since its record waits for the next tick as Linux's does.
* **IDEA starts on the LENOVO as fast as on Linux** with the first eight commits: 9.06 s against 9.01, the mean of eight starts each, whose errors are 0.10 and 0.12 s. The program needs the same time on both. The kernel took 5.09 thousand million cycles a start before and 4.17 after, on Linux 4.00. With the last two commits it is 8.93 s, error 0.05.
* **Firefox starts faster than on Linux, 2.38 s against 2.49, and Chromium in 1.41 s against 1.35,** less apart than Linux's own three starts of it.

## The table

One processor in a guest of 6 GiB, counted by the processor itself, one run of each. Ours is dcde799f9. Linux's cycles are its own with whatever its entry does for safety, so the instructions compare better than the cycles.

| | Ours, instructions | Linux | Ours, cycles | Linux |
|---|---:|---:|---:|---:|
| `getppid` | 388 | 343 | 160 | 1,378 |
| Fault on a new page, written | 2,986 | 3,545 | 2,752 | 6,245 |
| Fault on a new page, read | 2,918 | 1,566 | 3,560 | 2,834 |
| Fault that maps 16 pages of a file, c422971a4 | 11,100 | 1,278 | 5,580 | 1,583 |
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
| The same pages taken through every other step in one run | 032c34cb2, c422971a4 | 13,780 | 11,100 | 1,270 |
| The end of a thread, four processors, us | dcde799f9 | 63 to 75 | 16 to 19 | 26 to 29 |
| The same, `vfork` | | 72 | 19 to 23 | 21 to 25 |
| The same, `fork` | | 111 to 118 | 75 to 80 | 88 to 104 |
| An `fsync` of a directory with 150,000 files in the name cache, two processors, ms | 7ef25dccf | 39.4 | 0.4 | |
| The first store to a page after a fork whose child has gone, three other threads running, us | 86c2d5831 | 18.5 | 0.4 | |

c4d24dd23 is a repair on the way: the boot's check of the tick counted five halts, which five other interrupts can end between two ticks.

**In a whole start in a guest none of this shows.** Two rounds of three warm starts each gave 4.30 and 3.87 thousand million cycles of the kernel before and 4.04 and 3.96 after: the rounds of one kernel differ more than the kernels do.

**The 16-page fault is still nine times Linux's in instructions and three and a half times in cycles.** 032c34cb2 finds the file's record in the cache once for the run, moves pages that lie side by side in the order of use together, takes the two references of each page in one step, and looks up the leaves of the file's table and the history of evictions once for each row of pages. Some 500 instructions for each page are left, where Linux takes 80. Two things are left to Linux:

* It keeps no record of each mapping of a file's page, but finds them through the file's regions. Our records cost 30 ms of processor time in a start of IDEA on the LENOVO when they are made and 20 when they go.
* It puts a table's nodes of 64 pages in small blocks. Our leaf of 1,024 pages takes three pages of the heap in a row for a file of any size, 14 ms a start. A smaller leaf needs a table of more levels, since a file in memory may have 16 TiB.

`operations/runfault.c` proves the run: windows of a file mapped and compared by three threads beside truncations and anonymous memory, the count of resident pages, and the frames that come back. It passes on both architectures and on the lock checker's kernel, and it fails on a kernel that takes one reference too few, which stops, and on one that takes one too many, which loses 10 MiB.

**The end of a thread.** `proc_ref_put` freed the record by `call_rcu_hurry`, which wakes the thread of the grace periods at once, by an interrupt to another processor, for every record. It was kept when `call_rcu` was changed to wait for the tick, because `cowregrant` read the record of a dead process as a leak. That test waits until `RcuPending` is 0 since 958d3c4ad, as `ofdprobe` does. The other tests that fork and read the memory in use allow for a fall only, and a record that comes back late cannot cause one that counts.

**A sync visited every file in memory.** Before and after a write of the whole device ext2 looks for the files that have blocks listed for their own `fsync`. It walked the records of all files the name cache keeps, twice, with interrupts off. The ninth first kept 262,144 names in place of 65,536, and a sync then held the big lock 4 to 6 times as long: some 95 ms in place of 20 in a start of VS Code on the LENOVO. The ninth has the old number again. `later/sync-marked` 7ef25dccf keeps a list of the files that have something listed and walks that alone, so that the number may rise. It changes nothing in what is written, or in which order.

**A store after a fork interrupted the other processors for nothing.** A fork makes the parent's pages read-only. When the child has gone, the parent's next store to a page only makes the page writable where it is (`cow_fault`). It then had every processor that runs a thread of the program drop the page's translation. Linux has none do so (`wp_page_reuse`, `mm/memory.c`; `ptep_set_access_flags`, `arch/x86/mm/pgtable.c`): a processor that still has the page read-only faults at its next store, which drops the translation, and finds the page writable. `later/keep-no-flush` 86c2d5831 does the same. In a guest about half of the 375 to 430 such interrupts of a warm start of Chromium were of this kind. An interrupt costs far more in a guest than on the LENOVO, where all of them came to some 10 ms of processor time a start.

## The order of the clock

**The fault, mine.** fede605bb took the clock's floor away wherever the vDSO's clock said that it was in order, which in a guest it takes from a bit of KVM's. The kernel's clock then ran back 38,864 times in 5 s between the processors of a guest on the testing PC. Its counters differ by up to half a microsecond, and its own Linux gives programs a clock that runs back as much. 4ca5040ba keeps the floor in every guest: `tsc_in_order` asks for a machine of its own, a measured rate and counters that the boot found in step. So fede605bb is never to be taken alone.

`operations/back.c` shows it: four threads read the clock in turn under one lock, by the system call, by the vDSO and by the counter itself, and count the readings that are below the one before. In a guest on dcde799f9 the counter ran back 17 times in 3 s and the system call never. On the LENOVO all three must be 0, or the three commits must not go there.

## What stands in the way of measuring

* **The host takes the processors away.** One interrupt that ends a slice took 191 ms in one guest, 40 times the longest of the others. It did not come again. A throwaway kernel then printed the time and KVM's count of stolen time for each such interrupt over 0.5 ms, in four guests, one of them beside a busy process of the host on each processor: of 23 the longest took 8.1 ms, and at most 0.22 ms of any was not stolen. So those were the host's, and that one probably too.
* **A sampler by NMI stretches what it samples.** In a guest the waits for spinlocks were ten times those without it. For exact counts inside one function the plugin is better.
* **A read of the sampler's table holds the big lock** for up to 0.8 s, so the script reads it once, after the start.
* **A profile by the clock's interrupt does not compare** between the two systems, since code with interrupts off holds the interrupt back.

## IDEA on the LENOVO

Warm starts with no profile, the mean of eight for each system, seconds of processor time unless said. The ninth is f537f8d4c, first alone and then with `later/idea-start` c4d24dd23. Linux is 6.18.67 over the same programs. The records are of 23 December, 22:40 to 24 December, 00:24.

| | The eighth | The ninth | The ninth with this branch | Linux |
|---|---:|---:|---:|---:|
| The window, s | 9.03 | 9.16 | 9.06 | 9.01 |
| Its error, s | 0.08 | 0.09 | 0.10 | 0.12 |
| The program | 31.0 | 31.6 | 31.7 | 31.6 |
| The kernel with its interrupts | 2.8 | 2.8 | 2.3 | 2.0 |
| The kernel, thousand million cycles | 4.81 | 5.09 | 4.17 | 4.00 |
| The kernel, thousand million instructions | 2.72 | 2.94 | 2.18 | 1.80 |
| The timer's interrupts, ms | 415 | 445 | 262 | |
| Their scheduler's step, ms | 188 | 201 | 68 | |
| The same, us each | 21.4 | 22.5 | 7.6 | |

* **The cycles and instructions are the surest rows,** since the processor counts them, over four starts each. The seconds of ours come from the tick, which books its own interrupts to the program; they are moved to the kernel here.
* **The two rows of the card are explained.** The program's 0.9 s was half Linux's interrupts, which it books apart, and half the cost of our profile. The kernel's was the waits of the ticks for each other, the clock's shared lock, the hurried end of records, and what [switch.md](switch.md) found: a futex wait and a switch read the HPET.
* **What is left by the stacks,** the ninth without this branch against Linux: kernel threads and switches 0.59 s against 0.29, futexes 0.29 against 0.16, `open` and its kin 0.32 against 0.20, page faults 0.73 against 0.66. With this branch up to c422971a4 the kernel takes 2.14 s in all by the stacks, where Linux takes 2.34: page faults 0.68 against 0.66, futexes 0.25 against 0.17.

The starts of the seventh that gave the card its 9.20 to 9.65 s were profiled, and so were Linux's 8.9 s, but the profile costs us some 0.4 s and Linux next to nothing.

**The processor runs at 1.8 GHz, not at its nominal 1.9, and Linux asks for no more.** In all 16 starts with counters it made 18 cycles where the nominal rate gives 19. Its registers, read by `operations/rates.py`, say why: the firmware asks for 18 (`PERF_CTL`), and nothing limits it. Our kernel never sets the rate. Linux's `intel_pstate` takes the activation ratio of turbo as the highest one when it is one below the nominal ratio, and here they are 18 and 19 (`core_get_max_pstate`, `drivers/cpufreq/intel_pstate.c:2219`). The firmware has turbo off (`MISC_ENABLE` bit 38), so the policy's limit is that ratio (`intel_pstate_update_perf_limits`). So the rate explains nothing of the gap. Our `cpuinfo_max_freq` says 1.9 GHz, where Linux by the same rule would say 1.8.

**The scheduler's step of a tick waits for the other three.** It takes 21.4 us each time on the eighth, 188 ms of a start, where the end of a slice, which does the second half of the same work, takes 4.9 us. By the stacks two thirds of it are waits for `sched_lock`: all four processors take their tick at the same moment, and each holds the lock twice. With the ticks 125 us apart (0ab0f0c47) it takes 7.6 us.

## Firefox and Chromium on the LENOVO

Warm starts to the drawn window, on `k-d9984becce43` of c422971a4, 24 December, 01:16 to 01:25: four with the profile and cache on the disk and four with them on a tmpfs, in turn (`run.sh profiles`). Linux, three starts, keeps all files in memory. Means, in seconds; the last two rows are for all four processors together, and the first of them has the interrupts in it on both systems.

| | Firefox, disk | Memory | Linux | Chromium, disk | Memory | Linux |
|---|---:|---:|---:|---:|---:|---:|
| Drawn | 2.38 | 2.39 | 2.49 | 1.41 | 1.40 | 1.35 |
| From | 2.32 | 2.35 | 2.46 | 1.38 | 1.37 | 1.32 |
| To | 2.43 | 2.42 | 2.54 | 1.47 | 1.44 | 1.42 |
| Busy | 4.63 | 4.66 | 5.04 | 3.46 | 3.42 | 3.35 |
| Idle | 4.70 | 4.72 | 4.70 | 2.22 | 2.18 | 2.10 |

* **The disk makes no difference.** On the disk some thread of Chromium waits for it for 27 ms of a start, and in memory for none, but nothing that the window needs waits with it.
* **Firefox's lead is sure, Chromium's lag is not.** Over the eight starts of ours and the three of Linux Firefox is 0.11 s faster, with an error of 0.03, and Chromium 0.05 s slower, with an error of 0.03 too.
* **The split into programs and kernel is left out,** since our tick books most of its interrupts to the program and Linux books them apart.
* **Chromium's own code costs the same on both,** by the processor's counts of six warm starts of each in a guest: 2.56 thousand million cycles on ours and 2.66 on Linux, with the same instructions. The misses of the address translations and of the second cache differ by less than a tenth, one higher and the others lower.

## The programs

* `kcost FILE [OPERATION [TIMES]]` makes the table. It needs a file of 80 MiB, and root and `/dev/cpu/N/msr` on an AMD processor for the counts; without them it gives the time alone. Built with `gcc -O2 -static -pthread`, it runs on both systems.
* `back` is the test of the clock's order, 9 s, no root.
* `runfault SECONDS` tests the pages a fault maps around its own, on an empty ext2 disk `/dev/disk0` or in the directory `$D`.
* `reuse` times the first store to a page after a fork and checks that the other threads' stores through old translations arrive.
* `syncwalk FILES` times the `fsync` of a directory with that many files made, on an empty ext2 disk `/dev/disk0`.
* `rates.py` prints the rate of each processor of a Haswell and the registers that set or limit it. It writes none.
* `inside.c` is a QEMU plugin that counts what the kernel runs between the entry of one function and its return, and `inside.py` sums it by function. A run takes seconds and gives exact numbers. It is built with `gcc -O2 -shared -fPIC` against `qemu-plugin.h` of QEMU 11.1 and GLib's headers, and runs under `-accel tcg -smp 1`.
