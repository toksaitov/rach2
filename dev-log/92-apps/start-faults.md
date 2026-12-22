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

The measured extra cost under the competing calls is mostly lock waiting. Avoiding that wait safely is a larger change than removing an extra descriptor lookup or an allocation. `socket_poll` reads the live TCP control block, ring positions, shutdown, error, listener queue and connection state. `stream_readv_locked` reads the receive queue and then may consume an error, see the end of input, read or wait. `recv_lock` serializes readers; it does not serialize the TCP input and timer paths. The poll descriptor is held for the syscall by `fd_get` on shared descriptor tables, but that alone does not hold the TCP control block in place. The network's big lock is also the ordering of the producers of the socket's readiness.

* First give stream sockets a readiness record in the socket itself, with its own lock, published by the TCP and socket paths under the network lock. Include send room, readable bytes, FIN, shutdown, connect and error state, the listener queue and the final state, and update it before waking the socket's queue. The record must remain valid for the life of the socket, even when its TCP control block is detached. `socket_poll` can then read it without looking into the TCP control block. Audit the lock order of the queue wake and epoll callbacks: release the readiness lock before invoking them, including on close. Preserve the current queue lifetime through the descriptor and epoll references, the poll file/rescan/sleep sequence and the wake-free path. Start with the IPv4 and IPv6 stream readiness operation, leaving other families on their current path.
* Use the same record for the nonblocking stream receive that can establish a valid empty result in one observation. The fast answer must check the descriptor, flags and user address conditions that the current call checks before giving EAGAIN, including the open description's nonblocking flag. It must agree with the regular call for zero length, MSG_PEEK, MSG_WAITALL, shutdown, errors and a closed or connecting stream. Anything requiring data, an error's consumption or a wait goes to the existing locked path and checks the state again. Audit read, recv, recvfrom, recvmsg and the syscall ABI variants so that an optimization of recvfrom preserves their shared contract.
* Prove both with the socket and poll cases on i686 and x86-64 and the lock-checking kernel. Add narrow races for a concurrent descriptor close or replacement and final socket release, input arriving on the scan-to-enqueue boundary, the last send-room byte and an ACK, FIN, reset, shutdown and connect completion with SO_ERROR. Check poll, select and epoll, including edge-triggered and one-shot registrations, with the waiters on different processors. Re-run the controlled three-thread measurement and connected Firefox starts under the same conditions, recording both calls and measured kernel CPU.

This requires synchronized changes across the socket and TCP state producers, the poll dispatch and the receive path, plus the race cases. A flag that merely makes the present readiness operation unlocked, or an empty receive that looks into the live ring without that synchronization, has no such proof. The repair is accordingly planned here for the next release. There is no change to the fix-up kernel.

The comparison and the scratch builds ran only in QEMU on WSL, x86-64. The small program compiled and completed all six rows on both kernels. Two counted connected Firefox starts reached the named window and the later boundary. The setup attempts with an oversized cached closure, a Linux initrd for a different partition layout, cached generations without the required tools or matching development login, and a fresh profile whose directory had not been made supplied no measurement. The system was never installed. There is no kernel repair to link or run on i686 and no suite, review, or LENOVO step was run.
