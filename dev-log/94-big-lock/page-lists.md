# Lists of free pages for each processor

Task #6933, the locks that [mappings.md](mappings.md) found next once the big lock was gone from `munmap` and the page fault. Each processor now has its own list of free frames, its own batch of pages on their way to the page lists, its own free records of the reverse map, its own pages charged ahead to a memory group, and its own callbacks of RCU. The code is on `later/page-lists`, ffb4463bb8, over `later/memory-files` a7e28d260d, and is not installed. "Before" is a7e28d260d. Linux's lines are 6.18.67's.

Four processes that map, touch and unmap memory at once take 1.07 times as long each as one alone on x86-64 and 1.15 times on i686, where they took 2.1 and 1.8.

## What it saves

`kinds r` of [mappings/kinds.c](mappings/kinds.c) times a turn of each kind of mapping, one process alone and four at once on four processors. The table gives microseconds, the least of three rounds of each kernel in turn on a quiet host.

| Kind | x86-64 before: one, four | Now | i686 before: one, four | Now |
|---|---:|---:|---:|---:|
| Anonymous, 16 pages | 8.2, 17.4 | 8.5, 9.1 | 11.4, 20.4 | 11.5, 13.2 |
| Its rights changed | 9.0, 17.7 | 8.8, 10.1 | 12.5, 20.8 | 12.4, 14.3 |
| Its pages given back | 23.4, 51.0 | 23.6, 26.2 | 32.4, 60.1 | 33.2, 39.2 |
| Huge pages | 7.7, 7.8 | 7.5, 6.8 | 4.8, 6.3 | 5.1, 5.5 |
| ext2, private | 17.1, 33.2 | 17.0, 20.5 | 31.3, 43.7 | 31.5, 33.7 |
| ext2, shared | 54.2, 24.1 | 53.6, 25.4 | 106.0, 27.1 | 109.1, 28.9 |
| ext2, shared and synced | 40.6, 179.5 | 41.1, 175.4 | 89.0, 267.9 | 93.9, 277.6 |
| A library, as the loader maps it | 8.2, 13.5 | 8.1, 9.9 | 11.7, 16.2 | 11.8, 13.5 |
| tmpfs, private | 15.9, 32.8 | 15.6, 19.8 | 22.9, 44.0 | 23.4, 33.2 |
| tmpfs, shared | 5.8, 17.0 | 5.7, 10.5 | 7.8, 18.9 | 7.9, 16.5 |
| memfd, shared | 5.9, 17.0 | 5.7, 11.1 | 7.8, 18.7 | 7.9, 15.0 |
| Anonymous, shared | 10.4, 20.8 | 10.0, 11.7 | 13.8, 23.3 | 14.2, 16.7 |
| `/dev/zero` | 9.5, 17.1 | 9.2, 10.5 | 12.8, 20.5 | 12.8, 15.4 |
| `brk` | 8.1, 17.1 | 7.8, 9.0 | 11.2, 19.8 | 11.1, 13.4 |
| Moved | 9.3, 17.6 | 8.9, 10.0 | 12.5, 21.0 | 12.4, 15.0 |
| Reserved, then used | 9.2, 17.1 | 8.8, 10.0 | 14.4, 21.5 | 14.2, 16.6 |
| `mlock` | 4.0, 16.0 | 4.0, 5.0 | 7.6, 17.8 | 7.5, 10.3 |
| Read into | 2.2, 6.5 | 2.2, 5.7 | 4.0, 9.3 | 4.2, 8.2 |
| `fork`, with copies | 49.1, 87.6 | 48.9, 78.9 | 64.4, 96.9 | 63.1, 90.0 |
| A thread's stack | 31.5, 58.3 | 32.7, 50.7 | 34.6, 59.3 | 36.2, 57.5 |

* "tmpfs, private" and "A thread's stack" on i686 are the least of six rounds. The first falls by chance at 23 or 30 us from one start to the next, on both kernels.
* A processor now frees the records of the threads it ended, as in Linux, so a thread made and ended alone takes 4 to 5% longer.
* The testing host's own Linux took 20.8, 20.8 and 23.1 us for the anonymous turn alone and 21.9, 23.6 and 23.7 for four at once, 3 to 13% more. Four programs that only count, with no memory, cost each other 5% there.
* "ext2, shared" takes one process twice as long as four at once, before and now, which is not traced.

**What still waits.** "tmpfs, shared", "memfd, shared" and "ext2, shared and synced" map the same pages in all four processes. The first two wait on those pages' own chains of the reverse map, and Linux's count of a page's mappings is one word for all processors too. "Read into" waits on the lock of the one open file that the four share. `fork` and a thread's start wait on the heap's one lock, which [heap.md](heap.md) takes apart on a branch of its own.

## What stands in its place

| Data | Before | Now | Linux |
|---|---|---|---|
| Free frames | one table and its lock, `frame_lock` | a list for each processor (`struct frame_list`) with a lock of its own, filled from the table and emptied into it a batch at a time | `struct per_cpu_pages`, include/linux/mmzone.h:744; `rmqueue_pcplist`, mm/page_alloc.c:3384; `free_frozen_page_commit`, 2891 |
| The size of a batch and of a list | | a 4096th of the frames above the pool, 63 at most; the processor's part of the low watermark, at least four batches | `zone_batchsize`, mm/page_alloc.c:6092; `zone_highsize`, 6141 |
| The references of a frame | changed under `frame_lock` | one atomic step on the frame's word | `page_ref_inc`, include/linux/page_ref.h:151 |
| A page on its way to a page list | `lru_lock` for each run | 31 wait in the processor's batch (`struct lru_batch`); one unmapped meanwhile leaves without `lru_lock` | `struct cpu_fbatches`, mm/swap.c:50; `folio_batch_move_lru`, 184 |
| Free records of the reverse map | one pool and its lock | up to 64 for each processor (`rmap_cache`), taken and given back 32 at a time | the slab cache of `anon_vma_chain`, mm/rmap.c:139 |
| The chains of the reverse map | 64 locks | 512 locks, one for sixteen neighbouring frames | the lock of the `anon_vma` or of the file |
| The charge of a memory group | `memcg_lock` for each page | 64 pages charged ahead for each processor (`struct memcg_stock`) | `struct memcg_stock_pcp`, mm/memcontrol.c:1761; `MEMCG_CHARGE_BATCH`, include/linux/memcontrol.h:331 |
| Callbacks of RCU | one thread for all processors | a thread for each, `rcuc/N`, bound to it | `rcu_do_batch`, kernel/rcu/tree.c:2528; `rcu_cpu_kthread`, 2932 |

**The order of the locks:** a processor's list, then `frame_lock`; a chain of the reverse map, then a processor's batch, then `lru_lock`; a processor's records, then their pool; a processor's stock, then `memcg_lock`. Whoever empties the lists of all processors takes them one after another, never two at once.

**When memory is short.** The lists of all processors are emptied into the table before an allocation is refused and before a victim is looked for, and the table is then looked at again, as Linux drains and tries again (mm/page_alloc.c:4522). A scan of the page lists empties every processor's batch first, where Linux's empties its own (mm/vmscan.c:2038). The stocks are given back before a charge is refused (mm/memcontrol.c:2401).

**The counts.** `MemFree` and `nr_free_pages` add what the lists hold. The watermarks and reclaim go by the table alone, as by Linux's `NR_FREE_PAGES`, so memory seems shorter to them than it is by the lists at most: four processors on a machine of 512 MiB hold 222 frames each, 3.5 MiB together. `Active`, `Inactive` and the lists' lines of `/proc/vmstat` are read after the batches are emptied, and are exact. `memory.current` is read after the stocks are given back; `memory.peak` may stand 64 pages for each processor too high, as Linux's may.

**The callbacks of RCU.** A processor's thread runs ten at a time (`blimit`), or a 128th of a long list, and lets others in between. Once more than 10,000 are queued on the processor (`qhimark`) the limit falls away until 100 are left (`qlowmark`), and each thread that queues one more runs a batch itself at its return to user mode, where Linux's softirq takes the time of whatever thread it interrupts. This replaces the wait that 8e7b0905f6 put in for the one thread of before ([memory-files.md](memory-files.md)).

One wait is left, and Linux has none there. When the grace period itself comes late, no batch helps; Linux presses the processors past 20,000 callbacks (`qovld`) and lets them take all of memory. The kernel's heap has a bound here, so a thread that queues a callback past 20,000 on its processor waits for the grace period.

| Commit | What it does |
|---|---|
| 5cb7715cd8 | the lists of free frames, and references by atomic steps |
| 1fa1e5987a | the batches of the page lists, the records of the reverse map |
| ebcc5de7f6 | the stock of a memory group |
| af1eda3b31 | a truncation takes the private copies past the new end on the RAM root |
| 29e71203b1 | the callbacks of RCU for each processor |
| d056ab1dca | the second look after a drain that gave nothing |
| 9eb7ccd54e, ffb4463bb8 | host tests, Readmes, names for the lock checker |

## Faults found

| Fault | What a user could see | Where it was | Repair |
|---|---|---|---|
| A truncation left a program's private copies past the new end of a file on the RAM root, which keeps no record of its pages | they stay readable, and are there again when the file grows | on the base; [mappings.md](mappings.md) named it for files on a disk too, where [copies.c](page-lists/copies.c) finds it neither before nor now | af1eda3b31 |
| A processor that found the table empty, and then every list empty because another processor's drain had just emptied them into the table, refused the allocation | a program ended for lack of memory with a megabyte free | would have come with 5cb7715cd8; found by reading, then forced | d056ab1dca |
| The name of a kernel thread was cut at its last `/` | `rcuc/0` shows as `0` in `ps` | on the base, where no name had one | 29e71203b1 |

## The races, forced

[hold.py](page-lists/hold.py) puts a hold in each race's window and a switch over each protection; [races.c](page-lists/races.c) starts the rival while the first call is held. All six go wrong with the protection off and right with it, on x86-64, i686 and the lock checker's kernel, in each of four runs, the last on ffb4463bb8.

| Race | What shuts it | Protection off | On |
|---|---|---|---|
| Another processor's drain empties a list while an allocation takes a frame from it | the list's lock, for which the rival waits | 8 to 29 pages of one process that another wrote, or a guest that stops | 0 |
| Reclaim empties a batch while the last mapping of a page in it goes | one atomic step claims the page | 1 frame that the page lists have wrong | 0 |
| Pages are freed on another processor than the one whose batch they wait in, and used again | a look at the page's state as the batch is emptied, which passes over a page that waits no more | 147 to 180 frames wrong | 0 |
| The last free frame is asked for while others lie in the lists | the drain before a refusal | refused, with 200 to 266 frames on the lists | given |
| The same while another processor drains the lists | the second look at the table | refused, with 234 to 260 frames in the table | given |
| A page is mapped again while it leaves its page list | a second look at its mappings under `lru_lock` | a mapped page on no list, which reclaim never finds | 0 |

## The checks

All ran in guests under KVM on x86-64, i686 and the lock checker's kernel of x86-64, unless a line says otherwise.

* The three kernels link with no warning.
* **No page is lost.** [turns.c](page-lists/turns.c) has eight processes on four processors map, write, share, free and give back pages for 100,000 turns. No page held what another turn had written, and the page lists had no frame wrong. Free memory and the heap's pages together ended 8, 8 and 12 KiB lower than after the first tenth; as much was added to the inactive list, the program's own text. The group's charge came back to 0.
* **With too little memory,** 256 MiB of pages kept in a guest of 192 MiB with a swap disk, 10,000 turns: no wrong page, no process ended for lack of memory, and the swap space back within 8 KiB.
* **The callbacks.** Eight threads that make and close files with `O_TMPFILE` ([memory-files/pile.c](memory-files/pile.c)) had at most 66,804 waiting in any run and none refused. With the grace periods held back a second at a time at most 80,016 waited and none was refused; without the wait past 20,000, 170,582 filled the heap and 2.6 million opens were refused. Each `rcuc/N` runs on its processor alone ([bound.c](page-lists/bound.c)).
* **Truncation.** `copies` finds every private copy past the new end gone, on ext2, tmpfs and the RAM root. `cut` and `forklist` of [mappings](mappings/cut.c) found no wrong page in 63,560 to 393,920 cuts and none past the end after a fork.
* **The lock checker's kernel** reported nothing in any of these.

Not checked:

* `later/page-lists` has not run on the LENOVO. The manager has the times of the fifteenth system there and runs the same program on this kernel.
* No suite ran. The host tests that compile a changed file were compiled and linked, and none was run; `fd`, `kvm_slots` and `proc_ref` did not compile in that check, on the base either.
* Root can move an `rcuc/N` thread to another processor by `sched_setaffinity`, which Linux refuses with `EINVAL`. The callbacks still run one batch at a time.

## Joining it

`later/page-lists` merges with `later/seventeenth` e05b1320c8 with no conflict. The three kernels of the merge link with no warning, and `turns` with 100,000 turns and `copies` pass on them: 8 KiB of difference on each, no wrong page. The merge itself is not pushed.

## The programs

[guest.sh](page-lists/guest.sh) runs a program in one guest, [races.sh](page-lists/races.sh) builds the kernels with the holds and forces every race, and [compare.sh](page-lists/compare.sh) times `kinds r` on two kernels in turn. [init.c](page-lists/init.c) is the guest's process 1. The kernels are built by [memory-files/build.sh](memory-files/build.sh).

```
export W=...
sh memory-files/build.sh TREE new
sh page-lists/races.sh TREE
sh page-lists/compare.sh 64 3 old new
DISK=16 sh page-lists/guest.sh new 64 turns 100000,0
MEM=192 SWAP=512 sh page-lists/guest.sh new 32 turns 10000,32
MEM=160 CPUS=2 sh page-lists/guest.sh new dep copies ""
sh page-lists/guest.sh new 64 bound ""
sh memory-files/guest.sh each pile new
```

`TREE` stands at the commit to build and has no change of its own. `W` is an absolute path; it keeps the kernels, as `$W/k/new64`, and what the guests said.
