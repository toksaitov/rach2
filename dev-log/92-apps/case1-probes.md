# Case 1's slow probes

Task 6762 traced the probes that failed case 1 of the memory acceptance on the LENOVO on 22 December (#6628, kernel 57d48b8e1a65 at c9599e4e8, NCQ on): two SSH probes of 6.48 and 6.57 s and one remote desktop connection dropped, while the machine passed. It found two causes, each a wait that every program on the machine shares.

* The walk sequence: each create, rename and unlink on ext2 held a change of it across the operation's write of the directory, and every walk of a path waited for that change to end. ext2 now begins the change after its operation returns, as FUSE and overlay did already (0f91604c0).
* The lock of a mapped file: every page fault on a disk file takes the file's lock, which was handed on in order to waiters that the scheduler had yet to run, so that with more threads ready than processors each program start slept hundreds of times on the lock of libc and the loader. A freed lock may now be taken by whoever runs (503afe23f and its repair, 2202bb87e).

The first run's record does not say which of the two its slow probes met.

The fixes are named by their commits on the milestone branch. a9de164ed, 50d121037, a59b59284 and 2f29b4e24 are the builds that the LENOVO booted in trials and are on no branch: a9de164ed has the first fix, the others have both.

## The LENOVO's first record

The run's records were read on the testing host: the probes' logs, the dropped connection's client log, `bkl/long` drained every second, the kernel's ring, rdpd's log and the sampler's rounds.

* The two slow SSH probes were the only ones over 2.2 s in the case, at 01:36:59 and 01:37:32 (UTC+6). The dropped connection's client waited 7 s for rdpd's certificate, where a connection takes 117 ms; rdpd's child had logged its start within a second, so the accept was quick and the wait came inside the child, before TLS.
* Ping, through tailscaled, answered every echo in 2 to 10 ms through both episodes, so the network and tailscaled kept working.
* The holds of the big lock of 16 ms or more in that minute were 22 to 67 ms: .NET threads' opens of `/proc/PID/maps`, a `process_vm_readv` and a `clone`. None explains 6 s, and #6763 shortened them.
* The `bkl/long` drain loop, a root shell of `cat`, `echo` and `sleep 1`, stalled with the probes: 12 rounds took 19.3 s and 5 rounds 11.7 s, against about 1.1 s a round. Work of local processes that runs programs and walks paths stalled; ping, which does neither, did not. No sampler of threads ran, so the record does not tell a wait in a walk from one in a page fault.

## The stand-in in QEMU

[`case1-probes/`](case1-probes) holds a stand-in that runs on the testing host's WSL:

* `guest.sh` boots the installed system of task 6634's dry run (`build/nix/memaccept.disk`, its data and swap partitions) on an AHCI disk with NCQ, 16 GiB and four processors, at 10.77.0.2 on a tap in a network namespace of the user's, with QEMU's gdb stub on the namespace's 127.0.0.1:1234.
* `idxload.c` is four stand-ins for the programs of case 1 while they index a project: `tree` makes 250,000 files of 1 to 64 KiB, 100 to a directory; `app` runs indexer threads that list a directory at random, stat, open, read and hash its files, and write a record of it by a create and a rename over the last one, with a heap that grows to 2600 MiB at 8 MiB a second, a reader of `/proc/self/maps` every 50 ms and a fork of `true` every 10 s; `watch` times a start of `true` every 250 ms and `statw` a stat of true's path every 20 ms, a path the name cache holds, whose stat reads no disk.
* `run.sh` runs four programs of 12, 16, 12 and 6 indexers as the owner, each in a session of its own, beside memaccept's case 1 with no programs of its own and its probes as on the LENOVO, and drains `bkl/long`. It records Hyper-V's share of the host each second, since a host stall slows every guest.
* `catch.py` connects to sshd every second and, when its banner is 2 s late, has gdb take up to five snapshots of every thread (`snap.py`): its state, its wait on a run queue, its kernel stack, whether it holds a change of the walk sequence, and the TCP blocks of ports 22 and 3390.
* `starts.c` forces the second cause: loops that start one program again and again beside threads that only use the processors, with the time and the sleeps of each start.
* `sched.py`, `faults.py` and `vcpu.py` are samplers: the scheduler's record of the threads a probe goes through, every quarter second; their page faults and the kernel's reclaim counts, every 100 ms; and, on the testing host, whether the host ran the guest's processors.
* `logins.sh` runs against the LENOVO: a login every 2 s beside a filler, and beside the loops of `starts.c` when it is asked to; `loginsteps.py` gives the medians of a login's steps from the journals it keeps. `cpu.py` reads each program's use of the processor every 30 s, with that of the children it has waited for, and `births.py` counts the new processes by the names of the parent and the child. It takes under 1% of a processor on an idle machine and 2.5% in case 1, so it does not run beside a case that counts. `gemforce.c` forces i915's refusal of pages. `pictures.py`, the client that `accept.sh -P` takes, notes the time of each new picture, and `picturegaps.py` reads the gaps between them. `standstill.py` says when the testing host itself stood still or its clock was set. `pixels.py` shows two windows of coloured squares whose right look is known and compares the client's pictures with it, and `encfail.c`, preloaded into the run's own rdpd, makes the GPU's encoder fail while a file is there. `stallsample.py` and `stallseconds.py` are for case 2: the counts that the kernel's stall rule reads, ten times a second, and the rule's seconds replayed from them.
* `case1.sh OUT KERNEL` runs memaccept's case 1 on the LENOVO as the trials of 22 December did, with 4 GiB in the tmpfs, and `cpu.py`, `pictures.py` and `standstill.py` beside it. Its summary has the verdict, the logins' times before and from the filler on, which `logintimes.py` reads, and the gaps between new pictures. On the 11:04 run `logintimes.py` finds a median of 0.70 s before the filler and 1.07 s after it, 11 logins over 2 s and the longest of 2.88 s. The script itself has run against a stand-in for the machine and for `accept.sh`, to its end and to a stop in the middle, and not yet on the LENOVO.

## Runs

| Run | Kernel | Case 1's probes | Longest stat | Longest start | Longest banner |
|---|---|---|---|---|---|
| r5, 900 s | c7b95b1d5 | FAIL: ssh 7.76 s, one connection dropped, ping gap 1.31 s | - | 3197 ms | 7.12 s |
| r6, 600 s | c7b95b1d5 | FAIL: ssh 10.05 s, one probe failed, one connection dropped, ping gap 1.47 s | 8610 ms, 197 of 100 ms or more | 8688 ms | 14.3 s |
| r7, 600 s | a9de164ed | FAIL: ssh 10.23 s, no probe failed, no connection dropped, ping gap 0.53 s | 913 ms, 14 of 100 ms or more | 1966 ms | 1.1 s |

In r6 the 8.6 s stat began at guest uptime 3093.8, while Hyper-V's share of the host was 3.0 to 3.7%; it rose to 12 to 20% from 3100.4, as the snapshots ran. The stall was the guest's own. r6's longest probe and banner are longer than the stall itself, since each snapshot stops the guest for about a second.

r7 ran with the fix on a fresh boot. Of its 298 SSH probes one took over 3 s: 10.23 s from uptime 683.5, 15 s before the case's end, at 03:39:38 (UTC+6), while the release's suites held the testing host at full load from 03:32 (load average 48 on 32 processors). The guest's journal gives its steps: the key accepted after 0.46 s, PAM's session opened 1.18 s later, logind's session 1.12 s later, systemd's scope started 1.46 s later, and 5.8 s more to the client's disconnect. The walk sequence was not in it: `statw`'s stats every 20 ms through those seconds took at most 138 ms. The guest's kernel ran throughout, answering 55 pings in 11 s within 39 ms each, while its programs ran slowly: the drain loop's rounds took 4.2 and 5.4 s, and the host's steal was 6 to 14% of the big lock's held time, against 0.1% in the two minutes before. No snapshot was taken, since `catch.py` watches only the banner, which was on time.

## The first cause: the walk sequence

r6's five snapshots, 2.1 to 8.0 s into the 14.3 s wait for sshd's banner, read the same: the walk sequence stood at 2153215 with one change under way, its holder one indexer in a rename, its stack `dir_commit` -> `bcache_sync_block_ordered` -> `slot_waits` -> `wb_back` -> `pool_lock`, waiting for a request slot and then runnable; 50 to 53 threads slept in `vfs_seq_wait`, sshd-auth's opens and stats, a shell's `sleep`, the indexers' own walks and their children's execs among them. r5's snapshots, taken before `snap.py` marked a change's holder, showed the same waits beside an indexer in `bcache_sync_block_ordered` under `dir_commit`.

Each VFS wrapper that makes or removes a name began a change of the walk sequence before the type's call and ended it after the name cache's forget (`name_change_at`, vfs.c). On ext2 that call writes a removed name's directory block to the device before its next step (`dir_commit`, DIR_NOW), so that the name is gone on the disk before the inode loses its count, and writes a block at once when the caller keeps six orders already. Under the indexing load such a write waits behind the disk's queue for a slot of the request pool. A full walk reads the sequence with no change under way, and sleeps until none is (`walk_check_begin`); the walk from the name cache without the big lock goes to the full walk while one is. So every open, stat and exec on the machine waited while any rename waited for the disk, and with 46 indexers the changes followed one another.

Linux moves `rename_lock` only around `d_move`, after the file system's rename has returned (`vfs_rename` in fs/namei.c, `d_move` in fs/dcache.c, 6.12), and a lookup waits for a rename only when it must read a directory the rename has locked, on that directory's `i_rwsem` (`lookup_slow`).

## The first fix

0f91604c0 sets the mount's flag that FUSE and overlay set, renamed from `names_by_upcall` to `names_after_call`, on every ext2 mount: the change begins after ext2's operation returns and covers only the VFS's own records, the name cache's forget and the records of open files. During the operation:

* the directories' locks, which the system call holds from before the first forget to after the records' update, and which `ext2_lookup` takes, keep a full walk's lookup in those directories waiting for the operation, as Linux's `i_rwsem` does;
* a removed name is forgotten by the name cache before the call, so the walk without the big lock misses it and goes to the full walk, and one that took the cached entry before the forget answers as the name stood before the change; a name being made is missing, as before it;
* a lookup that slept while the cache was forgotten keeps its answer out of the cache (the forget's generation count), and a record of an open file whose walk began before a change that has begun since is refused;
* a walk by a thread that holds a file lock, as an ext2 operation's caller does, never waits for a change: it starts its call again (`walk_check_wait`).

ext2's balance write-back, which a change of names put off to its end, now runs at the end of the operation, with the directories still locked, as the put-off write did.

FAT32 and exFAT still bracket their whole operations; their writes wait for the disk inside the change too, on a removable disk the LENOVO's case does not use.

## The LENOVO with the first fix

Case 1 ran again on 22 December from 04:12:26 (UTC+6) at 0fcfebc47e32, the kernel of a9de164ed, with `sched.py` beside it and `faults.py` from the tenth minute. It failed by SSH alone: 959 probes, none failed, three over 3 s, 4.23 s from uptime 623.3, 8.07 s from 1274.1 and 3.02 s from 1282.2. Ping's longest gap was 0.29 s, none of 31 remote desktop connections was dropped, and the workload passed its 1883 s with every program alive and nothing killed. The run before it followed case 2 in the same boot and read three times as many pages from swap, so the two are not a clean pair.

The walk was not in the slow probes. Of the 82 sleeps in a kernel wait (`wq_wait_event_nointr`) that `sched.py` caught over the case, two were in a system call that looks a path up, an `openat` and a `mkdir`; most of the others were outside any system call, in page faults. The new session of the 8.07 s probe ran 1301 times and that of the 4.23 s probe 1159 times, where the median session ran 165 times. In each sample of 0.3 to 0.6 s they took some tens of minor faults, slept and woke 70 to 240 times, and read nothing from the disk. Every program started in those seconds did the same, a bare `sleep` and `cat` among them, and threads that started nothing did not.

## The second cause: a mapped file's lock

A fault on a page of a disk file takes the file's lock even when the page is in memory (`filemap_disk_page`, `filemap_around_disk`), and every program that starts maps the same libc and loader. The sleeping lock was first-in first-out: its last give handed it to the first waiter, which slept. Such a lock is held by a thread that does not run, until the scheduler has run it; every thread that faults on the file meanwhile queues behind it and sleeps too. One long wait on a run queue makes the queue, and with programs starting all the time it does not drain: each fault of each start is then a sleep.

`starts` shows it in QEMU with `true` as the program, on four processors. The two kernels ran one after the other on 22 December about 05:35 (UTC+6), on a busy host: its load average was 84 before the repaired lock's rows and 50 before the old lock's, on 32 processors, so the times favour the old lock. The sleeps are counts.

| Loops | Processor hogs | 94aef5da8a22, the first fix alone | With the repaired lock, 2202bb87e |
|---|---|---|---|
| 1 | 0 | 1 ms a start, 1 sleep | 5 ms, 1 sleep |
| 8 | 0 | 12 ms, 57 sleeps | 14 ms, 1 sleep |
| 16 | 0 | 93 ms, 880 sleeps | 31 ms, 1 sleep |
| 32 | 0 | 84 ms, 221 sleeps | 68 ms, 1 sleep |
| 16 | 8 | 330 ms, 423 sleeps, the longest 1048 ms | 32 ms, 1 sleep, the longest 223 ms |

Two gdb snapshots on the old kernel each showed six threads asleep in `vfs_node_lock` under those two functions. Task 6770 found the same independently: with the stand-in's four programs, six loops that start `true`, and QEMU held to four processors of the host shared with four busy loops, SSH probes took up to 4.85 s, and sshd's new session waited on the file's lock in nine of ten snapshots. That task also shows that r7's 10.23 s probe has this wait's pattern, slow starts beside fast stats, and not that of a slow host alone; r7 took no snapshot, so its own wait was not read. The snapshots of r5 and r6 have no thread in this wait.

## The second fix

503afe23f and 2202bb87e change the sleeping lock (`sleeplock.c`) to the order Linux's rwsem and mutex have. A give with waiters lets the lock go and wakes the first waiter alone; the first thread to look, that waiter or one that runs already, takes it. A first waiter that wakes after 4 ms or more to find the lock taken again asks for the handover, and the next give hands it over, as `RWSEM_WAIT_TIMEOUT` and `RWSEM_FLAG_HANDOFF` do, so no waiter is kept out for longer by threads that lock again and again. Each waiter sleeps on a queue of its own. The lock is ext2's for its nodes, writes, attributes, batch, groups and superblock, a mount's for its namespace and its renames, fsopen's context, a pipe's and a TCP socket's for its receives, so the change reaches all of these.

503afe23f alone did not bound the wait. `wq_wait` sleeps on until its condition holds, and the condition held only for a lock let go or handed over, so a first waiter that woke too late slept again and never asked. Task 6775 found it by reading the two together. The lock's host test had passed, since its wait returned after one step; it now waits as the kernel does, and fails on that commit.

## The load with the repaired lock

Task 6770's load, with QEMU held to four processors of the host shared with four busy loops, all on 22 December:

| Kernel | Probes, failed | Over 1, 2, 3 s | Median | Longest |
|---|---|---|---|---|
| 0f91604c0 without the lock change | 105, 0 | 26, 15, 7 | 0.69 s | 6.76 s, with 36% of its processors |
| with the lock change, 2202bb87e | 971, 0 | 191, 14, 2 | 0.71 s | 3.62 s, with 18% of its processors |
| 2202bb87e, processors not held | 208, 0 | 2, 0, 0 | 0.43 s | 1.15 s |

The two probes over 3 s, 3.62 and 3.46 s, came while the host gave the guest 18 and 22% of its processors; time multiplied by share is 0.80 s at the longest, and 3.09 s on the old lock. In 25 snapshots of late probes five threads waited on a mapped file's lock, none of them sshd's, where task 6770's ten snapshots of the old lock had 118. The queue is gone, but two probes passed the bound, so QEMU does not prove the case: the LENOVO's does.

## The LENOVO with the lock change

Case 1 on the LENOVO, 08:20 on 22 December, with both causes fixed ([the trial's log](memaccept-trial.md)): 978 probes, 9 over 2 s and 2 over 3 s, the longest 3.37 s, against 8.07 s before. No probe waited for a mapped file's lock. The usual login was slower than in both runs before it. The medians of the 20th to the 30th minute, in ms, 294 to 296 logins a run, from the journal:

| Step | 01:31 | 04:12 | 08:20 |
|---|---|---|---|
| connect to key accepted | 251 | 412 | 538 |
| PAM's session opened | 42 | 82 | 126 |
| logind's session | 31 | 68 | 99 |
| pid 1's scope | 31 | 45 | 55 |
| shell and command | 153 | 279 | 380 |
| end | 6 | 10 | 14 |
| the whole login, by the probe | 526 | 890 | 1207 |

Every step is slower, by 1.8 to 3.2 times, so no one wait explains it. The run of 01:31 had no samplers; those of 04:12 and 08:20 had `sched.py` from the start and `faults.py` from the tenth minute.

## The two kernels side by side

The usual login of the 08:20 run was slower than in the two runs before it, which differed from it in more than the kernel. On 22 December the LENOVO booted the old system on two kernels in turn, the installed one, 1687f4b54, and the trial's, a59b59284, which has both fixes. `logins.sh` timed a login every 2 s on each, with no samplers: five minutes beside a filler of 4 GiB in a tmpfs and 12 GiB of swept memory, then five with four loops that start a program and eight processes that compute as well.

| Load | Kernel | Logins, failed | Median | 90% | Longest | Over 1, 2, 3 s |
|---|---|---|---|---|---|---|
| filler | 1687f4b54 | 149, 0 | 0.18 s | 0.18 s | 2.95 s | 1, 1, 0 |
| filler | a59b59284 | 149, 0 | 0.17 s | 0.19 s | 0.24 s | 0, 0, 0 |
| filler and starts | 1687f4b54 | 149, 0 | 0.29 s | 0.37 s | 1.27 s | 5, 0, 0 |
| filler and starts | a59b59284 | 149, 0 | 0.31 s | 0.35 s | 0.38 s | 0, 0, 0 |

| Kernel | Starts | Mean | 99% | Longest | Of 1 s or more | Sleeps in a start |
|---|---|---|---|---|---|---|
| 1687f4b54 | 44993 | 32 ms | 132 ms | 1548 ms | 32 | 2 |
| a59b59284 | 51783 | 27 ms | 106 ms | 454 ms | 0 | 1 |

The fixes take the slow logins and the slow starts away. The usual login is the same beside the filler and 16 ms longer beside the starts, of which the loops made 15% more; with one boot of each kernel, that difference may be chance. The installed kernel's six slow logins waited 0.76 to 2.78 s longer than usual before sshd accepted the key, and no longer than usual after it; no sampler ran to say for what. Neither kernel shows the 0.84 s that the usual login took in the 08:20 run before its filler came, so the case's programs or the new system bring it, and not the fixes under this load.

## The LENOVO without the samplers

Case 1 ran again on 22 December from 11:04, on 2f29b4e24 with the milestone's new system, 4 GiB in the tmpfs in place of 2 and `cpu.py` as the only reader ([the trial's log](memaccept-trial.md)). No login took more than 3 s: 958 probes, none failed, 11 over 2 s, the longest 2.88 s, with 7.30 GB of swap in use at most.

| Phase | Figure | 01:31 | 04:12 | 08:20 | 11:04 |
|---|---|---|---|---|---|
| before the filler | median, longest | 0.66, 6.57 s | 0.79, 4.23 s | 0.84, 2.00 s | 0.68, 1.74 s |
| before the filler | over 1, 2, 3 s | 23, 2, 2 | 66, 1, 1 | 123, 1, 0 | 74, 0, 0 |
| from the filler on | median, longest | 0.55, 2.20 s | 0.92, 8.07 s | 1.14, 3.37 s | 1.07, 2.88 s |
| from the filler on | over 1, 2, 3 s | 70, 1, 0 | 160, 5, 2 | 388, 8, 2 | 313, 11, 0 |

* Ten of the 11 logins over 2 s began between 11:22:47 and 11:23:10, when swapping began in earnest: some 7,000 to 8,000 pages a second went out, and kswapd and the swap writer used 0.7 to 0.8 of a processor.
* The four processors were 99% busy in minutes 0 to 5, 90 to 93% in minutes 5 to 15 and 99% from the filler on, so a login waits for a processor at every step.
* In minutes 10 to 15 the median was 0.78 s, against 0.96 and 1.01 s in the two runs in which `faults.py` started at minute 10, and 0.61 s at 01:31 without it. In minutes 20 to 30 it was 1.08 s, against 0.53, 0.89 and 1.21 s, so the sampler does not explain those.
* Why the run of 01:31 kept its short median is not known: none of the three older runs had a reader of the processor. Steam's container started 6 times in each of the four runs, so it is not that.

## What the reading found beside it

Reclaim holds the big lock and most of a page fault does not, so the two run at once, and three races showed. None is known to have delayed a probe. Each was forced by a debug kernel that takes the page at the chosen moment and is on no branch.

* Reclaim took a page of a mapped ext2 file that a fault had found and not yet mapped, and the mapping then kept the old bytes after a write(2). It needs no debug kernel: with memory short an ordinary program sees it. b1b0c84fb leaves a page that anything but the file's pages and the file cache holds.
* A check that a user page is present, under the regions' lock held to read, did not keep reclaim out, which takes that lock to read too. The plain access after the check then stopped the kernel, in `strncpy_from_user`, `strnlen_user`, and the loads and exchanges of a user word that the futex calls make, on both architectures. In 9ef693375 each such access is one instruction with a fixup, as in Linux, and takes no lock.
* A UDP or packet send checked its payload and then read the address, which may sleep. The payload's fault was then served with interrupts off and could sleep inside the network lock, 58 times on i686 and 80 on x86-64 in some 1,700 sends. 88e1ef6db checks the payload last. It also gives each raw send a buffer of its own: two senders shared one across a copy that may sleep, and 58 of 217,931 messages on i686 and 81 of 234,915 on x86-64 held bytes of both.

## Left for later

A fault could find a page in memory without the file's lock, as Linux's `filemap_map_pages` does, and the queue would then not form at all. It was to go in only if case 1 kept logins over 3 s with the lock change alone, and is left out, since the last run has none. What the reading found:

* A fault maps a page only if its space's count of zaps has not moved since before the lookup (`region_same`), and a truncation's walk moves the count of every space under the space's regions' lock held to write. A lookup made before the walk is therefore safe without the file's lock.
* A lookup made after the walk and before the truncation takes the page out of the table is not: it needs a limit, set under a spinlock before the walk and cleared after the pages are gone, from which on no page is lent.
* The table's directory is replaced and freed as it grows (`reach` in shmem.c), so the lookup and the replacement need that spinlock too, and reclaim must test a page's references and take it out in one hold of it.
* Reclaim's test of b1b0c84fb relies on the file's lock, which keeps every fault from taking a new reference while it looks. A lookup without that lock breaks this, so the two must be made to fit, and the forced case run again.
* Making a file writable through a shared mapping (`mkwrite`) keeps the file's lock.
