# Reclaim's flush without the big lock

[Issue #6635](https://github.com/toksaitov/rach2/issues/6635) asked that reclaim's waits for other processors to drop their translations no longer hold the big lock, as [#6631](https://github.com/toksaitov/rach2/issues/6631) found them doing for as long as the hosts stopped the processor waited for, up to 1.54 s in reclaim on i686 ([reclaim-lock.md](reclaim-lock.md#the-holds-this-issue-began-from)).

The result: reclaim no longer holds the big lock while it waits for other processors. Under #6631's loads on i686 the trace recorded 21 flush waits past 50 ms in 11 of 16 runs, up to 1.85 s, each for a processor the hosts had stopped, as #6631 found at the head before this change; no hold of the big lock in those runs was longer than the boot's, reclaim's longest was 88.4 ms, and no reclaim, swap or memory.high hold ran 16 ms by the bound, where at the head reclaim held the lock 127 to 1,537 ms in such waits. The suite `stall`'s four cases and cgroup2's `reclaim-partition` passed on both architectures before and after the change to zeroing, with no hold running 16 ms by the bound. A frame's zeroing no longer takes a slot of `kmap_temp`; the sweep of those slots stays under the lock for its other callers.

## What changed

* Reclaim gathers its unmaps in a batch, as Linux's `TTU_BATCH_FLUSH` does (`struct unmap_batch`, [paging.h](../../rach2/sys/mm/paging.h)). Each call of `lru_shrink`, which kswapd, direct reclaim and memory.high's reclaim all make, opens one. When reclaim takes a page away from an address space, the take clears the entry, drops this processor's translation if the space is the one it runs, and keeps the entry's reference to the frame in the batch with the space. The frame counts as reclaimed when only the batch's references are left (`paging_unref_left`), but goes back to the pool only at the flush.
* The scan flushes the batch every four pages it tries, sooner when the batch has no room for the next page's entries, and at its end (`batch_flush` in [lru.c](../../rach2/sys/mm/lru.c)). The flush lets the big lock go, sends every processor that runs one of the batch's spaces one request and waits once for them all (`smp_tlb_shootdown_spaces`, Linux's `arch_tlbbatch_flush`), lets kswapd give other threads a turn, takes the lock back and only then drops the batch's frame references. With interrupts off or in an interrupt it keeps the lock, since its caller may hold a spinlock taken after it.
* A page of the swap cache that reclaim unmaps in a batch is marked `SC_READING` from before its unmap until after the flush (`swap_unmap_flushed` in [swap.c](../../rach2/sys/mm/swap.c)). A processor that had the page's writable translation can write the page until it drops it, so neither the swap writer, nor zswap's pool, nor another reclaim may read or free the page before the flush, and a fault on it waits as for a read. Then the page goes to the writer or to zswap, or is dropped, as reclaim's unmap would have done at once. A page of a file in memory (`shmem_reclaim`) is marked the same way.
* The invariant that no frame is used again while a processor may hold its old translation is kept at the flush: a frame reference of the batch goes only after `smp_tlb_shootdown_spaces` returns, when each processor that ran one of the batch's spaces has dropped its translations or was marked to load the space again before it next runs a thread of it. The comment of `batch_flush` says so.

The places #6613 and #6631 found:

* kswapd's turns at the big lock (`LRU_GIVE_WAY`) and memory.high's reclaim are both `lru_shrink`'s scan, and both flush in a batch with the lock let go.
* The sweep of `kmap_temp`'s slots stays under the lock. `kmap_temp` is called in any context, with spinlocks held and interrupts off, and its callers keep the big lock across the mapping; the sweep runs under its pool's spinlock with interrupts off, where the lock cannot be let go. Linux's `kmap` waits the same way in `flush_all_zero_pkmaps`, under `kmap_lock`; its answer is `kmap_local`, a mapping of the processor's own that needs no other processor, which Rach2 has as `kmap_cpu`. The swap writer, swap's decryption of a read, zswap, a mapped file's write-back and a file in memory map their pages so already, and the zeroing of a frame (`paging_zero_frame`) does now, since run A found it sweeping with the lock held (e3af22565). `paging_copy_frame`, which needs two mappings at once, and the other callers still take slots ([Left for others](#left-for-others)).

## Runs

All three ran on 2026-12-20 on the testing host under KVM, with other accounts' guests beside them. Runs A and B ran at 2bdce45aa, the change, with def037d0e's fix of a host test on it.

* Run A, at 04:09 (UTC+6): the suite `stall`'s four cases as it ships them and cgroup2's `reclaim-partition`, once each on both architectures: `RACH2_QEMU_ACCEL=kvm ARCH='i686 x86_64' RACH2_CASES='machine.stall.capacity machine.stall.bursts machine.stall.capacity-swap machine.stall.bursts-swap machine.cgroup2.reclaim-partition' tests/run -j 16 stall cgroup2`.
* Run B, at 04:23: #6631's loads on i686 with its trace of flush waits past 50 ms ([reclaim-lock/lag-trace.patch](reclaim-lock/lag-trace.patch)), as #6631 ran them: `stall-load.c` without 881b6e9ee, capacity-swap booted with `zswap.enabled=0`, and `RACH2_QEMU_ACCEL=kvm ARCH=i686 RACH2_CASES='machine.stall.bursts machine.stall.capacity-swap' tests/run -j 4 -S 6635 -R 8 stall`, eight runs of each case. The trace and the old load were applied to the tree for this run alone.
* Run C, at 04:37: run A again at e3af22565, which zeroes frames through `kmap_cpu`.

The logs are `build/runs/6635-a.log`, `6635-b.log` and `6635-c.log` of the clone that ran them.

## Results

Run A passed: every case of the suite `stall` passed every assertion on both architectures, and so did `reclaim-partition`. No reclaim, swap or memory.high hold ran 16 ms by the bound (`over` 0 in each). The longest hold of each work in `/sys/kernel/debug/mem_lock`, and the longest running time by the bound, in ms:

| Case | Arch | Reclaim | Swap | memory.high |
|---|---|---|---|---|
| capacity | i686 | 31.3, 14.5 | none | 6.0, 6.0 |
| capacity | x86_64 | 35.6, 12.2 | none | 8.8, 8.8 |
| capacity-swap | i686 | 21.1, 13.3 | 6.5, 1.7 | 12.6, 12.6 |
| capacity-swap | x86_64 | 19.5, 11.6 | 19.5, 2.0 | 10.0, 10.0 |
| bursts | i686 | 78.1, 6.1 | none | 3.2, 3.2 |
| bursts | x86_64 | 18.8, 9.9 | none | 9.9, 9.9 |
| bursts-swap | i686 | 20.7, 5.0 | 5.0, 1.0 | 2.2, 2.2 |
| bursts-swap | x86_64 | 37.3, 5.7 | 4.1, 4.1 | 37.3, 4.1 |

The hold of 78.1 ms on i686 had 53.5 ms of steal time and its tick after a stretch of 59.6 ms without one. No sample of `bkl/long` in run A lies in a shootdown. Two on i686, of 40.1 and 40.4 ms in an ioctl, lie in a sweep of `kmap_temp`'s slots from `paging_zero_frame`, which e3af22565 has since moved to `kmap_cpu` ([What changed](#what-changed)); the others are the holds outside memory work that [reclaim-lock.md](reclaim-lock.md#left-for-others) lists, the hosts' time, and a sleep's return.

Run C passed as run A did, on both architectures, with no hold running 16 ms by the bound (`over` 0 in each); the longest running times were 15.8 ms in reclaim and 12.5 ms in swap. Its holds were longer than run A's: reclaim's longest in a case was 40.7 to 123.8 ms, memory.high's in each but i686's bursts-swap, and each had a stretch of 40.6 to 122.0 ms without a tick, the hosts' time. No sample of `bkl/long` lies in a shootdown, `tlb_wait` or a sweep of `kmap_temp`'s slots. Those in reclaim came at the interrupt restore after `batch_flush` takes the lock back (73.2 ms, i686), at the interrupt restore in `take_tail` (111.0 ms, x86_64), at the release of the page-table lock in `take_file_entry` (123.3 ms, x86_64), each after a stretch as long without a tick, and in `rmap_unmap_as`'s release of an address space's regions (66.5 ms, x86_64), after a stretch of 40.4 ms without one; the others are the holds outside memory work, the hosts' time and a sleep's return, as in run A.

Run B shows the waits without the holds. The trace recorded 21 flush waits past 50 ms in 11 of the 16 runs, 16 in capacity-swap and 5 in bursts, from 50 ms to 1.85 s, seven of them past 1 s. In each the processor waited for stood with interrupts on at the `int $0x80` of a system call in user mode, in stall-load or busybox. In 17 it took the NMI only as the wait ended, at most 0.13 ms before its answer; in the other four, which ended within 0.4 ms of 50 ms, at once. Its steal time grew at most 0.08 ms in a wait. These are the waits #6631 found, of the same kind ([reclaim-lock/flush-waits.txt](reclaim-lock/flush-waits.txt)).

None of them shows as a hold of the big lock:

* In `mem_lock`, reclaim's longest hold in a run of capacity-swap was 12.0 to 88.4 ms and in bursts 3.7 to 16.9 ms, with running times by the bound to 15.9 and 9.7 ms; swap's longest hold was at most 88.4 ms, running at most 8.3 ms, and memory.high's 58.9 ms, running at most 9.7 ms. No hold of any of the three ran 16 ms (`over` 0 in each run).
* No hold of the load was longer than the boot's, about 319 ms (`bkl_hold_max_us` did not change under the load in any run), and the longest wait for the lock was 165 ms. No sample of `bkl/long` lies in a shootdown or in `tlb_wait`; the oldest, 164.6 ms, is the writeback thread's sync of dirty buffers.
* The holds of 86 to 88 ms in runs 1, 3 and 4 came 41.7 s after the boot in three guests at once, each with its tick after a stretch of 85 ms without one: at the interrupt restore of kswapd's turn at the lock in `batch_flush` (`bkl_mem_break`) and of `sched_service_point` from `fc_drop_step`, and at an ordinary instruction of a direct reclaim's `psi_memstall_leave`. That is the hosts' time, as [reclaim-lock.md](reclaim-lock.md#how-it-is-measured) reads such a tick.

Under the same loads at the head before this change, #6631 found five runs of bursts in 15 holding the lock 218 to 996 ms in memory.high's reclaim and five of capacity-swap 127 to 1,537 ms in reclaim, each waiting in a shootdown.

Each run of bursts in run B failed its `low` assertion alone, as each of #6631's runs of this load did at the head and before it: without 881b6e9ee the load's programs read no file before the hold, so it counts few major faults under memory.low. Each run of capacity-swap passed every assertion.

## Left for others

* A shootdown outside reclaim still waits with the big lock held where its caller holds it, as `munmap` and `mprotect` do around the change of entries that takes a page or a right away, and one that comes while reclaim's flush waits spins for `ipi_lock` as long. None came in run B.
* `paging_copy_frame` and the other callers of `kmap_temp` on i686 still take slots, and a sweep from one of them waits for every processor with the big lock held. `kmap_cpu` gives a processor one mapping at a time, where Linux's `kmap_local` gives it a stack of them, so a copy between two frames cannot use it as it is.
