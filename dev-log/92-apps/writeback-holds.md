# Writeback's holds of the big lock

[Issue #6626](https://github.com/toksaitov/rach2/issues/6626) bounds the flusher's holds of the big lock, which reached 640 ms on the LENOVO in [#6620](https://github.com/toksaitov/rach2/issues/6620)'s trial and kept the RTL8168's poll from the lock while the card missed frames. This is where the holds were, the fix, and its proof.

## Where the lock was held

On the installed release, af6bf17e5, kernel SHA-256 b3f35e973a60, on December 20 from 00:13 to 00:15 UTC+6, [`writeback-holds/wbhold.sh`](writeback-holds/wbhold.sh) wrote 1 GiB to `/data` and synced it, at 40.6 MB/s, beside a 25 s flood ping to MAC. It drained `bkl/long` every second, profiled the lock and traced the `writeback` thread's holds ([debugfs(5)](../../man/man5/debugfs.5)). The PCs were read against a build of af6bf17e5 whose kernel has the slots' SHA-256.

* All 55 holds that `bkl/long` sampled at 16 ms or older were the `writeback` thread's, each a take after a sleep. The longest, 315 ms, was in `gather_dirty` (`rach2/sys/fs/bcache.c`), the walk of every dirty buffer that a sync makes before its writes, called from the flusher's background turn: `write_background`, `vfs_writeback_all`, `bcache_writeback`, `sync_device`, `sync_passes`, `sync_pass`.
* The other 54, 34 to 52 ms, were in the look along a pointer block's way that `write_run_met` makes before it writes (`way_sweep`, `way_level`, `kin_meet`, `way_meet`, `must_precede`). For a block of the 1 GiB file it read every dirty block of the file at each look, and went on after its output of 64 blocks was full.
* Both walks run under the cache's own `wb_lock`, and `bcache.h` says that no call of the cache needs the big lock. The flusher held it only because a kernel thread runs under it between its sleeps.
* The flood ping lost nothing, 4,651 of 4,651, with a longest round trip of 53.2 ms; the release's card took its interrupts under the lock, on vector 52, and missed no frame in this run.

The milestone's kernel held longer in #6620's trial, 640, 583 and 560 ms against the release's 485, 336 and 251 ms. The code of both walks is the same in af6bf17e5 and in the milestone at 3651b4cb3, and in QEMU, below, the two kernels hold the lock alike: 1,608 holds of the flusher in 2.53 s, the longest 20.9 ms, on the release, and 1,610 in 2.49 s, the longest 20.9 ms, on the milestone. The gap on the LENOVO was between two boots of kernels 231 commits apart and was not reproduced. The milestone adds one path to the flusher, its pass over mapped files when reclaim meets a dirty mapped page (`writeback_kick_mapped`), which the stall load reaches and `flush.sh` does not.

## The fix

* b0ab33e27: the look along a way stops once it has its 64 blocks, past which nothing it reads can change what it returns.
* 5b2d2b17e: a sync (`bcache_sync`, `bcache_sync_unflushed`, `bcache_writeback`, `bcache_sync_owned`) and a reserve let the caller's big lock go for their length and take it back before they return (`big_out`, `big_back`), as each of their requests' sleeps already did. The walks and the writes are the same, under the same `wb_lock`, so ext2's write order, fsync and the read-only rules of #6617 and #6619 do not change.
* f4da767c2: the write-back pass over a mapped file's dirty pages (`dshare_pass`, `rach2/sys/mm/filemap.c`) gives the big lock to a waiter between its words of 32 pages (`sched_service_point`). The stall suite's first run at 5b2d2b17e sampled a hold of 712 ms there, on i686 in the capacity case: `dshare_pass`, `dshare_write_word`, `paging_wrprotect_where`, then a TLB shootdown, 58 us before the hold's end.

## QEMU

[`writeback-holds/run.sh`](writeback-holds/run.sh) boots a root of one static program under KVM, x86-64 with four processors, on an ext2 disk of 4 GiB whose writes QEMU throttles to 70 MB/s. [`wbinit.c`](writeback-holds/wbinit.c) writes 1 GiB and syncs it with 16 GiB of memory, at the default dirty ratio, tracing the flusher alone or, with `wb.all` on the line, every thread. [`mapinit.c`](writeback-holds/mapinit.c) dirties a 512 MiB shared mapping of an ext2 file with 4 GiB, leaves it 45 s to the flusher, dirties it again and calls sync(2). Each is built with `RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -O2 -static` and staged as `/sbin/init` of a 4 MiB KRFFS root by `mkfs.krffs` and `stageimage.krffs`.

| | Release af6bf17e5 | Milestone 3651b4cb3 | 5b2d2b17e | f4da767c2 |
| --- | ---: | ---: | ---: | ---: |
| 1 GiB written and synced: the flusher's holds | 1,608 | 1,610 | 54 | |
| Their time, ms | 2,527 | 2,493 | 0.153 | |
| The flusher's longest, ms | 20.9 | 20.9 | 0.024 | |
| Every thread traced: all holds, ms | | 2,244 | 124 | |
| The longest of any thread, ms | | 31.2, the flusher | 3.5, a console write | |
| Write; sync, s | 12.9; 2.4 | 13.1; 2.3 | 13.1; 2.2 | |
| 512 MiB mapping: the flusher's longest, ms | | 27.5 | 0.52 | 1.1 |
| sync(2)'s longest, ms | | 25.5 | 0.96 | 3.4 |

## Suites

On the testing host, by `tests/run`:

* ext2 and ext2stop, i686 and x86-64: all 56 cases passed at 5b2d2b17e and again at f4da767c2.
* stall under KVM, both architectures, at 5b2d2b17e and at f4da767c2: every case failed only its memory.high check, the known failure that [#6616](https://github.com/toksaitov/rach2/issues/6616) owns, with memory.current near 89 MB against a limit of 76.8 MB.

The stall suite's lock rows during the load's hold, at f4da767c2. `bkl/long` was printed at the end through a local change to `stall-load.c` that was not committed.

| Case | Hold or wait longer than any before the load | Waits of all processors, s | Writeback's holds in `bkl/long` |
| --- | --- | ---: | --- |
| i686 bursts | none | 4.1 | none |
| x86-64 bursts | none | 4.5 | none |
| i686 capacity | none | 16.0 | none |
| x86-64 capacity | none | 75.1 | none |

* The longest hold and wait before the load, about 320 ms (a take after an idle wait) and 35 to 37 ms, did not move. At 5b2d2b17e the i686 capacity case had the 712 ms hold above, a wait of 167 ms, and waits of 19.2 s in all; i686 bursts waited 10.5 s, x86-64 bursts 8.8 s and x86-64 capacity 19.2 s.
* The only holds `bkl/long` sampled at 16 ms or older, 23 to 35 ms, were the load's own ioctl calls.
* The x86-64 capacity case's waits rose with its reclaim before the holder was killed: direct reclaim scanned 53.7M pages against 15.4M in the first run, and the programs took 77k major faults against 3.6k.

## The trial on the LENOVO

Not yet run; it waits for the manager's go on the issue. The step there is the issue's comment that hands it over, and [`writeback-holds/trial.sh`](writeback-holds/trial.sh) arms, reboots and restores the machine. `flush.sh`, `measure.sh`, `trace.py`, `gaps.sh`, `sched.py`, `slots.sh` and `L` are [#6620's](rtl8168-poll), with 6620 changed to 6626 in their paths and the stall load's groups, and the stall load is built as [rtl8168-poll.md](rtl8168-poll.md) builds it.
