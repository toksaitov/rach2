# Reclaim, swap and the memory policies without the big lock

Task #6940, step 94-9.7 of [the plan](plan.md). The code is on `later/lock-out`, 18da05bd78, and not installed. It was written over the eighteenth system from 5877dfae50, the base of the figures here, and nobody else has read it. Linux's lines are 6.18.67's.

* **A program that runs short of memory holds up no other's calls.** In 4 s of shortage kswapd and the faults that reclaim took the big lock 174,000 times and had it for 3.4 s. Now they take it 46 times, for 0.3 ms.
* **A short call beside them waits for nothing.** `sysinfo` took 49 to 125 us in the mean and up to 14.7 ms. Now it takes less than 1 us in the mean.
* **The choice of a victim, the policies, `mincore`, `mseal`, the protection keys and the calls that read or move another process's pages do not take the lock at all.** `swapon` and `swapoff` take it for a path and the device tree.
* **A `swapon` waits for no `swapoff`.** It took 4.9 s beside one, and takes 0.3 ms.
* **Thirteen races were forced** on x86-64, i686 and the lock checker's kernel. Without its protection each went wrong, and with it none did.

## What it saves

[press.c](reclaim/press.c) runs three programs that write and read back, at random, twice the memory of a guest of 256 MiB and four processors. Beside them one program calls `sysinfo` and one touches a page and gives it back. The base and the new kernel ran side by side in two guests, so that both had the same host. No page came back wrong in any run.

Pages that compress go to the pool in memory, and the processors are the limit. Three pairs on x86-64 and two on i686, 4 s each:

| | x86-64, base | now | i686, base | now |
|---|---:|---:|---:|---:|
| pages written, thousands | 855, 546, 917 | 1114, 1285, 1220 | 570, 571 | 763, 942 |
| `sysinfo`, mean, us | 49, 125, 50 | 0, 0, 0 | 100, 128 | 1, 1 |
| its longest, ms | 11.3, 14.7, 13.0 | 0.1, 7.7, 0.1 | 15.3, 16.9 | 4.7, 2.4 |
| a touch, mean, us | 82, 429, 87 | 12, 14, 19 | 230, 279 | 52, 28 |
| touches over 1 ms | 167, 443, 183 | 10, 16, 17 | 336, 328 | 45, 30 |
| the longest, ms | 9.7, 15.4, 16.0 | 6.6, 16.1, 17.6 | 15.5, 34.7 | 99.0, 16.2 |

Pages that do not compress go to the disk, and the disk is the limit: 295, 304 and 235 thousand pages in 5 s before, 289, 296 and 228 now. `sysinfo` took over 1 ms in 13, 18 and 32 calls, and does in 0, 0 and 2.

**The longest touch did not get shorter.** A touch that needs a page reclaims for itself, as before and as on Linux. The one of 99 ms on i686, and two of 73 and 97 ms on x86-64 in earlier runs on a busier host, are not traced. In the three pairs on x86-64 there are 4 over 10 ms, and 8 on the base.

**The holds**, in the third pair on x86-64, by `bkl/calls`:

| Who | Base: holds | had it, ms | waited for it, ms | Now |
|---|---:|---:|---:|---:|
| kswapd | 86,547 | 1,802 | 1,334 | 0 |
| page faults | 87,320 | 1,638 | 2,674 | 46, 0.3 ms |

`mem_lock` still shows one to seven holds of up to 19 ms in its rows `reclaim` and `swap`, on a guest with a serial console. They begin at the timer's interrupt. It writes a waiting line of the kernel log to the console under the big lock, while the thread it stopped is in reclaim. That is the log's hold.

## The calls

[calls.c](reclaim/calls.c) runs all the calls at once in four programs that share a mapping, while a fifth turns swap on and off and a sixth reads `/proc/swaps`. Each answer is checked. On the base each call of these twelve was one hold:

`mincore`, `mbind`, `set_mempolicy`, `get_mempolicy`, `migrate_pages`, `move_pages`, `process_vm_readv`, `process_vm_writev`, `process_madvise`, `process_mrelease`, `pkey_alloc`, `mseal`. **Now each is none.**

`set_mempolicy_home_node`, `pkey_free` and `map_shadow_stack` are off the lock in the same way and were not counted. The testing host has no protection keys, so `pkey_alloc` answers that there is none.

| 4 s | Base | Now |
|---|---:|---:|
| rounds, x86-64 | 122,349 | 531,890 |
| rounds, i686 | 93,292 | 97,694 |
| holds of one `swapon`, one `swapoff` | 1, 1, the whole call | 2, 3 short ones |

The i686 kernel gains little there, and not for want of a lock. Each copy between two processes makes a temporary mapping (`kmap_temp`), and the i686 kernel interrupts the other processors at each (`smp_kernel_mapping_changed`). That design is older than this step and stays as it is.

[off.c](reclaim/off.c) turns off an area with 53 to 66 MiB of shared and private pages in it:

| | Base | x86-64 | i686 |
|---|---:|---:|---:|
| the `swapoff`, ms | 4,994 | 4,238 | 4,492 |
| a `swapon` of another area beside it, ms | 4,893 | 0.3 | 0.3 |
| `sysinfo` beside it, mean and longest, us | 84, 10,415 | 0, 2,120 | 1, 785 |

## What stands in its place

| What | Linux | Ours |
|---|---|---|
| the page lists | `lruvec->lru_lock`, for a batch of pages taken (mm/vmscan.c:2040) | `lru_lock`, for one page taken (`take_tail`) |
| a page's entries | the page-table lock (mm/rmap.c, `page_vma_mapped_walk`) | the space's `ptl` |
| entries taken whose flush waits | `mm->tlb_flush_batched` (mm/rmap.c:680, 748) | the space's `late` and `late_flushed` under `ptl`, and `late_batches`, an atomic count |
| the list of shrinkers | RCU, a count of users and a wait for the last (mm/shrinker.c:668, 795) | the same: `shrinker_first`, `shrinkers_wq` |
| how many reclaim for themselves | as many as leave enough pages on the lists (mm/vmscan.c:1887) | as many as there are processors (`direct_enter`) |
| the choice of a victim | `oom_lock`, only tried (mm/page_alloc.c:4110) | `oom_lock`, only tried |
| the victims whose pages are still to come | `signal->oom_mm` and `oom_reaper_lock` (mm/oom_kill.c:513) | `oom_spaces` under `oom_spaces_lock` |
| what reclaim counts | counters of each processor (mm/vmscan.c:2048) | `counts_lock`, since a 64-bit count is two words on i686 |
| when a shortage ends a process | the caller's own count of retries | `rules_lock`, since our rules look at all reclaimers |
| the swap areas | `swapon_mutex`, let go while pages are read back (mm/swapfile.c:2993, 3673) | the same, and `swapoff_mutex` for the swapoffs |
| `/proc/swaps` | `swapon_mutex` (mm/swapfile.c:3070) | `swap_rows`, for the copy of one row |
| the policies of a file in memory | `sp->lock` (mm/mempolicy.c:2894, 3083) | the file's `policy_lock` |
| the policies of a region, `mincore`, `mseal`, the keys | `mmap_lock` | the regions' lock |
| another process's pages | its `mm`, held, and `mmap_lock` (mm/migrate.c:2593, 2317) | the same (`proc_get_mm`) |

[The table of the locks' order](../../rach2/sys/proc/Readme.md) has them in rows 1, 8, 13 and 14.

**A caller that has the big lock lets it go for a reclaim** (`bkl_pause`). A few calls still come with it.

**The choice of a victim.** Without the big lock two threads can both find no memory and each end a process. So one chooses at a time, and it looks again once it has the choice: at the victims whose pages are still to come, and at the count of victims, which moved if another choice ended meanwhile. The lock is only tried, because the thread that wants it may hold a lock its owner waits for.

**A file cut beside a fork.** A truncation walks the spaces that may map the file. A child being made has copied entries and is not yet found by its space. `fork` now gives the child's record its space before it lets the parent's regions' lock go, for which the walk waits, so the walk meets the child after the parent.

**Two places where ours is wider than Linux's.** `lru_lock` is one for the machine, as it was, and Linux has one for each group and node. Two swapoffs take turns, since each marks the spaces it has searched.

**The number of direct reclaimers** was two, chosen when their scans shared the big lock. Limits of 2, 4 and 8 were tried three times each with eight writers on four processors. The frames given back were 371, 638 and 807 thousand with 2, 590, 780 and 790 with 4, and 794, 750 and 683 with 8. That shows no order, so the limit is the number of processors.

**What reaches a disk, and in which order, is unchanged.** Only kswapd writes dirty pages back, by the same calls as before. The flusher and the swap writer were not changed.

## The races

[hold.py](reclaim/hold.py) puts a wait into the window of each race and a switch over each protection, and [races.c](reclaim/races.c) runs the rival into the window. The last column is what happened without the protection, once each on the three kernels.

| | Race | Protection | Without it |
|---:|---|---|---|
| 1 | a victim ends as it is chosen | one hold for its mark and its place on the list | a space on the list for ever, for which every later choice waits |
| 2 | a choice right after another | the look at the count of victims | a second victim |
| 3 | two choices at once | `oom_lock` | one victim chosen twice |
| 4 | a shrinker unregistered during its call | the count of its users | the call goes on after the unregister |
| 5 | two batches that owe a flush | one atomic step for the count | a flush to make, and none counted |
| 6 | a take by reclaim during an unmap | the look for a flush after the walk | the unmap answers before the flush |
| 7 | a 64-bit count by two threads | `counts_lock` | a count lost |
| 8 | two scans at the end of one list | `lru_lock` | both take one page |
| 9 | a file cut beside a fork | the child's space in its record before the lock goes | the child keeps a page past the end |
| 10 | two files cut at once | one atomic step for a walk's number | a page past an end still mapped |
| 11 | a row of `/proc/swaps` beside `swapoff` | `swap_rows` | a row with no name |
| 12 | two policies for one file | `policy_lock` | a policy lost |
| 13 | a `swapon` beside the last area's `swapoff` | one hold in which an area stops and the lists are told | an area on that reclaim never writes to |

In 5 and 6 the program makes reclaim's take of an entry by hand, through the function that reclaim calls. The thirteenth came with this step: until `swapoff` let the mutex go, a `swapon` could not run beside it.

### A frame used beside reclaim

Reclaim takes the regions' lock to read, so a holder of that lock to read no longer keeps it away as the big lock did. Five places read a page's entry, or its absence, and used the frame after. The entry is now read and the frame held in one hold of the page-table lock (`pin_page`, `access_hold`, `shared_mkwrite`). [frames.py](reclaim/frames.py) puts a pause into each window that ends once the page has gone, and `race.old=N` gives the old code of a row back. [frames.c](reclaim/frames.c) ran on x86-64, i686 and the lock checker's kernel, the old code of row 5 on x86-64 alone.

The installed version has the third of them too, the store to a page of a mapped file, since a page fault there runs without the big lock. With pauses, 7b77a0d6d2 lost the reference in four runs of five, and each time 1 to 5 pages of another program were wrong and once 2,031 of the file's 2,048. With the repair, 99a4a2c3a5, four runs had nothing wrong.

| | Place | The old code | Now |
|---:|---|---|---|
| 1 | a buffer io_uring registers (`pin_range`) | 24 to 32 of some 300 refused; in two runs of four 1 and 2 pages without what the device read | none refused, none wrong |
| 2 | `process_vm_writev` and `process_vm_readv` (`access_copy`) | 1 to 7 pages wrong in some 200 | none wrong |
| 3 | a store to a shared file page (`shared_mkwrite`) | a panic on x86-64; 3 and 2 pages of another program wrong on the other two | none wrong |
| 4 | row 2 with a reference for a store in place of a pin | 1 of 96 pages without its store | |
| 5 | a page in swap in a core file and in a forced read of a region with no access | 64 of 64 a hole; 64 of 64 zeros | none |

A read takes a reference, as Linux's `FOLL_GET`. A store takes a pin, by row 4: with a reference alone reclaim still takes the entry and writes the page to swap before the store. The kernels without pauses registered 640,000 buffers and wrote 2.2 million pages beside reclaim, and none was wrong.

Row 3 is older than this branch: a page fault ran without the big lock before reclaim did, so 07ca803c20 has it too, by reading.

## Faults met on the way

* A system call that was refused a frame, and ext2 when it found no buffer, took the big lock for the wait for reclaim alone. They no longer do.
* `mincore` read the page tables with no lock. The tables go only with their space, so nothing came of it. It reads them under the regions' lock now.
* Case 5 of the memory acceptance ([memaccept](../../tools/lenovo/memaccept/Readme.md)) failed when no hold of the big lock included reclaim. That is now what it should find, so it passes.

## What still takes the lock

| Place | Whose |
|---|---|
| `i915_gem_shrinker_scan`, `i915_gem_shrinker_last` | the graphics, #6941 |
| the drivers' answer to a change of a mapping (`mmn_notify`, `page_change_begin`) | #6941 and KVM, #6942 |
| `paging_zap_device`, a device's pages taken back. Without the lock the object must refuse its pages before the walk, or keep a list of its spaces as i915 does. | #6941, #6942 |
| the page cache of KRFFS (`pagecache_source`, `pc_fault`, `pc_enter`) | #6945 |
| a mapped file of a type that needs it (`mount_enter`, `callback_begin`, `mm_reap`), and `filemap_sync_mount` | the types' owners |
| `swapon` and `swapoff`, for the path, the claim of a partition and its name | the device tree, #6944 |
| the row `mem_lock` and the marks of reclaim in a hold (`bkl_mem_scope`) | go with the lock, #6944 |

On the lock checker's kernel `mmap`, `munmap`, `madvise` and the calls on keys count one hold each. That is `paging_rss_check`, which only that kernel has.

## Not checked

* No run on the LENOVO, and none of the suites. The disk was a virtio disk of QEMU, never a real one.
* The host tests that this step touches build. Of them only `mmnotify` was run, for both sizes of a word.
* `memory.high` and `memory.max` were read and not loaded: no run here had a memory group with a limit.
* Linux was not measured beside it.
* A swap area on a disk that fails was not tried.

## Running it

`sh dev-log/94-big-lock/reclaim/races.sh TREE` builds the three kernels of the clean tree TREE with the holds and forces the races; `HELD=1` keeps the kernels, and `ROWS="0 13"` picks rows, 0 being all with their protection. [guest.sh](reclaim/guest.sh) runs one program on one kernel. `W` is a directory in memory and `BUILT` a tree with musl and the KRFFS tools. `DISK=96 APPEND=race.old=3 sh dev-log/94-big-lock/reclaim/guest.sh hold 64 frames 3` runs a row of frames.c on the kernel `$W/k/hold64`, built from a copy that frames.py has changed. [mkwrite.py](reclaim/mkwrite.py) puts the pauses of row 3 into a copy of the installed version, `later/eighteenth-heap`.
