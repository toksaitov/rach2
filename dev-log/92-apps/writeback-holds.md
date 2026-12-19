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

The commits are named as they are on the milestone branch. Each run below was of the same change on the task branch, over the milestone head it names.

* 8b32e9f86: the look along a way stops once it has its 64 blocks, past which nothing it reads can change what it returns.
* ee50bf3f5: a sync (`bcache_sync`, `bcache_sync_unflushed`, `bcache_writeback`, `bcache_sync_owned`) and a reserve let the caller's big lock go for their length and take it back before they return (`big_out`, `big_back`), as each of their requests' sleeps already did. The walks and the writes are the same, under the same `wb_lock`, so ext2's write order, fsync and the read-only rules of #6617 and #6619 do not change.
* a87ba72eb: the write-back pass over a mapped file's dirty pages (`dshare_pass`, `rach2/sys/mm/filemap.c`) gives the big lock to a waiter between its words of 32 pages (`sched_service_point`). The stall suite's first run at ee50bf3f5 sampled a hold of 712 ms there, on i686 in the capacity case: `dshare_pass`, `dshare_write_word`, `paging_wrprotect_where`, then a TLB shootdown, 58 us before the hold's end.
* 9ef4768b6: a range of the file cache that a write, a truncation or POSIX_FADV_DONTNEED drops is dropped by looking up each of its pages in the cache's table (`fc_seek`, `rach2/sys/mm/filecache.c`) when it is shorter than the file's list of cached pages, which each record now counts; a longer range walks the list as before. Each word the mapped-file pass writes goes through `vfs_write` to `filecache_changed`, which walked the whole list to drop the word's 32 pages, so one pass over a file whose pages the cache held cost the square of its size. A fault of a writable shared mapping keeps a copy of each page it reads from the disk in the cache, so the stall load's mapped file had its every page there. The file cache's host test has rows for both paths, and the code before the fix fails the three of the new one.

## QEMU

[`writeback-holds/run.sh`](writeback-holds/run.sh) boots a root of one static program under KVM, x86-64 with four processors, on an ext2 disk of 4 GiB whose writes QEMU throttles to 70 MB/s. [`wbinit.c`](writeback-holds/wbinit.c) writes 1 GiB and syncs it with 16 GiB of memory, at the default dirty ratio, tracing the flusher alone or, with `wb.all` on the line, every thread. [`mapinit.c`](writeback-holds/mapinit.c) dirties a 512 MiB shared mapping of an ext2 file with 4 GiB, leaves it 45 s to the flusher, dirties it again and calls sync(2). Each is built with `RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -O2 -static` and staged as `/sbin/init` of a 4 MiB KRFFS root by `mkfs.krffs` and `stageimage.krffs`.

| | Release af6bf17e5 | Milestone 3651b4cb3 | ee50bf3f5 | a87ba72eb |
| --- | ---: | ---: | ---: | ---: |
| 1 GiB written and synced: the flusher's holds | 1,608 | 1,610 | 54 | |
| Their time, ms | 2,527 | 2,493 | 0.153 | |
| The flusher's longest, ms | 20.9 | 20.9 | 0.024 | |
| Every thread traced: all holds, ms | | 2,244 | 124 | |
| The longest of any thread, ms | | 31.2, the flusher | 3.5, a console write | |
| Write; sync, s | 12.9; 2.4 | 13.1; 2.3 | 13.1; 2.2 | |
| 512 MiB mapping: the flusher's longest, ms | | 27.5 | 0.52 | 1.1 |
| sync(2)'s longest, ms | | 25.5 | 0.96 | 3.4 |

mapinit's file is sparse, so the faults of its first fill read holes and the cache keeps none of its pages. With `map.written` on the line it writes the 512 MiB file first, and the cache holds all of it after the fill; every thread is then traced through the fsync that writes the fill back. Before the fix the kernel is the first trial's, below:

| | The first trial's kernel | 9ef4768b6 |
| --- | ---: | ---: |
| fsync of the first fill, s | 97.4 | 7.6 |
| Every thread's holds during it, s | 89.9 | 0.84 |
| The longest, ms | 43.9 | 0.95 |
| fsync's own holds; their time | 4,270; 32.5 s | 607; 88 ms |
| The flusher's holds in it; their time | 2,838; 17.8 s | 187; 0.4 ms |
| Then: the flusher's longest, ms | 2.8 | 0.47 |
| sync(2)'s longest, ms | 6.0 | 0.92 |

The fixed kernel's first run, made while the host built the other kernel, had holds of up to 11.1 ms in the fsync and 7.9 ms in the flusher; run again on an idle host, 0.95 and 0.47 ms, and on the second trial's build, 7.5 and 1.7 ms.

## Suites

On the testing host, by `tests/run`:

* ext2 and ext2stop, i686 and x86-64: all 56 cases passed at ee50bf3f5 and again at a87ba72eb.
* stall under KVM, both architectures, at ee50bf3f5 and at a87ba72eb: every case failed only its memory.high check, the known failure that [#6616](https://github.com/toksaitov/rach2/issues/6616) owns, with memory.current near 89 MB against a limit of 76.8 MB.

The stall suite's lock rows during the load's hold, at a87ba72eb. `bkl/long` was printed at the end through a local change to `stall-load.c` that was not committed.

| Case | Hold or wait longer than any before the load | Waits of all processors, s | Writeback's holds in `bkl/long` |
| --- | --- | ---: | --- |
| i686 bursts | none | 4.1 | none |
| x86-64 bursts | none | 4.5 | none |
| i686 capacity | none | 16.0 | none |
| x86-64 capacity | none | 75.1 | none |

* The longest hold and wait before the load, about 320 ms (a take after an idle wait) and 35 to 37 ms, did not move. At ee50bf3f5 the i686 capacity case had the 712 ms hold above, a wait of 167 ms, and waits of 19.2 s in all; i686 bursts waited 10.5 s, x86-64 bursts 8.8 s and x86-64 capacity 19.2 s.
* The only holds `bkl/long` sampled at 16 ms or older, 23 to 35 ms, were the load's own ioctl calls.
* The x86-64 capacity case's waits rose with its reclaim before the holder was killed: direct reclaim scanned 53.7M pages against 15.4M in the first run, and the programs took 77k major faults against 3.6k.

## The trial on the LENOVO

[`writeback-holds/trial.sh`](writeback-holds/trial.sh) arms, reboots and restores the machine, and [`writeback-holds/wbhold.sh`](writeback-holds/wbhold.sh) is the first run. `flush.sh`, `measure.sh`, `trace.py`, `gaps.sh`, `sched.py`, `slots.sh` and `L` are [#6620's](rtl8168-poll), with 6620 changed to 6626 in their paths and the stall load's groups, and the stall load is built as [rtl8168-poll.md](rtl8168-poll.md) builds it. Each trial booted the kernel once from the candidate slot through a block with the release's line, from the installed release, af6bf17e5, whose kernel stayed in the fallback slot, and the release went back to both slots after it.

The first trial, of 8b32e9f86, ee50bf3f5 and a87ba72eb over the milestone at f0f3c9f5c (kernel SHA-256 72fb6d5e1e92), on December 20 from 02:30 to 02:44 UTC+6. Before is the release's figures above and in #6620's trial, and the milestone's kernel of #6620's trial:

| | Before | First trial |
| --- | --- | --- |
| `wbhold.sh`, 1 GiB written and synced: writeback's longest hold | 315 ms, and 54 of 34 to 52 ms (release) | none of 16 ms in `bkl/long`; traced, 770 holds, the longest 0.29 ms, 19.4 ms in all |
| The same: flood ping of 25 s | 4,651 replies, the longest 53.2 ms | 73,287 of 73,288, the longest 5.1 ms |
| `flush.sh`: writeback's longest holds | 485, 336, 251 ms (release); 640, 583, 560 ms (milestone) | none of 16 ms in `bkl/long` |
| `flush.sh`: frames the card missed | 984; 583 | 17 |
| `flush.sh`: flood ping of 25 s | 29,955, the longest 465 ms; 28,976, the longest 662 ms | 43,182, the longest 8.2 ms |
| `flush.sh`: uploads of 64 MiB, s | 9.0, 10.0, 6.2; 10.4, 8.0, 6.2 | 6.4, 6.3, 6.2 |
| Stall load: writeback in `bkl/long` | 150 ms; 173, 369 ms | one hold sampled at 25 ms |
| Stall load: frames the card missed | 0; 26, 0 | 0 |
| Stall load: the longest ping gap, LAN; Tailscale, s | 0.266, 0.376; 0.501, 0.520 | 0.331; 0.737, at the load's end |
| Stall load: the network thread's waits for the lock, s | 45.4; 19.6, 33.2 | 5.2 |

* The flush paths passed: no writeback hold of 16 ms or more.
* Under the stall load writeback held the lock 55.5 s and waited 56.4 s of the run's 5 minutes, in 217,899 holds. The profile of the ticks that found a hold of 16 ms or older put 732 of writeback's in `dshare_sync`, `dshare_pass`, `dshare_write_word`, `dshare_write_bytes`, `vfs_write`, `filecache_changed`, `fc_drop_range`, `fc_walk`, and the load's own holds of 16 to 30 ms in `bkl/long` were the same walk from `filemap_release`. The whole profile since the first run had 40,642 samples in that walk, the most of any place. The walk gave the lock to any processor that claimed it every 128 entries, so no wait behind writeback in the hold's traces passed 2.2 ms; its holds passed 16 ms while nobody claimed the lock. 9ef4768b6 is the fix.
* writeback's one row in `bkl/long`, 25 ms, was in the same pass, inside `ext2_file_write`, at `bcache_wait_unheld` under `ext2_writeback_fit`.
* The longest wait in the hold's traces, 177 ms, was behind a load thread's madvise (system call 28), which held the lock 176.6 ms; that is not writeback's.

The second trial, of those three and 9ef4768b6 over the milestone at 33c1a9cb9 (kernel SHA-256 ed86472706), on December 20 from 03:05 to 03:13 UTC+6:

| | First trial | Second trial |
| --- | --- | --- |
| `flush.sh`: writeback's holds of 16 ms or more | none | none |
| `flush.sh`: frames the card missed | 17 | 0 |
| `flush.sh`: flood ping of 25 s | 43,182, the longest 8.2 ms | 42,705, the longest 13.1 ms |
| `flush.sh`: uploads of 64 MiB, s | 6.4, 6.3, 6.2 | 6.4, 6.4, 6.3 |
| Stall load: writeback in `bkl/long` | one hold of 25 ms; 732 ticks of holds of 16 ms or older | none; no tick |
| Stall load: writeback's holds; held; waited | 217,899; 55.5 s; 56.4 s | 11,710; 2.4 s; 5.7 s |
| Stall load: from the end of the hold to the load's stop, s | 139.5 | 39.4 |
| Stall load: frames the card missed | 0 | 0 |
| Stall load: the longest ping gap from the load's start, LAN; Tailscale, s | 0.331; 0.737 | 0.334; 0.421 |
| Stall load: the network thread's waits for the lock, s | 5.2 | 5.0 |
| Stall load, the hold: 16 MiB download; upload, s | 9.7; 8.5 | 10.5; 10.1 |
| Stall load, the hold: flood ping of 8 s | 3,808, the longest 182.6 ms | 4,842, the longest 175.6 ms |

* It passes: no hold of the writeback thread of 16 ms or more in `bkl/long`, its profile or a trace, in either run.
* `wbhold.sh` did not run again. Its file is written by write(2) and is not in the cache, so the fix does not reach it, and `flush.sh`, which writes the same way, sampled no hold of 16 ms.
* All 29 rows of `bkl/long` and all 226 ticks of its profile in the stall run were the load's own. The longest wait in the hold's traces, 172 ms, was again behind the load's madvise, its `MADV_DONTNEED` of the whole of its anonymous memory (`tests/kvm/stall-load.c`), which held the lock 172.3 ms. That is the zap of a large anonymous range under the big lock, not writeback; it is left to the manager.
* The ping from the LENOVO over the LAN had one gap of 1.03 s, between its second and third requests with no reply lost, 4 s before the load started; its cause was not traced. The gaps in the table are from the load's start.

[`writeback-holds/fcinit.c`](writeback-holds/fcinit.c), on the same root and disk as mapinit, checks the new path's data in QEMU: it writes a 64 MiB file, reads all of it, which the cache then holds, overwrites 32 pages and one byte in place, and reads every page back through read(2) and a new private mapping. On both kernels, i686 and x86-64, of 9ef4768b6, every page read what was last written, and the cache lost exactly the 33 pages written, 132 KiB of 65,536.
