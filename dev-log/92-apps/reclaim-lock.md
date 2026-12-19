# The big lock in reclaim and swap

[Issue #6613](https://github.com/toksaitov/rach2/issues/6613) asked for the longest hold of the big lock in reclaim and in swap, with its site, and proof under the suite `stall` ([stall-load.md](stall-load.md)) on both architectures, with swap on and off, in capacity and bursts, that none goes over 16 ms. On the testing host the length of a hold cannot give that proof: its KVM runs within Hyper-V, the guest's steal time misses most of what the hypervisors take, and holds of 20 to 60 ms end where the guest ran a few hundred instructions. So the kernel bounds the time the processor can have run in each hold, keeps a sample of every hold that a tick found 16 ms old, and judges a hold by that bound, the sample deciding where the bound counted the hypervisors' time.

The result: at the milestone's head with this work on it, in the eight cases as the suite ships them (run 13) and with swap writing to its partition (run 14), no reclaim or swap hold ran 16 ms; the longest ran 15.97 ms in reclaim, a direct reclaim in capacity-swap on x86_64, and 12.8 ms in swap. In runs 6 to 12, each hold whose running time passed 16 ms was the hosts' time or the measurement's own by its sample: its tick came, 27 to 55 ms into the hold, at the interrupt restore just after the hold's take or just after the counter's read, or at a place with interrupts on after a stretch with none. Two causes were the kernel's and are gone: the serial console's line of kswapd's reclaim, 20 ms and more of its hold, is now written in a hold of its own, and a waiter's read of the clock, which held one take 13.6 ms, is now the processor's counter. A hold's length includes what the hosts took and the waits for spinlocks, and the lengths still reached 104.6 ms in run 13, a memory.high reclaim that spun 104.4 ms by the counter for a spinlock in `range_add` with interrupts off, and 36.6 ms in run 14.

In case 3 of the memory acceptance, exhaustion, no reclaim or swap hold ran 16 ms either, on both architectures. The case fails on its SSH probes, and its second round killed nothing in the 4 to 11 minutes each run was watched, with this work and without it alike ([Case 3 of the memory acceptance](#case-3-of-the-memory-acceptance)).

## How it is measured

* `/sys/kernel/debug/mem_lock` ([../../rach2/sys/mm/Readme.md](../../rach2/sys/mm/Readme.md), [debugfs(5)](../../man/man5/debugfs.5)) gives, for reclaim and for swap, the longest hold that included the work and, apart, the hold with the longest running time: the lesser of its time in named work and the cycles of the processor's counter from its first named work to its release, less the cycles it spun for spinlocks, with its first and last named sites, the counter's time it spun, the most any such hold spun, the count of holds whose running time reached 16 ms (`over`), and the time from the lock's exchange to the hold's marks (`run_acq_us`) and in them (`run_mark_us`).
* `/sys/kernel/debug/bkl/long` keeps the tick's sample of each hold the tick found 16 ms old: its age, the host's steal time in it, its longest stretch without a tick (`gap`) and eight return addresses, and a profile of the samples. The load writes the file after its baseline, which arms the counter's reads, and prints both files at its end.
* Under KVM within Hyper-V the counter also counts some of the hypervisors' time. In run 6 it gave 34.4 ms in a kswapd hold of 54.7 ms whose tick came at the interrupt restore just after the take, 54.6 ms in: the guest ran the take's few hundred instructions and nothing else. A bound under 16 ms is a proof; one over it is read with its sample.
* A tick decides because the guest's tick is due 4 ms after the last. A hold that ran with interrupts on takes a tick every 4 ms. A tick that comes at an ordinary instruction after a stretch of 30 ms shows that the guest did not run for most of the stretch; one that comes at an interrupt restore shows that interrupts were off since the matching save, and the code between the two is what the guest can have run.
* The counter's reads are exits, and the holds measured include them. Under the load one took up to 6 ms (`run_mark_us`), and in run 12 the read at a direct reclaim's first named work, in `bkl_mem_scope` with interrupts off, ended a stretch of 33.8 ms without a tick: the hold's tick came at that function's restore and the reclaim ran in the hold's last 98 us. Without `bkl/long` written the kernel reads no counter in a hold.

## Runs

Each run is `RACH2_QEMU_ACCEL=kvm ARCH='i686 x86_64' tests/run -j 16 stall`, the eight cases at once on the testing host, with other accounts' guests beside them, but run 8. "zswap off" adds `zswap.enabled=0` to the two swap cases' boot options in a copy of the manifest, since with zswap on, as the suite ships, the swap cases wrote no page to the partition (`pswpout` 0). Runs 3 to 12 ran this work on its task branch, before its rebase; run 13 ran it on the milestone's head a24da73dc and run 14 on 7dc78953c.

| Run | Started (UTC+6) | Swap cases | What the run added |
|---|---|---|---|
| 3 | 22:09 | zswap on | the bound, read at the tick |
| 4 | 22:16 | zswap off | the bound read from the hold's first named work |
| 5 | 22:26 | zswap off | the first site; reclaim's log line in a hold of its own |
| 6 | 22:33 | zswap off | waits for spinlocks left out of the bound |
| 7 | 22:38 | zswap on | |
| 8 | 22:44 | zswap on | capacity cases only, one guest at a time |
| 9 | 22:53 | zswap off | `over` |
| 10 | 22:59 | zswap off | the take timed (`run_acq_us`, `run_mark_us`) |
| 11 | 23:04 | zswap on | |
| 12 | 23:11 | zswap off | the waiter's wait timed by the counter |
| 13 | 23:22 | zswap on | on the milestone's head |
| 14 | 23:25 | zswap off | on the milestone's newer head |

## Results

Each cell is the longest running time, in ms, of a hold in reclaim and of one in swap. `over`, the count of holds whose running time reached 16 ms, was 0 in every case of these runs but (c). The swap cases with zswap off wrote 16,016 to 42,874 pages to the partition and read 2,146 to 9,164 back.

| Case | Run 10 | Run 11 | Run 12 | Run 13 | Run 14 |
|---|---|---|---|---|---|
| capacity i686 | 6.4 | 10.7 | 14.9 | 15.2 | 5.9 |
| capacity x86_64 | 11.8 | 6.2 | 21.1 (c) | 13.3 | 12.9 |
| bursts i686 | 14.5 | 10.2 | 4.6 | 12.1 | 1.9 |
| bursts x86_64 | 13.6 | 14.0 | 7.8 | 13.0 | 4.2 |
| capacity-swap i686 | 15.8, 10.0 | 15.8 (d), 5.5 | 12.7, 7.1 | 15.5, 10.7 | 14.8, 4.7 |
| capacity-swap x86_64 | 10.8, 4.2 | 12.2, 3.3 | 11.2, 5.5 | 15.97, 7.8 | 9.8, 2.9 |
| bursts-swap i686 | 12.8, 15.1 | 14.5, 12.8 | 8.6, 12.1 | 13.4, 12.8 | 2.5, 7.1 |
| bursts-swap x86_64 | 13.5, 8.6 | 13.2, 5.1 | 6.2, 10.0 | 10.5, 3.5 | 10.4, 6.8 |

* (a) Run 6: every bound under 12.5 ms but kswapd's 34.4 ms in capacity on x86_64, a hold of 54.7 ms that began at the take after `req_keep_shrink` let the lock go; its one tick came 54.6 ms in, at the interrupt restore just after that take.
* (b) Run 9: every bound under 12.6 ms but kswapd's 27.2 and 27.7 ms in capacity and capacity-swap on x86_64, holds of 44.1 and 44.7 ms that began at the take after `bcache_source` let the lock go; each one's tick came 44.0 and 44.6 ms in, at the interrupt restore just after that take.
* (c) A direct reclaim's hold of 33.9 ms in a page fault, whose tick came 33.8 ms in at the interrupt restore of `bkl_mem_scope`, after the counter's read at the reclaim's first named work; the hold was 98 us older when it ended. The stretch is the instrument's own exit, as above.
* (d) 15.75 ms, of which 13.6 ms passed between the lock's exchange and the hold's marks, in the waiter's read of the clock, which run 12's kernel no longer makes.
* Run 7, with zswap on: every bound under 10.6 ms but kswapd's 20.6 ms in a hold of 31.6 ms in capacity-swap on i686, whose tick came 31.3 ms in at `mem_frame_protected` in the LRU's scan, with interrupts on.
* Run 8, one guest at a time: every bound under 13.8 ms but kswapd's 17.8 ms in a hold of 27.8 ms in capacity-swap on i686, whose tick came 27.7 ms in at the interrupt restore of `sched_service_point`, after `fc_drop_step` had let the file cache's lock go with interrupts on and taken no tick there.
* The same take after a shrink that lets the lock go ended the stretch in five holds of 19 to 60 ms, at `bcache_source` and `req_keep_shrink`, in run 1 too, at the earlier work on this issue, before the counter was read at the take. A waiter spins for the lock with interrupts off, so a tick due during its wait comes at the restore after its take, which under KVM is an exit; in run 12 a page fault's hold began with 31.4 ms between the take and that restore, with no loop and no clock read between them, and its bound stayed under 14.9 ms since its reclaim's first named work came after.

## Fable's four leads

* Cross-processor interrupts: does not hold for reclaim or swap. No sample lies in a TLB shootdown's wait or a cross-processor call in reclaim or swap. One memory.high hold, which [#6616](https://github.com/toksaitov/rach2/issues/6616) owns, spun for spinlocks for 472.5 ms in run 6, and its tick came at the restore after the shootdown let `ipi_lock` go (`smp_tlb_shootdown`, from `filemap_reclaim`); the counter gave 0.23 ms of the spin, so the spinning processor did not run for the rest.
* Guests sharing the host: holds. The holds over 16 ms that the counter does not explain all have their tick where the guest ran little, as above, and the steal time reads 0 to 1 ms in most of them. Run 8 ran one guest at a time and still had one.
* The kernel log on the serial console under the lock: holds, for kswapd. In run 4 the tick found kswapd seven times in `serial_out` from `reclaim_log`, in holds to 42 ms, which a line's port writes, one exit each, explain ([../../tests/kvm/Readme.md](../../tests/kvm/Readme.md) gives 207 us an exit to QEMU). The line is now written in a hold of its own after the reclaim's. The line's hold is the console's and still holds the lock, as every record klog writes does; those holds reach 125 ms in run 10, most of it steal time. The buffer cache's `get: no free buffer`, 72 lines in one run, goes the same way ([#6617](https://github.com/toksaitov/rach2/issues/6617), [#6619](https://github.com/toksaitov/rach2/issues/6619)).
* The block layer polling: does not hold. virtio-blk completes by interrupt once started, the swap writer and kswapd sleep for their requests, and no sample lies in a poll.

## The swap writer and the buffer cache

* The swap writer's hold of 2.72 s on i686, which this issue keeps, did not come back. In runs 6, 9, 10 and 12, with zswap off, the longest running time of a swap hold was 15.1 ms, in bursts-swap on i686 in run 10. The longest writer hold of those runs was 72.3 ms, in capacity-swap on i686 in run 10, with 59.9 ms of steal time; no swap hold of that case ran more than 10.0 ms. The writer hold of 25.9 ms that [#6615](https://github.com/toksaitov/rach2/issues/6615) reported at the earlier work is a length, as these are.
* The buffer cache's 2.10 s hold in reclaim ([stall-load.md](stall-load.md)) did not come back either. In run 10 the longest reclaim hold was kswapd's, with the buffer cache its longest interval, in bursts-swap on x86_64: 150.8 ms long, with 110.9 ms of steal time, in a case where no reclaim hold ran more than 13.5 ms. The earlier work on this issue bounds the buffer cache's dirty walk in reclaim and lets kswapd free the caches' storage without the lock.

## Case 3 of the memory acceptance

The manager asked for case 3, exhaustion, of [#6615](https://github.com/toksaitov/rach2/issues/6615)'s acceptance in this work's proof, since [#6623](https://github.com/toksaitov/rach2/issues/6623)'s run of it at 166b6713ae, without this work, failed: by the manager's report, on i686 frame allocations were refused again and again and nothing was killed, on x86_64 the second round stopped advancing, and 33 and 29 SSH probes failed. Each run below is `accept.sh run -x ping,rdp -c 3` on `guest.sh`'s guest, 1 GiB and four processors with 2 GiB of swap on its IDE disk, on the testing host with other accounts' guests beside them; a round passes when the kernel kills the runaway alone, and the case only when every SSH probe over its time was answered too.

| Started (UTC+6) | Kernel | Round 1 | Round 2 | SSH probes failed |
|---|---|---|---|---|
| 23:31 | this work, x86_64 | "no progress" at 3.2 s, 768 MiB, none swapped | no kill in 11 min; stopped | 31 of 159 |
| 23:31 | this work, i686 | "stall" at 83 s, 1024 MiB, 163 MiB swapped | no kill in 9 min; stopped | 23 of 163 |
| 23:44 | this work, x86_64 (A) | "no progress" at 2.7 s, 768 MiB, none swapped | no kill in 7 min; stopped | 21 of 81 |
| 23:44 | 7dc78953c without it, x86_64 (B) | "no progress" at 3.7 s, 768 MiB, none swapped | no kill in 7 min; stopped | 22 of 74 |
| 23:51 | this work, x86_64, `bkl/long` armed | "no progress" at 2.6 s, 768 MiB, none swapped | no kill in 11 min; stopped | 36 of 162 |
| 23:51 | this work, i686, `bkl/long` armed | "stall" at 430 s, 1792 MiB, 923 MiB swapped | no kill in 4 min; stopped | 49 of 143 |

* The big lock kept to this work's bound through case 3. In the armed runs, since the boot, the longest running time of a reclaim hold was 15.3 ms on x86_64 and 15.96 ms on i686, and of a swap hold 12.6 ms and 13.2 ms, with `over` 0 on both. The longest holds were 151.9 ms and 121.9 ms long, with stretches of 150.9 ms and 96.8 ms without a tick.
* Case 3 failed on its probes in every run, and fails the same way without this work. A and B ran at once: round 1 ended alike, and in round 2, over the same 120 s, each wrote 142 pages a second to swap and neither killed. In those 120 s A scanned 155 million anonymous entries and B 83 million. All but two of the failed probes timed out in the banner exchange; the two had their connection reset.
* On i686 the frames ran out 6 s into round 1 and stayed out until the kill: user faults of init, the runaway and four other processes were refused, each refusal's direct reclaim took 1 to 49 frames from the caches, so it never counted a reclaim without progress, and the runaway grew as its pages went to swap at about 2 MiB a second until the stall rule ended it. The first i686 run's round 1 went the same way, with the stall rule's kill 83 s in.
* This work sends to the OOM path the refused allocations of file, shared and device faults and of a kernel copy, which before gave SIGBUS or `EFAULT`, and runs the OOM path's retry with the interrupted code's interrupts on. The refusals in these runs were of anonymous user faults, which went to the OOM path before it too. Why round 2 swaps at 142 to 270 pages a second while the guests stay unanswered was not traced here.

## Left for others

* memory.high's reclaim holds, to 131 ms in run 10, and the suite's memory.high and memory.low failures: [#6616](https://github.com/toksaitov/rach2/issues/6616).
* Holds outside memory work that the samples found over 16 ms: virtio-gpu's notify of the host (`vp_notify`, 16 to 146 ms, an exit to QEMU each), `drm_gem_close`'s free, i915's `madvise` walking every address space (`paging_zap_device`), tty output to the serial console, ext2's writeback, and the writeback thread's 711 ms in `req_take` with the request pool's lock taken and interrupts off, whose cause was not traced.
* Rach2's spinlock has no paravirtual wait, as Linux's `kvm_wait` and `kvm_kick_cpu` give its queued spinlock: a waiter spins while the holder's processor does not run.

## Fixed on the way

* The suite's `window` witness had a limit of 14, and a full baseline and hold print 16 records in bursts and 22 in capacity, so a case that passed every assertion failed as an invalid report, as capacity-swap on i686 did in run 7. The limits are now 18 and 24.
* A waiter that took the big lock read the clock for its wait's length before it marked its hold. The clock's read takes `rtc_mono_lock` and may exit, and in run 11 it held a hold 13.6 ms ((d) above). The wait is now timed by the processor's counter where the counter agrees with the timer.
