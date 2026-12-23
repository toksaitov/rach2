# What Steam's start waits for

[Issue #6872](https://github.com/toksaitov/rach2/issues/6872) follows [rename-wait.md](rename-wait.md). Its first question is whether Steam can keep the names of its temporary runtime in memory. Its second is how to take the wait for removals and replacements out of ext2 without giving up its order of writes.

## The temporary runtime

Pressure-vessel makes a private root for each container, including the one in which Steam runs its web helper. It changes the tree to use the graphics libraries of the running host. The runtime's maintainer describes the copy in `var/tmp-*` and its collection at the next container start in [steam-runtime #495](https://github.com/ValveSoftware/steam-runtime/issues/495). A live container's `pressure-vessel-adverb` holds a lock on its copy's `.ref`, so a concurrent start must leave it alone. The copies are made again to account for changes to the host's libraries and their search paths ([#704](https://github.com/ValveSoftware/steam-runtime/issues/704)). Keeping a copy for reuse would need a new rule in pressure-vessel for when to invalidate it.

`PRESSURE_VESSEL_VARIABLE_DIR` is the environment variable the maintainer names for moving the variable data. The installed tool also calls `PRESSURE_VESSEL_COPY_RUNTIME_INTO` a deprecated alias. Its low-level `--no-copy-runtime` option suppresses the copy; the Steam client's generated `run` script unconditionally requests one. There is no supported reuse of an old mutable copy in the client's launcher. A runtime on the same file system as its variable directory can share its files by hard links. Moving only the variable directory to tmpfs may make a private copy of the bytes of the libraries on every start ([#552](https://github.com/ValveSoftware/steam-runtime/issues/552)). A comparison should also put both the original runtime and its temporary trees in one tmpfs, with the cost of filling it measured separately. Steam's download, installed client, games, saved files and settings stay on the data partition.

## Measurements on Rach2

The testing host ran QEMU under KVM with 4 processors and 8 GiB, free flushes (`rename-wait/flushcost.c`) and a fresh `startbench` account with no Steam sign-in. The kernel was 2109e501ce, built on the Mac with cycle accounting enabled on the guest's command line. The guest started a new NixOS generation with the Steam module and GCC from the testing copy, with its own SSH key. The base disk took 8.0 GiB on the host and the overlay 4.9 GiB after the disk starts. The first start took 225.3 s to the drawn sign-in window, including the 505 MB client download. Steam updated to 1797911173 (the updater built 2026-12-21), pressure-vessel 0.20261110.0 and platform 3c.0.20261110.268876. No agreement was accepted.

The installed script `steamrt64/pv-runtime/steam-runtime-steamrt/run` sets `PRESSURE_VESSEL_COPY_RUNTIME=1` and takes its variable directory from `PRESSURE_VESSEL_VARIABLE_DIR`, defaulting to `var` beside the script. The source for the copy is `steamrt3c_platform_3c.0.20261110.268876/files`. The temporary copy below `var/tmp-*` from the first start held 6,022 regular names, 5,953 of them for files with more than one link, 1,616 symlinks and 1,300 directories. Its contents were 277 MiB by `du` alone, and only 7.3 MiB when the source platforms and pressure-vessel's own tree were counted before it in the same `du` (which counts each inode once). A later start removes the old tree and makes a different temporary name. The 8,938 entries differ from the 9,818 removals of #6864. In another traced start of this same client, the kernel counted 8,937 removals in the burst from 1.09 to 5.87 s (4.78 s), and 10,186 removals in all up to the drawn window.

### The place in memory

The ten starts consist of five consecutive starts with the tree on disk and five with both its original files and temporary copy mounted in one tmpfs. The time is to the drawn sign-in window, in seconds, measured with loop m1's `start.py` at e1be849ba1, with neither its profile nor its wait sampler. The first disk start was the one after the update. The tmpfs was filled once, by `cp -a` followed by a bind over the runtime, and the old temporary tree was included in that copy so that every start had a tree to collect. The extracted platform of the bootstrap was still there alongside the new platform.

| Start | Disk | Tmpfs |
| --- | ---: | ---: |
| 1 | 32.306 | 11.204 |
| 2 | 14.110 | 13.199 |
| 3 | 13.647 | 7.506 |
| 4 | 15.114 | 17.092 |
| 5 | 17.343 | 18.965 |
| Median | 15.114 | 13.199 |

The original disk tree was `tmp-3SPJ03` before and after the bind; the tree reached through the bind after the last memory start was `tmp-786K03`. All ten starts drew the sign-in window. Putting the whole runtime in tmpfs took five seconds and 658,583,552 bytes (628 MiB) of allocated pages, and 23,737 inodes. The pages and the inode count were the same after each start. From just before the fill to the end of the five starts, `/proc/meminfo`'s Shmem rose by 694,360 KiB and Slab by 170,676 KiB, including the rest of the machine's activity. Part of the memory was the old platform (316 MiB in `du`), which the benchmark also copied and which the active `run` did not name. The new platform alone was 316 MiB and the pressure-vessel tree 8.9 MiB on ext2.

A single start with only the variable directory on tmpfs, set by the documented environment variable, took 16.130 s to the drawn window. The new temporary tree appeared there, with 280,379,392 bytes (267 MiB) of pages and 8,940 inodes. Its data was copied across file systems. The whole-runtime method preserves hard links but retains a second copy of the original runtime too. At the measured medians the gain is 1.92 s per start and would take three starts to pay for the five-second fill. The ranges overlap widely. Keeping the runtime in tmpfs by default would charge this memory to every Steam session, including one that starts only once. It would also need to keep a persistent source outside the mount, ensure that Steam does not install an update into memory alone, and drop the memory copy once the session ends. The experiment covers the Steam client alone.

### Five alternating pairs after the host limit was removed

A host limit from 07:44 to 08:04 froze the guests in intervals of up to 38 ms. The manager withdrew the elapsed-time measurements made during it. The first five-and-five starts above were before the limit. After it was removed, the new guest ran [paired-memory.sh](steam-start/paired-memory.sh), with both source platforms and the temporary tree copied to one 2 GiB tmpfs as before. Its QEMU main thread and the first reported worker thread had affinity 12-21 when checked at 08:08:43; all its threads then had that affinity explicitly set. The guest ran alone for this task. Host load is the one, five and fifteen minute load just before each launch. The rounds were disk then memory, memory then disk, in turn. The second disk start failed to draw a window, as [window-failure.md](steam-start/window-failure.md) records. The guest's cgroup was stopped, the benchmark desktop restarted and the tmpfs filled again. The retry is the second disk figure below. The rest of the pairs finished.

| Pair | Disk seconds | Host load | Memory seconds | Host load |
| --- | ---: | --- | ---: | --- |
| 1 | 23.063 | 37.92, 37.50, 25.59 | 6.212 | 32.13, 36.04, 25.60 |
| 2 | 13.382 | 35.21, 34.47, 27.25 | 5.447 | 29.14, 35.12, 25.52 |
| 3 | 13.892 | 33.10, 34.03, 27.30 | 6.034 | 29.09, 32.95, 27.15 |
| 4 | 12.985 | 26.52, 31.75, 27.02 | 7.292 | 27.71, 32.38, 27.09 |
| 5 | 13.593 | 26.04, 31.21, 26.97 | 7.452 | 27.95, 31.15, 27.08 |
| Median | 13.593 | | 6.212 | |

The median difference is 7.381 s. Every successful disk round was slower than every memory round. The two fills of the runtime from disk took 7 and 1 s, the second with the disk's cache warm. Memory stayed at 628 MiB of allocated pages and 23,737 inodes, and the tmpfs's temporary name changed at every start. This gives a clear reason to try the full-runtime form on the Lenovo, where m1's measured upper bound from the two stages is 5.5 s of a 17.9 s start (2.0 s removing and 3.5 s making the copy, mostly kernel work). His figure is from [#6858](https://github.com/toksaitov/rach2/issues/6858), passed on by the manager at 08:10. The single variable-only start above, where the runtime stayed on the disk, spent 267 MiB and did not show a gain; the data of the libraries must cross mounts each start. The full-runtime form puts both sources and copies on one mount, leaving hard links available, so the removal and the creation of the copy both reach tmpfs.

For the owner's trial use the test account's `~/.local/share/Steam/steamrt64/pv-runtime/steam-runtime-steamrt` as the runtime, create a mode-0700 tmpfs of size 2 GiB at a new directory in the account's home, give the directory to the account, copy the entire runtime to `runtime` in that mount with `cp -a` and bind the copy over the original runtime. `PRESSURE_VESSEL_VARIABLE_DIR` is the runtime's `var` beside its `run` script and is already the default. Use the bind for the memory starts and unmount it for the disk starts. End every Steam process of the account before changing the mount or allowing Steam to update. Unmount the bind first, then the tmpfs, and remove its mount point after the trial, including if the account logs out; logout alone does not remove these mounts. If only the variable directory is moved, set `PRESSURE_VESSEL_VARIABLE_DIR` to a mode-0700 directory in the tmpfs, without the bind. The tmpfs size is a limit, not a reservation. Rach2 may swap tmpfs pages, and a full tmpfs gives ENOSPC. If the copy fails or memory pressure makes this form unsuitable, leave the disk runtime in use. The persistent runtime is not updated through a temporary bind. An adopted launcher would need a compatible logout cleanup and version check as well as memory-pressure handling.

### Making the next copy

A fresh second guest, after the host reset, used the same 2109e501ce kernel, 4 processors, 8 GiB and free flushes. The generation and disk were rebuilt with a new test key, with Nix restricted to two build cores and one builder, and only this guest ran for the task. The first update and a warm start with `STEAM_LINUX_RUNTIME_VERBOSE=1`, `STEAM_LINUX_RUNTIME_LOG=1` and `STEAM_LINUX_RUNTIME_LOG_DIR` were during the host's invalid timing interval (07:44 to 08:04). Their times are discarded. The client left no runtime log in the specified directory; those switches are used by `_v2-entry-point` but that path of the running Steam client produced no such record.

[copy-trace.py](steam-start/copy-trace.py) followed native-number calls of unlink/rmdir, link, mkdir and symlink, reading the machine's cumulative `bkl/calls` each tenth of a second and keeping the wait samples. It ran on the disk and drew the window in 13.26 s, with host load 45.96, 38.38, 25.25. Large bursts of names are the work of the pressure-vessel process, sampled from 0.86 to 7.57 s, with the outer Steam waiting for it. The calls of other threads and the same numbers of compatibility calls are also in the counts. The table uses the nearest samples on either side of a burst, so its boundaries are within about a tenth of a second.

| Stage | Seconds since start | Duration, s | What changed |
| --- | --- | ---: | --- |
| Old runtime's removal | 0.81 to 4.22 | 3.41 | 8,937 removals |
| Making the new runtime tree | 4.12 to 5.43 | 1.31 | 6,606 links, 1,252 mkdirs, 1,528 symlinks (including the few other threads' calls) |
| Host libraries and remaining setup | 5.43 to 7.57 | 2.14 | Second burst of some 890 removals and more links, symlinks and mkdirs |
| Client initialization | 7.68 to 10.26 | 2.58 | Main sleeps and polls, worker runs |
| Web helper to drawn window | 10.26 to 13.26 | 3.00 | Web helper and its renderers run, other threads poll or wait on futexes |

The link burst alone ran from 4.12 to 5.13 s. Its directories and symbolic links finished by 5.43 s. The first copy removal and the first links share a sample interval; the two times are separate stages to that precision. The raw differences in the calls give the time to make the tree as used by Steam, without charging the later replacement of its libraries to the creation of the hard-linked copy. The following setup includes a gap in the removals and the next burst, from 6.66 to 7.47 s. This stage both runs the library helpers and removes some of the hard links it just made.

After the alternating pairs, the same probe ran once on disk and once in the full tmpfs, with the QEMU threads pinned to 12-21. The sample boundaries give these intervals:

| Stage | Disk interval (s) | Memory interval (s) | Disk less memory (s) |
| --- | --- | --- | ---: |
| Remove 8,937 names | 1.01 to 5.48 | 1.12 to 1.32 | 4.27 |
| Create the new tree | 5.48 to 7.20 | 1.22 to 1.83 | 1.11 |
| Drawn window | 25.362 | 9.689 | 15.673 |

The 6,606 hard-link calls finish at 6.79 s on disk and 1.53 s in memory. Host loads before the two starts were 35.28, 32.28, 27.77 and 44.75, 35.07, 28.92. The tmpfs fill took another two seconds; its pages and inodes were again 628 MiB and 23,737. The sample boundaries of adjoining bursts can overlap by one interval. The difference in their whole starts includes the later setup, initialization and the host's other work too. The two measured name bursts directly establish about 5.38 s saved in this pair, without an estimate of the other phases.


### The removal alone

[remove.py](steam-start/remove.py) made a hard-linked copy of the old temporary tree in a fresh directory on the same file system, and used `os.fwalk` and `unlinkat`/`rmdir` to remove the copy. The copy's creation is outside the time. `synced` syncs after making it, `unsynced` leaves the names in the cache, after a sync before the copy. Each had 7,637 nondirectory names and 1,300 directories. Because the test makes more hard links, even the private regular files in the old copy have a surviving link during the removal. It measures the common linked-file case and the removal of the directories. The first attempt at the tmpfs removal used the bind's path and a destination on the original tmpfs mount, so link returned EXDEV. It was repeated with both paths through the original mount, after copying the disk runtime into it again.

| Volume and state | Wall seconds | User seconds | System seconds | Wall less user and system |
| --- | ---: | ---: | ---: | ---: |
| ext2, synced | 2.544 | 0.164 | 1.040 | 1.340 |
| ext2, unsynced | 4.051 | 0.152 | 1.332 | 2.567 |
| tmpfs, synced | 0.195 | 0.060 | 0.136 | 0.000 |
| tmpfs, unsynced | 0.182 | 0.072 | 0.108 | 0.002 |

The difference between wall and processor time also includes waits for locks and for a processor. The kernel accounts processor time in ticks, so the smallest differences are rounded to zero. In the traced real start, with free flushes, the 10,221 unlink/rmdir calls on the whole machine cost 5.285 thread-seconds, of which 1.556 s was sampled kernel time. The main thread of pressure-vessel alone was sampled 3.12 s in D state in unlinkat. The disk wait counts are subject to the sampling rate and to other threads' work. The ext2 copy's processor time, 1.20 to 1.48 s, is about a second more than the tmpfs copy's. Its writes cost even when the medium's flush is free: `dir_remove_at` commits a block of the directory through `bcache_sync_block_ordered` during each removal, and the inode's count and times, the scan, and the cache's orders also take work. The kernel's profile below names the two largest stacks in those calls.

### The loader's removal

On this client, in the finished container the names `usr/lib/{i386,x86_64}-linux-gnu/ld-2.31.so` are symlinks into the host's NixOS glibc. In the source platform both names are regular files. Pressure-vessel first links the source files into the private root, and then replaces the loader with a symlink to the host loader. The earlier #6864 trace found the long removal in a file with other names. [loader.py](steam-start/loader.py) made a hard-linked copy of the source platform and removed the loader before removing any other file. Times in seconds, with flushes set by the host. Both loaders had two links in the copy.

| Flush cost | Names synced first | First unlink, 64-bit loader | Second unlink, 32-bit loader |
| --- | --- | ---: | ---: |
| 0 ms | yes | 0.00055 | 0.00049 |
| 0 ms | no | 1.43124 | 0.00026 |
| 5 ms | yes | 0.00191 | 0.00064 |
| 5 ms | no | 3.77916 | 0.00066 |

One more unsynced copy, with free flushes, removed `bin/ls` first (three links) in 1.53347 s and the 64-bit loader after it in 0.00101 s. The cost follows the first unlink of a multiply linked file, independent of the loader. `ext2_unlink` calls `links_commit` before removing such a name. The mark `em->linked_at` covers the whole mount, so it writes every pending directory block up to that mark via `bcache_sync_block_ordered` and then flushes; the next unlink has little left to write. Step 2 of #6864 batches this path without weakening the order. The loader is neither an unusually large file nor unusually costly to remove once those links have reached the medium.

## The same start on Linux

The first Linux and branch comparisons, made during 07:44 to 08:04, have their time measurements withdrawn because the testing host's limit stopped guests for intervals of up to 38 ms. The counts remain evidence. After the limit was removed, Linux 6.18.67 ran on a child overlay of the second Rach2 disk after a clean shutdown, with the QEMU threads pinned to 12-21. The data partition was ext4 with the same ext2 format and no journal. It had the same four processors, 8 GiB, software rendering and free flushes. The first attempted Linux boot of the earlier run was interrupted by the host reset; its overlay was discarded, and the backing disk of the repeat had been shut down cleanly.

| Start | Drawn seconds | Host load before launch |
| --- | ---: | --- |
| Linux, first after boot | 13.897 | 30.65, 32.96, 29.78 |
| Linux, second | 18.577 | 33.38, 33.40, 30.03 |
| Linux, third | 8.740 | 36.51, 34.13, 30.38 |
| Linux, traced warm | 17.776 | 37.17, 34.46, 30.59 |
| Linux, profile only | 9.775 | 40.61, 35.60, 31.11 |
| Rach2 2109e501ce, traced warm | 18.608 | 45.65, 36.65, 29.75 |
| Rach2 2109e501ce, profile only | 15.055 | 42.48, 36.81, 30.02 |

The Linux trace had two web-helper processes in succession, with a gap of about seven seconds between the first group's end and the second's start. It eventually drew the sign-in window. The profile-only Linux start had a shorter duration. The scatter of the plain starts is wide. The host is shared by several tasks, and these are individual measurements with its load recorded, without a guarantee of equal scheduling or client behaviour in all starts.

The two rows for Linux complete the removal experiment with the same `remove.py` load, from its own last temporary tree. Host load 41.26, 36.19, 31.43 before each:

| Volume and state | Wall seconds | User seconds | System seconds | Wall less user and system |
| --- | ---: | ---: | ---: | ---: |
| Linux ext4, synced | 0.244 | 0.069 | 0.118 | 0.057 |
| Linux ext4, unsynced | 0.168 | 0.060 | 0.087 | 0.021 |

### From the command to the window

The start's records are from [trace.py](steam-start/trace.py), with loop m1's scripts at fafbc5f798 (the later copies of `start.py` and `waits.c`, to count the removals). On Linux the disk name pattern in `start.py` also included `vd[a-z]`. The main threads' samples fall in intervals of one second since launch; a state R includes a thread ready to run, D is a wait that a signal does not interrupt, S is interruptible sleep. The removal count is the change of the machine's cumulative count sampled before each boundary. The parent-child chain is from their pids, names and wait channels. The sampler itself consumes some time and the two kernels' threads can run in parallel.

| Second from start | Rach2, work and waits | Removals | Linux, work and waits |
| ---: | --- | ---: | --- |
| 0 | Steam's launcher and initial verification | 46 | Same launcher; pressure-vessel starts at 0.78 s |
| 1 | Parent waits in `do_wait`; pressure-vessel 0.57 s sampled in D in `unlinkat` | 1,804 | Pressure-vessel in R for 0.80 s of samples |
| 2 | Parent waits; pressure-vessel 0.62 s in D in `unlinkat` | 1,704 | Pressure-vessel polls and runs |
| 3 | Parent waits; pressure-vessel 0.50 s in D in `unlinkat` | 1,739 | Pressure-vessel becomes srt-bwrap at 3.37 s; pv-adverb starts the client |
| 4 | Parent waits; pressure-vessel 0.71 s in D in `unlinkat` | 1,839 | Client runs, web helper starts at 4.47 s |
| 5 | Parent waits; pressure-vessel 0.47 s in D in `unlinkat` | 1,652 | Client polls; web helper sleeps, other threads poll or wait on futexes |
| 6 | Pressure-vessel in R for 0.92 s of samples | 199 | Web helper in `hrtimer_nanosleep` for 0.69 s, other helpers wait |
| 7 | Pressure-vessel runs, polls and waits in unlinkat | 9 | Client polls, last sample of first web-helper group at 7.77 s |
| 8 | Pressure-vessel 0.54 s in D in unlinkat; parent waits | 0 | Container and client wait; no web-helper sample |
| 9 | Pressure-vessel 0.57 s in D in unlinkat | 0 | Client polls and runs |
| 10 | Pressure-vessel polls and waits in unlinkat | 145 | Client polls and runs |
| 11 | Pressure-vessel runs and waits; exec of srt-bwrap at 11.62 s | 757 | Client polls and runs |
| 12 | Client's main sleeps while its worker runs | 8 | Client polls and runs |
| 13 | Client's main sleeps, worker in R for 0.90 s | 0 | Client polls and runs |
| 14 | Client initializes, main sleeps and worker runs | 3 | New web helper appears at 14.70 s |
| 15 | Client runs and waits on futex; web helper starts at 15.29 s | 96 | Web helper runs and waits on futexes |
| 16 | Client and web helper run, other threads wait | 25 | Client polls; web helper's renderer runs |
| 17 | Client polls, web helper's renderers run | 114 | Client polls, web helper's threads run and wait, window drawn at 17.78 s |
| 18 | Client polls; renderer runs, window drawn at 18.61 s | 82 | |

The outer Steam launcher waits for the container, pid 12028 in Rach2 and 2876 in Linux. On Rach2 the container process first appeared at 1.15 s and execed srt-bwrap at 11.62 s. Its main thread slept for 4.60 s of the unlinkat D samples and was in R for 3.84 s of samples. Linux's pressure-vessel appeared at 0.78 s and became srt-bwrap at 3.37 s, with 1.25 s in R and no D samples. Pv-adverb starts the real client and waits for it, at 11.85 and 3.48 s respectively. The Rach2 client initializes for 3.44 s before the web helper appears, with its main thread asleep in `hrtimer_nanosleep` while another thread runs. The first web helper in Linux appears 0.99 s after its client, with the same sort of sleep while another thread runs. Its processes last appear in the samples at 7.77 s. The client then polls until another web helper appears at 14.70 s; the cause of the first group's exit was not established. From the second web helper to the drawn window takes 3.08 s, against 3.32 s from Rach2's web helper. The guest's cgroup had some thread waiting for I/O for 6.787 s on Rach2 and 0.0296 s on Linux. `io full` was 3.249 and 0.0167 s. The difference in time through the container is 7.88 s in this pair; the later retry of the Linux web helper makes the whole start's difference much smaller.

### The kernel's time by cause

Whole-machine profiles, one sample for 4 ms of kernel time, from `bkl/profile` in whole-kernel mode and Linux's `kprof`, as loop m1's scripts do it. The two trace columns are the starts in the table above; the profile-only column removes the wait and process-tree samplers. The trace and profile-only starts have different wall times. The CPU seconds below may overlap each other in wall time, and they count where the timer interrupt was taken (a sample at `kirq_restore` may include time that interrupts were off). The two ABIs share system call numbers in Rach2's `bkl/profile` and `bkl/calls`. The rows classify the syscall numbers as x86-64, with the small contribution of the compat helpers included where their numbers collide. Linux's profile leaves some calls as syscall 999, included in "remaining".

| Cause | Rach2 trace | Linux trace | Rach2 profile only | Linux profile only |
| --- | ---: | ---: | ---: | ---: |
| Open and close | 3.472 | 1.280 | 2.928 | 0.424 |
| Stat | 0.840 | 0.200 | 0.864 | 0.220 |
| Readlink | 0.524 | 0.228 | 0.448 | 0.260 |
| Access and directory reads | 0.412 | 0.188 | 0.616 | 0.140 |
| Unlink and rmdir | 2.352 | 0.064 | 1.976 | 0.056 |
| Other name changes | 0.612 | 0.556 | 0.452 | 0.928 |
| Page faults | 1.452 | 1.540 | 1.056 | 1.228 |
| Memory mappings | 0.452 | 0.308 | 0.316 | 0.188 |
| Fork, exec and exit | 0.488 | 0.512 | 0.344 | 0.288 |
| Poll and select | 0.972 | 0.860 | 0.252 | 0.924 |
| Futex | 0.132 | 0.284 | 0.100 | 0.172 |
| Read and write | 1.108 | 0.948 | 0.456 | 0.264 |
| Fsync and related calls | 0.168 | 0.024 | 0.120 | 0.000 |
| Remaining | 1.904 | 3.492 | 1.636 | 1.964 |
| Total samples, seconds | 14.888 | 10.484 | 11.564 | 7.056 |

Linux's trace includes two web-helper launches and the whole machine's interrupts. Its `system` time in `/proc/stat` was 6.59 s, with another 4.18 s of IRQ and softirq time. Both profiles show the difference of the name calls and removals. Rach2's trace found 0.036 s and Linux's 0.024 s in stacks with an explicit compatibility or i386 frame, and 0.072 s and 0.104 s in a stack naming a pipe read, write, poll or wait. These are lower bounds. The main client and web helper were ELF64 on both. In the earlier Rach2 trace with names the process samples also found short-lived i386 helpers and `gldriverquery` of ELF class 32. A whole-call time by ABI cannot be recovered from these counters. The main threads' waits for other processes or for their own workers are visible above; there was no separate multi-second pipe or futex bottleneck in Rach2's trace.

A large repeated Rach2 stack in `openat` was `kirq_restore`, `pci_read_config32`, `pci_list_take`, `pci_nth`. It took 0.920 s in the profile-only pinned run, 0.980 s in its trace, and all stacks naming `pci_read_config32` took 1.192 s in the profile-only run. The earlier valid run without the wait sampler had 1.084 s in the first stack. Linux gave no sample in that function. `pci_nth` calls `pci_read_device_info` in `rach2/sys/pci.c`, reading nine dwords of configuration space (id, class, interrupt and six BARs). `sysfs_device_key` in `rach2/sys/fs/procfs.c` needs just the PCI function's place for enumeration, and a lookup past the last physical function walks the list again to count it before looking for virtual functions. `sysfs_pci_ident`, used by `procfs_gen_pciattr`, the uevent and the test for the existence of `boot_vga`, walks the list to calculate `boot_vga` for every VGA function's attribute, including `vendor`. Both walks need only the place and class, which are already in `pci_list`; the second also reads the VGA candidates' command registers. A configuration access on this host is a VM exit. The time of this path on the Lenovo could be very different. For the removals, the earlier valid profile-only run had 0.656 s in `kirq_restore`, `vblk_submit`, `block_partition_submit`, `block_request_flags` and 0.632 s in `kirq_restore`, `vfs_name_unlink`, `vfs_unlink_name`, `unlink_named`, both in unlinkat. The pinned profile gives 0.604 and 0.580 s at the same two stacks.

### Which of the PCI reads cost the time

After the matching control runs below, [pci.py](steam-start/pci.py) opened and closed the VGA function's `vendor` attribute 500 times, then another function's `vendor`, then the VGA function's `boot_vga`. It profiled only its own thread; it did not read the descriptor. The synthetic file generator runs at open. The pinned repeat, with host load 37.90, 36.26, 30.06, replaces the measurements of the invalid interval. The sample columns are processor seconds, with the innermost stacks naming `pci_nth` counted separately.

| 500 opens | Wall seconds | System seconds | Samples in PCI config reads | Samples in pci_nth |
| --- | ---: | ---: | ---: | ---: |
| VGA vendor | 0.733 | 0.676 | 0.688 | 0.560 |
| Other vendor | 0.116 | 0.092 | 0.100 | 0.000 |
| VGA boot_vga | 1.971 | 1.892 | 1.884 | 1.616 |

This distinguishes the enumeration of the VGA functions from the ordinary read of the vendor ID. The generated contents of `vendor` do not use `boot_vga`. The stack was the same as the large stack in Steam's `openat` profile. A read of the real `boot_vga` still needs to know which VGA function is enabled, but most of the repeated reads of BARs and interrupt lines in that walk are unnecessary.

On 23 December, the first three rounds of the Lenovo measurements from loop m1 on [#6858](https://github.com/toksaitov/rach2/issues/6858) gave a much smaller cost. I counted each sample whose stack named `pci_nth`, `pci_read_device_info` or `pci_read_config32` once, using the symbols of the kernel of each round and 4 ms per sample. Each round had one cold and three warm starts of each program. Across the two rounds on the installed kernel and one on the joined kernel, the ranges of processor time per start were 0 to 20 ms for Steam, 0 to 8 ms for Chromium and 0 to 4 ms for VS Code. All 36 starts were below 0.1 s in these stacks. The threshold set by [#6878](https://github.com/toksaitov/rach2/issues/6878) therefore leaves the PCI enumeration unchanged in this fix-up. No new start was needed for this count.

## What later/start-speed already changes

The first direct comparison took two separate child overlays of the same closed Rach2 disk, one on `later/start-speed` at 0c1eff7c84, compiled on the Mac, and one on 2109e501ce. It fell within 07:44 to 08:04 and its elapsed times are discarded. The profiles and counts establish the paths to be measured again. `vfs_name_unlink` in `name.c` on start-speed searches the bucket of its directory rather than a machine-wide list of open names (3269ca49f4). The valid earlier 2109e501ce profile had 170 samples in stacks naming `vfs_name_unlink`; the speed profile had two such samples. The fork changes in `paging.c` and `syscall_proc.c` give way between tables and omit a file region with no anonymous pages of its own from the copy. The COW entry changes and the narrow open and stat walks are in those branches' records, and the socket change takes the big lock out of readiness polling of TCP sockets. The branch contains no change to `ext2_dir.c` or the PCI enumeration against the control kernel. The joined installation kernel includes these changes and its new measurements follow.

After the joined trial, another child of the same stopped disk booted `later/start-speed` at 0c1eff7c84 with SHA256 `bd5ce4557d18d645646875ebc6e15329a09705c80b6091618632ca8ff47f8a4d`, pinned to 12-21. The three ordinary starts and a profile-only start all drew:

| Start | Drawn seconds | Host load |
| --- | ---: | --- |
| First after boot | 9.663 | 22.65, 32.64, 34.76 |
| Second | 11.808 | 21.73, 31.62, 34.37 |
| Third | 13.587 | 21.82, 30.85, 34.04 |
| Profile only | 8.473 | 21.50, 29.91, 33.62 |

The three plain starts have a median of 11.808 s. The host load was lower than during the earlier control, so the 6.582 s difference of the profile-only starts is not an isolated gain from the branch. Its sample times, grouped in the same way as the pinned control above, were:

| Cause | Control seconds | Start-speed seconds |
| --- | ---: | ---: |
| Open and close | 2.928 | 1.876 |
| Stat | 0.864 | 0.276 |
| Readlink | 0.448 | 0.448 |
| Unlink and rmdir | 1.976 | 0.748 |
| Fork, exec and exit | 0.344 | 0.148 |
| Poll and select | 0.252 | 0.176 |
| Futex | 0.100 | 0.096 |
| Memory mappings | 0.316 | 0.268 |
| Page faults | 1.056 | 0.728 |
| All sampled kernel time | 11.564 | 6.876 |

The counts of unlink and rmdir were 10,227 and 10,212; 0.1932 and 0.0732 ms of kernel samples per call. The pinned control had 156 samples naming `vfs_name_unlink`, while the repeat on the branch had none. The largest remaining removal stack was `kirq_restore`, `vblk_submit`, `block_partition_submit`, `block_request_flags`, with 99 samples (0.396 s). The branch has clearly removed the large open-name walk from the profile. Open and close still contain 0.956 s in stacks naming `pci_read_config32` (against 1.192 s in the control). The difference in name lookup, removal and fork costs is consistent with the branch's changes, but the times include variation in client behaviour and scheduling. The branch's work is already joined into the installation candidate. With these four additional successful starts the complete study had 86 drawn windows in 87 attempts.

### Where the kernel's time in one unlink goes

The 07:56 finished table of loop m1 on [#6858](https://github.com/toksaitov/rach2/issues/6858) gives for the Lenovo, with its installed kernel at 58310f9c6, 2.31 s in the warm start's 10,160 removals, 0.46 s of it asleep, and 2.73 s cold, 0.78 s asleep. The long runs of 8,937 and about 755 names take 2.6 s warm, of the 17.24 s to the drawn window. These are m1's measurements. The disk waits account for less than a second there. The Linux comparison above and the following division of the QEMU samples give more weight to the processor's work.

Group the sampled stacks for `unlink`, `rmdir` and `unlinkat` by the innermost group of functions in the stack (the block requests first, the VFS's open-name records, ext2, the buffer cache, lookup, heap, and the rest). The initial 2109e501ce trace with name counts had 10,186 calls, the new pinned profile-only control 10,227. In each column are the sampled processor seconds, divided by the count of the calls. The samples may cover work with interrupts off until the restore of interrupts at the head of the stack.

| Work in the call | 2109e501ce trace, ms/call | Pinned control without waits, ms/call |
| --- | ---: | ---: |
| Block requests | 0.0754 | 0.0712 |
| Open-file name records | 0.0679 | 0.0610 |
| Ext2 directory and inode | 0.0393 | 0.0317 |
| Path lookup | 0.0106 | 0.0090 |
| Buffer cache | 0.0012 | 0.0012 |
| Heap | 0.0012 | 0.0023 |
| Other | 0.0114 | 0.0168 |
| Total | 0.2070 | 0.1932 |

Around one third of the 0.207 ms was sampled at the end of `vfs_name_unlink`, which used to examine the whole list of open-file names in `name.c` for each removal. The start-speed profile had only two samples in that stack. More than a third was sampled in the block-request path. This is work to submit a write and finish the request rather than the sleep while the device writes it. The largest stack was `kirq_restore`, `vblk_submit`, `block_partition_submit`, `block_request_flags`, and 0.640 s of the 2.108 s sampled over the initial trace's removals was there. Ext2's scans of the directory, lookup of the inode, change of its count and marking of its directory block were the next group. The repeated pinned Linux trace totalled 0.064 s of samples for these calls, and the isolated synced removal took 0.244 s. The VFS name change therefore deserves the earlier place it now has in start-speed. The block requests have another source in the synchronous write of every removed name and are the reason deferred removals can also save some kernel work. A real medium has a different submission path, so the QEMU split gives no exact number of CPU seconds on the Lenovo.

## Thirty starts on the installation kernel

The manager supplied the joined kernel for the fix-up `2026-12-23-speed`, SHA256 `848a52a68ac06e8961bcdebf0a4ce8eb1939607252c1b1c701a4500b81e893cc`. It ran on a child of the cleanly stopped second disk, with four processors, 8 GiB, free flushes and QEMU pinned to 12-21. The guest booted once, started one benchmark desktop and ran Steam 30 times from disk. Each start had a 60-second window limit. [keep-desktop.patch](steam-start/keep-desktop.patch) keeps labwc and Xwayland output outside the desktop's working directory, and leaves the processes alive for inspection if a window fails to draw. No window failed. All the Steam processes ended after each start. The first row includes the first start after boot.

| Start | Drawn seconds | Host load |
| --- | ---: | --- |
| 1 | 23.776 | 37.12, 36.20, 31.88 |
| 2 | 16.157 | 42.35, 37.61, 32.53 |
| 3 | 17.553 | 40.11, 37.53, 32.67 |
| 4 | 14.012 | 44.91, 38.96, 33.33 |
| 5 | 12.085 | 39.34, 38.25, 33.27 |
| 6 | 13.372 | 34.99, 37.30, 33.09 |
| 7 | 13.040 | 31.77, 36.32, 32.90 |
| 8 | 16.302 | 32.51, 36.07, 32.90 |
| 9 | 16.701 | 32.72, 35.70, 32.90 |
| 10 | 12.058 | 36.23, 36.25, 33.17 |
| 11 | 14.037 | 35.55, 36.07, 33.19 |
| 12 | 23.058 | 34.36, 35.79, 33.19 |
| 13 | 25.190 | 32.55, 35.12, 33.07 |
| 14 | 12.560 | 38.43, 36.23, 33.52 |
| 15 | 14.396 | 41.32, 37.14, 33.91 |
| 16 | 13.359 | 47.21, 38.96, 34.62 |
| 17 | 25.191 | 48.32, 39.92, 35.05 |
| 18 | 21.881 | 49.27, 41.24, 35.70 |
| 19 | 16.046 | 48.60, 42.01, 36.17 |
| 20 | 12.816 | 48.53, 42.71, 36.62 |
| 21 | 22.256 | 45.97, 42.57, 36.74 |
| 22 | 26.560 | 47.60, 43.44, 37.28 |
| 23 | 16.022 | 43.23, 42.90, 37.36 |
| 24 | 15.115 | 41.11, 42.40, 37.40 |
| 25 | 16.827 | 41.41, 42.36, 37.55 |
| 26 | 12.021 | 38.53, 41.64, 37.46 |
| 27 | 17.381 | 33.96, 40.21, 37.12 |
| 28 | 13.767 | 31.18, 38.96, 36.80 |
| 29 | 11.730 | 29.08, 37.84, 36.49 |
| 30 | 12.938 | 27.60, 36.65, 36.14 |
| Median | 15.569 | |

The range is 11.730 to 26.560 s and the mean is 16.607 s. The retained compositor log contains 29 reports of `Failed to get window property` and XCB DeleteProperty errors during the run; every sign-in window drew. Those messages alone do not account for the failed start on the older kernel. The guest was shut down after its records were taken.

Before this series the study attempted 38 launches on 2109e501ce (15 in the first guest, five in the control child, 18 in the second guest). Of these, 37 drew the window, including the attempts whose elapsed times were withdrawn. There were five on the first start-speed child and ten on Linux, all successful. The joined trial therefore had zero missing windows in 30, and the study through that trial had one in 83. The lost window recorded in [window-failure.md](steam-start/window-failure.md) did not recur, so its cause is still open.

## A memory runtime for the installed system

Use logind's per-account tmpfs at `$XDG_RUNTIME_DIR`, with a private directory of mode 0700. A launcher running as the account stages the active platform and pressure-vessel, preserving hard links, and selects a variable directory on the same mount. The login creates the mount; each launch needs no privileged command. Leave out older, unused platforms. The active platform and tool took about 325 MiB on disk, against 628 MiB of pages in the trial with both platforms.

The updater must see the persistent runtime below the home. Stage and verify the exact version after its update, then publish the complete cache by renaming a directory. The generated `run` takes its source beside itself and forces a copy. The supported variable-directory setting selects only scratch; establish a supported way to select the staged source at container launch before shipping this form. A new update selects a new cache, leaving old versions while in use. Serialise each fill and keep a reference from selection until the container exits, including pressure-vessel's own `.ref` locks. Two sessions of the same account share this cache. One logout must leave the other's live versions alone. Drop idle versions on the last logout even if the account's manager lingers; logind removes the mount when the account stops.

On the Lenovo, 628 MiB is 3.8% of 16 GiB before metadata. The tmpfs limit does not reserve RAM. Its pages can swap under pressure, losing the gain. Check available memory, mount bytes and inodes before a fill, discard idle versions on memory pressure, and never remove a live copy. If staging fails or space is short, select the persistent runtime and Steam starts as before. An update failure retains the persistent runtime for Steam's retry.

Moving scratch alone cost 267 MiB because hard links cannot cross mounts; its one start showed no gain. A read-only source with private overrides, or a supported private overlay with a tmpfs upper, could share the source bytes. The old hard-linked tree had only 7.3 MiB of private allocated data, plus metadata. Measure that smaller form, the fill, update, concurrent sessions, logout and low-memory fallback before changing `nix/apps/steam/default.nix` and its Readme.

## Removing names without waiting for the disk

### The promise after a cut

Linux's ext4 journal makes metadata transactions atomic on replay. A transaction with no valid commit is discarded; the ordinary `data=ordered` mode writes newly allocated file data before committing the metadata that names it. The default `commit=5` starts a commit of the running transaction after five seconds. This is a period for metadata write-back, with the time spent on the disk in addition. It is no promise that a successful call to `unlink` or `rename` is already persistent. Without `fsync` or the directory's sync a cut can undo a removal or a replacement; a cut during checkpointing cannot leave journaled metadata half updated. `auto_da_alloc` in ordered mode also arranges for the data written by the common replace-by-rename and replace-by-truncate idioms to precede the commit that publishes it. An overwrite in place has no such promise of whole contents. With `data=writeback` even a replacement's new allocation may contain old data until its write completes. [Ext4 mount options](https://docs.kernel.org/admin-guide/ext4.html#options), [the journal](https://docs.kernel.org/filesystems/ext4/journal.html).

On the same volumes as Rach2, Linux uses ext4 without a journal. Changing the directory entry makes its buffer dirty and returns. Neither an atomic journal transaction nor its replay is present. A cut may leave the bitmap, table, data and directory blocks at different stages of a change; even a name of a freed inode is possible. The journal's five-second commit rule and the ordered-data rule apply when there is a journal. A successful `fsync` of a file is needed for its data and inode, and a sync of the containing directory for a changed name, as [`fsync(2)`](../../man/man2/fsync.2) describes.

Rach2's ext2 keeps an order even without a journal. `dir_commit` (`ext2_dir.c`) has `DIR_NOW` write a removal before its inode's count falls or the blocks are freed. The write can still be in the disk's volatile cache, and the following ordered write flushes it. `links_commit` first makes other names of a multiply linked file persistent. For a rename over a file, `dir_replace` writes its new entry before `child_drop_link` lowers the victim's count. The source's new name precedes the old name's removal. For a rename to a free name in another block `moved_hold` already keeps the directory block and raised count in memory while the cache writes them back.

The proposed change keeps the same order on the medium, and may leave an old name or a new one for longer after the call returns. It may leak a counted inode or blocks until recovery sets the counts, as today. It must never leave a reference to a reused inode or block, a source whose previously durable data has no name at all during a move, or a replaced name with the other file's bytes. The current limit for a torn directory block remains (the ext2 Readme's Limits section). The change does not give ext2 journal replay or an atomic rename across two device blocks.

### A smaller first step

The Lenovo's 0.46 to 0.78 s of sleeps in all the removals is the ceiling of the direct gain from taking out disk and lock waits. The rest is kernel work. Do the separate batching of `links_commit` and `ext2_moved_settle` in #6864 first. There were 5,953 multiply linked regular names among 8,938 entries of the guest's temporary tree, so the following first step may cover much of it without changing the allocator.

1. Use `moved_hold`'s single kept count for the removal of a regular file's name when it has another name and `links_commit` has made the surviving paths durable. Cache the removal, leave the stored count high until its mark is durable, and settle it before the next name change or the relevant `fsync`. Last names, directories, victims of replacement and strict mounts keep their existing path. Files: `ext2_dir.c`, `ext2.c`, `ext2_internal.h` and the Readme. The gain needs a new count after batching.
2. For last-name removal, a new hold must retain the old on-disk count, the inode and all its blocks while its removed entries may still be on the medium. `child_unlinked`, `node_final` and `inode_encode` must respect this even if the inode table block is written by another operation. A removed directory holds its parent's count and cannot return its blocks while prior changes to its entries may still be written. Multiple pending names need multiple counts and an order covering all their blocks. The same holds cover an xattr block. Keep `statfs` and the allocator consistent, settling held space before returning ENOSPC; space of a file still open or named cannot be returned. Bound the holds by nodes and bytes and drain under memory pressure. Files: those above, `ext2_alloc.c`, `ext2_file.c`, `bcache.c`. This is the large lifetime change.
3. Replace a regular file using the same hold on the victim, until the replacement entry is on the medium, after the source's data, inode and new path. Keep one of the source's names at every stop and hold its raised count while needed. Repeated replacements of the same destination must account for all the victims; an open victim keeps its normal lifetime. Directory replacement stays on today's path. Files: `ext2_dir.c`, `ext2.c`, `ext2_internal.h`, `bcache.c`.

A failed write keeps the holds, and sync reports the mount's write failure. `fsync` of the inode or directory, `syncfs`, remount read-only, unmount and shutdown settle the relevant holds and their orders. Write these directory blocks back at least as often as the five-second ext4 commit period, when the device permits, because some programs take removal of a journal as their commit. The existing fast path for a name that never reached the device still applies. The cuts must cover mixed links and last unlinks, open files and victims, directory removal, replacements in the same and different blocks, full volumes with reuse of blocks and inode numbers, errors and the five ways of draining the holds. Add a cut load of 600 or more synced files with a concurrent creator and a failing control with the hold omitted. Run the existing `names`, `moves`, `places`, `places-flusher`, `saves`, `saves-copy`, `truncs`, `locks` and `ops-moves` cases, and the full cut collection on both architectures at the end. Repeat the calls and flush counts of #6864.

## Work in order of the measured gains

The gains below overlap. Times from a profile bound processor work that may be saved, while the times of starts are wall times. The physical machine's measured costs give the main order: its 7.94 warm kernel seconds in opening and looking up names, 3.5 s to make the temporary tree and 2.0 s to collect it, and under a second of sleep in all its removals. The next measurements should start at the new kernel after the separate repairs of #6864.

| Change | Gain | Files and risk |
| --- | --- | --- |
| Use memory for the client runtime's source and temporary copies | 7.381 s at the median of five alternating pairs on the old kernel in QEMU. The Lenovo's measured ceiling from the two copy stages is 5.5 s. | `nix/apps/steam/default.nix` and the runtime's launcher. Stage the active version after the persistent update, keep it per account, and give back unused versions under pressure. Failure must fall back to the disk. The installed form needs a supported source selector as well as the variable-directory setting. |
| Existing start-speed changes | The pinned control and start-speed profiles sampled 11.564 and 6.876 kernel seconds, with 156 and zero samples in `vfs_name_unlink`. The drawn windows took 15.055 and 8.473 s under different host loads. The 30 joined-kernel disk launches had a median of 15.569 s. | `name.c`, `paging.c`, `syscall_fs.c`, `syscall_proc.c`, the TCP socket and polling code. The name, fork, memory and socket changes have their own proof. |
| Batch the pending link and move blocks, already in the separate plan of #6864 | The old trace's 0.4 to 2.2 s loader unlink, less the remaining writes. The new control paid 1.43 s, or 3.78 s at a flush cost of 5 ms, before the first unlink of a multiply linked file. | `links_commit`, `ext2_moved_settle` and `bcache.c`. The same dependencies and flush order as today, a bounded set of pending blocks. Low risk relative to deferring the removals themselves. |
| The rest of opens, stat and readlink | In the pinned profile-only pair, 2.928 s for open and close against Linux's 0.424 s (1.192 s of the Rach2 figure names a PCI config read); 0.864 against 0.220 s for stat and 0.448 against 0.260 s for readlink. The difference beyond the PCI reads is about 2.14 processor-seconds, an upper bound, with some unmatched calls. | `syscall_fs.c`, `fs/name.c`, `fs/vfs.c`, `fs/fd.c`, `procfs.c`. Count the calls by their paths first, separate the procfs and sysfs opens from disk files, then measure the remaining cached walks. Risk to lookup, lifetime and access checks. No further repair was isolated. |
| Avoid unneeded PCI configuration reads in sysfs | The stack ending at `pci_nth` is 0.920 to 1.084 processor-seconds per profile-only start. The actual boot_vga value still needs some configuration reads. | In `procfs.c`, calculate boot_vga only when its attribute is read, and let `sysfs_pci_is_vga` test just the class. For enumeration add a PCI interface in `pci.c` and `pci.h` that reads a function's cached place and class and the list's count, without changing `pci_nth`'s existing interface. Keep dynamic reads of the command register when selecting the enabled VGA function. Risk is a bad PCI identity or stale function after hotplug. Prove that every attribute and list still agrees with the real configuration on a QEMU boot, including a device added and removed, and repeat the 500 opens and Steam's start. No such change was made here, since its caller is in the synthetic file system. |
| Defer ext2's removals, starting with a single name of a multiply linked file | Up to 0.46 to 0.78 s of waits on the Lenovo. Some of the work submitting and finishing a block request can go too. That work took 0.0712 ms per removal in the pinned control profile. | The plan above, `ext2_dir.c`, `ext2.c`, `ext2_internal.h`, eventually the allocator and cache. Risk to durable names and the allocator. The first step holds a count; last removals and replacements need the new holds. |
| Replace a file after the directory block is dirty, step 3 above | 55 flushes of the earlier Steam start at 5 ms, about 0.275 s of flush waits, plus some of the work of writing those blocks. | Same hold as last unlink, `ext2_dir.c`, `ext2.c`, `ext2_internal.h`, `bcache.c`. The cut proof includes the previous victim and the new name. |
| Further page fault and mapping costs | The pinned profile-only Rach2 and Linux times for mapping were 0.316 and 0.188 s, and for faults 1.056 and 1.228 s. The prior fork and COW work is in the joined kernel. | `mm/paging.c`, `mm/mm.c`, `syscall_proc.c`. Measure the remaining faults by source and by number of pages before changing them. Risk of a missed invalidation or a store to the wrong frame. |

The principal waits in the traced starts were waits for a process that was still working. There is no separate new futex or pipe repair to make from this trace. No additional kernel repair outside the file-system and cache work was isolated with a proven gain.

## Run and limits

Use the existing scripts from `task/6858` at fafbc5f798, or e1be849ba1 for the first plain starts and the trace without the removal count. The Linux kernel is from `nix/reference/installed.nix`. Make a fresh NixOS generation with the Steam module and GCC and a test key of its own, and an image with `tests/system/systemd/mkdisk.sh` as in #6864. Its throwaway guest starts with `rach2.desktop=console`. Start the headless desktop with `START_SOFTWARE=1 sh desk.sh up` from `/data/bench`, compile `waits` and `kprof` as the start-profile record describes and run `start.py -w 300 -s 8 -t 'Sign in' TAG steam` after the first Steam client update. The guest's NixOS generation had Python 3 in the store rather than on PATH, so its full path was given explicitly. The five memory starts and the removal alone are in [memory.sh](steam-start/memory.sh). The loader control runs [loader.py](steam-start/loader.py) with the current platform's `files` directory and the throwaway account's home as the two paths; run `synced` and `unsynced`, then `unsynced other`. [trace.py](steam-start/trace.py) keeps the main-thread waits and the tree, with `--names` on Rach2 using the later start-profile script. It samples each executable's ELF class from the throwaway guest. Use the plain `start.py -k` for the profile without the wait samplers. Stop the desktop and power off before reusing a guest's disk as a backing image. The base, its disk overlay and the Linux, joined and start-speed child overlays together took about 14 GiB on the host at the end. The desktop log and missing-window changes for these runs are in [keep-desktop.patch](steam-start/keep-desktop.patch); the comparison guests used affinity 12-21. The 30 joined starts used the installation candidate supplied by the manager.

The QEMU measurements used the testing host only. The Mac linked the control and start-speed x86-64 kernels for the measurements. No kernel, block layer, file-system or cache implementation changed in this task. The Lenovo was neither connected to nor used. The measurements do not cover i686, real disk flushes, other games, accounts signed in to Steam, or the power-cut proof of the plan. No suite, host test, style check or review ran. The warm starts are short distributions from a shared testing host; the gains of the proposed changes remain estimates until those changes are implemented and measured.
