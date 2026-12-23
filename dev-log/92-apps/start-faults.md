# Page faults of VS Code and Firefox at startup

[Issue #6831](https://github.com/toksaitov/rach2/issues/6831) follows the starts measured on the LENOVO in #6822. The comparison below runs the released kernel 5abdd7f231 and Linux 6.18.67, with counts of the former from scratch builds of that commit. No kernel change from the study is in the fix-up.

## The experiment

The testing host's WSL ran QEMU under KVM, one guest at a time, with four processors, 8 GiB of memory, virtio block and graphics, and the same 12 GiB disk. The disk was made with `tests/system/systemd/mkdisk.sh` from a NixOS generation with the standard desktop and `nix/apps/vscode` added. It gives VS Code 1.150.0 and Firefox 162.0, both from the system's packages. The Linux initrd of `nix/reference/installed.nix` mounts that disk as Linux ext4. The Linux comparison hides virtual terminals as `nix/reference/hide-vt.nix` does, for the installed desktop's login. Each guest wrote its own fresh overlay. Neither had the owner's system or files. The test account logged in at the desktop, and the default routes were removed before starting the programs.

Each program was started through the account's systemd manager with the panel's environment, in a unit with `ExitType=cgroup`. The first start of each came from the new home; each program was closed and started again with the home and caches it left. A monitor read the processes of the unit from `cgroup.procs` and their `stat` files throughout the start. The first window is the first Wayland toplevel whose title or application id names the program. The second boundary is three seconds after that window, as counted by the guest's monotonic clock. The latter gives time for the welcome page and background work, but is an elapsed interval, and need not hold precisely the same application work on the two kernels. The LENOVO's measurement in #6822 instead ended at a settled picture.

## Unmodified kernels

The minor and major columns are the sum of the last sample of each process observed in the service, with user and system time from the same samples. They can miss work in processes that ended between samples. [The process rows](start-faults/processes.tsv) give the respective PID, command, fault counts and CPU times (in 100 Hz ticks) at both boundaries. The program's whole cgroup counters, which include the short-lived processes, follow. The figures are a pair of starts on each kernel, from 02:03 to 02:07 UTC+6 on December 23. Load is the testing host's one-minute load average before and after the start.

| Kernel | Program | Start | Window, s | Window + 3 s, s | Minor | Major | User CPU, s | System CPU, s | Host load before/after |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Rach2 | VS Code | first | 2.272 | 5.473 | 557780 | 1539 | 3.02 | 2.03 | 1.12/1.94 |
| Linux | VS Code | first | 1.152 | 4.273 | 504107 | 81 | 3.08 | 1.46 | 3.66/3.45 |
| Rach2 | VS Code | warm | 0.701 | 3.921 | 312377 | 66 | 2.00 | 0.97 | 2.27/2.17 |
| Linux | VS Code | warm | 0.574 | 3.769 | 281177 | 1 | 1.87 | 0.63 | 4.17/3.92 |
| Rach2 | Firefox | first | 2.819 | 6.048 | 177958 | 1889 | 3.47 | 2.49 | 1.94/2.27 |
| Linux | Firefox | first | 1.861 | 4.939 | 167870 | 118 | 2.84 | 1.21 | 3.45/4.17 |
| Rach2 | Firefox | warm | 1.853 | 4.875 | 193187 | 28 | 3.13 | 2.58 | 2.17/2.29 |
| Linux | Firefox | warm | 1.203 | 4.228 | 133586 | 0 | 1.89 | 0.68 | 3.92/3.93 |

The exact Linux service totals from `memory.stat` and `cpu.stat`, and the counts in the scratch Rach2 kernel, are below. Linux's `pgfault` includes faults that reach its accounting but fail; its per-process accounting excludes those, and can classify a retried fault as major even if it eventually finds its page in memory (`mm_account_fault`, [mm/memory.c in Linux 6.18](https://github.com/torvalds/linux/blob/v6.18/mm/memory.c)). Rach2 counts each completed backing or copy of a page, including one resolved for a kernel access (`fault_count`, `paging.c`). Thus Linux's `pgfault - pgmajfault` is used as an approximate minor count at the cgroup level.

| Kernel | Program | Start | Minor | Major | Host load before/after |
| --- | --- | --- | ---: | ---: | --- |
| Rach2, counted | VS Code | first | 443588 | 1633 | 1.70/1.81 |
| Linux | VS Code | first | 547023 | 92 | 3.66/3.45 |
| Rach2, counted | VS Code | warm | 295266 | 66 | 2.23/1.96 |
| Linux | VS Code | warm | 303348 | 1 | 4.17/3.92 |
| Rach2, counted | Firefox | first | 201500 | 1915 | 1.81/2.23 |
| Linux | Firefox | first | 171646 | 119 | 3.45/4.17 |
| Rach2, counted | Firefox | warm | 194146 | 27 | 1.96/2.21 |
| Linux | Firefox | warm | 138063 | 0 | 3.92/3.93 |

VS Code's warm totals agree within the variation between starts. Its first start varied from 445221 faults in the scratch kernel to at least 559319 in the unmodified kernel, as different amounts of the welcome page's work had run at the second boundary. The earlier sampled comparison in the issue gave 299027 against 227999 on the branch 4c645b3dfe, a measure that misses the short-lived processes. Firefox's warm excess in the full service counts here is 56110 faults, 41%.

Linux's system CPU time for the complete service was 1.64 and 0.77 s for the first and warm Code, 1.28 and 0.75 s for Firefox. Rach2's `cpu.stat` reports total CPU time only; the table gives its split by samples of the processes.

## What the faults are

The copied kernel adds counters at the sites of `fault_count` in `rach2/sys/mm/paging.c`, counting only the two named application service cgroups. The same counts cover every thread that enters or leaves a process between samples. The number of pages installed by `share_around`, and the number of frames actually copied by `cow_fault`, have their own counters. The normal desktop services ran. There was no other application load or suite in either guest.

| Completed fault or resolution | Code first | Code warm | Firefox first | Firefox warm |
| --- | ---: | ---: | ---: | ---: |
| Anonymous read | 2728 | 590 | 761 | 698 |
| Anonymous write | 381513 | 233074 | 161758 | 156199 |
| File fault-around, resident | 9966 | 11121 | 12766 | 10967 |
| Single shared page, cached | 45069 | 45539 | 16570 | 17215 |
| Single shared page, read from file | 1633 | 66 | 1915 | 27 |
| Present anonymous COW | 2230 | 2791 | 8396 | 7903 |
| Present file COW | 2082 | 2151 | 1248 | 1163 |
| Shared write notification | 0 | 0 | 1 | 1 |
| Huge, swap, device or private fill | 0 | 0 | 0 | 0 |
| Total | 445221 | 295332 | 203415 | 194173 |

The single shared page rows include both disk mappings and memory files. Of the warm starts, single memory-file resolutions were 32632 and 11249, disk writes 12491 and 5707, and single disk reads 482 and 286. The writes include private file writes, which enter `shared_fault` and then perform COW in the same resolution. `cow_fault` actually copied 968 and 2159 anonymous frames and 14629 and 6841 file frames for the warm starts. The other present COW resolutions may make a frame writable in place. An anonymous frame copied after a fork is a subset of the anonymous copies; these counters do not infer the origin of every COW entry.

`share_around` already maps up to 16 pages of a resident ext2 file for a read, private or shared, bounded by the region and page table, and its file-page cache can lend already read pages to it (`filemap_around_disk` in `filemap.c`). A store takes the file's single-page path. A memory file has `share` but no `around`. In the successful resident fault-around operations 155985 pages were mapped for Code and 158380 for Firefox warm, or 14.0 and 14.4 pages per operation. Linux's measured `fault_around_bytes` is also 65536, but its `filemap_map_folio_range` may map a complete larger file folio when it fits the file, region and page table. [Linux mm/filemap.c](https://github.com/torvalds/linux/blob/v6.18/mm/filemap.c).

Neither kernel allocated an anonymous transparent huge page during any start in these runs. Both had the 2 MiB policy at `madvise`. Linux had every smaller mTHP size disabled, and Rach2 has no smaller orders. Rach2's `huge_fault` otherwise supplies a 2 MiB page when `thp_region_allows` agrees, falling back to `anon_fault`, which backs one zeroed 4 KiB frame. Linux's `alloc_anon_folio` can back multiple pages when a smaller order is enabled; here none was. [Linux mm/memory.c](https://github.com/torvalds/linux/blob/v6.18/mm/memory.c). The difference between the kernels' fault counts here cannot be attributed to Linux allocating larger anonymous pages.

There were no new workingset refaults, scans, steals or pages swapped in or out on either kernel during the measured application starts. The scratch count of actual resident pages removed by `madvise` is more informative than its requested range sizes. The later run below tracks marked resident entries dropped by that call and counts their addresses that faulted again, clearing the mark on other unmaps. It is a bounded table with collisions (the last column); it can miss a recurrence, or count a virtual address reused by an intervening mapping change that did not take that entry through the unmap walk. It counts actual faults, leaving out pages brought in by a neighbour's fault-around.

| Rach2 scratch run | DONTNEED resident pages dropped | Addresses faulting again | FREE resident pages dropped | Addresses faulting again | Displaced marks | Host load before/after |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Code first | 71923 | 37971 | 0 | 0 | 101 | 6.40/7.27 |
| Code warm | 28601 | 21424 | 0 | 0 | 1676 | 8.05/13.02 |
| Firefox first | 2316 | 213 | 4581 | 2080 | 1999 | 7.27/8.05 |
| Firefox warm | 3584 | 2816 | 9939 | 5295 | 919 | 13.02/16.56 |

Rach2 implements both `MADV_DONTNEED` and `MADV_FREE` by calling `unmap_user_range` (`syscall_proc.c`). Linux leaves the resident pages of the latter marked for lazy freeing (`madvise_free_pte_range` in [mm/madvise.c](https://github.com/torvalds/linux/blob/v6.18/mm/madvise.c)). The warm Linux Firefox marked 3383 pages lazy-free and reclaimed none. This difference accounts for some of Firefox's extra base-page faults; it is much smaller than the whole excess. Code uses DONTNEED, which both kernels must implement by discarding the pages.

Linux's dynamic kprobe performance counters attached to the application's cgroup give the following function entries. An entry can be retried, and a file fault can enter both the map-around and single-page functions, so these rows must not be summed as faults. The functions inlined by the Linux build have no separate probe point. The probe runs used the Linux reference kernel, with the helper holding the application until the counters were open.

| Linux function entries | Code first | Code warm | Firefox first | Firefox warm |
| --- | ---: | ---: | ---: | ---: |
| do_anonymous_page | 280918 | 249456 | 182915 | 103919 |
| do_wp_page | 7044 | 5379 | 11310 | 8582 |
| filemap_map_pages | 13130 | 15252 | 14759 | 12777 |
| filemap_fault | 12314 | 12271 | 5539 | 5374 |
| shmem_fault | 10403 | 8107 | 6932 | 7274 |
| do_swap_page | 0 | 0 | 0 | 0 |
| do_huge_pmd_anonymous_page | 0 | 0 | 0 | 0 |
| madvise_free_single_vma | 0 | 0 | 345 | 267 |
| pgfault, cgroup | 324555 | 291424 | 222055 | 138850 |
| Host one-minute load before/after | 9.30/10.55 | 12.30/13.16 | 10.55/12.30 | 13.16/12.60 |

Warm VS Code has a similar count of anonymous first touches on both kernels. For Firefox, 156897 anonymous resolutions on Rach2 against 103919 entries of Linux's anonymous fault handler give the largest category of the excess, about 53000 events. The largest contribution in the per-process rows is the browser's main process, `.firefox-wrappe`, after its first window. Before that window, the sampled counts are much closer (193215 faults by window plus three seconds versus 65584 at the window on Rach2, and 133586 versus 63336 on Linux). The measurements identify the class of fault. They leave open why the main process touches so many more anonymous pages: the lazy-free difference accounts for only a few thousand, the policy and results exclude large anonymous pages, and neither kernel reclaimed memory. The amount of work done in the fixed interval and the application paths selected by the two systems can change the count.

## Cost of a fault

A static C program ran in the same guests. It wrote and synced a 64 MiB ordinary file, read it through `pread` to warm the cache, and mapped it privately eight times, touching each 4 KiB page in order. It also mapped eight anonymous ranges of the same size, marked MADV_NOHUGEPAGE, and wrote the first byte of each page. A child wrote a parent's populated 64 MiB private range after fork. `getrusage(RUSAGE_SELF)` before and after each touch loop gives the kernel time and faults; mapping, unmapping, fork and waiting are outside the timed intervals. The warm file read measured zero major faults on both kernels.

| Operation | Kernel | Faults | System CPU, s | us per fault | Host load before/after |
| --- | --- | ---: | ---: | ---: | --- |
| Cached file read, 8 maps | Rach2 | 8192 | 0.016000 | 1.953 | 2.29/2.29 |
| Cached file read, 8 maps | Linux | 632 | 0.002531 | 4.005 | 3.93/3.69 |
| Anonymous 4 KiB write, 8 maps | Rach2 | 131072 | 0.088000 | 0.671 | 2.29/2.29 |
| Anonymous 4 KiB write, 8 maps | Linux | 131072 | 0.142921 | 1.090 | 3.93/3.69 |
| Fork COW, 1 map | Rach2 | 16384 | 0.020000 | 1.221 | 2.29/2.29 |
| Fork COW, 1 map | Linux | 16384 | 0.031783 | 1.940 | 3.93/3.69 |

The file read demonstrates the large-file-folio effect despite the equal nominal fault-around window: 16 pages a fault on Rach2, about 207 on Linux, for the same 131072 page touches. When the parent has made its pages writable again after the fork, a separate write pass after MADV_FREE took 16384 minor faults and 0.012 s of system time on Rach2 (host load 2.29/2.29). Linux took zero faults and reported zero system time for that pass (host load 19.93/19.93, measured separately at 02:15). These controlled loops do not show a greater cost of an individual fault on Rach2. They exclude application work and use contiguous regions; they do not establish the cost of every fault of a browser, and Rach2's time accounting has 4 ms ticks.

## Where Firefox spends its kernel time

The whole-kernel profile at `bkl/profile` on the unmodified release gave 458 samples in a warm start. Its 55 fault samples, 388 system call and ioctl samples and 15 other samples represent the entire guest, including the compositor. The scratch kernel then restricted the profile and `bkl/calls` to the Firefox service by a flag set with each thread's cgroup membership. Linux's software CPU clock sampled kernel call chains at 1 ms, also restricted to the service. The two runs gave the following. The Rach2 tick is 4 ms; the sampler stops with interrupts off and can take a pending tick just after the interrupt restore, so the stack at that return identifies an interval more reliably than its exact instruction. Linux too has samples at interrupt restore. The profiles estimate time; they do not account it exactly.

| Entry | Rach2 samples | Rach2 estimated ms | Linux samples | Linux estimated ms |
| --- | ---: | ---: | ---: | ---: |
| Page fault | 94 | 376 | 250 | 250 |
| System calls | 551 | 2204 | 579 | 579 |
| Other | 5 | 20 | 29 | 29 |
| Total | 650 | 2600 | 858 | 858 |

There were no lost samples. The warm window plus three seconds took 4.387 s on Rach2 and 3.892 s on Linux. System CPU time from the process samples was 2.37 s on Rach2, and the Linux service counted 0.769 s. Host load before/after was 34.78/33.66 for Rach2 and 19.93/17.73 for Linux.

| Entry | Rach2 samples | Linux samples |
| --- | ---: | ---: |
| rename | 104 | 0 |
| poll | 103 | 76 |
| openat | 59 | 46 |
| futex | 42 | 70 |
| fsync | 29 | 0 |
| recvfrom | 27 | 0 |
| mmap | 20 | 0 |
| mprotect | 19 | 12 |

Of Linux's syscall samples, 282 had an entry or return on the stack but no named syscall handler. A zero in this table means no sample of that named handler. The calls themselves were counted in a further Linux run using dynamic kprobes on their entry functions, with host load 52.87/55.87. Rach2's counts are from the 650-sample service profile.

| System call | Rach2 calls | Linux entries |
| --- | ---: | ---: |
| poll | 176279 | 10945 |
| ppoll | 361 | 369 |
| recvfrom | 245567 | 17 |
| openat | 16461 | 15835 |
| rename | 185 | 8 |
| fsync | 40 | 23 |
| futex | 26990 | 18322 |
| mmap | 4768 | 4146 |
| mprotect | 5307 | 3022 |

The elapsed time over all recorded outer waits for the big lock in the Rach2 service was 0.528 s, including 0.141 s charged to poll, 0.045 s to recvfrom, 0.031 s to openat, 0.029 s to rename and 0.013 s to vector 14, the page fault. The holds totalled 0.869 s. These times sum over concurrent threads and may include the time a guest processor was descheduled. They must not be added to the sampling estimates as if they were disjoint CPU time. Linux has no corresponding kernel-wide lock.

The call profiles put most of the excess kernel CPU time in work outside the page fault handler. Two causes in the calls are clear.

* Rename walks the system's whole list of names of open files, in `vfs_name_same` and `vfs_name_rename` in `rach2/sys/fs/name.c` under `rename_names`. Forty-four samples found the interrupt restore from those walks, 0.176 s at the tick rate; other samples found their bodies. Thirty-seven more samples found the block request or flush submission in rename. The count of renames itself was much greater in this particular Rach2 start. The change that links the name records by directory, 7de071e7bc on `later/names-by-directory`, is already described in #6822 and was kept out of the fix-up by the owner. It addresses the name walks; a repeat is needed to measure its gain in a complete start.
* Part of openat's time was reads of PCI configuration space, 17 samples at the return of `pci_read_config32` inside `pci_list_take` and `pci_nth`; six more such samples came from getdents64. The sysfs PCI identification in `procfs.c` reads current configuration registers, and `pci_nth` rereads the function's registers even when a caller needs its cached identity. The repair would keep immutable identity data alongside the PCI list and invalidate it when a device is added or removed, leaving live status and resource queries live. The observed share is about 0.09 s in QEMU, whose configuration port accesses exit to the emulator. The effect on the LENOVO is unmeasured.

* The number of socket calls itself varies greatly. In the same 650-sample run, 59 of poll's 103 samples found the interrupt restore from `file_ops_lock` in `poll_scan`. Poll alone took 2063488 outer holds of the big lock. `poll_fd` asks each descriptor under that lock unless `file_poll_unlocked` admits its operations (`io/poll.c`, `syscall_fs.c)). The IPv4 and IPv6 sockets use the locked path. Pipes, Unix sockets and the anonymous descriptors observed here ran without the big lock.

A separate scratch count of poll's timeout and return, and of the family and result of recvfrom, found the following in the warm Firefox start ending at 4.11 s, with host load 22.38/20.31. Its 112380 polls included 80097 positive-timeout polls that had a ready answer and 1 that expired, 18034 zero-timeout polls with nothing ready, 11423 zero-timeout polls with readiness and 2825 infinite-timeout polls with readiness. No poll returned an error. Of those calls the Socket Thread made 78451 and the main thread 31486.

| Observation | Count |
| --- | ---: |
| IPv4 socket poll questions | 555417 |
| IPv4 ready answers | 177950 |
| IPv4 POLLOUT answers | 177086 |
| IPv4 POLLIN answers | 888 |
| IPv4 error or hangup answers | 0 |
| IPv4 recvfrom calls | 180216 |
| IPv4 recvfrom returning EAGAIN | 178201 |
| IPv4 recvfrom returning data | 2013 |
| IPv4 recvfrom returning zero | 2 |
| Socket Thread recvfrom calls | 180206 |

The poll counters showed that the extra calls are driven primarily by the browser's Socket Thread and are associated with IPv4 sockets that can write while its receives find no data. The largest opportunity in the poll path is fewer repeated calls and fewer big-lock takes per descriptor. A repair to the second part would need to give the socket readiness path its own synchronization, including the receive queue, TCP state, shutdown and error flags, and wait queue life. The 59 samples at the lock's return represent 0.236 s in this run; the lock wait estimate for poll is 0.141 s. Simply declaring the operation unlocked would be unsafe.

## Matching the network activity

The Socket Thread's repeating receives were on IPv4 TCP streams. In another run of the normal QEMU backend, with the default route removed, it made 132334 IPv4 receives (131092 returned EAGAIN) and 67915 polls in the 4.243 s warm interval. Connect and send calls on those streams were few, 28 and 138 respectively. The thread's per-descriptor counters in one run gave 32617 POLLOUT answers and 32616 EAGAIN receives for one descriptor, and 29532 of each for another. Rach2's `socket_poll` in `network/socket/socket.c` adds POLLOUT for an established TCP stream with send room. `do_recvfrom` in `syscall_net.c` calls `stream_recv` for TCP, which returns EAGAIN when an empty receive buffer is read in nonblocking mode. Both are normal socket results. Firefox's service asks NSPR to poll the active sockets and calls their handlers for the returned flags (`nsSocketTransportService::Poll` and its caller in [nsSocketTransportService2.cpp](https://searchfox.org/firefox-main/source/netwerk/base/nsSocketTransportService2.cpp)). These observations identify the busy loop and the expensive locked path it runs; they do not establish an incorrect readiness result or the browser's reason for making so many receives.

Removing the default route leaves QEMU's connected network and its services available. To bound this effect, the same scratch kernel was booted with the user network's `restrict=on` option, which preserves the configured SSH forward but prevents ordinary traffic outside the virtual network. Both with the default route removed and with it restored for a subsequent start, the repeated IPv4 receives disappeared.

| Warm start | Minor (sampled) | Major (sampled) | System CPU, s (sampled) | Poll | recvfrom | Host load before/after |
| --- | ---: | ---: | ---: | ---: | ---: | --- |
| Rach2 normal backend, route removed | 191177 | 26 | 1.85 | 67915 | 132334 | 10.23/9.42 |
| Rach2 restricted backend, route removed | 136917 | 28 | 1.02 | 10795 | 0 | 12.47/13.39 |
| Rach2 restricted backend, route restored | 134556 | 17 | 0.81 | 10702 | 0 | 13.39/13.45 |
| Linux restricted backend, route removed | 135415 | 0 | 0.53 | 10387 | 13 | 6.37/5.47 |

The Rach2 recvfrom counts are IPv4 only; Linux's probe counts every recvfrom entry. The restricted Linux service as a whole counted 141426 faults, zero major, and 0.614 s of system CPU. Its anonymous fault handler was entered 106740 times and madvise marked 3597 pages lazy-free, reclaiming none. The reduction of about 54000 sampled minor faults and 0.83 s of sampled system CPU on Rach2 is of the same size as much of the original difference with Linux. The two kernels' sampled fault counts under the restricted backend now agree within 1502 minor faults. This establishes that the initial excess in the guest's warm Firefox start depends on the network activity during that interval. It leaves open the kernel or application's reason for the TCP loop with the normal QEMU backend and its incidence on the LENOVO. The dominant measured kernel work in that loop is the repeated poll and recvfrom calls; their per-descriptor locking amplifies it on Rach2.

## Connected starts

The manager asked for three starts on each kernel with the ordinary QEMU network and the default route present, after the testing host's kernel checks ended (#6835). The guest generation was rebuilt with the same two applications and strace available for a possible follow-up trace. Each start used a new Firefox profile, nobody signed in, and Firefox opened the same local HTML file with the title Startup study. We measured from launch to three seconds after the window with that title first appeared. The guests ran in turn, Rach2 from 02:40 to 02:41 and Linux from 02:42 to 02:43 UTC+6. The guest reported two IPv4 default entries on Rach2 and one on Linux.

Rach2's scratch kernel counted entries of poll, recvfrom calls and their EAGAIN returns within the entire Firefox service. Linux counted the same entries with dynamic kprobes and the tracepoint `sys_exit_recvfrom` filtered for return value -11, restricted to the service. The per-process samples give both kernels' minor and major counts and the sampled system CPU.

| Kernel | Start | Elapsed, s | Poll calls | recvfrom calls | recvfrom EAGAIN | Minor | Major | System CPU, s | Host load before/after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | --- |
| Rach2 | 1 | 6.033 | 149148 | 121348 | 120343 | 200849 | 2284 | 3.16 | 4.31/4.41 |
| Rach2 | 2 | 5.294 | 170493 | 133379 | 130302 | 248492 | 23 | 2.66 | 4.41/4.30 |
| Rach2 | 3 | 5.092 | 693103 | 93929 | 91143 | 263933 | 10 | 2.59 | 4.30/4.09 |
| Linux | 1 | 4.506 | 131279 | 105191 | 100915 | 230315 | 430 | 1.83 | 1.45/1.22 |
| Linux | 2 | 4.252 | 126348 | 92773 | 88288 | 232012 | 0 | 1.47 | 1.22/1.41 |
| Linux | 3 | 4.275 | 125924 | 96522 | 92176 | 244710 | 0 | 1.47 | 1.41/1.29 |

Linux's cgroup system CPU was 1.946, 1.563 and 1.557 s, and its complete service fault counts were 236776, 238056 and 250744. The [process rows](start-faults/processes.tsv) also cover these starts.

The repeated receives run on Linux in all three starts. In the earlier comparison, the route removal and the backend left different network work running on the two guests. Under the ordinary connected backend the volume of EAGAIN receives is of the same order on both kernels, and so are the sampled fault counts. Rach2 does more polling and spends more time in the kernel. Its extra polls and the big-lock takes of its IPv4 descriptor readiness path are the performance finding, beside the name walks. The manager's conditional request to follow the connect and SO_ERROR sequence on both kernels was for a loop exclusive to Rach2; that condition did not occur.

## What is owed

The upper bound on the direct reduction from lazy MADV_FREE in the refault run is the 5295 observed returned addresses (about 4 ms at the controlled anonymous fault cost, beside the time for the discarded entries' unmap and translation flushes). Its repair would require the anonymous page manager to retain the contents until reclaim or a new write, with the corresponding LRU, reverse-map and fork/COW treatment, and the madvise interface in `syscall_proc.c`.

The file-read loop establishes a gain that larger file folios or wider adaptive fault-around could offer (about 13.5 ms of kernel time for 512 MiB of cached sequential reads in the comparison). The changes would touch the file-page cache, `filemap_around_disk`, `share_around` and page-table/reverse-map installation and reclaim. The warm Firefox result gives only about 11000 successful ext2 fault-around resolutions, and the work of installing the extra entries remains. The actual startup gain is unmeasured. No anonymous huge-page difference between the two guests supports changing that policy for these programs.

The next release's performance work can address the locked stream-socket readiness path and the name cache walks, with connected starts and the LENOVO's network for the comparison. The repeated EAGAIN receives themselves are common to both kernels. The counts do not establish a wrong TCP readiness result or a memory-manager fault as the explanation of the original Firefox result.

The study built and booted the released x86-64 kernel and scratch kernels in QEMU on WSL. It used the same applications in a guest on Linux 6.18.67, including the three connected starts. No suite, review, install or LENOVO step was run.

## Cost of the socket calls

Issue #6839 follows the connected starts. The earlier measurements name Linux 6.18.67, which is also the kernel of this comparison. The x86-64 Rach2 kernel is from later/volume-study at 4e0b3d5a52, whose poll, receive, syscall entry and big-lock code agree with 5abdd7f231. Both guests ran in turn on WSL under KVM, with four processors, 8 GiB, virtio devices, the normal QEMU user network and fresh overlays of one 12 GiB disk. The disk held a cached NixOS desktop generation with Firefox 162.0. No other guest of this study ran alongside them. The measured runs were from 02:58 to 03:08 UTC+6 on December 23. Host load was not recorded for these rows.

[The measurement program](start-faults/socket-calls.c) is one static x86-64 executable on both machines (GCC, -O2). A TCP listener on 127.0.0.1 accepts a connection and keeps the peer open without sending data. The measured thread runs 500000 iterations of poll for POLLOUT (one descriptor, 1 ms timeout), recvfrom with MSG_DONTWAIT and a one-byte buffer, or the two calls in that order. Every poll must report POLLOUT alone and every receive must return EAGAIN. The second set runs alongside three threads that repeatedly call getsockname on independent IPv4 sockets and getpid. This load contends for the Rach2 big lock with no network data or shared socket state. The measured thread's monotonic time and RUSAGE_THREAD system CPU time are divided by the number of iterations, so a pair costs two calls. Rach2's stock kernel ran with `rach2.cycleaccount` for its existing bkl/calls counters. Its system CPU time has the granularity of its accounting ticks.

| Other threads | Iteration | Rach2 elapsed, us | Linux elapsed, us | R/L | Rach2 system, us | Linux system, us | R/L |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | poll | 0.306 | 0.609 | 0.50 | 0.240 | 0.440 | 0.55 |
| 0 | recvfrom | 0.134 | 0.405 | 0.33 | 0.112 | 0.219 | 0.51 |
| 0 | pair | 0.440 | 0.991 | 0.44 | 0.376 | 0.612 | 0.61 |
| 3 | poll | 0.926 | 0.605 | 1.53 | 0.848 | 0.432 | 1.96 |
| 3 | recvfrom | 0.699 | 0.442 | 1.58 | 0.648 | 0.267 | 2.42 |
| 3 | pair | 1.634 | 1.049 | 1.56 | 1.512 | 0.697 | 2.17 |

The same calls cost less on Rach2 in the single-threaded measurements. With competing calls, the system CPU cost of the pair rises fourfold on Rach2, and by 14% on Linux. The existing big-lock counts identify much of the increase. Each call took the big lock once. The following are the totals of 500000 iterations in the same stock-kernel run, divided by the syscall counts. The wall column excludes the portion of the architectural entry and return outside `syscall_run`; a hold includes the body of the call that ran under the lock, and a wait precedes its hold. A pair's two lines come from the same measurement.

| Other threads | Loop | Call | Wall, us | Held, us | Wait, us |
| ---: | --- | --- | ---: | ---: | ---: |
| 0 | poll | poll | 0.258 | 0.035 | 0.003 |
| 0 | recvfrom | recvfrom | 0.089 | 0.058 | 0.001 |
| 0 | pair | poll | 0.254 | 0.035 | 0.004 |
| 0 | pair | recvfrom | 0.093 | 0.058 | 0.001 |
| 3 | poll | poll | 0.857 | 0.089 | 0.475 |
| 3 | recvfrom | recvfrom | 0.617 | 0.118 | 0.417 |
| 3 | pair | poll | 0.892 | 0.090 | 0.511 |
| 3 | pair | recvfrom | 0.591 | 0.114 | 0.408 |

In the paired loop with three other threads, 0.919 us per pair was spent waiting for the big lock, 61% of its measured 1.512 us of system CPU. This wait alone exceeds the difference of 0.815 us between the system CPU cost of the pair on this Rach2 run and Linux's. Linux's measured pair time shows little increase under the same independent calls. The increase in the measured Rach2 hold time includes the cost of transferring the lock and other shared cache lines between processors.

The second scratch build adds cycle intervals to `smp_calls_show` in `proc/smp.c`, reset with bkl/calls and scoped to the measured thread. It records the descriptor lookup (`fd_get`), the lock's take, the locked readiness operation and release (`poll_fd`), the allocation of `poll_wait`'s two arrays and its teardown, and the body of `sys_poll`. For recvfrom it records each of the two descriptor lookups (`socket_call`, `do_recvfrom`), the lock take, the legacy socket call and release, the nested stream read (including its receive lock), and the whole `sys_recvfrom` body. Each region has its own count and accumulated cycles, converted to microseconds at readout. The table uses the paired measurements, in nanoseconds per call, with one descriptor question per poll. The entry/return column subtracts the whole syscall body from the existing `wall_us` total. It includes the dispatcher's work before and after the handler, within the measured entry. The lock take includes the wait, whose separate value is from the existing big-lock counters. The receive body's descriptor lookup is subtracted from its socket-work column. The final column is the unassigned portion of the measured syscall body, including instrumentation, poll's descriptor array allocation and user copies, deadline handling and scan loop.

| Other threads | Call | Wall | Entry/return | Descriptor | Lock take | Of which wait | Socket body | Lock release | Poll table setup | Poll table end | Other body |
| ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | poll | 407 | 29 | 7 | 45 | 6 | 7 | 16 | 31 | 22 | 250 |
| 0 | recvfrom | 250 | 29 | 14 | 47 | 2 | 71 | 17 | 0 | 0 | 73 |
| 3 | poll | 909 | 56 | 11 | 435 | 339 | 7 | 38 | 33 | 25 | 304 |
| 3 | recvfrom | 802 | 63 | 21 | 512 | 416 | 74 | 52 | 0 | 0 | 80 |

The nested stream read took 24 ns per call in each paired row of this scratch run. The added measurements themselves cost time. Without competing threads, the instrumented pair's 0.657 us of measured wall time exceeds the stock run's 0.347 us. With competing threads, wait times differ between runs, since adding time inside the lock changes the contention. The table identifies where time goes and gives the size of the components under instrumentation. The stock-kernel numbers above give the comparison of costs without these probes. In the contended scratch run most of the additional time is again at the lock take, while the readiness computation, stream read and poll table allocation and teardown change little.

### Connected Firefox profile

The scratch kernel also ran a connected Firefox start on the same four-processor QEMU setup, with the test account on the desktop. For this disk the generation was built with Python and wlrctl for the monitor. Firefox 162.0 ran in a fresh profile in one user service with `ExitType=cgroup`. The monitor checked the window with wlrctl and summed each process's last stat sample; the scratch counters and the whole-kernel tick profile were filtered to that service's cgroup. The default route was present. The first window titled Startup study appeared after 2.709 s and the measurement ended at 5.741 s. The last per-process samples sum to 3.13 s of user CPU and 3.30 s of system CPU, with the same limitations as the earlier process samples.

The first run made 131159 polls and 91785 receives. The polls asked 598976 descriptor questions and took the big lock 336710 times. The 91769 receive lock takes were almost one per receive. The table gives the measured interval totals in milliseconds across the service's threads. The descriptor questions include all descriptor kinds and the socket work includes the dispatch of non-socket descriptors. The stages are accumulations of elapsed intervals, including interrupt and scheduling effects where those occur, and are not independent CPU samples.

| Stage | Poll, ms | recvfrom, ms |
| --- | ---: | ---: |
| Descriptor lookups | 9.904 | 2.859 |
| Lock decision and take | 98.571 | 54.392 |
| Of which big-lock wait | 69.993 | 44.350 |
| Readiness question or receive body | 10.171 | 33.587 |
| Lock release | 9.635 | 2.171 |
| Poll table allocation | 7.142 | 0 |
| Poll table end | 10.129 | 0 |
| Dispatcher before and after handler | 14.639 | 7.113 |

Poll's full call wall total was 45.084 s across concurrent threads, dominated by sleeping waits. The full recvfrom wall total was 0.110 s. Neither is a system CPU measurement. The lock waits together took 0.114 s, as timed at the lock itself. The nested stream-read counter recorded 27.309 ms in 91757 stream reads, including those reached via the other read call forms.

The tick profile gives the approximate running kernel cost of each call and the rest of the work. It samples every 4 ms of kernel execution with interrupts enabled, including exceptions, and misses intervals with interrupts off, including the big-lock spin. There were 906 samples and none lost. The measured poll and recvfrom shares were 81 and 27 samples, or 0.324 and 0.108 s (12% of the combined profile). The rest was:

| Entry | Samples | Estimated time, ms |
| --- | ---: | ---: |
| Page faults | 200 | 800 |
| fsync | 92 | 368 |
| futex | 77 | 308 |
| openat | 69 | 276 |
| rename | 60 | 240 |
| mmap | 30 | 120 |
| mprotect | 25 | 100 |
| write | 24 | 96 |
| Other system calls | 185 | 740 |
| Kernel outside a named entry | 36 | 144 |

The profile totals 3.624 s, an estimate from sampling, against the process samples' 3.30 s of system CPU. The 0.432 s assigned to poll and recvfrom and the separately timed waits locate the repeated calls' cost. In this startup the rest is substantial, particularly faults, fsync, futex, openat and rename. The study's controlled pair explains the effect of competing kernel work, while the connected start confirms that many descriptor questions of the browser take the same lock. The tick samples cannot give an exact partition of the application's system CPU into spinning and running intervals.

A further scratch build counts the handler intervals of recvfrom calls returning EAGAIN and the complete `poll_fd` question on an IPv4 stream socket, including its lock and probes. In the second connected start the window appeared in 2.618 s and the measurement ended at 5.665 s. The sampled user and system CPU times were 2.96 and 3.17 s. The results agree in scale with the first start, with the following counts and times:

| Observation | Count | Total interval, ms |
| --- | ---: | ---: |
| Poll calls | 116606 | 44215.122 |
| All descriptor questions measured in the poll scan | 484511 | |
| IPv4 stream questions in poll_fd | 247458 | 142.762 |
| Poll big-lock takes | 251683 | 33.278 held, 98.892 waiting |
| recvfrom calls | 78319 | 105.789 |
| recvfrom returning EAGAIN | 75793 | 43.637 (handler) |
| recvfrom big-lock takes | 78306 | 30.151 held, 53.076 waiting |

The EAGAIN receives are 96.8% of all recvfrom calls, and the complete measured IPv4 stream questions average 0.577 us each. Their intervals include the scratch measurements. The second profile had 876 samples, none lost, of which 63 were poll and 32 recvfrom (0.380 s, 10.8%). Most of the other samples were again page faults (192), fsync (103), openat (90), rename (73) and futex (51). The repeated calls are substantial but the measurements give no basis for assigning the whole startup difference to them. The cost of unrelated calls and the number of polls also matter.

### Work for the next release

Task 6856 did the first two points below for poll, recv, recvfrom without an address and read: [tcp-ready.md](tcp-ready.md).

The measured extra cost under the competing calls is mostly lock waiting. Avoiding that wait safely is a larger change than removing an extra descriptor lookup or an allocation. `socket_poll` reads the live TCP control block, ring positions, shutdown, error, listener queue and connection state. `stream_readv_locked` reads the receive queue and then may consume an error, see the end of input, read or wait. `recv_lock` serializes readers; it does not serialize the TCP input and timer paths. The poll descriptor is held for the syscall by `fd_get` on shared descriptor tables, but that alone does not hold the TCP control block in place. The network's big lock is also the ordering of the producers of the socket's readiness.

* First give stream sockets a readiness record in the socket itself, with its own lock, published by the TCP and socket paths under the network lock. Include send room, readable bytes, FIN, shutdown, connect and error state, the listener queue and the final state, and update it before waking the socket's queue. The record must remain valid for the life of the socket, even when its TCP control block is detached. `socket_poll` can then read it without looking into the TCP control block. Audit the lock order of the queue wake and epoll callbacks: release the readiness lock before invoking them, including on close. Preserve the current queue lifetime through the descriptor and epoll references, the poll file/rescan/sleep sequence and the wake-free path. Start with the IPv4 and IPv6 stream readiness operation, leaving other families on their current path.
* Use the same record for the nonblocking stream receive that can establish a valid empty result in one observation. The fast answer must check the descriptor, flags and user address conditions that the current call checks before giving EAGAIN, including the open description's nonblocking flag. It must agree with the regular call for zero length, MSG_PEEK, MSG_WAITALL, shutdown, errors and a closed or connecting stream. Anything requiring data, an error's consumption or a wait goes to the existing locked path and checks the state again. Audit read, recv, recvfrom, recvmsg and the syscall ABI variants so that an optimization of recvfrom preserves their shared contract.
* Prove both with the socket and poll cases on i686 and x86-64 and the lock-checking kernel. Add narrow races for a concurrent descriptor close or replacement and final socket release, input arriving on the scan-to-enqueue boundary, the last send-room byte and an ACK, FIN, reset, shutdown and connect completion with SO_ERROR. Check poll, select and epoll, including edge-triggered and one-shot registrations, with the waiters on different processors. Re-run the controlled three-thread measurement and connected Firefox starts under the same conditions, recording both calls and measured kernel CPU.

This requires synchronized changes across the socket and TCP state producers, the poll dispatch and the receive path, plus the race cases. A flag that merely makes the present readiness operation unlocked, or an empty receive that looks into the live ring without that synchronization, has no such proof. The repair is accordingly planned here for the next release. There is no change to the fix-up kernel.

The comparison and the scratch builds ran only in QEMU on WSL, x86-64. The small program compiled and completed all six rows on both kernels. Two counted connected Firefox starts reached the named window and the later boundary. The setup attempts with an oversized cached closure, a Linux initrd for a different partition layout, cached generations without the required tools or matching development login, and a fresh profile whose directory had not been made supplied no measurement. The system was never installed. There is no kernel repair to link or run on i686 and no suite, review, or LENOVO step was run.

## Cost of faults on four processors

Issue #6841 compares the cost of each fault when several threads run in one space. The stock Rach2 kernel is the head of later/volume-study at 7455d73cf8, including the changes to the reclaim of zero pages since the installed release. The reference is Linux 6.18.67. The guests ran one at a time in QEMU under KVM on WSL, four processors and 8 GiB each, on fresh overlays of the same 12 GiB installed disk. Its cached NixOS desktop generation has Firefox 162.0. The boots used its console target with no graphical seat and a restricted user network. The first guest was started after 03:45 on December 23 (UTC+6). Its old generation did not accept the clone's development key and supplied no measurement. Both rounds below used a fresh disk of a generation that accepted that key. They ran from 03:49 to 03:55, with the second scratch boot ending after the second round. The testing host was busy throughout.

[The measurement program](start-faults/page-faults.c) is the same static x86-64 executable on both kernels (GCC, -O2). It starts one or four touching threads in one address space; each touches the first byte of every 4 KiB page of a distinct 256 MiB mapping. The anonymous and fork COW mappings have MADV_NOHUGEPAGE. For the latter, the parent fills its pages before the fork, keeps them while the child changes them, and checks their contents after the child ends. The file is on the ext2 data partition, through Linux's ext4 driver in that guest. It is written, synced and read back to put its pages in the cache before the read loop. Each thread reads eight distinct private mappings of that same file in order and checks the sum of the bytes touched. The eight mappings make the timed interval longer without increasing the cached file's size. In the third configuration one touching thread runs beside three threads making getsockname on independent IPv4 sockets and getpid calls in the same address space. The program creates the mappings, forks where needed and has its touching threads ready before their timed passes. Each measured thread takes its own monotonic time and RUSAGE_THREAD counts and CPU times around the touch loop. Mapping, file preparation, fork, joining and freeing the mappings are outside these intervals. Each invocation runs in its own service cgroup with MemoryAccounting=yes.

Each anonymous or COW thread made 65536 minor faults, no major faults, in every stock run on both kernels. Each file thread touched 524288 pages. Rach2 made 32768 minor faults per thread with no major faults. Linux made 2168 minor faults in either single-toucher case in both rounds, and in the four-toucher case 8671 minor and 3 major faults in round one, 8673 minor and 25 major faults in round two. Neither guest reported a rise in the scan, steal or swap I/O counts over its run. [The thread rows](start-faults/page-fault-rows.tsv) give all counts and times, with the host's one-minute load before and after each invocation.

### Comparison without added probes

The pairs of values in the next two tables give rounds one and two respectively. System CPU per fault is the sum of the touchers' system CPU times divided by their total minor and major faults; per page divides the same time by the number of page touches. R/L is the ratio of Rach2 to Linux for the same row of the same round. Elapsed time is also summed over the touching threads, so its per-page and per-fault figures are mean costs for the touchers rather than the throughput of their group. Rach2's stock kernel booted with rach2.cycleaccount for its existing bkl/calls counters. Its system CPU measurements have 4 ms resolution.

| Operation | Touchers / other threads | Rach2 system us/fault | Linux system us/fault | R/L per fault | Rach2 system us/page | Linux system us/page | R/L per page |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Anonymous write | 1 / 0 | 2.625, 2.380 | 1.428, 2.584 | 1.84, 0.92 | 2.625, 2.380 | 1.428, 2.584 | 1.84, 0.92 |
| Anonymous write | 4 / 0 | 5.508, 3.860 | 1.996, 2.793 | 2.76, 1.38 | 5.508, 3.860 | 1.996, 2.793 | 2.76, 1.38 |
| Anonymous write | 1 / 3 | 1.831, 1.099 | 1.371, 1.296 | 1.34, 0.85 | 1.831, 1.099 | 1.371, 1.296 | 1.34, 0.85 |
| Cached file read | 1 / 0 | 1.709, 2.441 | 3.104, 4.263 | 0.55, 0.57 | 0.107, 0.153 | 0.013, 0.018 | 8.32, 8.66 |
| Cached file read | 4 / 0 | 6.195, 5.859 | 5.168, 4.720 | 1.20, 1.24 | 0.387, 0.366 | 0.021, 0.020 | 18.11, 18.71 |
| Cached file read | 1 / 3 | 1.099, 1.831 | 2.624, 3.831 | 0.42, 0.48 | 0.069, 0.114 | 0.011, 0.016 | 6.33, 7.22 |
| Fork COW | 1 / 0 | 2.197, 3.967 | 1.790, 1.816 | 1.23, 2.19 | 2.197, 3.967 | 1.790, 1.816 | 1.23, 2.19 |
| Fork COW | 4 / 0 | 99.152, 96.909 | 21.404, 22.791 | 4.63, 4.25 | 99.152, 96.909 | 21.404, 22.791 | 4.63, 4.25 |
| Fork COW | 1 / 3 | 20.447, 20.874 | 22.017, 25.620 | 0.93, 0.81 | 20.447, 20.874 | 22.017, 25.620 | 0.93, 0.81 |

| Operation | Touchers / other threads | Elapsed R/L per fault | Elapsed R/L per page | Rach2 load before/after | Linux load before/after |
| --- | --- | ---: | ---: | --- | --- |
| Anonymous write | 1 / 0 | 1.69, 0.87 | 1.69, 0.87 | 28.57/28.57, 32.10/32.33 | 26.90/26.90, 33.27/33.27 |
| Anonymous write | 4 / 0 | 2.42, 1.26 | 2.42, 1.26 | 28.57/28.57, 32.33/32.33 | 26.90/26.90, 33.27/33.27 |
| Anonymous write | 1 / 3 | 2.02, 0.96 | 2.02, 0.96 | 28.57/27.97, 32.33/32.33 | 26.90/26.90, 33.27/33.27 |
| Cached file read | 1 / 0 | 0.63, 0.64 | 9.56, 9.75 | 27.97/27.97, 32.33/32.63 | 26.90/26.90, 33.27/33.27 |
| Cached file read | 4 / 0 | 0.94, 0.88 | 14.20, 13.25 | 27.97/27.57, 32.63/32.63 | 26.90/26.90, 33.27/33.27 |
| Cached file read | 1 / 3 | 0.60, 0.79 | 9.02, 11.95 | 27.57/27.57, 32.63/33.06 | 26.90/26.90, 33.27/33.27 |
| Fork COW | 1 / 0 | 1.13, 2.24 | 1.13, 2.24 | 27.57/27.57, 33.06/33.06 | 26.90/26.90, 33.27/32.45 |
| Fork COW | 4 / 0 | 4.35, 4.05 | 4.35, 4.05 | 27.57/27.58, 33.06/33.13 | 26.90/26.90, 32.45/32.45 |
| Fork COW | 1 / 3 | 0.93, 0.79 | 0.93, 0.79 | 27.58/27.58, 33.13/33.92 | 26.90/26.75, 32.45/32.45 |

The single-thread anonymous costs vary substantially between rounds. Four anonymous faulting threads cost more per page on Rach2 in both rounds, but the ratio ranges from 1.38 to 2.76. The high host load and the variation preclude assigning a fixed factor to this case. The file mapping and four-thread COW results repeat. The file's sequential read maps 16 pages per fault on Rach2 and about 242 on Linux, whose larger file folios map beyond the 64 KiB window. Even though a single fault costs less on Rach2 with one toucher, the cost per page is much greater. Four COW touchers cost 4.25 to 4.63 times Linux's system CPU per copied page. Both kernels become much dearer when the other processors run threads of the space whose translation changes, even when those threads make calls on sockets. In that configuration Rach2's single COW toucher cost about 20 to 21 us/page in both rounds, against 22 to 26 on Linux.

### Counts in the fault path

[The scratch changes](start-faults/page-fault-counters.diff) add per-processor cycle and operation counts to bkl/calls, reset before each invocation. They count threads named fault-study, inside user page-fault handling, except for the C entry and return intervals. `entry` is the exception router through its lock decision, `handler` is its dispatch through the handler's return, and `leave` is the C return path. The assembly's register saves and restores and the processor's exception delivery and return lie outside those intervals. The other counters time `vm_find`, `alloc_user_frame` including `mem_charge` and its frame-lock take, `paging_zero_frame` or `paging_copy_frame`, `mm_ptl_lock` and `mm_ptl_unlock`, the outer region lock in `fault_resolve`, `mm_resident_add`, `fault_count` and outer `bkl_enter`. The existing vector 14 counters give the actual big-lock holds and waits. The names are set just before the threads' initial clock calls, so the scratch counters include a few faults outside the timed touch loops. There is no change to the kernel's fault decisions. [The stage rows](start-faults/page-fault-stages.tsv) give each count and its accumulated microseconds, including both stock rounds' vector 14 totals.

The first scratch round ran at host loads between 25.97 and 26.33. Each interval below is in ns per handler entry, including waits, interrupts and any time the host delayed the processor during it. The handler contains the other parts except for the entry and leave. The two page-table-lock columns measure its take and its release including the restore of interrupts, which can service pending interrupts before returning. The same thread's measured regions can be nested, and the intervals of different threads can overlap. The extra probes perturb both timing and contention. For example, the first scratch anonymous single-touch row reported 0.080 s system CPU against 0.172 s on the stock kernel in the first round. These intervals locate work under instrumentation and are not an exact decomposition of stock-kernel system CPU.

| Operation | Touchers / other threads | Handler entries | Handler | Entry + leave | Region lookup | Page-table take | Page-table release | Region lock take + release | Big-lock take | Big-lock wait |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Anonymous write | 1 / 0 | 65538 | 900 | 29 | 24 | 13 | 11 | 20 | 0 | 0 |
| Anonymous write | 4 / 0 | 262146 | 2743 | 31 | 23 | 424 | 14 | 26 | 0 | 0 |
| Anonymous write | 1 / 3 | 65538 | 1120 | 34 | 24 | 14 | 14 | 18 | 0 | 0 |
| Cached file read | 1 / 0 | 32770 | 1984 | 30 | 38 | 15 | 34 | 18 | 0 | 0 |
| Cached file read | 4 / 0 | 131074 | 5723 | 31 | 47 | 2493 | 44 | 35 | 0 | 0 |
| Cached file read | 1 / 3 | 32770 | 2251 | 39 | 37 | 17 | 26 | 21 | 10 | 10 |
| Fork COW | 1 / 0 | 65538 | 2149 | 29 | 30 | 15 | 19 | 18 | 0 | 0 |
| Fork COW | 4 / 0 | 262146 | 75671 | 95 | 71 | 27834 | 23472 | 81 | 0 | 0 |
| Fork COW | 1 / 3 | 65538 | 21049 | 53 | 50 | 28 | 192 | 50 | 0 | 0 |

The allocation column below includes the frame-lock take and cgroup charge columns. The cgroup counter is the call of `mem_charge` from `alloc_user_frame` (the controller's `mc_charge`, which takes the scheduler and memory-controller locks and updates the group and its ancestors). RSS is the count of a changed resident entry in the address space, distinct from the cgroup's frame charge. Clear and copy count the respective operations as reached by the fault. On the file reads 524290 or 2097154 RSS operations were counted, and no user frame allocations. On the COW rows the copy counts were 65536 or 262144, as intended.

| Operation | Touchers / other threads | Frame allocation | Frame-lock take | Cgroup charge | Clear or copy | RSS | Fault count |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Anonymous write | 1 / 0 | 107 | 8 | 44 | 308 | 18 | 7 |
| Anonymous write | 4 / 0 | 508 | 103 | 242 | 753 | 49 | 12 |
| Anonymous write | 1 / 3 | 126 | 8 | 60 | 284 | 18 | 8 |
| Cached file read | 1 / 0 | 0 | 0 | 0 | 0 | 230 | 8 |
| Cached file read | 4 / 0 | 0 | 0 | 0 | 0 | 312 | 8 |
| Cached file read | 1 / 3 | 0 | 0 | 0 | 0 | 266 | 8 |
| Fork COW | 1 / 0 | 91 | 7 | 38 | 1328 | 7 | 7 |
| Fork COW | 4 / 0 | 1084 | 72 | 521 | 3140 | 14 | 27 |
| Fork COW | 1 / 3 | 361 | 13 | 187 | 631 | 15 | 12 |

The stock and scratch vector 14 counters agree that neither anonymous nor COW faults took the big lock in these runs. Each file row on either build took it 64 times, against 32770 or 131074 entries. The greatest stock wait for those takes was 1182 us in the second file row with three other callers. The four anonymous touchers compete for the page-table lock, frame allocation and cgroup charge, and take longer to clear memory. No one measured part accounts for most of those faults. For four file touchers the page-table take alone accounts for about 44% of the handler interval. The excess in the four-thread COW row is much larger, and the two page-table-lock intervals account for about 68% of its measured handler time.

### The COW shootdown

In `cow_fault` (mm/paging.c) the fault first copies the old frame, then `page_change_begin` takes the space's page-table lock. After checking the old entry again, it changes the entry and calls `paging_flush_dir` while still holding that lock. `paging_flush_range` drops the local translation and calls `smp_tlb_shootdown`. `tlb_shoot` (proc/smp.c) takes `ipi_lock`, finds the other processors running the space, sends requests and waits until each has invalidated its translation. Only then does the COW fault let go of the page-table lock and drop the old frame's mapping reference. For simultaneous COW copies at distinct addresses of the same space, the lock is occupied while each of these flushes runs. Processors spinning with interrupts off service pending TLB requests while they spin. Restoring interrupts at a lock's release can also service a pending request before returning.

A second scratch build [extends the counters](start-faults/page-fault-shootdown.diff) to measure `tlb_shoot`, its IPI-lock take, sending, waiting and release, and the number of requests sent or left for the hypervisor's deferred flush. It ran the three COW rows after round two, host load 35.56/35.56, 35.56/35.45 and 35.45/35.45 respectively. Times are microseconds per handler entry. The target columns count actual requests per call of `tlb_shoot`.

| Touchers / other threads | Handler entries | Shootdowns | IPIs per shootdown | Deferred per shootdown | Handler, us | Page-table take | Page-table release | Shootdown | IPI-lock take | Send | Wait | IPI-lock release |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1 / 0 | 65538 | 65536 | 0.000 | 0.0000 | 2.187 | 0.026 | 0.035 | 0.213 | 0.011 | 0.008 | 0.052 | 0.012 |
| 4 / 0 | 262148 | 262144 | 2.909 | 0.0018 | 88.036 | 34.141 | 25.000 | 19.457 | 0.018 | 11.484 | 7.674 | 0.015 |
| 1 / 3 | 65538 | 65536 | 2.999 | 0.0001 | 17.258 | 0.020 | 0.303 | 15.171 | 0.011 | 9.469 | 5.520 | 0.013 |

In the four-toucher row 762460 requests were sent and 477 deferred. The shootdown consumed 5.100 s and page-table take and release another 15.504 s across the four threads, of the 23.078 s of handler intervals (89%). Sending and waiting account for nearly all the shootdown's own interval, while the IPI-lock take is small. With one toucher and three other threads in the same space, 196569 requests were sent and 9 deferred. Sending and waiting consumed much the same time per shootdown as in the four-toucher row, but the page-table lock had almost no competition. The time in the shootdown is 88% of its handler interval. With one thread alone the second scratch run sent one remote request over the entire pass. The cost of clear, copy, lookup, cgroup charge and entry is much smaller than the concurrent COW cost. The two contended measurements identify synchronous remote invalidation under the shared page-table lock as the source of most of the four-toucher delay. The big lock has no part in these measured copies.

### Work for the next release

The code cannot simply omit the remote flush of a COW copy. Other threads of its space may have a translation of the old physical frame, and the old mapping reference cannot be freed before every such translation is gone. Releasing the page-table lock across the existing flush also needs a change to the contract of faults, pins, notifiers and unmap walks that check or change the entry under it. A large repair is warranted for the contended COW case. Its plan is:

* First count concurrent COW copies, their target processors and their shootdown intervals in Firefox's connected start, in its cgroup, and repeat the controlled rows at lower host load. The earlier service counts include many anonymous first writes and only a subset of copied COW frames. The present experiment shows the cost of concurrent copies, and does not establish what part of Firefox's total fault time they consume.
* In mm/paging.c, mm/mm.c and the architecture page-table walkers, give independent page-table leaves separate protection where possible, preserving the address-space region lock, entry revalidation, reverse maps, resident counts and notifier ordering. In proc/smp.c study how simultaneous requests for independent pages of the same space can share an invalidation round. The protocol must order entry changes, keep replaced frames referenced through acknowledgements, and make every fault wait for the invalidation that covers its own entry before returning. It must also preserve the switch and deferred-flush handshakes. A narrower page-table lock alone still leaves synchronous IPI work for each copy, and the IPI-lock take itself was cheap in the measured path.
* Prove the races before timing the change. Use concurrent COW of the same and distinct pages, fault against fork, unmap, protect, discard, and a pin or registered notifier, with the old frame shared by a surviving space. Include a processor entering or leaving the space while invalidation runs, one spinning with interrupts off, idle spaces and deferred flushes under KVM. Check the memory manager cases and host tests on i686 and x86-64, and run the same fault races on the lock checker's kernel. Compare the four-thread rows and the connected Firefox start again, with the same fault and page counts. A repair must preserve the contents and references in every case before any lesser time matters.
* The cached file row carries a different cost per page: Linux's larger folios map about fifteen times as many pages per fault here. Study a wider resident file fault-around bound and the page-table work for those batches separately, keeping the region, end-of-file, truncation and invalidation bounds. That requires changes to mm's file-page mapping path and its race cases, and is not part of this COW repair.

No kernel repair goes into this fix-up. The stock x86-64 kernel and the two scratch variants linked, and each measured guest shut down after its rows. The program completed all nine rows twice on stock Rach2 and Linux, all nine once on the first scratch kernel, and the three COW rows once on the second scratch kernel, on WSL alone. The experiment used no LENOVO, install, full suite, host tests or review. There is no operational kernel change for i686 or the lock checker to prove in this study.

## Combining concurrent COW flushes

Issue #6848 takes the first step of the repair on `later/volume-study`. The page-table lock remains the one lock for an address space: reclaim's changes, huge page splits, notifier registration and KVM's check and map of an entry all rely on it. Splitting leaves off from it would require changes to those contracts. A prepared copy now queues its entry change before waiting for that lock (`cow_copy_batch`), so its next holder can install several independent copies and flush their span together. The page-table lock covers entry revalidation, reverse maps and resident counts up to the flush. Each fault keeps its source reference through revalidation and any replaced mapping's reference through the acknowledgement. The switch, idle-space and deferred-flush handshakes are the existing ones. Notified changes, changes under the big lock, copies into other spaces, and permission-only changes keep their individual path.

The baseline is the kernel linked from 282315cd66 (its kernel sources are those of 7455d73cf8); the repair is 9cfd45fd52. Both were linked on the Mac. In the testing host's WSL the same static musl build of `page-faults.c` ran in fresh overlays of a 512 MiB ext2 root with a 64 MiB swap partition, with four processors, 8 GiB and virtio block under KVM. The guest ran only the test programs, with no external network and with `rach2.cycleaccount`. The nine rows use the same mappings, passes and thread counts as above. The host's one-minute load was 46.28/48.12 for the baseline and 48.12/46.88 for the repair. The high and changing load affects the times, including the anonymous rows that take the same path on both kernels. The [thread rows](start-faults/cow-batch-rows.tsv) give the measured times and counts.

| Operation | Touchers / other threads | Minor faults per toucher | System us/fault before | System us/fault after | Elapsed us/fault before | Elapsed us/fault after |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Anonymous write | 1 / 0 | 65536 | 2.81 | 1.16 | 2.79 | 1.17 |
| Anonymous write | 4 / 0 | 65536 | 4.38 | 3.63 | 4.49 | 3.94 |
| Anonymous write | 1 / 3 | 65536 | 1.04 | 0.85 | 1.05 | 1.20 |
| Cached file read | 1 / 0 | 32768 | 3.30 | 2.93 | 6.35 | 5.11 |
| Cached file read | 4 / 0 | 32768 | 7.11 | 8.39 | 9.30 | 10.27 |
| Cached file read | 1 / 3 | 32768 | 3.17 | 1.95 | 5.35 | 6.26 |
| Fork COW | 1 / 0 | 65536 | 5.13 | 1.65 | 5.50 | 1.84 |
| Fork COW | 4 / 0 | 65536 | 98.85 | 72.94 | 100.39 | 73.48 |
| Fork COW | 1 / 3 | 65536 | 22.40 | 20.26 | 22.85 | 20.36 |

All rows completed with no major faults, the file sums right and the checked bytes of every parent unchanged after the child exited. A second pair of boots ran the four-toucher COW row alone with `/proc/stat` read before and after the program, including its mapping, fork and exit. The host's load was 41.22/40.48 and 40.48/38.92 respectively.

| Measure | Before | After |
| --- | ---: | ---: |
| Minor faults of the touchers | 262144 | 262144 |
| System us/fault | 108.15 | 74.69 |
| Elapsed us/fault | 109.13 | 75.35 |
| Remote shootdown rounds | 260227 | 201463 |
| IPIs | 761346 | 572160 |
| Deferred targets | 197 | 85 |

The four-touch COW row took 26% and 31% less system CPU per fault in the two comparisons. In the counted run, shootdown rounds fell 23% and IPIs 25%. The main remaining cost is still synchronous invalidation under the lock. The per-leaf lock work and wider file fault-around remain open, as does the measurement of the changed kernel in connected Firefox starts on a lightly loaded host.

### Proof

The i686 and x86-64 kernels linked with the Mac cross compilers, and their four-processor KVM guests on WSL ran `cowfork`, `mapmusl`, `privatefilemusl`, `threadmusl`, [cow-same-page.c](start-faults/cow-same-page.c) and `latemusl` directly on the ext2 fixture. The same-page check has four threads read each of 2048 shared pages before storing to distinct bytes of it, checks every thread's store and checks the parent's bytes after the child exits. Every program returned 0 on both architectures. `latemusl` ran all nine of its cases for 10 s on the fixture's disposable swap partition, with no failed operation. Its fork case met a page out of memory 14 times on x86-64 and once on i686, and its zero case did so 320 and 222 times respectively. Each boot powered off after its checks. The same programs ran on the lock checker's kernels, also built on the Mac, in four-processor KVM guests on WSL. All returned 0. Each checker ended still enabled, with zero reports and zero reports not made.

The initial boot fixture used a script as its init where the kernel needs an ELF program. Replacing it with a compiled launcher fixed the fixture. A later run was stopped after its buffered serial output appeared to stand; the completed comparison above uses an unbuffered reader. No full suite, host test, review, install or LENOVO step ran. The pin and registered-notifier cases need their own checks before a further change of the entry locking, and no connected Firefox start was measured in this step.

## Cost of an open

An openat costs Rach2 half of what it costs Linux when the names are cached, nothing else runs and nothing is watched, and two to four times as much when an inotify watch is anywhere on the file system and other threads make calls. In a Firefox start no one cause carries most of the opens' time, so this section ends in a plan and no kernel code is changed. It compares 7455d73cf with the source of Linux 6.12.115 by reading, runs [open-calls.c](start-faults/open-calls.c) on both kernels, and counts the steps in a scratch build.

### Step by step

An open of an existing file by an absolute path on the ext2 root. The line numbers are those of the two trees. When every name is in the cache and no watch is on the file system, neither kernel takes a lock like the big lock.

| Step | Rach2 | Linux |
| --- | --- | --- |
| Copy the path | A page from the path buffers (`user_text`), with the text made canonical in it | A name from a slab (`getname_flags`, fs/namei.c:134), no canonical form |
| Start the walk | The walk sequence is read, and the root and its mount are held (`cached_start`) | `rcu_read_lock` and two sequences (`path_init`, 2481), nothing held |
| Permission to search, each directory | The mode and owner of the held node (`may_search`, fs/vfs.c:716), no lock | The same of the inode (`may_lookup`, 1767), no lock |
| Look up a name, each | A hash, then the cache's one lock with interrupts off, under which the entry is found, moved to the young end of the age list and its node held (`hit`, fs/dcache.c:365) | A hash, then the bucket read under RCU with the entry's sequence (`__d_lookup_rcu`, fs/dcache.c:2186), no lock and no write |
| Step onto it, each | The attributes are read (`cached_found`), the directory left is kept for a `..`, and the mounts are searched under their one lock (`cached_cross`, fs/vfs.c:2939) | A flag of the entry says whether anything is mounted there (`__follow_mount_rcu`, 1521), so the mounts are searched only at a mount point, under a sequence |
| A symbolic link | The target from the held node when the inode has it, fewer than 60 bytes, else the full walk | `i_link` (`pick_link`, 1819), and for a longer target the cached page |
| End the walk | The sequence is read again, and each directory kept is put and its mount left | One reference on the entry and one on the mount (`complete_walk`, 888) |
| The description | Two allocations, one of some 300 bytes for its name record and one for its path, under the locks of the descriptions, the names and the descriptor table | One from its own slab (`alloc_empty_file`, fs/file_table.c:214) and the table's lock (`alloc_fd`, fs/file.c:492) |
| inotify | With no watch on the file system, nothing. With one anywhere on it, the big lock, a second walk of the whole path to find the directory (`open_record_parent`), the type's own lookup of the name and an allocation | The superblock's count (include/linux/fsnotify.h:81), then the inode's mask and one flag of the entry (`__fsnotify_parent`, fs/notify/fsnotify.c:229-232), no lock and no walk |
| The last close | With a watch anywhere on the file system, the big lock | The same two tests |

A missing name is answered from a negative entry without the big lock, as on Linux. The first question for a name goes to the directory, on Rach2 under the big lock and by a full walk from the root, on Linux from where the walk stands and under the directory's lock (`lookup_open`, 3589). Rach2's cache has at most 8192 entries for the whole system and drops the oldest. A name removed is forgotten and asked of the directory again, where Linux keeps a negative entry when nobody else holds it (`d_delete`, fs/dcache.c:2396).

Rach2 makes the whole open under the big lock, by the full walk, for a path relative to a descriptor (`path_from_text_unlocked`), for one that crosses any type but ext2, which alone sets both `name_cache` and `reads_unlocked`, for O_TRUNC, O_PATH, O_DIRECT, O_TMPFILE and O_EXCL, for a file it makes, for a link of 60 bytes or more, and when a change of names is under way.

### Both kernels in turn

Each guest had four processors and 2 GiB under KVM on the testing host, and the same ext2 disk, which Linux mounted with its ext4 driver. Linux was NixOS's 6.18.67 with its default mitigations, since no 6.12 kernel was at hand, so a ratio below 1 is no merit of Rach2's. The path has ten components. `calls` has three more threads that call getsockname and getpid, and `opens` three that open and close files of their own. The watch is for IN_CREATE on a directory that no row opens anything in. A figure is Rach2's time for the open and its close over Linux's in the same turn, the median of three turns, or one turn for the names never asked before. The host ran some 30 other threads throughout, and a single turn's ratio lay up to 45% from the median.

| Name, on ext2 | alone | calls | opens | alone, watch | calls, watch | opens, watch |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Existing file | 0.5 | 0.6 | 1.8 | 1.0 | 1.8 | 4.1 |
| Missing, asked before | 0.5 | 0.7 | 2.1 | 0.5 | 0.7 | 1.3 |
| Missing, never asked before | 1.0 | 1.0 | 2.7 | 0.9 | 1.3 | 3.0 |
| Through a symbolic link | 0.6 | 0.6 | 1.6 | 0.9 | 2.1 | 4.1 |
| Relative to a descriptor | 2.3 | 2.8 | 3.8 | 2.4 | 3.2 | 6.5 |

On tmpfs, where every open takes the big lock, the existing file costs 0.7 alone, 1.7 beside the calls and 4.6 beside the opens.

Three texts the kernel makes, alone, in two turns, the open, the whole read and the close together:

| File | Rach2, us | Linux, us |
| --- | ---: | ---: |
| /proc/self/maps, 1000 mappings of one file | 1671, 1652 | 503, 441 |
| /proc/self/mountinfo | 10.1, 10.6 | 11.2, 10.3 |
| `vendor` of a PCI device, of 11 devices | 153, 604 | 6.6, 6.3 |

Rach2 makes the text at the open and Linux at the read, so only the sums compare. The mounts were not the same: Rach2's mountinfo had 610 bytes and Linux's 274.

### The steps counted

Nanoseconds of one open of the existing file in the scratch build, whose own readings of the counter are in them:

| Step | alone | opens | calls, watch |
| --- | ---: | ---: | ---: |
| The whole open | 1599 | 4147 | 4954 |
| Copy of the path | 44 | 57 | 67 |
| Descriptor | 87 | 438 | 145 |
| Walk | 1314 | 3283 | 1588 |
| of which permission to search | 80 | 132 | 114 |
| of which the name cache | 287 | 1294 | 364 |
| of which waiting for its lock | 76 | 873 | 174 |
| of which steps and mounts | 223 | 462 | 279 |
| of which waiting for the mounts' lock | 73 | 126 | 92 |
| of which the name record | 52 | 206 | 67 |
| of which letting go of the directories | 77 | 292 | 84 |
| inotify | 0 | 0 | 2906 |
| of which waiting for the big lock | 0 | 0 | 1223 |
| of which the second walk | 0 | 0 | 1616 |
| The close | 196 | 683 | 1483 |
| of which waiting for the big lock | 0 | 0 | 1073 |

An open relative to a descriptor takes 5382 ns alone, 5276 of them in the full walk of the same ten components under the big lock. An open of a PCI device's file makes 8 reads of configuration space, and nearly all its time is theirs: the 8 of `vendor` took 113 us, and another open of it 109 us whole. Under QEMU each read leaves the guest twice. A processor on a real machine makes them itself, so this figure does not carry over to the LENOVO.

### In a Firefox start

The desktop of `build/nix/desktop.disk` started Firefox 162.0 in the test account on a scratch kernel that counts the running time of each thread, twice. The figures are Firefox's own session over 12 s, the first and the second start. The opens and their time agree with the 16461 opens and 236 to 360 ms of the earlier profiles.

| Opens | Count | Processor time, ms |
| --- | ---: | ---: |
| All | 16484, 16837 | 304, 271 |
| Without the big lock but for inotify, file found | 1991, 2187 | 41, 37 |
| of which inotify's step | 1991, 2187 | 31, 27 |
| Without the big lock, name missing | 7270, 7191 | 14, 14 |
| Under it: /sys | 213, 213 | 105, 76 |
| Under it: /proc and /dev | 210, 322 | 60, 79 |
| Under it: a name not in the cache | 3531, 3615 | 39, 38 |
| Under it: files made or emptied | 123, 156 | 25, 11 |
| Under it: a path that crosses a tmpfs | 1681, 1685 | 13, 11 |
| Under it: a link of 60 bytes or more | 1461, 1464 | 7, 6 |
| Under it: a change of names under way | 4, 4 | 0.2, 1.0 |

In the second start the files of PCI devices took 73 ms in 102 opens, /proc/self/maps 50 ms in 20 and /proc/self/mountinfo 21 ms in 148. Every open that found its file without the big lock, Firefox's and the rest of the desktop's, met a watch on the root. No open of Firefox's was relative to a descriptor, but 10560 of the 30000 that the rest of the desktop made in the same seconds were, for 57 ms, 9093 of them with O_PATH.

### What the differences would save

In the order of what each would take from this start:

* The files of PCI devices, some 70 ms under QEMU. The vendor, the device, the subsystem, the class and the revision do not change while a function is on the kernel's list, and Linux answers them from `struct pci_dev`. Keep them in the list's record (`pci_list`, pci.c) and have `sysfs_pci_ident` and `sysfs_pci_real` read them there. Measure one such open on the LENOVO first, since eight reads may cost next to nothing there.
* /proc/self/maps, some 35 of its 50 ms if a line cost what Linux's does, 0.5 us in place of 1.6. By reading, `procfs_maps_names` makes a path in buffers of its own for each mapping of a file, since each mapping has its own `struct vm_file`, and the text grows a character at a time. Make one path for each open file and mount, and append whole fields.
* The watch, some 30 ms of the opens, and its part of the closes, reads and writes. A draft gives the name record its directory's inode number and takes the big lock only when the table of watches has one in the slot of the file or of that directory, read without the lock. In two turns of the program the existing file then cost 0.4 to 0.6 of Linux's time alone and beside the calls, with the watch or without. In one Firefox start the desktop's holds of the big lock fell from about 39400 to 36200 for openat, 17400 to 14400 for close, 12600 to 8200 for read and 3000 to 800 for write. The draft also reports an open file by the name and directory it has at the event, as Linux does, where Rach2 reports those of the open, and nothing for a file opened before the watch. `guest.default.inotifymusl`, with a new check of that, passed on it on i686 and x86-64, and the lock checker's kernels link but were not booted. It is not merged.
* The one lock of the name cache and the one of the mounts, which cost only when threads open files at once: 1.8 times Linux's time with four of them. A flag on the node for "something is mounted here" removes the second for nearly every component. The first needs lookups that write nothing, and so entries and nodes that are freed only when no walk can still see them. It is the largest change of these, in the cache and in ext2's holds.
* A path relative to a descriptor, nothing in Firefox and some 40 ms in the rest of the desktop. Start the cached walk at the descriptor's directory, held as the working directory is (`vfs_cwd_take`), and let O_PATH take that way too.
* A path that crosses a tmpfs and a link of 60 bytes or more, 20 ms together. Both are changes of a file system, which a fix-up does not make.

A name asked for the first time is no difference: it costs what it costs Linux. `later/names-by-directory` takes away the time a rename holds the walk sequence, and with it the opens that meet a change of names: 4 of 16484 here, at most 1 ms. Its gain is in the renames themselves. It rewrites `name_move`, which the draft for the watch changes too, so the second of the two to land sets the directory's inode number in the one pass that moves the records.

One difference in inotify came up on the way. When a file and its directory are both watched, Linux tells the directory first (`fsnotify_handle_event`, fs/notify/fsnotify.c:333-363), and Rach2 the file. `inotifymusl` expects Rach2's order and so fails on Linux.

### What was checked

The program ran every row on both kernels, and the counts are from the scratch build, all on x86-64 under QEMU on WSL. Its times vary with the host's load, and the counts do not. Not measured: the LENOVO, i686, a 6.12 kernel, and what the 8192 entries of the name cache cost a longer session. No suite and no review ran.

## The faults of six programs and the kernel's own translations

Issue #6898 compares the six starts of [start-profile.md](start-profile.md) with Linux's on the LENOVO, warm, the middle of three. Both kernels take about as many faults; each of Rach2's costs more. Zeroing and copying a page take the same time on both. Seconds of the processors:

| | Faults | Rach2 | Linux | Own code, Rach2 | Own code, Linux |
| --- | ---: | ---: | ---: | ---: | ---: |
| Steam | 387,000 | 1.63 to 1.78 | 0.99 | 8.7 | 8.0 |
| VS Code | 700,000 | 1.29 | 0.91 | equal | |
| IDEA | 220,000 | 1.0 | 0.66 | 33.6 | 31.2 |
| Firefox | 122,000 | 0.62 | 0.33 | 3.9 | 3.5 |
| Chromium | 80,000 | 0.48 | 0.27 | equal | |
| Blender | 54,000 | 0.25 | 0.16 | equal | |

### Seven repairs of the faults

They are on `later/fault-time-rates`, on 59faf49c1, and change nothing that is written to a disk.

* 2fadd07ba maps the up to sixteen pages in memory around a read fault as one run, with one hold of the frame lock, the record pool's and the page lists', as Linux's `set_pte_range` does. Each page took all three before.
* 1ba54761b gives a store to a missing page of a private file mapping its copy at once, as Linux's `do_cow_fault` does. The file's page was mapped first and replaced after, which interrupted every processor the program ran on.
* 22acc0048 charges a frame to its memory cgroup without the scheduler's lock.
* db6880e5a maps up to sixteen pages around a read fault of a tmpfs or memfd file, a System V segment or shared anonymous memory too, as Linux's shmem has `filemap_map_pages` do.
* 9dfca2c37 looks a fault's region up once more only when the first look refused the fault, and leaves interrupts on in a program's fault.
* bd7663b0a has a thread that finds an address space's region lock taken look again for a short time before it sleeps, as the kernel's mutex does. A fault that met another thread's `mmap` or `munmap` slept and had to be woken. Linux's fault takes a lock of its region alone.
* 61775ccda gives eight neighbouring pages of a file slots in a row in the refault table. A fault that maps sixteen cached pages asks it for each, and a slot anywhere for each was a miss of the processor's cache each time: 48 ms of Steam's start on the LENOVO, 19 of Chromium's.

`start-faults/start-kinds.c` times each kind of fault, alone and beside threads that switch and make calls. Nanoseconds a page in a guest of four processors, the middle of three boots by turns, ae3562d5b and then the four repairs on it:

| | Alone, before | Alone, after | Beside, before | Beside, after |
| --- | ---: | ---: | ---: | ---: |
| File, first read | 359 | 216 | 395 | 228 |
| File, read again | 117 | 84 | 109 | 84 |
| Private file, store | 1203 | 828 | 16021 | 902 |
| New anonymous memory | 691 | 570 | 848 | 586 |
| Shared memory, read | 522 | 80 | 596 | 86 |
| Shared memory, store | 800 | 682 | 922 | 719 |

`start-faults/crowd-faults.c` has threads on four processors fault at once, and beside a thread that maps and unmaps. Nanoseconds a page in the same guest, the middle of three boots by turns:

| | 9dfca2c37 | bd7663b0a | Linux |
| --- | ---: | ---: | ---: |
| New anonymous memory, beside a mapping thread | 6978 | 2026 | 1635 |
| Private file, store, beside a mapping thread | 12312 | 3527 | 2921 |
| New anonymous memory, four threads | 987 | 1027 | 1248 |
| Private file, store, four threads | 1390 | 1428 | 1775 |

`start-faults/missing-pages.c` checks what these paths leave in the pages, 19 rows.

On the LENOVO the first four repairs, db6880e5a, took 17 to 24% off the faults' time in five of the six programs, and the windows came 0.0 to 0.2 s sooner. Warm, the middle of three, seconds:

| | Faults, before | After | Linux | Window, before | After | Linux |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Steam | 1.69 | 1.40 | 0.99 | 12.05 | 11.84 | 7.41 |
| IDEA | 1.02 | 0.83 | 0.66 | 9.94 | 10.00 | 8.92 |
| VS Code | 1.33 | 1.01 | 0.91 | 4.42 | 4.33 | 3.89 |
| Firefox | 0.64 | 0.49 | 0.33 | 2.87 | 2.83 | 2.14 |
| Chromium | 0.50 | 0.39 | 0.27 | 1.70 | 1.70 | 1.20 |
| Blender | 0.23 | 0.22 | 0.16 | 1.54 | 1.47 | 1.39 |

The window moves less than the faults' time because much of that time lies on threads the window does not wait for. Firefox's first thread, which computes most of the time until its window is drawn, was runnable 2.25 s before and 2.16 after, and 1.79 on Linux; Chromium's 1.24, 1.25 and 0.96.

What is left is spread thin. The way into the handler, up to where interrupts come on again, takes what it takes on Linux: 309 ms against 259 in Steam's start, 145 against 165 in IDEA's.

### The kernel's own translations

Rach2 dropped every translation at each load of CR3, the kernel's own among them, and mapped the 4.4 MB of its code in pages of 4 KiB. Linux keeps the kernel's and maps its code in pages of 2 MiB. `later/kernel-pages`, on db6880e5a, has the two changes apart, and `later/global-pages` the first alone with 8762afd5d, which has a processor that starts drop the kernel's translations once more after it first has the big lock, since no message was sent to it before it was counted:

* 6e14fcda0 makes the kernel's image, its heap and the direct map global pages. A flush of more than 33 kernel pages, which reloaded CR3, now turns CR4.PGE off and on.
* 50026bdbe starts the kernel's text at 2 MiB and maps each 2 MiB that the text or the data fills with one large page.

`start-faults/switch-cost.c`, microseconds a round in the same guest, the middle of three boots by turns:

| | db6880e5a | 6e14fcda0 | 50026bdbe |
| --- | ---: | ---: | ---: |
| Two programs pass a byte to and fro | 2.87 | 2.32 | 2.65 |
| The same, each reads 256 of its pages in its turn | 3.84 | 3.31 | 3.51 |
| `open`, `fstat`, `pread`, `close`, `stat` | 4.13 | 4.11 | 4.50 |

The large pages lose in this guest. By trying each alone, it is the text's and not the data's. The cause is not found: it is not a flush of single pages that a broken large page would turn into a whole one, since these calls make none. The guest's memory goes through two hypervisors, and its processor, a Ryzen 7950X3D, has more places for translations than the LENOVO's i3-4030U, so the LENOVO decides.

A processor that kept a global translation too long would read another's page. `start-faults/heap-cross.c` has two pairs of processors pass datagrams of 9 to 40 pages, which the kernel keeps in runs of heap pages that it unmaps and maps again: 700,000 datagrams, none wrong. On a kernel whose full flush keeps the global pages it finds 176 wrong words.

### The programs' own time

In IDEA's and Steam's starts the programs' own code takes Linux's time. The ticks that the first table is made of book 1.8 s and 1.0 s of the kernel's work to them. Loop d counted the starts on the LENOVO with the processor's counters, which tell the kernel's cycles from a program's at any moment. Seconds of the processors, the middle of three at 59faf49c1, Linux's by its ticks with the time in interrupts apart:

| | IDEA | Steam | Firefox |
| --- | ---: | ---: | ---: |
| Own code, Rach2, by the counters | 31.58 | 8.21 | 4.13 |
| Own code, Linux | 31.2 | 8.15 | 3.66 |
| Kernel, Rach2, by the counters | 4.56 | 9.76 | 1.70 |
| Kernel, Rach2, by the ticks | 2.75 | 8.70 | 1.80 |
| Kernel, Linux, with its interrupts | 2.03 | 4.47 | 1.01 |

A tick charges its whole period to what it interrupted, so an interrupt between two ticks that stopped a program is the program's. The kernel's profile is sampled by the same tick, with interrupts on, and shows none of it either. IDEA's start has 49,258 interrupts of the local timer in 9.63 s. If all of the 1.8 s were theirs, one would take 37 us, where one of Linux's 36,000 ticks takes 11. Loop m's repair, eb202fc04, takes the polls of the drivers out, which held the big lock for 0.6 s of it.

1456cc12a, `later/slice-timer`, on bd7663b0a, repairs a part of the rest. A thread that competes for its processor has a timer event at the end of its slice. The event stood among the times that programs ask for, so a thread that slept before its slice ended left its interrupt behind, and an interrupt for a slice's end alone read the clock's reference, on the LENOVO the HPET, at least three times and looked at every sleeper and timer. Now the event is kept apart: the next thread's takes its place, and its interrupt runs the scheduler's step alone. It is armed 0.1 ms after the slice's end, since a slice leaves out the time of the interrupts within it, so that one armed at the end came too early after each tick and had to be armed again.

`start-faults/slices.c` has threads compute on four processors. Interrupts of the timer a second and processor in a guest, the middle of three boots by turns: 830 before and 702 after with two threads a processor, 837 and 703 with four, with as many switches and as much work done. The pass over sleepers and timers ran 144 times in place of 3,235, at some 6,200 cycles each.

df1363eb3, `later/tick-parts`, has debugfs's `bkl/tick` count each interrupt of the local timer whole and by its parts outside the big lock. `start-faults/tick-parts.c` prints them under a load.

`start-faults/own-rate.c` times plain code, sums and reads of near and far memory, with one thread and four: in the guest it runs as fast on Rach2 as on Linux.

### What was checked

Both kernels link at each commit, on i686 and x86-64. `missing-pages` passed at db6880e5a, 6e14fcda0 and 50026bdbe on x86-64, on i686 at the four repairs on ae3562d5b and at the global pages; `heap-cross` at 6e14fcda0 and 50026bdbe. TinyCC links 50026bdbe's layout, and that kernel boots. `cowregrant`, `forkro`, `mapmusl`, `ipcmusl`, `memfdmusl`, `truncmusl`, `smptlbmusl`, `privatefilemusl`, `protectprobe` and two cases of the memory cgroup passed on both architectures at the four repairs on ae3562d5b. `missing-pages` passed on x86-64 at 9dfca2c37, bd7663b0a, 61775ccda, 1456cc12a and 8762afd5d, and `heap-cross` at 8762afd5d. `sched_hosttest`, `timercal_hosttest` and `usbstamp_hosttest` passed on both architectures at 1456cc12a, the first two with rows for the slice's end. `tick-parts` at df1363eb3: 14,534 interrupts are 4,770 slice ends, 6,841 passes and 3,003 ticks, less the 80 that were two at once.

On the LENOVO db6880e5a ran whole, and bd7663b0a the starts of Firefox, Chromium and VS Code. Not checked: memory running short on these kernels, a virtual machine under them. No suite and no review ran.
