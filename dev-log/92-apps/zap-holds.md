# The zap's holds of the big lock

[Issue #6636](https://github.com/toksaitov/rach2/issues/6636) takes a large unmap's walk out from under one hold of the big lock. #6626's trials on the LENOVO found the stall load's `madvise(MADV_DONTNEED)` of its whole anonymous memory holding the lock 172 to 177 ms ([writeback-holds.md](writeback-holds.md)).

## The change

`unmap_user_range_as` (`rach2/sys/mm/paging.c`) walks its range in batches of `ZAP_BATCH`, 2,048 entries or 8 MiB of 4 KiB pages, a span with no table counting as one entry. It marks a batch's entries going under the big lock and the table's lock, lets the big lock go, flushes the batch once, frees its frames and gives way before the next batch, as Linux's `zap_pte_range` flushes and frees each full gather. No frame is freed before its batch's flush. munmap, brk, mremap, an mmap over a mapping, madvise's `MADV_DONTNEED`, `MADV_DONTNEED_LOCKED`, `MADV_FREE` and `MADV_GUARD_INSTALL`, and the out-of-memory reap all come through it. A caller that holds the big lock already, `paging_zap_where`, keeps it over the whole range as one batch. Exit's teardown (`free_user_pages`) already gave way after each leaf table and is unchanged. #6635's batch (`struct unmap_batch`, `paging.h`), which landed just before, gathers reclaim's takes through the reverse map and holds at most 128 frames' references until its flush; the zap keeps its own batch of 2,048 entries, whose frames stay in their marked entries until the flush, since 128 at a time would flush sixteen times as often.

## Proof

`memprobe zap MIB` fills MIB of anonymous memory on two processors while a second process times each `uname`, a call that takes the big lock, and then lets the memory go with `madvise(MADV_DONTNEED)` and unmaps it. It counts each call's takes of the lock from `bkl/calls` and fails below one take for each 16 MiB, and where holds are timed it fails on any `bkl/long` record of madvise or munmap. bigmem's `zap-8192` runs it with 4 GiB on x86-64, and memory's `zap-4096` with 2 GiB on i686. By hand, under KVM on the testing host:

| Kernel | Architecture | Zapped | madvise | munmap | Longest `uname` |
|---|---|---|---|---|---|
| milestone | x86-64 | 4 GiB | 1 hold, 36.7 to 38.3 ms, in 4 boots | not reached | not reached |
| batched | x86-64 | 4 GiB | 512 holds, 38.6 to 73.1 ms in all, in 4 boots | 512 holds, 39.1 to 63.3 ms in all | 0.14 to 4.98 ms |
| milestone | i686 | 2 GiB | 1 hold, 28.0 ms | not reached | not reached |
| batched | i686 | 2 GiB | 256 holds, 27.9 ms in all | 256 holds, 28.0 ms in all | 0.17 ms |

The probe fails at once on the milestone's kernel, so the rows marked not reached did not run. Both cases fail on the milestone's kernel under TCG. On the batched kernel both pass under TCG, and bigmem's passes under KVM, where holds are timed, too.

* `tlb_hosttest` and `tlb64_hosttest` have rows for the batches: with the big lock free, a shootdown of each batch's one page, the earlier batches' frames freed, its own still held and not present, the later pages present, and a give-way between batches; with it held, one shootdown and no give-way. The milestone's `paging.c` fails six rows of each.
* The ten host tests that compile `paging.c` pass. `devmap_hosttest` needed a stub of the `sched_give_way` the batches call. Two failed on the milestone already and were repaired on the way: `thp64_hosttest` asked the huge page shrinker with `may_sleep` 0, for which it gives nothing since the memory reserve's cap, and `mmnotify_hosttest`'s model thread had no thread group and ran its shrinker rows as root, whom direct reclaim now leaves to the reserve.
* The stall suite under KVM passed its eight cases. No record of `bkl/long`'s eight rings, which lost none, was of madvise or munmap, and `mem_lock`'s longest holds were at reclaim's own sites.
* smp, and default's and limits' cases of mappings, madvise, munmap, fork and exec, passed on both architectures. memory's memprobe-64, memprobe-4096, framefail-64 and oom-two-users fail on both architectures, as they do with the milestone's `paging.c`, and bigmem's memprobe-8192 fails on the same check as memory's memprobe cases ([end-list.md](end-list.md)).
