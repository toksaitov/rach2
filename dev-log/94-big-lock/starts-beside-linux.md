# What still parts a program's start from Linux's

[Issue #6971](https://github.com/toksaitov/rach2/issues/6971), 24 December 2026, for the next plan: for each large difference between a start on Rach2 and on Linux 6.18.67, its size, its cause in our design, what Linux does in its place, and how sure that is. Written by reading alone, from the records and studies there are; nothing was run for it but the two measurements of [the installed kernel](#on-the-installed-kernel), taken there after it was written. A line of ours is of `later/lock-out` 9efd40750c, in `rach2/sys/`; a line of Linux is of 6.18.67.

* **At the window little is left.** IDEA, VS Code and Blender start as fast as on Linux or faster. Steam is 0.05 to 0.2 s behind, Firefox lies between Linux's own two figures, and Chromium is 0.05 to 0.4 s behind. No first start is slower than Linux's.
* **Steam's rest is the disk.** With its container in memory it starts as fast as Linux, 7.21 s against 7.28 and 7.40. Linux wrote nothing to a disk in any start it is compared with.
* **Behind the window our kernel works no more than Linux's in IDEA and VS Code,** 1.93 s of processor time against 2.01 and 1.83 against 1.99, and 0.4 s more in Steam. On the ninth system it was 0.4, 0.5 and 0.7 s more.
* **So of the causes below only the order of writes shows in a start.** The others, a file's pages one by one, one lock for all run queues and an open's record of its name, are for loads other than these.

## Where the starts stand

Seconds until the window is drawn. Ours are the manager's of 24 December, 21:18 (UTC+6), kernel d9b13848b15e of 8eb392dcc3, without the big lock, home on the SSD, one start each but for Chromium. Linux's are of 23 December.

| | Ours, first | Ours, later | Linux, first | Linux, later |
|---|---:|---:|---:|---:|
| Steam | 9.21 | 7.45 | 11.56, 11.82 | 7.28, 7.40 |
| IDEA | 9.22 | 8.75 | 9.7 | 8.9 to 9.0 |
| VS Code | 4.34 | 3.73 | 4.6 | 3.9 |
| Firefox | 2.97 | 2.34 | 3.0 to 3.1 | 2.14 and 2.49 |
| Chromium | 2.96 | 1.63, then 1.56, 1.44, 1.40 | 2.9 to 3.0 | 1.20 and 1.35 |
| Blender | 2.19 | 1.33 | 2.3 | 1.4 |

Four things limit the comparison:

* **Linux's disks were read only and its writes went to memory.** Its figures have no write in them, ours have all of them.
* **Linux ran with its guards against processor faults and ours has none.** The script that starts it there names no `mitigations` word (`start-profile/linux.sh`), and the LENOVO's Haswell is a processor that Linux guards by default: it changes the page tables at each entry and each return. What they cost there was never measured. The largest start on record makes 1.7 million calls, so each 100 cycles a call are 0.1 s of processor time at 1.8 GHz. To be level with this Linux is what a user sees; the kernel's own paths are further apart than the sums below say.
* **Linux's two figures of Firefox and Chromium are of two runs of one day,** 09:10 and 15:05, 0.35 and 0.15 s apart. The programs' own processor time differs too, 3.69 and 4.18 s for Firefox. The profile had been used by more starts in the second. The cause is not known, and a gap smaller than this cannot be judged.
* **Chromium has two kinds of start on both kernels** (#6903). The slow kind takes 0.38 s more, 0.83 s more of its own code, 22,000 more faults and 25 more threads or processes. What chooses the kind is not known.

## On the installed kernel

Measured on the LENOVO on 24 December, 21:56 to 22:04 (UTC+6), kernel 51d73722785a of 7c843e1bb7, home on the SSD, by `run.sh unwatched steam idea code` and `run.sh memory`, once each. Linux's column is the one of the table that follows. Seconds of all processors until the window is drawn, the mean of two later starts:

| | Steam, ours | Linux | IDEA, ours | Linux | VS Code, ours | Linux |
|---|---:|---:|---:|---:|---:|---:|
| until drawn | 7.69 | 7.34 | 9.08 | 8.91 | 3.73 | 3.90 |
| the programs' own code | 8.40 | 7.96 | 31.98 | 31.18 | 7.23 | 7.30 |
| the kernel, interrupts with it | 4.41 | 4.01 | 1.93 | 2.01 | 1.83 | 1.99 |
| names: open, stat, access, close | 1.14 | 1.08 | 0.34 | 0.33 | 0.19 | 0.23 |
| page faults | 1.02 | 0.90 | 0.73 | 0.66 | 0.84 | 0.90 |
| names made, removed, renamed | 0.41 | 0.14 | 0.03 | 0.01 | 0.02 | 0.00 |
| `read`, `write` | 0.28 | 0.15 | 0.11 | 0.17 | 0.15 | 0.19 |
| sockets | 0.25 | 0.06 | 0.04 | 0.00 | 0.06 | 0.03 |
| `poll` and its kin | 0.17 | 0.12 | 0.05 | 0.02 | 0.07 | 0.04 |
| `fsync` | 0.01 | 0.00 | 0.01 | 0.00 | 0.01 | 0.00 |
| futex | 0.08 | 0.04 | 0.24 | 0.14 | 0.09 | 0.05 |
| under no call | 0.15 | 0.14 | 0.22 | 0.02 | 0.09 | 0.01 |

Steam with its container on the SSD and in memory, three starts each, in turn:

| | On the SSD | In memory |
|---|---:|---:|
| window | 7.48, 7.57, 7.51 | 6.95, 6.90, 6.79 |
| drawn | 7.86, 7.87, 7.81 | 7.27, 7.19, 7.19 |
| the kernel | 5.24 | 4.59 |
| names made, removed, renamed | 0.42 | 0.12 |

* **The disk costs Steam 0.64 s,** more than the 0.2 to 0.4 s that cause 1 reckons by subtraction. Without it Steam is level with Linux, whose writes went to memory.
* **Two starts are few.** IDEA's two were drawn after 9.22 and 8.93 s, so a gap of 0.2 s there means nothing.
* **The sampler costs VS Code 0.3 s,** 4.03 s against 3.75 and 3.72 without it, and Steam and IDEA less than they differ from start to start.

## The kernel's time by cause

Seconds of all processors until the window is drawn, the mean of two or three later starts, a sample each 4 ms, by [causes.py](starts-beside-linux/causes.py). **Ours is the ninth system,** 945080ef7 of the night of 24 December, the last with a profile. The last column says what has changed since.

| | Steam, ours | in memory | Linux | IDEA, ours | Linux | VS Code, ours | Linux | Since the ninth |
|---|---:|---:|---:|---:|---:|---:|---:|---|
| until drawn | 8.15 | 7.28 | 7.34 | 9.23 | 8.91 | 3.93 | 3.90 | |
| the programs' own code | 7.91 | 7.74 | 7.96 | 32.19 | 31.18 | 7.20 | 7.30 | |
| the kernel, interrupts with it | 4.75 | 4.49 | 4.01 | 2.44 | 2.01 | 2.49 | 1.99 | |
| names: open, stat, access, close | 1.15 | 1.34 | 1.08 | 0.59 | 0.33 | 0.42 | 0.23 | no big lock, in `/proc`, `/sys` and `/dev` too |
| page faults | 1.04 | 1.10 | 0.90 | 0.80 | 0.66 | 0.90 | 0.90 | 16 pages in one run, no needless flush |
| names made, removed, renamed | 0.42 | 0.18 | 0.14 | 0.02 | 0.01 | 0.01 | 0.00 | rules 1 and 2 of the writes |
| `read`, `write` | 0.35 | 0.36 | 0.15 | 0.28 | 0.17 | 0.29 | 0.19 | |
| sockets | 0.19 | 0.21 | 0.06 | 0.01 | 0.00 | 0.07 | 0.03 | fewer locks and wakes in each receive |
| `poll` and its kin | 0.19 | 0.20 | 0.12 | 0.05 | 0.02 | 0.08 | 0.04 | the same |
| `fsync` | 0.14 | 0.00 | 0.00 | 0.05 | 0.00 | 0.05 | 0.00 | |
| futex | 0.13 | 0.12 | 0.04 | 0.25 | 0.14 | 0.13 | 0.05 | shorter by a quarter in a guest |
| under no call | 0.16 | 0.19 | 0.14 | 0.25 | 0.02 | 0.13 | 0.01 | |

The two samplers do not count alike, so a row is a hint and a sum is better:

* **Linux's sampler files 0.2 to 0.5 s under "other calls",** the entry of every call among them. That row is left out here (Steam 0.46, 0.35 and 0.68).
* **"Under no call" is on ours mostly the return to a program,** not a kernel thread as `table.py` calls it: 0.195 of IDEA's 0.245 s stand in `isr_leave_work`, where a thread is switched and interrupts come on again. It belongs to the switches, cause 3. The samples stand where interrupts are let in, so they hold the time before that too.
* **By the processors' counters the gap is smaller.** IDEA's kernel took 4.17 thousand million cycles against Linux's 4.00, and 2.18 thousand million instructions against 1.80, before the shorter futex ([operations.md](operations.md)).

Blender's rows are level. Firefox and Chromium have no such profile on the ninth. By the counters Firefox's kernel took 1.20 s and Linux's 1.16 beside it, Chromium's 0.97 and 0.83.

## The causes

In the order of what they cost at a window, and then of processor time.

### 1. The order of writes on ext2

**Size.** Steam alone. On the thirteenth system it was drawn after 7.94 to 8.09 s, and after 7.13 and 7.22 with its home in memory. Rules 1 and 2 are installed since, and it takes 7.4 to 7.6. So 0.2 to 0.4 s are left, by subtraction between versions, not by a pair of starts. In a guest some program waits 428 ms for the disk with the two rules, on Linux 13 without a journal and 3 with one. A whole start writes 35 MiB in 3,870 writes. Linux writes 16 without a journal, 0.4 of them up to the window, and 25 with one, 11.6 of them up to the window in 123 writes.

**Ours.** Without a journal the order is kept by writing in the call and waiting:

* the removal of a last name writes the names and files given before it: `closed_commit`, `fs/ext2_dir.c:2405`;
* a bitmap with a freed number goes out before a number of it is given again, and a new inode waits for that: `bit_turn`, `fs/ext2_alloc.c:306`;
* an `fdatasync` writes the whole device once a file was closed without a sync and its list of blocks went with it: `node_list_lost`, `fs/ext2.c`, and `node_wants_device`, `fs/ext2_file.c:1541`;
* the names removed from a directory go before the directory: `removal_settle`, `fs/ext2_dir.c:1961`.

**Linux.** With a journal what changes together goes into one transaction, which a thread writes later (`fs/jbd2/commit.c:348`); an `unlink` only marks its blocks (`fs/ext4/namei.c:3224`). Without one, as the LENOVO's Linux mounts the volume, it keeps no order at all: `ext4_fsync_nojournal` writes the one file (`fs/ext4/fsync.c:82`), a freed block's buffer is forgotten (`fs/ext4/ext4_jbd2.c:268`), and an inode freed in the last seconds is passed over (`recently_deleted`, `fs/ext4/ialloc.c:675`). A power cut can then cost it what ours keeps.

**Sure:** the counts, measured on both; that the disk is the whole of Steam's gap, measured on the thirteenth and again on the installed kernel. What an ext4 waits for on the LENOVO's own SSD was never measured.

**For the plan.** Rule 3 and the narrower sync are out, since a file that is safe today could be lost; rule 4 saves little without them ([steam-blocks.md](steam-blocks.md)). What is left is the journal, chapter 1 of [writes.md](writes.md), a decision that this page does not reopen. Firefox and Chromium started no sooner with their profiles in memory, and of IDEA and VS Code the profile shows only the `fsync`, 0.05 s of processor time each.

### 2. A file's pages are handled one by one

**Size.** `read` and `write` cost 0.1 to 0.2 s more in each of the three starts; the row holds pipes and `/proc` too. Faults cost 0.14 s more in Steam and IDEA on the ninth, and in IDEA 0.68 against 0.66 since. In a guest, one processor:

| | Ours, instructions | Linux | Ours, cycles | Linux |
|---|---:|---:|---:|---:|
| `pread` of 4 KiB | 1,679 | 1,387 | 868 | 2,681 |
| `pread` of 64 KiB | 16,860 | 5,656 | 10,480 | 10,893 |
| fault that maps 16 pages of a file | 11,100 | 1,278 | 5,580 | 1,583 |

**Ours.** The page cache holds single pages. `filecache_file_read` (`mm/filecache.c:1732`) goes through `fc_read_page` for each: a lookup, a reference, a temporary mapping, a copy and the way back. A read fault maps up to 16 pages (`share_around`, `mm/paging.c:948`), and each of them gets a record of its own in the reverse map, with the space, the address and a link (`map_run`, `mm/paging.c:889`; `rmap_add_run`, `mm/rmap.c:501`). Those records took 30 ms to make and 20 to free in a start of IDEA on the LENOVO, and the leaf of 1,024 pages that every file's table begins with 14.

**Linux.** Two things, which need not come together:

* **No record for a file's page.** A folio counts its mappings (`folio_add_file_rmap_ptes`, `mm/rmap.c:1646`), and whoever must find them walks the file's regions, `i_mmap`.
* **Folios of several pages.** A read takes a batch of them at once (`filemap_get_read_batch`, `mm/filemap.c:2421`) and copies each in one piece. A fault maps a folio's pages with one reference and one count (`filemap_map_folio_range`, `mm/filemap.c:3701`). ext4 allows them for every regular file (`fs/ext4/inode.c:5184`).

**The ninefold fault is not what a start sees.** The measured file had been read in order by `pread`, which makes large folios. What a start maps is read by its faults, and there Linux asks for single pages: `order = 0` for the window around a fault and for code (`do_sync_mmap_readahead`, `mm/filemap.c:3265`; `exec_folio_order`, `include/linux/pgtable.h:465`, which x86 leaves at 0). Only a window started ahead, for a mapping that is not code, grows by two orders (`page_cache_async_ra`, `mm/readahead.c`). This agrees with the LENOVO, whose faults are nearly level.

**Sure:** the counts in the guest, measured; the reason why the LENOVO shows less, by reading alone. Which part of the `read` row is files, and which pipes and `/proc`, is not known.

**For the plan.** The reverse map through the regions stands by itself and saves some 50 ms of processor time in IDEA's start. Larger units in the page cache touch reclaim, truncation, write-back and each file system, for at most 0.1 to 0.2 s of processor time a start and less at the window. That is a milestone for copying and building, not for starts.

### 3. One lock for all run queues, and a dear switch

**Size.** Futexes 0.08 to 0.11 s more in each of the three starts on the ninth, and the return to a program some 0.2 s in IDEA, whose threads outnumber the processors. In a guest a round of two threads costs 6,552 cycles against 4,983, a yield 4,181 against 2,870, and with four pairs at once a round 15,166 against 5,467.

**Ours.** `sched_lock` (`proc/sched.c:43`) covers every processor's queue, each thread's state and the groups. A switch takes it once now, and so does a wake. The instructions that a round needs more than Linux are the clock (860), lock calls and the interrupt flag (590), a timer set for the end of each slice (540; `sched_slice_arm`, `proc/sched.c:2582`) and the control groups (370), by [switch.md](switch.md).

**Linux.** A lock in each queue (`struct rq`, `kernel/sched/sched.h:1118`) and one in each thread for its wake (`try_to_wake_up`, `kernel/sched/core.c:4137`). A wake for a processor with another cache is handed to it on a list (`ttwu_queue_wakelist`, `core.c:3942`). A slice ends at the next tick, since `HRTICK` is off (`kernel/sched/features.h:66`).

**Sure:** the guest's cycles, measured. That a start waits little for the lock is reckoned: scheduling with interrupts off was 3 to 7 of 100 samples of the kernel ([run-queues.md](run-queues.md)). With the big lock gone more processors meet at this one, and nobody has looked since.

**For the plan.** A lock for each queue is step 94-11 of [plan.md](plan.md), not begun. For a start its worth is a few hundredths of a second; for loads that wake each other, servers and builds, it is two to three times. Whether a slice may end at the tick is a decision of its own, since it gives up slices shorter than 4 ms.

### 4. An open makes a record of its name, a rename forgets two

**Size.** 0.19 s more in VS Code and 0.26 in IDEA on the ninth, 0.07 in Steam. In a guest, at dcde799f9 over the ninth, where the walk already read under RCU and a made name stayed in the cache: `open` and `close` 15,804 instructions against 8,423, `stat` 11,520 against 5,986, `readlink` of `/proc/self/exe` 22,282 against 7,834. `access` of a missing name is cheaper here, 2,941 against 4,560.

**Ours.** The walk itself is Linux's by now: it reads the chains under RCU and writes nothing until the last name (`dcache_lookup_rcu`, `fs/dcache.c:861`), and a name made or removed stays in the cache (`name_left`, `fs/vfs.c:6331`). What is left:

* an entry of the cache is a copy of a name, so an open makes a record of the name beside the descriptor's and takes a lock of the directory's list for it (`name_new`, `fs/name.c:140`);
* a rename forgets both names (`renamed_forget`, `fs/vfs.c:6739`), and the next use of each asks ext2;
* all writers of the chains share one `dcache_lock` (`fs/dcache.c:77`);
* there are a cached walk and a full one (`resolve_once`, `fs/vfs.c:4821`), and a miss of the first pays for both.

**Linux.** The entry is the name. An open file points to it and makes no record (`do_dentry_open`, `fs/open.c:903`); a rename moves it (`__d_move`, `fs/dcache.c:2837`); each chain has its own lock and each entry its own sequence. One walk runs in two modes (`path_openat`, `fs/namei.c:4117`, called with `LOOKUP_RCU` first).

**Sure:** the causes, read in the code. The sizes are the ninth's. What came since took locks away and hardly an instruction, so the guest's counts should still hold; nobody has taken them again.

**For the plan.** Nothing for a start: on the installed kernel the row is level with Linux's. For loads that open many files the open file would hold the cache's entry in place of its own record; the rename follows from that.

### 5. The kernel's own translations are dropped at each switch

**Size.** Not measured on the LENOVO. In a guest a byte passed between two programs and back takes 2.32 us in place of 2.87 with them kept. By the LENOVO's counters the kernel's walks for its code take 0.9 to 2.4% of its time, 0.03 s in Firefox's start, 0.09 in Steam's and 0.11 in IDEA's, before most of the repairs. Walks for data are more: 3.9 to 8.8% for loads.

**Ours.** No entry of the kernel is global, and the image is mapped in pages of 4 KiB (`arch/x86_64/mmu.c`, the comment of the kernel's PML4). Each load of CR3 drops them all.

**Linux.** The kernel's entries are global (`arch/x86/mm/init.c:243`) unless its guards are on, as on the LENOVO; then most are not (`:251`). There the processor's tags keep them, and the programs' own as well, for the last few address spaces of each processor (`setup_pcid`, `init.c:277`; `choose_new_asid`, `arch/x86/mm/tlb.c`). Its image lies in pages of 2 MiB (`arch/x86/kernel/head_64.S:680`). We use neither the global bit nor the tags.

**Sure:** the mechanism, read; the gain, measured in a guest alone, whose processor holds more translations than the LENOVO's.

**For the plan.** The cheapest of the five: `later/global-pages` 8762afd5d is written, was read by a second loop, which found no fault, and has no trial on record. It no longer merges without conflicts, and the flush it adds after the big lock's first take needs a new place. `later/kernel-pages` 50026bdbe, the large pages, lost in the guest for a reason nobody found, and stays out.

### 6. What a first start reads

**Size.** Nothing at the window: ours are level or ahead. In a guest the time in which only the disk could hold a program up is Linux's within a tenth ([cold-reads.md](../92-apps/cold-reads.md)).

**Ours and Linux's.** A missing page brings 32 pages around it on both. Linux reads code forward and cut to its region, starts the next window ahead for other mappings (`do_async_mmap_readahead`, `mm/filemap.c:3366`), stops for a file that mostly misses, and obeys `MADV_RANDOM` and `MADV_SEQUENTIAL` in a fault. Ours does none of the four.

**Not explained:** Linux reads 230 to 280 MiB more in Steam's first start, 993 to 1,046 MiB against 767, and 230 more in IDEA's, there nearly all from five files of its own cache. Steam's 2.4 s of advantage may be this alone. Until it is known, our first start of Steam should not be called faster by design.

## What parts them no more

* **The big lock.** Its waits were 0.21 s in Steam's start on the ninth.
* **The programs' own code.** It takes the same cycles on both, and the processor runs at 1.8 GHz on both. Where a tick showed more, it had charged the kernel's interrupts to the program.
* **Ticks of all processors at one moment,** the HPET read at each futex wait, a flush for each page after a fork, one list of free pages for all processors: repaired, in the installed system.
* **Sockets and `poll`.** A client that asked and waited was woken twice for each answer; now once, as on Linux (1feb41d009, c47c262934). In a guest a small `sendto` and `recvfrom` take some 0.9 us together in place of 1.1. The rows above are from before.
* **Fork, `mmap` and the graphics calls,** level or cheaper here.

## What to measure

On the LENOVO, in this order. The first two are done: [On the installed kernel](#on-the-installed-kernel).

| | Run, in `dev-log/92-apps/start-profile` | What it settles |
|---|---|---|
| 1 | `run.sh unwatched steam idea code` | the table above for the installed kernel: whether causes 2, 3 and 4 are still worth a task each. Done: not for these starts |
| 2 | `run.sh memory` | Steam's start with and without its container on the disk, in turn: what the order of writes costs now. Done: 0.64 s |
| 3 | `run.sh counters steam idea` | the kernel's cycles, instructions and walks, by which the samples are checked and cause 5 is weighed |
| 4 | `run.sh same firefox chromium` | starts from one kept profile, for the pair with Linux |
| 5 | `run.sh cold steam`, the first thing after a restart | the reads of a first start |

When Linux next runs there:

| | Run | What it settles |
|---|---|---|
| 6 | `run.sh same firefox chromium` | which of Linux's two figures holds; without it no gap under 0.35 s means anything for Firefox |
| 7 | `../start-faults/start-kinds.c` | one fault of each kind, whose nanoseconds are known for our kernel alone (file read first 697, again 564; private file stored 2,702; new memory 2,031) |
| 8 | Steam with its home on a scratch ext4 of the SSD, once with a journal and once without | what Linux waits for when it writes as we do, the one figure that a decision on a journal lacks |
| 9 | runs 1 and 3 with `START_WORDS=mitigations=off` at `linux.sh arm` | what Linux's guards cost, and so how far apart the two kernels' own paths are |
| 10 | `run.sh cold steam` with a list of the files read, on both | where the 230 to 280 MiB come from |

Cause 5 needs a trial boot of `later/global-pages`, once it is brought to the last kernel, and run 3 on it.

**The scripts were brought to the new kernel for this.** They told Rach2 from Linux by the directory `bkl` of debugfs, which went with the big lock: they would have taken the installed system for Linux and started Linux's sampler there. They read `calls` and `profile` in their new place now. The reading of both forms of `calls` was tried on written texts, and the C programs compile; no start was made with them. `run.sh stacks` cannot run on Rach2: it needs the test kernel of `later/nmi-profile` 7bc28e3e68, which is older than the end of the big lock and was not brought forward. `holds.py` measured the lock itself and has no use now.

## Where the figures are from

* The starts: the manager's comments on #6971 and #6898. The other systems' starts of Steam: #6897, #6899.
* The profiles, on the testing host: `/tmp/start-1224-ninth9` and `/tmp/start-1224-ninth/inmemory` for the ninth, `/tmp/start-1223-lin` and `/tmp/start-1223/results/linux/out` for Linux. They lie in memory and go with a restart of the host. The table is `causes.py steam unwatched=DIR...`, and with `warm=DIR...` for IDEA and VS Code.
* The guest's counts of one operation: [operations.md](operations.md), [switch.md](switch.md), at the commits named there. The writes: [steam-blocks.md](steam-blocks.md), [steam-writes.md](steam-writes.md). The faults: [start-faults.md](../92-apps/start-faults.md). The walks for translations: loop d's comment on #6901, of kernel 59faf49c1.
