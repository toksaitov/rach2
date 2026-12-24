# 94 big lock: the plan (draft)

Drafted 2026-12-23 16:00 UTC+6 on task 6900, against `later/fourth` at f35a12855, whose lines a file and line below give. Linux 6.18.67 is the yardstick, and a Linux file and line is that tree's. The figures of a start are of the LENOVO on 2026-12-23, by tasks 6900 and 6901. This is the part on the big lock. Its chapters on names ([names.md](names.md), #6899), on the graphics and the timer (#6898) and on the order of ext2's writes (#6897) are written by those tasks. How the parts were put together is in [eighth.md](eighth.md) for the eighth system and in [ninth.md](ninth.md) for the ninth.

## Goal

The kernel has no lock over all of it. Each structure names the lock that guards it, as in Linux, and a reader of a function can tell from it what the function relies on. The purpose is the design; a start of a program gets shorter by it, and the seconds show whether a cure worked.

84 locks (`dev-log/84-locks/plan.md`) took the big lock off what the games hit and left it "only around code not converted". This plan ends that remainder, by Linux's own scheme and by nothing of our own invention. The means are in the kernel: spinlocks, mutexes, sleeping locks, RCU (`lib/rcu.h`), sequence counts, and the lock-order checker (`lib/lockdep.h`).

What the plan does not change: the format on the disk, a flush, a sync, or the order of the writes.

### What to expect

The end of a lock saves the waiting for it. The work done under it stays, unless that work is cured itself. Steam's start, warm, without the programs that watch it, waits 0.48 and 0.62 s for the big lock, summed over all processors, and spends 6.40 and 6.92 s of kernel time; Linux spends 3.82 and 4.16 s. So the lock itself is at most about a fifth of the 2.7 s between the two. Names are two thirds of that gap.

| Entries, mean of two starts | Held, ms | Waited, ms | Share of others' waits that began behind them, two traces of an older kernel |
|---|---:|---:|---:|
| open | 391 | 53 | 19, 24% |
| make, remove, rename | 343 | 16 | 2, 2% |
| look at names | 211 | 74 | 18, 17% |
| attributes, listings | 139 | 13 | not listed, 4% |
| `fork`, `exec`, exit | 275 | 16 | 20, 11% |
| the tick, and its services on the idle boot processor | 268 | 16 | 16, 18% |
| calls that wait, sockets | 170 | 102 | 1, 3% |
| memory calls, page faults | 138 | 96 | 3, 4% |
| `read`, `write`, `close`, sync | 150 | 78 | 13, 11% |
| mounts | 98 | 0 | 5%, not listed |
| signals, ids, the rest | 122 | 86 | |
| all | 2304 | 549 | |

The names' rows hold it for 1.08 s, 47%. Holds of 0.1 ms and more were a fifth of the time held in the older traces and caused 60% of the waiting, so the long holds go first wherever a step has a choice.

### Done, in figures

| Figure | Now | Done |
|---|---|---|
| system calls that take the big lock at their entry, x86-64 | 222 of 321 | 0 |
| places that take it inside a call that began without it | 154 in 56 files | 0 |
| tables of file operations that run under it | 76 of 87; on `later/file-ops` 69 | 0 |
| waits for it in a start of Steam | 0.48, 0.62 s | none, and the waits for the locks in its place under 0.1 s |
| processors that run the network's stack at once | 1; on `later/net-split` all, for the TCP and UDP that programs send and the loopback delivers | all |
| the longest hold with interrupts off in a step of a driver's thread | the whole USB step; on `later/usb-lock` the wait for the big lock before a report | the interrupt's own part |
| reports of the lock-order checker over the loads below | 1, a pulled USB stick; on `later/usb-lock` 0 | 0 |

## The faults

They stand in the order of how much rests on each.

### Fault 1: one lock guards the code and not the data

The rule of the big lock is that between two sleeps nothing else in the kernel changes. The code relies on it and does not say where. That is why a later reader cannot tell what a function needs, and why taking the lock off one call has meant reading everything the call reaches.

What still takes it at a call's entry, on x86-64 (`syscall_unlock`, `struct syscall_def`); on i386 more do, since fewer rows of its table are marked:

| Group | Calls | Which |
|---|---:|---|
| identity, signals, scheduling, the rest | 60 | `rt_sig*` but the mask, `set*id`, `prctl` in part, `sched_*`, `prlimit64`, `capget`, `capset`, `seccomp`, `ioprio_*`, `uname`, `sysinfo`, `umask`, `getrandom` |
| names below the walk | 40 | `link`, `unlink`, `mkdir`, `rmdir`, `rename`, `symlink`, `mknod` with their `at` forms, `creat`, `openat2`, `chmod`, `chown`, `utimensat`, `truncate`, every call of extended attributes, the file handles |
| descriptors, file data, polls | 33 | `dup*`, `close_range`, `pipe*`, `eventfd*`, `epoll_create*`, `pselect6`, `preadv*`, `pwritev*`, `sendfile`, `copy_file_range`, `memfd_*`, `inotify*`, `signalfd*`, `timerfd_*`, `fadvise64`, `readahead`, `vmsplice`, `cachestat` |
| System V, message queues, io_uring | 21 | all of them |
| time and timers | 16 | `timer_*`, `*itimer`, `clock_*` that set or sleep, `nanosleep`, `alarm`, `times`, `adjtimex` |
| memory | 16 | the memory policies, `process_vm_*`, `process_madvise`, `process_mrelease`, `msync`, `mincore`, `mseal`, `pkey_*`, `map_shadow_stack` |
| mounts, sync, swap | 15 | `mount`, `umount2`, `pivot_root`, the calls of the new mount interface, `sync`, `syncfs`, `sync_file_range`, `swapon`, `swapoff` |
| start and end of processes | 13 | `fork`, `vfork`, `clone*`, `execve*`, `exit*`, `unshare`, `setns`, `pidfd_*` |
| places | 8 | `chdir`, `fchdir`, `chroot`, `getcwd`, `statfs`, `fstatfs`, `ustat`, `sysfs` |

By the file of their handlers: `syscall_fs.c` 73, `syscall_proc.c` 59, `syscall.c` 21, `ipc/sysv.c` 12, `io/timerfd.c` 8, `fs/mountapi.c` 7, `ipc/mqueue.c` 6, `mm/mempolicy.c` 6, `proc/process_vm.c` 4, `io/inotify.c` and `io/uring/uring.c` 3 each, and 14 files with one or two.

What takes it inside a call that began without it, by `bkl_enter()`: `syscall_fs.c` 26, `mm/paging.c` 14, `ipc/unix.c` 11, `syscall_proc.c` 9, `fs/vfs.c` 9, `mm/pressure.c` 7, `syscall.c` 5, `fs/ext2.c` 5, `arch/x86/isr.c` 4, `io/poll.c` 3, and 46 files with one or two. ext2 reaches it through `ext2_big_enter` in 18 more places.

What else runs under it:

* The 76 tables of file operations without `FILE_OPS_UNLOCKED`, in `/proc`, `/sys`, the terminals, input, sound, video, the DRM's helpers, KVM, VFIO, timerfd, inotify, signalfd, pidfd, message queues and io_uring. The 11 with it are the DRM device's, pipes, Unix sockets, epoll, eventfd, the null, zero and full devices, a KVM device's and vCPU's, and the MSR device's.
* Every type of file system but ext2 and tmpfs, whose files left it with 94-4.4.
* Every kernel thread, from its start and between its sleeps (`proc/process.c:1919`); 32 files make threads.
* The interrupts of handlers without `ISR_UNLOCKED`: the PS/2 mouse, the clock, the SCI, the IOMMU's faults, the Sound Blaster, RTL8139, e1000, ath9k, VFIO, virtio's shared line, and every exception but the page fault.
* 14 services of the boot processor's tick (`kernel.c:537`).

What makes it worse:

* Many calls exist twice. `open_from_user` first walks without the lock (`open_unlocked`, `syscall_fs.c:7294`), and when that gives up it takes the lock and begins again from the first name (`syscall_fs.c:7368`). Both must give the same answer by two sets of rules. In a start of Steam at most 36 in 100 of its 82,060 `openat` took the lock, and 3 to 9 in 100 of `access`, `stat`, `newfstatat`, `readlink` and `readlinkat`, 19 in 100 of `lstat`. How many of those walked twice, and why, no counter says; step 4 adds it first.
* Whoever waits for a device inside it keeps everybody out. The embedded controller was waited for so, 500 ms at each read when it did not answer, and the IdeaPad's driver 200 ms at each command. That is step 0.

In Linux each structure names its lock beside its fields, and the order of the locks is written in the source: `fs/namei.c:3321-3405`, `fs/inode.c:46-62`, `mm/rmap.c:20-52`, `mm/filemap.c:80-130`, `fs/notify/mark.c:21-45`, `ipc/util.c:20-48`. The table of 14 rows in `rach2/sys/proc/Readme.md` is ours of the same order.

What else suffers: a game, whose frame waits when another program does what 84 did not convert (before 84 the lock was held for 61% of SuperTuxKart's run, and its p99 frame took 23.40 ms against Linux's 18.53); many programs at once, which queue for one lock; sound and input, whose programs take it in calls of their own. A power cut does not touch it.

The cure is faults 2 to 5, and then the lock itself.

### Fault 2: a thing lives because nobody else runs

An object found in a table stays valid under the big lock since nobody else runs, so the code takes no hold and says nothing. No call can leave the lock before what it found is held by a count or by RCU. The other faults rest on this one.

| Thing | Ours | Linux |
|---|---|---|
| an address space, a descriptor table, a process's directories | plain counts: `mm->users` (`mm/mm.c:350`), `fd_table.refs` (`fs/fd.c:1314`), `fs->refs` (`proc/process.c:1230`) | `mm_users`, `files->count` and `fs->users`, atomic (`kernel/fork.c:1158`, `1606`); the pointers under `task_lock` (`include/linux/sched/task.h:216`) |
| namespaces, seccomp filters, autogroups | plain counts (`proc/ns.c:116`, `proc/seccomp.c:507`) | atomic counts; a filter's chain is read by its own thread under no lock ([filters.md](filters.md)) |
| the list of processes | 94 walks in 29 files, 66 of them in files that never take `tasklist_lock` | `tasklist_lock` to change it, RCU to read it (`kernel/fork.c:156`, `2341`; `kernel/pid.c:438`; `kernel/exit.c:249`) |
| a process's rights | fields of its record, changed in place (`proc/process.h:402`) | a record of their own, replaced whole and read under RCU (`kernel/cred.c:392`) |
| ext2's inodes in memory | the node table is the big lock's (`ext2_node_for`, `fs/ext2.c:1548`) | `inode_hash_lock`, `i_lock` and `i_count`, with states for an inode that is being read or freed (`fs/inode.c:32-62`, `779`, `1362`, `1945`) |
| a page that is present | stays until its holder sleeps (`vm_resident`, `mm/paging.c:2925`, 9 places in 5 files); reclaim takes entries by the same rule (`mm/paging.c:2365-2500`) | the page-table lock and a count of the page (`mm/memory.c:1238`, `1848`) |
| the memory of a dead process | freed under the lock, which is offered once every 512 pages (`free_user_pages`, `arch/x86_64/mmu.c:744`) | freed when nobody can reach it, under no lock of the system (`exit_mmap`, `mm/mmap.c:1254`; `exec_mmap`, `fs/exec.c:846`) |

What else suffers: a program that ends with much memory holds up every other, and so does a `fork` of a large one; `clone` held the lock for up to 4.7 ms.

The cure is Linux's counts and locks for these rows. The first six make nothing faster. The last gives back most of the 0.28 s that `fork`, `exec` and exit hold the lock.

### Fault 3: one processor keeps house for all, by the clock

The boot processor's tick runs 14 services under the big lock: the load, kswapd's wake and the pressure averages, the network cards' poll, netconsole, ath9k, TCP's timers, the ends of fragments and held datagrams, IPv6, netlink and conntrack, the loopback, USB, input, the platform, the console, and the log's flush. When that processor is idle it wakes to do the same. Kernel threads keep the lock from one sleep to the next and are not switched by the tick (`no_tick_switch`, `proc/process.c:1911`), "whose work changes state that only the big lock guards".

In Linux each thing sets a timer of its own on the processor that uses it, and runs under its own lock (`net/ipv4/tcp_timer.c:732`, `kernel/softirq.c:579`, `kernel/time/tick-sched.c:253`). Work that may sleep goes to a work queue (`kernel/workqueue.c:3206`). A device speaks by its interrupt (`drivers/usb/host/xhci-ring.c:3238`).

The pulled USB stick is this fault. The USB thread takes a whole step with interrupts off (`usb_serve`, `usb/usb.c:592`), and in that step tells the buffer cache that a disk is gone, whose lock may sleep (`bcache_device_gone`, `fs/bcache.c:5646`). The tick makes the same step in its interrupt (`usb/usb.c:466`, `block/usbdisk.c:465`), and any program's call does the same farewell at its entry (`syscall.c:4227`). Task 6901 forced all three: the tick slept inside the interrupt, on processor 0, with everything that only its tick does. Linux's hub thread alone does it, from a queue and with interrupts on (`hub_event`, `drivers/usb/core/hub.c:5883`), under the hub's mutex (`5908`) and then the lost device's (`usb_disconnect`, `2324`, `2345`), so that every driver may sleep in its part. `later/usb-lock` does the same for USB ([usb.md](usb.md)).

Of the other threads, 15 loops were read and the files of the rest searched. Only the RTL8168's is like it: it hands a batch of frames to the stack with interrupts off (`network/driver/rtl8168.c:1545`) and never sleeps there. Linux's poll of a card runs with interrupts on (`net/core/dev.c:7750`).

What else suffers: a connection's timers wait while the lock is busy, for up to four ticks, and downloads and the remote desktop with them; an idle laptop wakes for nothing, at a cost to its battery that is not measured.

The cure: each service gets a timer or a thread of its own, on any processor, and a lock of its own. The measure is the 268 ms held in a start, the wakes of an idle machine, and the longest time with interrupts off.

### Fault 4: the network is one single thing

"Every entry to the stack takes the big lock ... so the stack runs on one processor at a time" (`rach2/sys/network/Readme.md`, Counters and concurrency). `net_lock` turns interrupts off and does nothing else (`network/core/net_core.c:148`), in 237 places of 35 files. That excludes other processors only as long as the big lock does.

In Linux a socket has a lock, and a queue for what arrives while a program holds it (`net/core/sock.c:3729`, `3743`; `net/ipv4/tcp_ipv4.c:2215`, `2385`). Connections, routes and devices are found under RCU (`net/ipv4/inet_hashtables.c:527`, `net/ipv4/route.c:2750`). Neighbours have a lock each (`net/core/neighbour.c:96`), and changes of devices go under one mutex (`net/core/rtnetlink.c:76`). Each processor polls its cards by itself (`net/core/dev.c:7750`, `7915`).

What else suffers: the remote desktop, downloads, games played online, and every other call while many packets arrive. A start of a program hardly does: sockets hold the lock for 42 ms.

The cure is written: the ninth system's network needs no big lock for a packet, and on `later/net-split` the packets of several processors run beside each other (94-7).

The cure is Linux's scheme as it is. It is the largest single piece.

### Fault 5: a small question is answered by a pass over the whole machine

| Question | Ours | Linux |
|---|---|---|
| May this directory be removed? | asks every process, twice, whether it is its root (`vfs_leaf_root`, `fs/vfs.c:1115`): 62 ms of a start | asks only whether something is mounted there (`fs/namei.c:4543`) |
| May this mount become read-only? | asks every open file, with interrupts off (`fd_mount_readonly_begin`, `fs/fd.c:439`): 60 ms of a start | a count of writers for each mount and processor (`fs/namespace.c:402`, `450`, `626`) |
| The next entry of `/proc` | counts from the first one each time (`procfs_nth_pid`, `fs/procfs.c:4054`) | goes on from the last number (`fs/proc/base.c:3538`, `3564`) |
| Open a file of `/proc` | makes the whole text at once, under the lock (`procfs_open`, `fs/procfs.c:13790`) | makes it at the read, under the file's own mutex (`fs/seq_file.c:171`; `fs/kernfs/file.c:172` for sysfs) |

What else suffers: the cost grows with the number of programs, files and processes, so containers, builds and `top`.

The cure is to keep the answer where the question is asked. It stays right in any design, needs nothing of the other steps, and saves work, some 0.1 s of a start.

### What is in the kernel already

* `mmap` and `mprotect` without the big lock (e105ca0eb, a09d8f2f1) stay right.
* The looks at USB and the network cards ten times a second (69308c1fe, c21996fd1, fc47d4c19) and the passes between two ticks that run only what asked for them (e76ef18e8) make fault 3 cheaper and cure nothing. They cost nothing and go with step 8. USB's look stays, outside the big lock, as the guard against a lost interrupt, which Linux does not have.
* The places where a long call offers the lock to others (`bkl_yield`, `sched_give_way` between two page tables) make fault 1 cheaper. The offers of the big lock go with step 10; the offers of the processor stay.

## The lock order

The table in `rach2/sys/proc/Readme.md` stands, with the big lock as its row 2 until step 10. The steps add these, each in Linux's place:

| Row | New lock | Linux's |
|---|---|---|
| 3 | a USB device's mutex, a hub's before those of the devices below it; written on `later/usb-lock` | `usb_lock_device` (`drivers/usb/core/hub.c:5908`) |
| 3 | a network configuration mutex | `rtnl_mutex` (`net/core/rtnetlink.c:76`) |
| 3 | a synthetic file's mutex, over its text | `seq_file`'s `m->lock` (`fs/seq_file.c:182`) |
| 3 | the mutex of a mount namespace | `namespace_sem` (`fs/namespace.c:89`) |
| 3 | an execution's mutex | `cred_guard_mutex`, `exec_update_lock` (`fs/exec.c:1387`, `858`) |
| 10 | ext2's table of inodes, then an inode's own lock | `inode_hash_lock`, `i_lock` (`fs/inode.c:46-62`) |
| 10 | a process's record lock, over its `mm`, files, directories and namespaces, inside `tasklist_lock` | `task_lock` (`include/linux/sched/task.h:205-219`) |
| 11 | a socket's lock, then a bucket of the connections, a neighbour, a device's queue | `sk_lock` (`net/core/sock.c:3729`), `neigh->lock` |
| 12 | a thread's own scheduling lock, then the lock of its run queue, two queues in the order of their processors | `pi_lock`, `rq->__lock` (`kernel/sched/core.c:550-559`) |

## Interfaces fixed before parallel work

* Processes: `proc_get_mm` gives another process's address space held, or NULL, under the record's lock, as `get_task_mm` does; `fd_table_lock_of` gives its descriptor table locked, and `fd_peek` a copy of one descriptor; `proc_dir_of` and `proc_cwd_of` read its directories, and `ns_of` gives a namespace held. Nobody reads these fields of another process without them (94-2).
* Inodes in memory: `ext2_node_for` returns a held node, and needs no lock of its caller (94-2). The walk's use of it is #6899's.
* A mount's writers: `mnt_want_write` and `mnt_drop_write`, taken before the directory's lock (94-3).
* Sockets: `sock_lock` and `sock_unlock` for a call, and the queue for what arrives meanwhile (94-7).
* Waits for a device: `osl_poll_begin` and `osl_poll_end` in ACPI's drivers (94-0, done).

## Files shared, and their order

| File | Owner and order |
|---|---|
| `syscall_fs.c` | the walk's part #6899; then 94-4, and 94-6 after it, by one worker |
| `fs/ext2.c`, `fs/ext2_dir.c` | 94-2 for the table of inodes, on #6899's commit that frees them after a grace period; then 94-4 with #6897 |
| `fs/vfs.c` | #6899, then 94-3 and 94-4 |
| `fs/fd.c` | 94-3 for the writers, then 94-6 |
| `syscall_proc.c`, `proc/process.c`, `proc/exit.c` | 94-2, then 94-5, then 94-9 |
| `mm/paging.c`, `mm/mm.c`, `arch/x86_64/mmu.c` | 94-5, then 94-9 for reclaim |
| `kernel.c` | 94-8 alone |
| `network/`, `syscall_net.c` | 94-7 alone, then 94-8 for the timers and the cards' threads |

## Tasks

Each task has three commits:

* (a) The data gets Linux's lock or count, and every user takes it, still under the big lock. No program sees a change.
* (b) The lock-order checker and the races below run on (a), and what they find is repaired.
* (c) The calls stop taking the big lock, and the second copy of a path goes.

So each can be installed alone, and (c) can be taken back alone. A task is done when both kernels link, its races pass in a guest under both kernels, the checker's and the plain one, and `bkl/calls` counts no hold for its calls.

### 94-0 Waits for a device under the lock

* The embedded controller and the IdeaPad's command register are waited for without the big lock: done, c911c2db1 on `later/big-lock`. With a controller that never answers, another program's calls went from 6 to 26,193 in 8 s.
* The pulled USB stick: the USB thread alone says the farewell, with interrupts on (#6901, `later/usb-gone`, installed with the fifth system). On `later/usb-lock` a thread of its own says it, `usb-storage`.

### 94-1 The walk and the lookup

#6899, in the six steps of [names.md](names.md). Steps 1 and 2 are done, on `later/names-unlocked`: a walk writes to nothing until its last name. Step 5, a lookup that misses, needs ext2's inodes of 94-2 and a lock of a directory that readers share.

### 94-2 Who holds what (fault 2; 3 tasks; waits for nothing)

1. ext2's inodes in memory: a lock for the table, a lock and a count for each inode, and the states of one that is being read or freed, for which others wait. Done, 5d841ab72 on `later/ext2-inodes`. Its races found two older faults, both repaired there: a `mkdir`, a `syncfs` and a remount to read-only could wait for each other for ever, and a pass that wrote a mapped file's pages did not hold the file, so that on a full volume a removed file kept its blocks.
2. Atomic counts of address spaces, descriptor tables, directories, namespaces and filters; the record's lock over the pointers to them. Done, 9c1f8bf21 on `later/held-counts`. The filters follow Linux and take the signal state's lock. The writers and every reader of one other process are converted. No call leaves the big lock here, since a call that looks at another process also judges its rights, which 94-2.3 gives their lock. In place of that step a test kernel had a call of its own, without the big lock, that took what the records of running, starting and ending threads lead to; it found a descriptor table freed under its reader, repaired there, and after that nothing wrong in 16 million takes each of address spaces, tables and directories, 80 million of namespaces and 2 million of descriptors. An older fault went with it: a `process_madvise` with two buffers or more went on in a freed address space when its target ended meanwhile.
3. The list of processes under `tasklist_lock` or RCU in all 94 walks, those that sleep holding the process they stand on; rights in a record of their own. Done, 166e20382 on `later/process-list`, over the second step, and not installed.
   * The threads of a process stand in a list of their own, and the members of a process group in its index. A walk that sleeps goes by `space_walk`, which holds the record and the address space it stands on. Where such a walk drops the last count of a space under a file's lock, the thread `kmmput` ends the space, as Linux's `mmput_async` has it done.
   * The ids, groups, capabilities and user namespace of a thread are a `struct cred`, which never changes once a thread has it. A change is made on a copy and replaces the pointer in one store; the old record is freed after a grace period. `proc_cred` reads another thread's in a read section, and `proc_cred_get` holds it for a reader that sleeps. A judgement of another process's rights reads one record, and reads whether the process may be dumped after it.
   * Its races, forced once on both architectures and under the checker's kernel: 8 programs that change their rights in every way, run programs, fork and make threads, beside 8 readers, half of them by a test call without the big lock, with freed memory overwritten. 209 million records were judged; none was torn, wrong or freed, and the checker had no report. With the record freed at once, without the grace period, the reader faulted within half a second.

Part (c), the calls without the big lock, belongs to the tasks that own the calls: 94-5 for the start, the end and the wait, 94-9.1 to 9.3 for signals, ids and scheduling. What these find still resting on the big lock around processes:

* a record that `get_process` found and nobody holds, for a caller that sleeps or leaves the read section: done with 94-5.3, bf8214360;
* the number of a process, its namespace's counts, its control group and its autogroup, changed by a start and an end: done with 94-5.3, but for a clone with new namespaces or into another control group;
* a reader who sees the new rights of an `execve` with the old address space, for which Linux has `exec_update_lock` (`fs/exec.c:858`): 94-5.2;
* two writers of one `uid_map`, which Linux parts by `userns_state_mutex` (`kernel/user_namespace.c:27`), and the counts of a user's processes: 94-9.2.

Left for a later step too, valid until then only under the big lock: the network namespace `net_ns_named` lends (94-7).

### 94-3 The passes (fault 5; 2 tasks; waits for nothing)

Done, and in the ninth system: the first commits of `later/no-passes` came with the seventh, and its last four are the first of `later/name-changes`, 90b98502b, which a second loop read. [passes.md](passes.md) has the figures.

1. A mount's writers counted, for a bind and for a whole file system; the removal of a directory asks only for a mount there. Done.
2. The text of `/proc` made at the first read, and listings that go on from the last id. Done, but for the files whose open judges the opener or takes its namespaces, and for `/sys`, whose text is still made at the open. The look-ups, opens, reads and listings of `/proc`, `/sys` and the cgroups' files without the big lock are done, aff4213b9 on `later/proc-files`, over the seventeenth system and not installed; [proc-files.md](proc-files.md) has the list, the locks beside Linux's, sixteen races forced, and what it left: the disks, the interfaces, which are done with 94-7, a followed link of `/proc` and the writes. The disks, the loop devices, the numbers of the devices and kueventd are done too, #6948, 197db3df8f in `later/lock-out` and not installed: a table of the disks with a lock of its own, no hold in place of 1 to 4 a call, and fourteen races forced ([disks.md](disks.md)). Of the 54 kinds of access to these files in a start of IDEA, all took the lock, and none of those it makes does now.

### 94-4 Names below the walk (fault 1; 4 tasks; waits for 94-2.1)

1. ext2's changes of names without the big lock, with #6897.
2. The calls that open, make, remove and rename. First a counter of why a call gives up without the lock. Done for the calls that make, link, remove and rename a name, eedb6ba8b on `later/name-changes`, which is in the ninth system: they walk once without the lock, and in a tmpfs take it for the change alone. [changes.md](changes.md) has the figures. `mknod` and the creation by `open` in a tmpfs, which it left, are done with step 4.
3. The calls of attributes, and the other calls of the group. Done on ext2 for `statfs` and for the calls that change a file's mode, owner, times or size, c195f6526b on `later/file-attributes`, over the fourteenth and not installed; [attributes.md](attributes.md) has the figures, the table of what each call reads and writes, and the races forced. `getdents64`, `readlink` and `access` on ext2 took no big lock before it. The size of a mapped file is done with 94-5.5. The extended attributes and the file handles are done, #6946, 76b8b78177 in `later/lock-out` and not installed: 1,611 holds in a desktop's start in a guest and now none, with 13 races forced ([xattrs.md](xattrs.md)). FAT, exFAT, the overlay, FUSE and the KRFFS have locks of their own since, with 94-9.9. A change of a name can still end after a bind's remount read-only has answered.
4. tmpfs and the KRFFS root. The files in memory are done, 8e7b0905f6 on `later/memory-files`, over the fifteenth system and not installed; [memory-files.md](memory-files.md) has the figures, the table of the data with Linux's locks, and ten races forced. A start of Chromium made 85,460 calls into these files under the big lock, and makes 1,804. Those left are opens through `/proc/self/fd`, 94-6.2, `/dev/udmabuf` and the sandbox's `chroot`. The KRFFS root is done with 94-9's step 9 ([krffs.md](krffs.md)).

### 94-5 Processes and their memory (fault 2; 5 tasks; waits for 94-2)

1. The copying of page tables in `fork` and the freeing of a dead address space, under that space's locks alone. Done, f3b6918a8 on `later/address-spaces`, read by a second loop, over `later/process-list` and not installed; [address-spaces.md](address-spaces.md) has the figures. A call beside forks of 64 MiB waits 0.13 us on average in place of 5.8. `vm_resident` did not stand in the way, since its check takes the regions' lock. A last put may begin with the big lock or without it, as 94-5.3 needs.
2. `execve`. Six steps of nine, 9ad6742ae on `later/execve`, over `later/address-spaces` and not installed; [execve.md](execve.md) has the figures and the steps. From the copy of the arguments to the new space's regions and stack it runs in one piece without the big lock, which the call of a small program now holds for 11 us in place of 18, in two holds.
3. `clone`, exit and the wait for it, `unshare`, `setns` and the pidfds. The wait and the end are done, 8ac485943 on `later/thread-end` and e98dafe68 on `later/end`, both in the ninth system. `fork`, `vfork`, `clone` and `clone3` are done on `later/fork` 2738db8e0, over the ninth and not installed; [processes.md](processes.md) has the figures, what each part holds and the faults forced. `unshare`, `setns`, a clone with new namespaces and the last hold of an end, in `mm_end_files`, are done on `later/mounts` be1c2e29e, over the fourteenth and not installed ([mounts.md](mounts.md)).
4. Huge pages in `fork`: put off. One entry copied for 2 MiB, as Linux's `copy_huge_pmd`, would save a tenth of 415 us for 64 MiB, not bring them to Linux's 15: each of the 512 frames has a count and a record in the reverse map of its own, and a fork pays for each. Linux has one of both for the whole page. All copying of page tables was 20 ms of Steam's start before 94-5.1, so the path that copies a program's memory is not changed for this. It comes back if a huge page gets one count and one record ([address-spaces.md](address-spaces.md)).
5. `munmap`, page faults, `mmap`, `mprotect`, `madvise`, `mremap`, `brk` and `msync`. Done but for files of the first root, 6fcc356ee on `later/mappings`, over the fifteenth system, which has all of it but `msync`; [mappings.md](mappings.md) has the figures, the table of data and locks, and the races forced. Files in memory are 94-4.4, on `later/memory-files`. The change notice of a driver whose range is met is done with 94-9.12; the walk of a truncation that finds mapped pages of a disk file, and reclaim, with 94-9.7. The locks of the whole machine that these calls met next, those of the free frames, the page lists, the reverse map's records and a memory group's charge, are split among the processors, and each processor runs its own callbacks of RCU, ffb4463bb8 on `later/page-lists`, over `later/memory-files` and not installed: four processes that map, touch and unmap at once take 1.07 times as long each as one, where they took 2.1 ([page-lists.md](page-lists.md)).

### 94-6 Descriptors (fault 1; 3 tasks; waits for 94-4 in `syscall_fs.c`)

1. The table: `dup`, `close_range` and the rest; an `open` and a `close` together take its lock twice and not six times (#6899). `dup`, `dup2` and `dup3` are done with the next step.
2. The 76 tables of operations, first timerfd, inotify, signalfd, pidfd and `/proc`. The reads of `/proc` are done with 94-3.2 ([proc-files.md](proc-files.md)). Signalfd, inotify, pidfd, the random devices, dma-bufs and sync files are done, a3abab036 on `later/file-ops`, over the seventh system and not installed; [descriptors.md](descriptors.md) has the count of what each kind takes, the races and what is left. A start's calls that this branch frees waited 120 of its 886 ms, 116 of them in `getrandom`, `getcwd`, `eventfd2` and `prctl`.
3. The calls of file data, `pselect6`, `epoll_create`, pipes and memfds. `select`, `pselect6`, `epoll_create`, the making of a pipe and a seek in a memfd or another file of a tmpfs are done with step 2. Memfds are done with 94-4.4.

### 94-7 The network (fault 4; 8 tasks; waits for nothing)

1. Sockets and their life. 2. TCP. 3. UDP, raw and packet sockets. 4. Routes, neighbours, addresses and devices. 5. IPv6. 6. Netlink. 7. Filters, connection tracking, translation and the bridge. 8. The cards and the wireless stack.

Unix sockets, which stand beside these, are done, d96456a39 on `later/unix-sockets`, joined with the seventh system 39723e030 and not installed; [unix-sockets.md](unix-sockets.md) has the figures. Their big lock was one list of all sockets under one lock: a datagram beside 1000 idle sockets takes 0.53 us in place of 6.6. The inode number and the walk of a path still take the big lock and go with `later/sockets` and `later/one-walk`.

Done on `later/sockets` and `later/net-paths`, both in the ninth system: 1, 2, 3, the calls of 5, and of 8 the wired cards, virtio, the loopback and the network's timers. A packet arrives and leaves under `net_lock` alone, a spinlock there, one processor at a time.

Done on `later/net-split`, 6eb875237 over the ninth system: `net_lock` is split, and with it what a packet reads of 4 and 5, and of 7 the filters, connection tracking and translation. TCP and UDP that programs send and the loopback delivers run on all processors at once, and four threads get 1010 bytes a millisecond where they got 199 and Linux gets 547. The arrivals of a card, ICMP, fragments, raw sockets and veths still have the stack to themselves. [sockets.md](sockets.md) has the design, the races and the figures.

Done on `later/net-cards` and `later/net-join`, 02a9a9cb4 over the eleventh system: of 8 the wireless card and vhost-net, the making and the close of a socket, and of 6 all but the answer to a request. Both branches are in `later/twelfth` up to 0f47e4500. What they left is in [sockets.md](sockets.md) too.

Done on `later/net-devices`, e3c1040af5 over `later/proc-files` and not installed or run on the LENOVO: the changes of 4 and 5 and netlink's requests under a mutex of the configuration's own, as Linux's `rtnl_mutex`; an interface held by a count; its files in `/sys/class/net`, `/proc/net` and `/proc/sys/net`; `sendfile` and `splice` on a socket; and the bridge. [net-devices.md](net-devices.md) has the locks, the races and how it joins the next system. vhost-net's requests are done with 94-9.12. Left are SO_ATTACH_BPF and a card's arrivals beside each other.

### 94-8 The tick, the threads and the interrupts (fault 3; 5 tasks; the first waits for 94-0, the network's for 94-7)

1. USB: a mutex for each device, a step in the thread alone with interrupts on. Done, 8d116a65b on `later/usb-lock`, on master 12771561b and not installed; [usb.md](usb.md) has the figures. The step left the tick before the mutexes came, since an interrupt cannot take one. In six pulls of a stick in use, stretches of more than 1 ms with interrupts off went from 92 to 250 down to 0 to 3, and an idle machine makes no pass where it made ten a second. The camera's driver is done with 94-9.11. It is joined with the timers on `later/sixth`, 440242425 ([input.md](input.md)).
2. The tick's services: a timer for each. Done, and the programs' timers with them, so that a tick walks no list: `later/timer-lists`, over `later/sleepers`, with the figures in [timers-graphics.md](timers-graphics.md). The ATA drives' waits, the samples of pressure and the watch over free memory left the big lock last, on `later/kernel-threads`: the tick takes it only for log records kept for a holder of it.
3. The network's timers and the cards' polls.
4. The kernel's threads, each begun without the lock. Done, 3a43d169e3 on `later/kernel-threads`, over `later/memory-files`, joined with the seventeenth and in the eighteenth, and not installed: an idle minute of a guest counts 24 holds, all of QEMU's graphics card, in place of 1,367. [kernel-threads.md](kernel-threads.md) has the figures, the locks against Linux's, sixteen races forced and what still takes it; reclaim, the largest of it, is done with 94-9.7.
5. The interrupts still under it, and the embedded controller's transfers by its interrupt in place of looks. The PS/2 keyboard's is done with 94-9.10. The PS/2 mouse's, ACPI's, the shared line of the virtio devices, the IOMMU's and the graphics chip's are done on `later/kernel-threads` with step 4. The controller still waits by looks, since its interrupt is a new way to speak to the hardware.

### 94-9 The rest (fault 1; 13 tasks)

1. Signals. 2. Ids and limits. Both are done, 958060fe0 on `later/signals`, over the closed eleventh system and not installed; [signals.md](signals.md) has the counts, the faults found and how it joins the next systems. 3. Scheduling. Done with 5 and 6, a765792640 on `later/last-reads`, over the eighteenth system, and in `later/lock-out`; not installed. [last-reads.md](last-reads.md) has the locks, the faults, the times for one, two and four processes and 35 races, and the reads that 94-3 left, `/dev/kmsg` among them. 4. Time and timers. The sleeps and a timer descriptor's read, setting and asking are done, 219e1fc16 on `later/sleeps-signals`, over the seventh system and not installed ([timers-graphics.md](timers-graphics.md), chapter 2): while another processor holds the lock 60 ms, a sleep of 1 ms ends 0.1 ms late in place of 59. 5. System V and message queues. Done. 6. io_uring. Done, with the request whose thread has ended, from the later list. 7. Reclaim, swap and the memory policies. Done, 18da05bd78 in `later/lock-out`, not installed; [reclaim.md](reclaim.md) has the figures, the locks against Linux's and thirteen races forced: in 4 s of shortage kswapd and the faults that reclaim take the big lock 46 times, for 0.3 ms, in place of 174,000 times for 3.4 s. 8. Mounts. Done, be1c2e29e on `later/mounts`, over the fourteenth system, joined with the seventeenth on `later/mounts-seventeenth` and not installed; [mounts.md](mounts.md) has the counts, the locks against Linux's and the races forced: a start of a sandbox takes the big lock 8 times in `mount`, `umount2`, `pivot_root` and `unshare`, for 2 us, in place of 54 times for 177. The calls that make a mount in steps (`fsopen` and its kin) are done too, 59085eb5c3 in `later/lock-out`. 9. FAT, exFAT, the overlay and FUSE. The reads of an overlay came first, 715e12591 on `later/overlay-join`, installed with the thirteenth system; [overlay.md](overlay.md) has the figures: a `stat` there takes 939 ns in place of 5,038 and as long as one without an overlay. The rest is done, 691a40aad9 on `later/other-volumes` and in `later/lock-out`, not installed; [other-volumes.md](other-volumes.md) has the counts, the locks against Linux's, the comparison of the requests to the disk, the faults and seventeen races forced: no call on a file or a name of these takes the big lock, nor does a mount of an overlay or a FUSE, and an open in `/proc` beside a slow stick takes 0.2 ms at most in place of 900 to 2400. KRFFS is done too, the first root and a volume, #6945, 68bc413134 in `later/lock-out`, not installed; [krffs.md](krffs.md) has the counts, the locks against Linux's, the requests to the disk, the answers that changed and 24 races forced: no call on a file or a name of it takes the big lock, in place of 1 to 27 times for up to 3.9 ms. 10. Terminals and input. Input is done, 4079e29af on `later/input-lock`, over `later/sixth` and not installed, and [input.md](input.md) has the figures: a USB report's longest wait for the big lock went from 15.4 and 48.7 ms to none. The terminals are done, b60b68fc6 on `later/tty-lock`, over the seventh system and not installed, but for the console's output and keys, the opens and last closes, and the sessions; [terminals.md](terminals.md) has the figures: 4000 bytes of output in each of four pseudo-terminals at once take 15 to 18 us in place of 122 to 128. The rest of both, the log and the timers of the console with them, is done, 7c8373bd2b in `later/lock-out` and not installed; [terminals-input.md](terminals-input.md) has the counts, the locks against Linux's and 32 races forced: two seconds of a busy console take the big lock 63 times for 0.4 ms in place of 45,246 times for 1.51 s. 11. Cameras, the DRM's rest and the frame buffers. Done, 65e71d3397 in `later/lock-out`, not installed; [graphics.md](graphics.md) has the figures, the locks against Linux's and fourteen locks switched off: in 5 s of a desktop that draws, the calls on the card take the big lock once in place of 3,098 times, and the GPU's threads never in place of 3,622 times. A start on the LENOVO with its screen and camera is left. The queued pictures and the question for the master are done, a7a3f8a5c on `later/drm-queues`, over `later/timer-lists` and not installed ([timers-graphics.md](timers-graphics.md), chapter 4); on the Intel driver so is the close of a buffer, b2b00b37da ([kernel-threads.md](kernel-threads.md)). 12. KVM and VFIO, with vhost-net's requests and the calls of a driver whose memory changes. Done, 493ed6c2d1 in `later/lock-out`, not installed; [virtual-machines.md](virtual-machines.md) has the counts, the locks against Linux's, the faults and 22 races forced: a guest under load takes the big lock 0 times in 8 s in place of 212 to 16,162, and a start with a PCI function of its own 4 times for 13 us in place of 913 times for 4.3 s. A start on the LENOVO, for VMX and a real function, is left. 13. The places that no other task has: the processor-time clocks and small calls, the texts of `/proc` and `/sys`, `execve`, the Unix sockets, the control groups, `ptrace`, the binds of PCI functions, `reboot`, and the descriptors of namespaces. Done, 0bad72d9e4 in `later/lock-out`, with FUSE's ring and the pins of io_uring in 493ed6c2d1, not installed; [last-places.md](last-places.md) has the counts, the locks against Linux's, ten faults and 51 protections forced: a start of the desktop took the big lock some 22,000 times in these places, and takes it some 300 times now. The filters of seccomp and eBPF and the clone into a group, which were most of those, are done too, 198527260a there; [filters.md](filters.md) has the counts, the locks against Linux's, three faults and thirteen races forced: 0 holds in a start in place of 1,272. 14. The futexes with priority inheritance, group 10 of the table of #6943. Done, bb062b66bc in `later/lock-out`, not installed; [futexes.md](futexes.md) has the counts, the locks against Linux's, four faults and twelve races forced: a lock and an unlock take the big lock 0 times in place of 2, and a wake finds its sleeper after the word's page has been to swap.

The calls on names and places that the parts above left, the calls that make a mount in steps, inotify and the types in memory are on `later/names-left` and `later/lock-out`, 4327f46b32, and not installed; [places.md](places.md) has the locks, the races forced, the answers that changed and what was left, the mounts of volumes. Those are done too, #6954, 7b64937f1a: [volumes.md](volumes.md) has the counts, what each type has in place of the lock, the disk's requests before and after, eighteen races forced and the mounts that still take it. So are the calls that copy and that steer the page cache, `copy_file_range`, `vmsplice`, `close_range`, `fadvise64`, `readahead` and `cachestat`, 605e8b6dbd: [copies.md](copies.md) has the counts, the locks against Linux's and eight races forced. And so are `sync`, `syncfs`, `sync_file_range`, a removal's write of another volume and the record of a failed write, #6947, fcd68afc9e: [syncs.md](syncs.md) has the counts, the locks, the disk's requests before and after, and nine protections forced. The small devices of `/dev`, the batteries, the radio switches and the last closes that inotify hears of are done as well, #6953, f4c9e9441b: [small-devices.md](small-devices.md) has the counts, the locks against Linux's, five faults, thirteen protections forced and the locks of a power off. The virtio console, the virtio disks and the file tables that no card had, debugfs's among them, are done too, #6955, 5065ddb4da: [virtio-locks.md](virtio-locks.md) has the locks against Linux's, four older faults and 22 protections forced, and a power off takes the big lock nowhere. The calls themselves, epoll, `/sys`, the loop devices, the sticks and `/dev/cpu/N/msr` are done as the first third of 94-10, #6959, 1dd52f2d6c: [last-uses.md](last-uses.md) says what each place guarded and what does so now, and has two protections forced.

### 94-10 The lock (1 task, shared by four workers)

`bkl_enter` and its counters, `bkl/*` in debugfs, the marks of what runs without it (`FILE_OPS_UNLOCKED`, `ISR_UNLOCKED`, `syscall_unlock`, `reads_unlocked`, `writes_unlocked`), row 2 of the order and `bkl_assert_held`, whose 17 places have become checks of the new locks. Done, 334f344b5f on `later/lock-out`, and not installed. [the-lock.md](the-lock.md) has the holds before, what each place guarded, the two races forced, the shutdown and the pass under the lock checker; [last-calls.md](last-calls.md) and [last-uses.md](last-uses.md) have the parts of #6958 and #6959.

### 94-11 The run queues (2 tasks; the sleepers' trees it waited for are on `later/sleepers`)

`sched_lock` (`rach2/sys/proc/sched.c:41`) is one lock for the run queues of all processors. A wake or a switch on one processor stops every other one, whatever they run. The walk over all sleepers, which held it too, is gone (1b5bbfe59 on `later/sleepers`). Linux has a lock in each queue (`struct rq`, `kernel/sched/sched.h:1120`). This is a fault of design like fault 1, in a smaller place. [The page on timers](timers-graphics.md) has it as the last step of its chapter 2. It had to wait until the sleepers left their single list, since each interrupt walked them under this lock, and no lock of one queue covers threads of all.

1. A lock for each thread, over its state, its timed wait, its policy and the processors it may use, as Linux's `pi_lock`. Done, 0f16aed9b on `later/run-queues`, over `later/sleepers` and the seventh system and not installed. [The page on the threads' locks](thread-lock.md) has the counts, two faults that went with it, and the takes of `sched_lock` outside `sched.c`, sorted by what each guards. A sleep with a time takes the shared lock 5 times in place of 7. One part goes with the second task, since it changes nothing while the queues share a lock: a wake that waits until the thread has left its old processor, and only then chooses a queue (`try_to_wake_up`, `kernel/sched/core.c:4137`).
2. A lock for each queue. A switch takes its own processor's alone. The balance takes threads off the busier queue under that queue's lock, marks them as moving, and puts them on its own under its own, never both at once (`detach_tasks` and `attach_tasks`, `kernel/sched/fair.c:9823`, `9988`). Where two are needed, they are taken in the order of the processors (`double_rq_lock`, `core.c:703`). Our choice of a real-time thread reads the lists of all processors (`sched_find_rt`). It becomes Linux's push and pull between queues (`kernel/sched/rt.c`).

The wait for `sched_lock` was counted first: in real starts it is a few milliseconds, beside some 0.14 s that the ticks waited for each other until `later/idea-start` set them apart, so **the second task waits** until forks have left the big lock or a machine has more processors. [The page on the run queues](run-queues.md) has the figures. The futex calls and the switch were shortened under the one lock instead, 6d0845a20 on `later/futex-switch`, over the ninth system and not installed: two threads that wake each other take it 3 times a round in place of 5. Four such pairs at once still wait for it in half their time, in place of two thirds, and [the page on the switch](switch.md) says what would make the task due. The step is done when a wake and a switch take no lock that another processor's queue needs, and when the time of a byte's way between two processors stays the same beside other pairs that do the same.

The heap's one lock, `heap_lock`, is the same fault in `kmalloc` and `kfree`. It waits for nothing and is written, on a branch of its own: [heap.md](heap.md).

### The order

94-0 and 94-1 are under way. 94-2 follows before every change of names, since names, processes and memory all rest on it, and in it ext2's inodes first, which both #6899 and #6897 need. Then 94-3, and 94-5.1, whose holds are the longest. 94-3, 94-6.2 and 94-7 can run beside them. 94-8 rests on a timer that each part owns and on one queue for work that may sleep, both written on `later/timers` (#6898). The second task of 94-11 waits, by its measurement, and holds up no other step.

## The proof

All of it runs in guests with their disks in memory, on 2 and 4 processors and on both architectures, in minutes for each task. The base is the checker's run on f35a12855: 127 classes, 355 orders, no cycle, one report, the USB stick's. The runs of `later/usb-lock` have none.

| Task | Races to force |
|---|---|
| 94-2, 94-5 | `fork`, `exec` and exit in a loop beside readers of `/proc/PID`, `ptrace`, `kill` and reclaim; an inode found again while its last hold goes; freed records filled with a pattern (`missing-pages`, `forkfilemusl`, `forkyieldmusl`, `vforkmusl`, `ptracemusl`, `cowracemusl`) |
| 94-3, 94-4 | make, link, rename and remove in the same two directories beside walks, `rmdir`, unmounts and changes to read-only (`renlockmusl`, `tmpwalkmusl`, `inotifyloadmusl`); `ext2cut`, since what is written, and when, must stay the same |
| 94-6 | `dup2` and close beside use in another thread (`closeheldmusl`, `lockstressmusl`); descriptors passed over a socket |
| 94-7 | connect, accept, close and reset beside each other; a route, an address and a card taken away under traffic; two packets at one queue, one flow, one buffer. Forced, each with its protection and without ([sockets.md](sockets.md)) |
| 94-8 | a stick pulled while it is written; every interrupt lost; a full log; `clockloadmusl` |
| 94-9 | each part's own loads (`sigmusl`, `sigwakemusl`, `devptsracemusl`) |
| 94-11 | a wake while the thread is still leaving its processor; a change of affinity, policy, nice value or group beside wakes and the balance; a signal beside a deadline; a real-time thread that becomes ready while every processor is busy |

## The size

* 94-2 to 94-11 are 44 tasks: 36 of the ordinary size and the network's 8.
* Measured on 84: 18 tasks that took a part off the big lock were open for 1.4 h on average and 1.0 h in the middle, from 0.3 to 3.3 h. The longest were the tick's 3.3, signals 3.0 and Unix sockets 2.9 h. The whole of 84 took 14 days, with its games, its review and the faults found on the way.
* A guess from that: 36 tasks at 1.4 h are 50 h of one worker. The network's are taken at 2 h each, near the longest of 84, so 16 h. As much again goes to races and repairs. The sum is 132 h of one worker, of which the network is 32, or 33 h of four workers when none waits.
* Least sure are the network and the drivers.

## Risks and guards

* Code that relies on the silent rule and that nobody has listed. Commit (a) of each task is there to find it while the big lock still stands, and the checker reports a sleep or an order that is wrong.
* `kirq_save` as the only guard, in 357 places: on one processor it excludes the interrupt, on another nothing. Each task lists those of its files.
* A walk of processes that sleeps cannot hold `tasklist_lock`; it holds the process it stands on and finds its place again.
* An end of a file system's object now runs beside others. Neither its writes nor their order may change; a task that would change one stops and asks.
* A lock in the place of the big lock can be fought over as much. `bkl/calls` and `/proc/fs/lockwait` before and after each task show it.

## Not known

* What makes single holds of 3 to 5 ms in `stat`, `open` and `clone`.
* How many calls give up without the lock and begin again, by reason: 94-4 counts it first.
* What the wakes of an idle machine cost its battery.
