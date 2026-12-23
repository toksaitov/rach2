# The life of a short process

Task 6884 follows the warm Steam starts measured on the Lenovo in [#6858](https://github.com/toksaitov/rach2/issues/6858). The helpers' reported 5.8 s in the kernel on the joined kernel, against 1.4 s on Linux, includes all the work done by the helpers. Starting and ending an address space is only a part of that work.

## The helpers

The retained records under `build/runs/start-1223/results` have two views of a process. The `waits.mains` table counts samples of the main thread every 10 ms, and the `waits.line` table gives each batch of samples and the slower reading of the command and its CPU times. The `processes` list is taken after the picture has settled. A process sampled in the first table and absent from the last is a short-lived process for this count. Sampling can miss a process that starts and ends between readings. The picture's drawn time is chosen from earlier pictures, so disappearance by the final process list does not itself give an exact exit at the drawn time. Linux's records lack the batch times but have the main-thread samples.

| Kernel | Warm starts | Observed short-lived processes, by start |
| --- | --- | --- |
| Installed | 1, 2, 3 of first run | 133, 123, 124 |
| Joined | 1, 2, 3 of first run | 126, 113, 121 |
| Joined | 1, 2, 3 of second run | 127, 118, 124 |
| Installed | 1, 2, 3 of second run | 133, 118, 130 |
| Linux | 1, 2, 3 | 91, 86, 97 |

[The per-process rows](short-processes/helpers.tsv) give the last sampled command name, the sum of its main-thread samples in seconds, and, where retained, the span between the first and last batches that saw it. A 0.01 s observation may be a much shorter lifetime. A span of zero means one batch. A dash means that the batch times were not saved. The kernel truncates a command name to 15 characters; in particular the i386 and x86-64 GNU library helpers have truncated names. The slower command records identify the sampled long-lived members of both groups as `capsule-capture-libs`. The test wrapper's store name has been replaced with its program name.

In the first joined warm start, the 126 observed helpers comprise 35 i386 and 29 x86-64 library helpers, seven `srt-bwrap`, six `sh`, four each of `rach2-steam-check`, `dirname` and `pressure-vessel`, and the other names in the rows. The longest sampled times were 1.21 and 0.83 s in `steam`, 0.57 s in an i386 library helper, 0.39 s in an x86-64 library helper, 0.24 s in `ldconfig` and 0.13 s in `steamsysinfo`. Most helpers had one or two samples. The first joined warm run's count of native-number `execve` was 261 and of `clone` was 287. These are machine-wide call-number counts, including compatibility calls with overlapping numbers, and include threads, failed calls and other activity. They give a working scale of about three hundred creations for this experiment. The actual number of processes and the exact birth and exit times require a separate event trace; the sampling records alone cannot give them. Such a trace was requested on #6858.

## The paired guests

The testing host ran one QEMU/KVM guest at a time, with `-cpu host`, 2 GiB of memory, the same CPU affinity (12-19) and one or four virtual processors. Linux was NixOS's Linux 6.18.67, with the same kernel and initrd as [the one-call study](one-call.md). Rach2 was the head `b349735061` of `later/volume-study` (kernel source `96b352961bac`, with `rach2.cycleaccount`). The task branch takes that head as the worker loop instructs. The original study point `95ec8b117` precedes the relative-open and absolute-open repairs and namespace lock count changes; those are included here. The guest disk is a 64 MiB ext2 partition in a disposable overlay, mounted by ext4 in Linux. The init mounts a tmpfs, binds the ext2 directory containing the executables below it, then changes root to the tmpfs. No desktop or application service runs. Both kernels boot the same static musl init. The guest powers off after the rows.

The static executable uses the same musl as the init. The dynamic executable uses the testing host's glibc and thirty small libraries with distinct sonames. Both execute the same [child](short-processes/child.c), which sends a monotonic timestamp from `main` to its parent and returns. The library contents are the same empty function, one per library. The linker uses `--no-as-needed` to retain the thirty dependencies and the C library, `--dynamic-linker=/disk/lib/ld-linux-x86-64.so.2` and `-rpath /disk/lib`; the loader and libc are copied into that directory on the disk. The dummy libraries were built with `gcc -shared -fPIC -Wl,-soname,liblifeN.so`. The two static programs were cross-linked against the staged musl's `crt1.o`, `crti.o`, `libc.a`, `libgcc` and `crtn.o`. The [init](short-processes/life.c) warms each executable ten times, then runs it a thousand times with fork and with vfork. Each call's parent reads the child's timestamp and reaps it with `wait4`. The parent measures the time before creation to its return, to the child's `main`, and from `main` to the completed reap. The create-return and main intervals overlap, especially on four processors. The parent's return from vfork includes waiting for the child's exec; it may even run after the child has reached main.

The first round was Linux one and four processors, then Rach2 one and four. The second round reversed the kernel order at each processor count and added the page measurements below. The third round ran Linux then Rach2 at each processor count and used an allocated file for the fault measurements. Host one-minute load ranged from 48.19 to 66.83 during these rounds. The host was busy, so the ranges are retained. The wall times include scheduling and user work. [The complete lifetime rows](short-processes/lifetimes.tsv) also give the reaped children's CPU time and fault counts, which are accounted differently by the two kernels. Each guest printed `LIFE DONE` and powered off.

| Program | Create | CPUs | Rach2 us per lifetime, three turns | Linux us per lifetime, three turns |
| --- | --- | ---: | ---: | ---: |
| Static | fork | 1 | 89.9, 57.6, 57.2 | 139.7, 102.1, 135.8 |
| Static | vfork | 1 | 79.7, 47.3, 57.7 | 106.2, 84.3, 71.0 |
| Dynamic | fork | 1 | 1177.5, 1179.8, 1229.7 | 1877.4, 1970.1, 2035.9 |
| Dynamic | vfork | 1 | 1486.0, 1248.9, 1218.2 | 1787.8, 1848.3, 1912.5 |
| Static | fork | 4 | 280.7, 221.8, 103.9 | 325.2, 269.5, 236.2 |
| Static | vfork | 4 | 139.0, 189.5, 97.9 | 248.9, 196.7, 182.4 |
| Dynamic | fork | 4 | 1189.1, 1403.8, 1317.0 | 2148.8, 2045.0, 1989.7 |
| Dynamic | vfork | 4 | 1094.4, 1378.5, 1293.3 | 1926.0, 2013.7, 1979.1 |

Every whole-lifetime row was shorter on Rach2. The dynamic child counted about 247 to 248 minor faults per fork and 245 to 246 per vfork on Rach2; Linux counted 254 to 255 and 251 respectively. The ten warmups include disk reads, and all the measured child rows had zero major faults.

### The calls

The Rach2 init reads `bkl/calls` immediately before and after each thousand children. The Linux measurements come from separate boots which enable the function profiler over the same thousand-child loops. Its results include instrumentation time, and a function's time can include a wait; the inclusive values may overlap. `do_exit` never returns, so the Linux profiler counts entries without giving its duration. `exit_files` and `release_task` give two parts of exit and reaping, and the wall interval from the child reaching main until the parent has reaped it gives the complete end of the life. The Rach2 exit-group row counts its holds but has no call return. Its page-fault row likewise gives entries and time holding the big lock, without whole fault elapsed time. The calls and function totals for all four rows on each processor count are in [stages.tsv](short-processes/stages.tsv).

The following are aggregate microseconds divided by one thousand dynamic children created with fork. The `openat` row is the loader's 34 opens per child; the exec interval includes exec's own opens. The `mmap` and `mprotect` rows have 132 and 33 calls per child respectively.

| Stage | Rach2 1 CPU | Linux 1 CPU | Rach2 4 CPUs | Linux 4 CPUs |
| --- | ---: | ---: | ---: | ---: |
| fork / kernel_clone | 12.7 | 31.9 | 43.4 | 82.0 |
| execve | 40.8 | 85.2 | 42.4 | 102.5 |
| openat | 64.2 | 84.3 | 49.2 | 82.7 |
| mmap | 123.8 | 475.5 | 93.4 | 466.0 |
| mprotect | 22.5 | 104.2 | 21.1 | 97.1 |
| wait4 (includes sleeping) | 83.0 | 64.7 | 176.5 | 170.5 |
| Exit group, big lock held | 101.1 | | 111.9 | |
| Main to completed reap, first unprofiled turn | 150.6 | 182.7 | 259.8 | 330.9 |
| Main to completed reap, second unprofiled turn | 152.0 | 191.4 | 342.2 | 283.5 |

The difference in `wait4` elapsed time includes the child's work while its parent is asleep. The single-processor Rach2 dynamic fork row held the big lock for 11.7 us per wait. Linux's whole wait was 64.7 us. In the four-processor row Rach2 held it for 61.3 us and waited for it for 11.5 us per reap. The direct after-main measurements include both the child's exit and the parent's pipe read, close and reap. In the Linux four-processor dynamic fork row `exit_files` and `release_task` account for 1.2 and 3.7 us per process. They are parts of its end and cannot establish a comparison of whole exit groups.

### Page faults

The third boot on each kernel warms a file of 64 allocated pages on ext2 and then makes a private writable mapping of it a thousand times. It first reads one byte per page, then changes one byte per page to force private copies. Finally it replaces the mapping with an anonymous one and writes the same offsets to force zeroed pages. The second round used a zero-filled file which the image builder stored as a sparse file (zero allocated blocks). Its fault rows are retained in the TSV, and the table uses the repeat with 64 data blocks and one indirect block, as read by debugfs. Timed intervals contain the accesses only; the fault counts come from `getrusage` around them. The warmed file has no major faults. The loader's exact mix of faults is not classified on Rach2 by `bkl/calls`; these rows force each kind separately. Linux's profiler counts the mapping of file pages, write-protection and anonymous functions separately within the dynamic loader, as the stage rows show.

| Fault kind | Rach2 1 CPU ns/page | Linux 1 CPU ns/page | Rach2 4 CPUs ns/page | Linux 4 CPUs ns/page |
| --- | ---: | ---: | ---: | ---: |
| Cached file read | 270 | 129 | 271 | 139 |
| Private file copy | 989 | 1649 | 1228 | 2037 |
| Anonymous zero page | 729 | 1263 | 783 | 1493 |

[Fault counts](short-processes/faults.tsv) give 4,000 minor faults for 64,000 Rach2 file pages touched (one byte each), and 5,000 on Linux; each kernel counts 64,000 private copies and zero-page faults. Rach2 maps 16 resident file pages per read fault on this load, so the higher cached-read cost is about 2.3 us per completed read fault on the one-processor guest and 2.1 us on four. The copy and zero-page cases are faster on Rach2 in both guests.

## What the figures buy on the Lenovo

The joined kernel's median native-number `clone` and `execve` rows already hold the big lock for 0.097 and 0.113 s per complete Steam start, against 0.311 and 0.173 s on the installed kernel. These are loop m1's measurements, and include all machine activity and the ABI-number overlap. The joined kernel already saves about 0.27 thread-seconds in these two rows. The separate path studies assigned the full tmpfs walks to #6881, the descriptor-relative walks to #6882, and other holders of the big lock to #6883. The previous absolute-open and namespace-lock changes are in the measured Rach2 binary; the kept-path work of #6882 was recorded separately while these guests ran. No savings claimed for those paths are counted as process-life savings here.

The two largest positive differences found in the isolated measurements are the cached file read, and the four-processor vfork parent's return in the second dynamic turn (531 against 293 us). The latter changed direction in the first turn (191 against 291 us), and the child reached main some 636 us earlier on Rach2 in the second turn. It measures scheduling as well as vfork's wait for exec. Even charging that largest observed difference to 287 creations would account for 0.068 s; the retained native vfork count is seven. The cached-file read's extra cost on the slower one-processor guest, applied to 287 copies of the thirty-library program, with all of its approximately 250 faults charged as 16-page cached reads, gives 0.162 s. This is a scale estimate for the helpers, with their actual file-fault count still unknown. Actual helpers differ substantially in their work and mappings. The whole Steam start has about 375,000 page faults, of which the published profile does not give the types or the helpers' share. A whole-start page-fault difference remains outside this estimate.

No measured process-life difference gives the requested half second of Steam's start. The lifetime rows themselves give no excess, including the loader with thirty libraries. The 4.4 s excess in loop m1's aggregate helper kernel time cannot be assigned to process creation or destruction by these measurements. The larger library helpers actually work on thousands of names and the path and lock cards cover those costs. No kernel repair is made on the evidence of these rows.

The two static programs and the dynamic program compiled; all three rounds of paired guests and the separate Linux function-profile guests completed and powered off. The task changed only its measurement programs and record. No suites, host tests, lock-checker kernels, review or Lenovo boot were run. The exact process-event trace, a breakdown of individual Steam helpers' fault types and a paired Lenovo rerun of the isolated load remain unmeasured.
