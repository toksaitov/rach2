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

The first Linux and branch comparisons, made during 07:44-08:04, have their time measurements withdrawn because the testing host's limit stopped the guests in intervals of up to 38 ms. The counts remain evidence. The comparisons below are being repeated with the QEMU threads pinned to 12-21.

Linux 6.18.67 ran on a child overlay of the Rach2 disk after a clean shutdown. The data partition was ext4 with the same ext2 format and no journal. The Linux guest had the same four processors, 8 GiB, software rendering and free flushes. Its first boot was interrupted by the testing host's lost SSH connection, before it began the measurements. Its overlay had no open holder afterwards and was discarded. The new overlay booted and all its starts drew the sign-in window. Three plain starts took 11.362, 5.760 and 4.734 s, the first after the kernel restarted. The traced warm start took 4.541 s. A profile without the wait sampler gave 6.449 s. The preceding Rach2 profile without the wait sampler gave 18.129 s.

The two rows for Linux complete the removal experiment with the same `remove.py` load, from its own last temporary tree:

| Volume and state | Wall seconds | User seconds | System seconds | Wall less user and system |
| --- | ---: | ---: | ---: | ---: |
| Linux ext4, synced | 0.119 | 0.038 | 0.077 | 0.004 |
| Linux ext4, unsynced | 0.123 | 0.039 | 0.073 | 0.011 |

### From the command to the window

The start's records are from [trace.py](steam-start/trace.py), with loop m1's scripts at fafbc5f798 (the later copies of `start.py` and `waits.c`, to count the removals). Rach2's trace with that count took 17.796 s. Its earlier wait trace without the count took 16.644 s. On Linux the disk name pattern in `start.py` also included `vd[a-z]`. The samples of the main threads are placed in intervals of one second since the launch; a state R includes a thread ready to run, D is a wait that a signal does not interrupt, S is interruptible sleep. The removal count is the change of the machine's cumulative count sampled before each boundary. The reason for a pause between a child and its waiting parent is read from their pids, names, wait channels and the parent's state. The sampler itself consumes some time and the two kernels' threads can run in parallel.

| Second from start | Rach2, work and waits | Removals | Linux, work and waits |
| ---: | --- | ---: | --- |
| 0 | Steam's launcher and initial verification | 45 | Same launcher, pressure-vessel starts at 0.53 s |
| 1 | Parent waits in `do_wait`; pressure-vessel begins the removal, 0.44 s sampled in D in `unlinkat` | 1,703 | Pressure-vessel becomes srt-bwrap at 1.57 s; pv-adverb starts the client |
| 2 | Parent waits; pressure-vessel 0.60 s in D in `unlinkat` | 1,979 | Client's main thread sleeps while its worker runs; web helper starts at 2.61 s |
| 3 | Parent waits; pressure-vessel 0.53 s in D in `unlinkat` | 1,648 | Client polls, web helper's renderers run and other threads wait on futexes |
| 4 | Parent waits; pressure-vessel 0.58 s in D in `unlinkat` | 1,784 | Client polls, web helper's threads wait, window drawn at 4.54 s |
| 5 | Parent waits; pressure-vessel 0.54 s in D in `unlinkat` | 1,824 | |
| 6 | Pressure-vessel ready or running, its main thread's sample 0.90 s in R | 0 | |
| 7 | Pressure-vessel runs, polls and waits in `unlinkat` | 9 | |
| 8 | Pressure-vessel 0.58 s in D in `unlinkat` while the outer parent waits | 0 | |
| 9 | Pressure-vessel 0.59 s in D in `unlinkat`, with more removals | 135 | |
| 10 | Pressure-vessel polls and waits in `unlinkat`; the parent still waits | 755 | |
| 11 | The container starts; Steam's main thread sleeps while its worker runs | 20 | |
| 12 | Steam's main thread sleeps; its worker in R for 1.00 s of samples | 0 | |
| 13 | Client initializes; main thread sleeps and worker runs | 3 | |
| 14 | Client runs and waits on futex; web helper starts at 14.19 s | 97 | |
| 15 | Client and web helper run; some threads wait on futexes | 35 | |
| 16 | Client polls; web helper's renderers run | 92 | |
| 17 | Client polls; renderer runs, window drawn at 17.80 s | 57 | |

The outer Steam launcher waits for the container (pid 10744 in Rach2, 2671 in Linux). The container process changes its name from pressure-vessel to srt-bwrap when it execs it. On Rach2 it does so at about 11.05 s, after its first sample at 1.20 s, of which 4.27 s was sampled in D in unlinkat and 3.46 s in R. On Linux those two times are 0.53 and 1.57 s, with 0.54 s in R and no D samples for that process. Then pv-adverb starts the real client and waits for it, 11.27 and 1.57 s respectively. The main thread of the client sleeps in `hrtimer_nanosleep` while another thread of Steam's runs for about two seconds of Rach2 samples and 0.78 s of Linux samples. The web helper appears at 14.19 and 2.61 s. The drawn window comes 3.61 and 1.93 s later. The intervals from command, through container creation, client initialization and web helper to drawn window were thus about 1.20/0.53, 9.85/1.04, 3.14/1.04 and 3.61/1.93 s (Rach2/Linux). The container accounts for the largest difference. The main thread of Steam sleeping during its worker's work is common to both kernels; the samples give no evidence of a kernel wake-up lost there. The program's cgroup reported 5.390 s with some thread waiting for I/O on Rach2 and 0.0075 s on Linux. The `io full` figures were 2.250 and 0.0058 s.

### The kernel's time by cause

Whole-machine profiles, one sample for 4 ms of kernel time, from `bkl/profile` in whole-kernel mode and Linux's `kprof`, as loop m1's scripts do it. They include the desktop and the readers of `/proc`; the profile-only column removes the wait and process-tree samplers. The trace and profile-only starts have different wall times. The CPU seconds below may overlap each other in wall time, and they count where the timer interrupt was taken (a sample at `kirq_restore` may include time that interrupts were off). The two ABIs share system call numbers in Rach2's `bkl/profile` and `bkl/calls`. The rows classify the syscall numbers as x86-64, with the small contribution of the compat helpers included where their numbers collide. Linux's profile leaves some calls as syscall 999, included in "remaining".

| Cause | Rach2 trace | Linux trace | Rach2 profile only | Linux profile only |
| --- | ---: | ---: | ---: | ---: |
| Open and close | 3.832 | 0.288 | 2.820 | 0.240 |
| Stat | 0.980 | 0.124 | 0.452 | 0.100 |
| Readlink | 0.552 | 0.128 | 0.684 | 0.132 |
| Access and directory reads | 0.444 | 0.096 | 0.376 | 0.148 |
| Unlink and rmdir | 2.108 | 0.040 | 2.320 | 0.024 |
| Other name changes | 0.540 | 0.200 | 0.708 | 0.240 |
| Page faults | 1.276 | 0.736 | 1.368 | 0.632 |
| Memory mappings | 0.408 | 0.144 | 0.448 | 0.156 |
| Fork, exec and exit | 0.412 | 0.124 | 0.444 | 0.188 |
| Poll and select | 0.884 | 0.172 | 1.116 | 0.492 |
| Futex | 0.128 | 0.040 | 0.136 | 0.064 |
| Read and write | 0.984 | 0.112 | 0.500 | 0.096 |
| Fsync and related calls | 0.100 | 0.008 | 0.072 | 0.004 |
| Remaining | 2.008 | 0.520 | 2.016 | 0.712 |
| Total samples, seconds | 14.656 | 2.732 | 13.460 | 3.228 |

The traces found 0.020 s on Rach2 and 0.012 s on Linux in stacks with an explicit compatibility or i386 frame, and 0.020 s and none in a stack naming a pipe read, write, poll or wait. These are lower bounds. The short-lived i386 helper processes and the `gldriverquery` helper of ELF class 32 appeared in the Rach2 samples. The main client and web helper were ELF64 on both. A whole-call time by ABI cannot be recovered from the existing counters. The Linux profile includes a compat stack, but none of the one-second process-tree samples caught a 32-bit executable. The source of the 10 ms wait samples has the kernel's own names for waits; the main threads spent some time in `pipe_read` and `futex_wait_queue` during initialization, but the worker's own work comes before those sleeps can end. There is no separate multi-second pipe or futex bottleneck in this trace.

The largest single repeated Rach2 stack in both its profiles without and with the wait sampler was in `openat`: `kirq_restore`, `pci_read_config32`, `pci_list_take`, `pci_nth`. It took 1.084 s and 1.024 s respectively, and all stacks naming `pci_read_config32` took 1.340 s in the profile-only run. The equivalent Linux profile gave no sample in that function. `pci_nth` calls `pci_read_device_info` in `rach2/sys/pci.c`, reading nine dwords of configuration space (id, class, interrupt and six BARs). `sysfs_device_key` in `rach2/sys/fs/procfs.c` needs just the PCI function's place for enumeration, and a lookup past the last physical function walks the list again to count it before looking for virtual functions. `sysfs_pci_ident`, used by `procfs_gen_pciattr`, the uevent and the test for the existence of `boot_vga`, walks the list to calculate `boot_vga` for every VGA function's attribute, including `vendor`. Both walks need only the place and class, which are already in `pci_list`; the second also reads the VGA candidates' command registers. A configuration access on this host is a VM exit. The time of this path on the Lenovo could be very different. For the removals, the profile-only run had 0.656 s in `kirq_restore`, `vblk_submit`, `block_partition_submit`, `block_request_flags` and 0.632 s in `kirq_restore`, `vfs_name_unlink`, `vfs_unlink_name`, `unlink_named`, both in `unlinkat`.

### Which of the PCI reads cost the time

After the matching control runs below, [pci.py](steam-start/pci.py) opened and closed the VGA function's `vendor` attribute 500 times, then another function's `vendor`, then the VGA function's `boot_vga`. It profiled only its own thread; it did not read the descriptor. The synthetic file generator runs at open. The sample columns are processor seconds, with the innermost stacks naming `pci_nth` counted separately.

| 500 opens | Wall seconds | System seconds | Samples in PCI config reads | Samples in pci_nth |
| --- | ---: | ---: | ---: | ---: |
| VGA vendor | 0.719 | 0.712 | 0.640 | 0.532 |
| Other vendor | 0.093 | 0.096 | 0.092 | 0.000 |
| VGA boot_vga | 2.009 | 1.984 | 1.888 | 1.624 |

This distinguishes the enumeration of the VGA functions from the ordinary read of the vendor ID. The generated contents of `vendor` do not use `boot_vga`. The stack was the same as the large stack in Steam's `openat` profile. A read of the real `boot_vga` still needs to know which VGA function is enabled, but most of the repeated reads of BARs and interrupt lines in that walk are unnecessary.

## What later/start-speed already changes

Two more guests took separate child overlays of the same closed Rach2 guest as Linux did. One booted `later/start-speed` at 0c1eff7c84, compiled on the Mac, and the other the 2109e501ce kernel again (control). Each ran the first start after its boot, then two more plain starts, one with the whole-kernel profile and the name and wait samplers, and one with the profile alone. Flushes were free on both. The three plain starts and their median, then the counted starts, in seconds to the drawn window:

| Start | Control | Start-speed |
| --- | ---: | ---: |
| 1 | 17.186 | 12.754 |
| 2 | 17.620 | 11.565 |
| 3 | 26.375 | 11.147 |
| Median of the three | 17.620 | 11.565 |
| Trace with names and waits | 15.463 | 10.688 |
| Profile alone | 15.453 | 11.111 |

In the start-speed trace, the bulk removals were between 0.64 and 3.27 s (about 2.63 s), the pressure-vessel process execed srt-bwrap at 6.22 s and the client began at 6.33 s. Web helper appeared at 7.20 s. The same burst in the control trace went from about 0.90 to 4.43 s (3.53 s). Pressure-vessel sampled 2.06 s in D state in unlinkat on start-speed. The same measure in the earlier traced run of 2109e501ce with name counts was 4.27 s, and the same earlier run had a 4.78 s burst. Host load differed during the rounds. The control and start-speed rounds ran one after the other and the time difference includes that variation.

The profile-only pair has these sample times, in seconds. The trace pair, from 12.808 to 9.244 sampled kernel seconds, gives the same direction of change.

| Cause | Control | Start-speed |
| --- | ---: | ---: |
| Open and close | 2.748 | 1.980 |
| Stat | 0.420 | 0.288 |
| Readlink | 0.524 | 0.436 |
| Access and directory reads | 0.348 | 0.292 |
| Unlink and rmdir | 1.880 | 0.876 |
| Other name changes | 0.524 | 0.416 |
| Page faults | 1.108 | 0.956 |
| Memory mappings | 0.472 | 0.340 |
| Fork, exec and exit | 0.332 | 0.140 |
| Poll and select | 0.416 | 0.452 |
| Futex | 0.104 | 0.060 |
| Read and write | 0.496 | 0.300 |
| Fsync and related calls | 0.076 | 0.064 |
| Remaining | 1.776 | 1.224 |
| Total | 11.224 | 7.824 |

The 6.055 s median difference and 4.342 s difference between the profile-only starts measure the whole branch. Several changes contribute. `vfs_name_unlink` in `name.c` on start-speed searches the bucket of its directory rather than a machine-wide list of open names (3269ca49f4). Across all entries, the profiles had 0.680 s in stacks naming `vfs_name_unlink` in the earlier 2109e501ce run, 0.464 s in the matching control and 0.008 s on start-speed. The fork changes in `paging.c` and `syscall_proc.c` give way between tables and omit a file region with no anonymous pages of its own from the copy. The COW entry changes and the narrow open and stat walks are described in the respective records, and the socket change takes the big lock out of readiness polling of TCP sockets. These changes address some of the name, page-fault, fork and polling costs measured here. The remaining PCI config reads account for 0.984 s of the start-speed profile-only run, including 0.776 s in the stack ending in `pci_nth`. The branch contains no change to `ext2_dir.c` or the PCI enumeration against the control kernel.

### Where the kernel's time in one unlink goes

The 07:56 finished table of loop m1 on [#6858](https://github.com/toksaitov/rach2/issues/6858) gives for the Lenovo, with its installed kernel at 58310f9c6, 2.31 s in the warm start's 10,160 removals, 0.46 s of it asleep, and 2.73 s cold, 0.78 s asleep. The long runs of 8,937 and about 755 names take 2.6 s warm, of the 17.24 s to the drawn window. These are m1's measurements. The disk waits account for less than a second there. The Linux comparison above and the following division of the QEMU samples give more weight to the processor's work.

Group the sampled stacks for `unlink`, `rmdir` and `unlinkat` by the innermost group of functions in the stack (the block requests first, the VFS's open-name records, ext2, the buffer cache, lookup, heap, and the rest). The initial 2109e501ce trace with name counts had 10,186 calls, the matching profile-only control 10,220 and the profile-only start-speed run 10,205. In each column are the sampled processor seconds, divided by the count of the calls. The samples may cover work with interrupts off until the restore of interrupts at the head of the stack.

| Work in the call | 2109e501ce trace, ms/call | Control without waits, ms/call | Start-speed without waits, ms/call |
| --- | ---: | ---: | ---: |
| Block requests | 0.0754 | 0.0787 | 0.0451 |
| Open-file name records | 0.0679 | 0.0454 | 0.0008 |
| Ext2 directory and inode | 0.0393 | 0.0278 | 0.0208 |
| Path lookup | 0.0106 | 0.0168 | 0.0082 |
| Buffer cache | 0.0012 | 0.0012 | 0.0016 |
| Heap | 0.0012 | 0.0008 | 0.0012 |
| Other | 0.0114 | 0.0133 | 0.0082 |
| Total | 0.2070 | 0.1840 | 0.0858 |

Around one third of the 0.207 ms was sampled at the end of `vfs_name_unlink`, which used to examine the whole list of open-file names in `name.c` for each removal. It is now nearly absent on start-speed. More than a third was sampled in the block-request path. This is work to submit a write and finish the request rather than the sleep while the device writes it. The largest stack was `kirq_restore`, `vblk_submit`, `block_partition_submit`, `block_request_flags`, and 0.640 s of the 2.108 s sampled over the initial trace's removals was there. Ext2's scans of the directory, lookup of the inode, change of its count and marking of its directory block were the next group. The same samples on Linux totalled 0.040 s for these calls, and the isolated removal took 0.119 s. The VFS name change therefore deserves the earlier place it now has in start-speed. The block requests have another source in the synchronous write of every removed name and are the reason deferred removals can also save some kernel work. A real medium has a different submission path, so the QEMU split gives no exact number of CPU seconds on the Lenovo.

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

The gains below overlap. Times from a profile bound processor work that may be saved, while the times of starts are wall times. The next measurements should start at the new kernel after the separate repairs of #6864.

| Change | Gain | Files and risk |
| --- | --- | --- |
| Existing start-speed branch | 6.055 s at the middle of the three control and changed starts, 4.342 s between their profile-only starts | `name.c`, `paging.c`, `syscall_fs.c`, `syscall_proc.c`, the TCP socket and polling code. The name, fork, memory and socket changes have their own proof; this run measures their combined effect. |
| Defer ext2's removals, starting with a single name of a multiply linked file | Up to 2.8 to 4.1 s of disk waits in #6864. The current controlled tree removal gains 2.35 to 3.87 s between ext2 and tmpfs; some of that is kernel work. The start-speed trace's main container thread waited 2.06 s in unlinkat, so the gain at that head needs a new count. | The plan above, `ext2_dir.c`, `ext2.c`, `ext2_internal.h`, eventually the allocator and cache. Risk to durable names and the allocator. The first step holds a count; last removals and replacements need the new holds. |
| Batch the pending link and move blocks, already in the separate plan of #6864 | The old trace's 0.4 to 2.2 s loader unlink, less the remaining writes. The new control paid 1.43 s, or 3.78 s at a flush cost of 5 ms, before the first unlink of a multiply linked file. | `links_commit`, `ext2_moved_settle` and `bcache.c`. The same dependencies and flush order as today, a bounded set of pending blocks. Low risk relative to deferring the removals themselves. |
| Use memory for the client runtime's source and temporary copies | Median 1.92 s of the five starts, with wide overlapping ranges, after a 5 s fill and 628 MiB of allocated pages. One retry may copy only the active platform and pressure-vessel tree, around 325 MiB before accounting for its private copies and heap. | `nix/apps/steam/default.nix` or a benchmark wrapper. A persistent source and a version check, one mount per throwaway account, never a shared writable runtime, and a way to abandon the mount on an update or lack of memory. An ordinary session on a small machine would give up memory for an uncertain gain. Keep this as an experiment until it has a repeatable gain including the fill and the effect on the other programs. |
| Avoid unneeded PCI configuration reads in sysfs | The stack ending at `pci_nth` is 0.776 to 1.084 processor-seconds per profiled start. Some of that is still required for the actual boot_vga value. | In `procfs.c`, calculate boot_vga only when its attribute is read, and let `sysfs_pci_is_vga` test just the class. For enumeration add a PCI interface in `pci.c` and `pci.h` that reads a function's cached place and class and the list's count, without changing `pci_nth`'s existing interface. Keep dynamic reads of the command register when selecting the enabled VGA function. Risk is a bad PCI identity or stale function after hotplug. Prove that every attribute and list still agrees with the real configuration on a QEMU boot, including a device added and removed, and repeat the 500 opens and Steam's start. No such change was made here, since its caller is in the synthetic file system. |
| The rest of opens, stat and readlink | At start-speed, 1.980 s for open and close against Linux's 0.240 s (of the Rach2 figure 0.984 s names a PCI config read); 0.288 against 0.100 s for stat and 0.436 against 0.132 s for readlink. These are upper bounds on additional processor gains, with some unmatched calls. | `syscall_fs.c`, `fs/name.c`, `fs/vfs.c`, `fs/fd.c`, `procfs.c`. Count the calls by their paths first, separate the procfs and sysfs opens from disk files, then measure the remaining cached walks. Risk to lookup, lifetime and access checks. No further repair was isolated. |
| Further page fault and mapping costs | At start-speed 0.956 s in faults and 0.340 s in mappings against Linux's 0.632 and 0.156 s. The fork and exit cost is now near Linux's. | `mm/paging.c`, `mm/mm.c`, `syscall_proc.c`. Measure the remaining faults by source and by number of pages before changing them. Risk of a missed invalidation or a store to the wrong frame. |
| Replace a file after the directory block is dirty, step 3 above | 55 flushes of the earlier Steam start at 5 ms, about 0.275 s of flush waits, plus some of the work of writing those blocks. | Same hold as last unlink, `ext2_dir.c`, `ext2.c`, `ext2_internal.h`, `bcache.c`. The cut proof includes the previous victim and the new name. |

The profile-only starts on start-speed and Linux spent 0.452 and 0.492 s in poll and select, and 0.060 and 0.064 s in futex. The principal waits in the traced starts were waits for a process that was still working. No additional kernel repair outside the file-system and cache work was isolated with a proven gain.

## Run and limits

Use the existing scripts from `task/6858` at fafbc5f798, or e1be849ba1 for the first plain starts and the trace without the removal count. The Linux kernel is from `nix/reference/installed.nix`. Make a fresh NixOS generation with the Steam module and GCC and a test key of its own, and an image with `tests/system/systemd/mkdisk.sh` as in #6864. Its throwaway guest starts with `rach2.desktop=console`. Start the headless desktop with `START_SOFTWARE=1 sh desk.sh up` from `/data/bench`, compile `waits` and `kprof` as the start-profile record describes and run `start.py -w 300 -s 8 -t 'Sign in' TAG steam` after the first Steam client update. The guest's NixOS generation had Python 3 in the store rather than on PATH, so its full path was given explicitly. The five memory starts and the removal alone are in [memory.sh](steam-start/memory.sh). The loader control runs [loader.py](steam-start/loader.py) with the current platform's `files` directory and the throwaway account's home as the two paths; run `synced` and `unsynced`, then `unsynced other`. [trace.py](steam-start/trace.py) keeps the main-thread waits and the tree, with `--names` on Rach2 using the later start-profile script. It samples each executable's ELF class from the throwaway guest. Use the plain `start.py -k` for the profile without the wait samplers. Stop the desktop and power off before reusing a guest's disk as a backing image. All four sets of guest disks, including the base, took about 13.4 GiB together on the host at the end.

The QEMU measurements used the testing host only. The Mac linked the two x86-64 kernels for the measurements. No kernel, block layer, file-system or cache implementation changed in this task. The Lenovo was neither connected to nor used. The measurements do not cover i686, real disk flushes, other games, accounts signed in to Steam, or the power-cut proof of the plan. No suite, host test, style check or review ran. The warm starts are short distributions from a shared testing host; the gains of the proposed changes remain estimates until those changes are implemented and measured.
