# A login on a busy machine, the installed kernel and the fix-up's

Task 6865 asked whether the fix-up's kernel, 58310f9c6, makes a login slower than the installed one, 5abdd7f231, when every processor is busy. On the LENOVO the memory acceptance's case 1 had counted 9 logins over 2 s of 980 with the release's kernel, the longest 2.29 s, and 17 of 984 with the fix-up's, the longest 3.06 s.

It does not, in guests under KVM: 1,860 logins on each kernel, under four loads, gave the same times and the same tail within what chance gives. The slowest 5% of the logins hold 91 of the old kernel's and 90 of the new one's, and the slowest 1.5% hold 25 and 27. The second ratio, 1.08, has a 95% interval of 0.63 to 1.86, so the near doubling that the LENOVO's counts suggest, 1.88, is outside it, and a smaller change of the longest logins is not ruled out. The fix-up's new flushes of the TLB did not show in the counts. The LENOVO's own two counts differ by chance in 17% of cases (Fisher's exact test), and those runs also differed in the word `rach2.noncq`.

## The comparison

[`login-busy/`](login-busy) holds it. `pair.py` boots two guests at the same time, one on each kernel, from overlays of one disk with the installed system. Each has four processors, held to four of the testing host's, and the two places change hands every round. In a round `idebusy.c` keeps the processors busy on both, four programs whose threads compute, map, unmap, protect, drop and move memory and fork, and a login is made on each every 2 s, `true` as root by SSH, as the case makes it. After every fifth round both guests start afresh. `statlog.c` writes the kernel's counts each second, and `persec.py` compares them and judges the logins by the rank-sum test and by Fisher's exact test of those longer than a bound.

All runs were on the testing host on 23 December, 06:32 to 07:24 (UTC+6), with other accounts' guests beside them. The bound in the table is the 95th percentile of the two kernels' logins together, and each pair of figures is 5abdd7f231's and 58310f9c6's.

| Load | Logins on each | Median, s | 99%, s | Longest, s | Over the bound | Chance, times and count |
|---|---|---|---|---|---|---|
| 36 threads, 8 GiB | 600 | 0.198, 0.200 | 0.49, 0.55 | 1.33, 0.67 | 0.34 s: 26, 32 | 0.50, 0.50 |
| 48 threads, 8 GiB | 300 | 0.187, 0.191 | 0.46, 0.53 | 0.68, 0.73 | 0.34 s: 12, 17 | 0.36, 0.45 |
| 36 threads, 4 GiB, swapping | 600 | 0.206, 0.204 | 0.66, 0.60 | 1.05, 1.44 | 0.45 s: 35, 24 | 0.49, 0.18 |
| 36 threads, 4 GiB, swapping and drawing | 360 | 0.200, 0.199 | 0.63, 0.57 | 2.24, 2.62 | 0.39 s: 18, 17 | 0.84, 1.00 |

Some 39 tasks were ready with 36 threads and 51 with 48, and the processors were idle for at most 1% of the time. The swapping load is a tmpfs of 1 GiB, the acceptance's cycler over 3.5 GiB and the same programs with smaller heaps: some 2,050 pages a second went to swap and 780 came back. In the last row two programs also draw, each 20 pictures of 1280 pages a second, on the kernel's fake i915.

A first swapping run is left out: its cycler of 2 GiB fitted once the tmpfs was in swap, and rounds 2 to 5 did not swap.

## The flushes

`flushrows.patch`, which is for a trial build and not for the tree, has the kernel add up each flush that it sends to other processors by its callers, with the time its sender waited, and `flushes.py` reads it. A second of the guest, 5abdd7f231 and 58310f9c6, the wait in microseconds:

| Asked by | Flushes, to spare | Wait | Flushes, swapping | Wait |
|---|---|---|---|---|
| munmap, madvise | 143.5, 140.9 | 6846, 6408 | 143.5, 143.8 | 5069, 4852 |
| a copied page | 121.7, 123.9 | 4729, 4552 | 125.5, 124.2 | 3496, 3617 |
| mprotect | 94.2, 93.1 | 4358, 3382 | 93.9, 95.6 | 3013, 3046 |
| mremap | 47.9, 45.3 | 2572, 2152 | 46.6, 46.7 | 1675, 2131 |
| fork | 3.1, 3.2 | 183, 155 | 3.2, 3.4 | 86, 105 |
| reclaim | none | | 69.2, 68.7 | 1351, 1577 |
| all | 410.6, 406.3 | 18687, 16649 | 481.9, 482.5 | 14690, 15328 |

* All flushes together wait 15 to 19 ms a second, 0.5% at most of the four processors' time, on either kernel. In the 0.2 s of a login that is some 3 ms of 800.
* The fix-up's flush of a whole space, where reclaim has yet to flush, takes the place of a flush the call makes anyway: 224 flushes a second dropped a whole space on the old kernel and 225 on the new. A fault's own flush before it fills an entry, 341e049fe, did not come once.
* fork held the big lock 80 and 78 ms a second to spare, and 56 and 58 swapping, so the exchange for each page that 5954a6173 added does not show. All processors together waited for the big lock 402 and 405 ms a second to spare, and 461 and 444 swapping.
* Context switches were 2190 and 2171 a second to spare, 3234 and 3236 swapping. kswapd took 4.6 and 4.5 hundredths of a processor. The LENOVO's kswapd had gone from 16 to 19 hundredths to 26, which these guests do not show.

## What the changes can hold up

Read in the diff of the two kernels, for whatever could keep a ready task waiting for longer:

* The scheduler (`sched.c`, `fair.c`), the tick, the big lock and the sender of flushes (`smp.c`) are the same in both. No priority and no rule of preemption changed.
* `batch_late` reads one word and returns while no batch of reclaim has a flush to make. Otherwise it takes the page-table lock to read two counts. Its flush is `batch_flush`'s, after the walk and outside that lock.
* `install_entry` and `huge_install` let the page-table lock go before they flush (`fill_due`).
* `cow_fault` flushes under the page-table lock, as it did before, and writes the entry once more after it.
* `sched_give_way` in reclaim's `batch_flush` (lru.c) runs after the flush and before `unmap_batch_flushed`, so while a busy machine keeps kswapd from a processor there, `late_batches` still says that a flush is due, and a call that changes a space reclaim took from flushes it whole once more. The counts above show no such flush. If one is ever seen, the note belongs before the turn.
* In the i915 driver the shrinker leaves buffers marked DONTNEED for up to 3 s, at most 1/512 of memory, and asks again every 3 s; the first touch of a buffer's map takes all its pages, with the driver's lock let go while it waits in reclaim. With two programs drawing, 1% of the pictures took over 84 to 256 ms on the old kernel, by round and program, and over 30 to 134 ms on the new, which made 4,023 buffers for 28,508 pictures where the old made 4,287 for 27,571. kswapd took 5.1 and 4.9 hundredths.

## Limits

* A login takes 0.2 s here and 0.7 to 1.2 s on the LENOVO, whose processors are slower and whose system does more at a login, so the case's bounds of 2 and 3 s say nothing here. The bounds in the table are the same place in the tail: the LENOVO's 9 and 17 logins are its slowest 1 and 2%.
* The kernel took 70.6 and 69.0 hundredths a second of the four processors' 400 to spare, and 86.8 and 88.0 swapping. By cause it was read only as the flushes and the big lock's holds by system call, alike on both, and not as a profile of all its functions.
* The programs are stand-ins, and the i915 is the kernel's fake one, with no GPU behind it.
* The two logins over 2 s, 2.24 s on the old kernel and 2.62 s on the new, began within 4 ms of each other: at 07:13:52 both guests of that pair stood nearly still for some 2 s, their processors in the kernel waiting for the big lock. A third pair, on other processors of the host, went on. The cause was not traced, and it does not tell the kernels apart.
* What made the LENOVO's longest logins was not found, only that these changes do not make them here.
