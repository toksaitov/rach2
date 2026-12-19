# memory.high and memory.low under the stall load

[Issue #6616](https://github.com/toksaitov/rach2/issues/6616) asked why the suite `stall` ([stall-load.md](stall-load.md)) failed its memory.high and memory.low checks, for the fix, proven on both architectures under KVM with swap off and on, and for memory.high's reclaim to hold the big lock no more than 16 ms by `mem_lock`'s running time ([reclaim-lock.md](reclaim-lock.md)).

The result: at the milestone's 48243eaa7 with this work on it, the suite's four cases, capacity and bursts with swap off and on, passed every check twice on each architecture, 16 runs, and cgroup2's `reclaim-none` and `reclaim-partition` twice on each, 8 runs. In every stall run memory.low counted no event and the protected program took 0 to 5 major faults against 210 to 4,454 of the others; the group under memory.high ended at 76.7 to 77.0 MB against its limit of 76.8 MB, where the check allows an eighth more; and `mem_lock`'s `high` row counted no hold whose running time reached 16 ms, the longest 13.3 ms.

## The checks

* high: the group has had a `high` event, and its memory.current at the end is at most its memory.high and an eighth.
* low: the protected program's major faults are at most a quarter of the other programs'. The load reads its files once before the hold, so that a major fault counts a page reclaim took.

## memory.high

* Fault-around mapped file pages without entries in the reverse map, so reclaim did not find them on the page lists and the group's mapped file pages stayed charged. `share_around` now records them.
* The machine has one set of page lists, where Linux keeps one for each group. The group's reclaim now gives half its entries to the active list, deactivating what it finds there, and keeps the group's referenced pages on the inactive list, as the group's own lists in Linux would be short of inactive pages.
* The reclaim held the big lock 45 to 134 ms while its scan of the file cache waited for `fc_lock`. That scan now runs without the big lock, and the page lists' scan stops at the entry it reached once it has held the lock 2 ms, so that the reclaim holds it in slices. `mem_lock`'s `high` row names the reclaim's sites, the waits of its unmaps for a page table's lock and for the other processors' flush among them, and the time its processor spent in interrupt handlers.

## memory.low

* Reclaim took a protected group's pages as soon as a source passed them over. It now takes them only once a round of every source gave nothing, as Linux's `do_try_to_free_pages` retries with `memcg_low_reclaim` only then, and kswapd never takes them.
* The second file pass of one call of the lists' shrinker deactivated and freed the pages the first had activated, so a reclaimer whose own pages were all that was left freed each page it needed next and never gave nothing. No list now gives one call more pages than it held when the call began.
* The count of fruitless rounds before direct reclaim takes protected pages was one for the machine. Temporary counters in five failing runs of i686 capacity found that 92 to 99.7% of a run's 758 to 1,026 breaches were made by a direct reclaim whose round found the count already at its mark, and that kswapd's rounds, which never take protected pages, added 89 to 90% of the count. Each thread now keeps its own count, which any round that gives a frame starts again for every thread. Before this change i686 capacity failed the check in 2 of 5 runs at this work's head, with 2,153 and 1,952 major faults against 7,566 and 7,537, and in 5 of 5 before #6613's work was merged into it, with 2,635 to 3,936 against 8,432 to 9,893; after it, it passed in 5 of 5, with 4 against 1,654 to 2,728.

## Left for others

* Holds of the machine's reclaim, outside memory.high's, whose running time passed 16 ms: in 3 of the 16 stall runs, 21 to 37 ms in direct reclaim and the heap's shrink, at the file cache's and the buffer cache's locks. Runs of this work without its last change, the count for each thread, had them at 18 to 26 ms. They were not read against `bkl/long`'s samples, which tell the hosts' time from the kernel's.
