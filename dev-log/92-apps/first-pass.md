# Reclaim's first pass in case 2

Task 6674. In run 1 of task 6669's soak ([stall-runaway.md](stall-runaway.md#the-head-with-queued-commands)), reclaim sent nothing out for some 12 s at the first shortage of case 2's load that makes progress, and the stall rule then killed one of its workers. The cause is task 6668's fault, [Case 1's hold of 8 s](stall-runaway.md#case-1s-hold-of-8-s): timer interrupts, on processor 0 above all, each ran past the next tick, so that the thread they interrupted, and those on that processor's queue, ran nothing; kswapd, which makes nearly all of reclaim's first pass, was among them, and so were direct reclaims that held the big lock. The soak's kernel, a2435c3fb, did not have task 6668's fix, f8b384c16 and 55264817f, which holds the timer off after three such interrupts in a row. On the milestone head 0423ce8fa with task 6663's queued commands, three runs of case 2 sent pages out in every second that free frames were under the min mark while the load that makes progress ran, and killed none of its workers. Forced, the fault kept reclaim from sending anything out for 28 s on the soak's kernel and ended in the soak's kill; on the head it cost one such second and killed nothing. No code changed in this task.

## The first pass

The load that makes progress writes 20,442 MiB once over 60 s in four workers, 1.25 times memory, and reads none of it back. Each page joins the inactive list's head with the accessed bit its fault set, so at the first shortage the list holds some 3.9 million pages that reclaim must look at once before any can go: the first look clears the bit and puts the page back at the head marked referenced, and the second, a whole turn of the list later, takes it (`shrink_inactive`, as Linux's folio_check_references keeps a page referenced once). Until that turn is done nothing goes out, however fast the disk.

[`first-pass/lruread.py`](first-pass/lruread.py) read the stall rule's state, the lists, the scans, kswapd's state and the swap writer's ring twice a second through QMP, in the guest of [`stall-runaway/ahci.sh`](stall-runaway/ahci.sh) with its disk's writes held to 60 MB/s and `ahci: port 0: NCQ, 8 commands at once`, case 2 alone by [`first-pass/case2.sh`](first-pass/case2.sh). The table gives, for the load that makes progress, the uptime of kswapd's first turn, of the first reading under the min mark and of the first reading with pages sent to swap (`pswpout`); the anonymous pages looked at between the first and the last; and the seconds the stall rule marked as having free frames under the min mark and nothing sent out (`stall_scant_at`). The rows at a1c348235, whose kernel has task 6668's fix and not 4b5155c77, ran on two builds of it with a9dfe44b1 merged, which differ in size; one of them may be loop s's counting kernel below.

| Kernel, run | kswapd from, s | Under min | Pages out | Looked at | Seconds with nothing out | Kill in the load |
|---|---|---|---|---|---|---|
| a2435c3fb, 1 | 227.1 | 227.6 | 234.9 | 3.90 M in 7.8 s | 6, 228.5 to 233.7 | none |
| a2435c3fb, 2 | 223.4 | 223.9 | 226.5 | 3.78 M in 3.1 s | 0 | none |
| a2435c3fb, 3 | 201.0 | 201.6 | 204.7 | 3.96 M in 3.6 s | 1, 203.5 | none |
| a2435c3fb, 4 | 389.8 | 391.3 | 393.4 | 3.95 M in 3.6 s | 1, 392.2 | none |
| a2435c3fb, 5 | 207.3 | 208.3 | 210.9 | 4.02 M in 3.6 s | 0 | none |
| a1c348235 + 6663, 1 | 413.2 | 413.7 | 414.7 | 2.45 M in 1.6 s | 0 | none |
| a1c348235 + 6663, 2 | 339.5 | 340.6 | 341.1 | 3.06 M in 1.6 s | 0 | none |
| 0423ce8fa + 6663, 1 | 307.0 | 308.6 | 308.6 | 3.69 M in 1.5 s | 0 | none |
| 0423ce8fa + 6663, 2 | 308.5 | 309.5 | 310.0 | 3.40 M in 1.5 s | 0 | none |
| 0423ce8fa + 6663, 3 | 284.1 | 285.7 | 286.2 | 3.82 M in 2.1 s | 0 | none |

* A pass with nothing in its way took 3.1 to 3.6 s on the soak's kernel and 1.5 to 2.1 s on the kernels with task 6668's fix. On the head the free count stays at the min mark, where the soak's kernel let root's faults take it to half the reserve (4b5155c77), so the head's pass runs before the count is under the mark, and task 6667's balance no longer asks the caches first in each batch.
* In run 1 on the soak's kernel no list was looked at from 229.7 to 233.8 s, a few hundred pages in all, while kswapd was in its turn and one or two direct reclaims had begun, the swap writer's ring empty: the stop of the soak's run 1, 4 s long. Ping's longest gap in it was 1.22 s. "What stopped reclaim" below gives the holds of the big lock in it.
* The stall load's own first pass, on the head, left one second with nothing out in each run, at 83.4, 66.1 and 58.0 s, and the rule killed the stall worker 36.4, 37.7 and 28.7 s after its touches began: case 2 passed in all three. At a1c348235 the case failed on the stall load alone, by no kill in run 1 and a kill 48.1 s in, past the case's 40 s, in run 2.

## What stopped reclaim

The stops came only on the soak's kernel, and each came with ticks running back to back, on processor 0 above all.

* In run 1, bkl/long recorded 25 holds of 16 ms or more from 229.7 to 233.8 s, which covered 3.60 s of its 4.1 s: 13 on processor 0, 2.78 s in all, and 12 on the other three. Every one ended at the `kirq_restore` that turns interrupts on, 15 of them under `rmap_referenced` (rmap.c:416) in a page fault's direct reclaim, each with 8 to 93 ms without a tick, where a tick is 4 ms; the longest was cat's 1.12 s on processor 0.
* In run 4, during the stall load, nothing was looked at, taken or written from 189 to 210 s, with 128 writes to swap under way; ping had no reply for 18.07 s from 192.2 s, bkl/long's longest hold was 17.98 s by systemd-timesyncd, and the kernel wrote `watchdog: BUG: soft lockup - CPU#0 stuck for 21s! [systemd-timesyn:102]`, its RIP in `kirq_restore` under `batch_flush` < `shrink_inactive` < `direct_reclaim` < `mem_oom_fault`. Earlier, from 86 to 89 s, kswapd's count of pages looked at did not move, and four snapshots a second apart by [`first-pass/snap.py`](first-pass/snap.py) found processor 0 each time in its tick's work (`ip_hold_idle_ticks`, `block_request_idle_ticks`, `psi_group_share`, `psi_groups_sample`) with the big lock held and the other three in `bkl_acquire`; kswapd was ready but on no processor in three of them, and in the fourth one of the three waiting for the lock.
* In the soak's run 1, the holds bkl/long recorded as reclaim came back, from 204.3 s, were kswapd's: seven to 208.8 s, six of them on processor 0, and five at one instruction, the `kirq_restore` under `rmap_referenced`, with 9 to 39 ms without a tick. From 191.3 s to then no reclaim took a frame, nothing was held 16 ms or more and ping answered; no snapshot was taken in that run, so its first 8.5 s show no more than that.

To make the trigger certain, [`first-pass/force.sh`](first-pass/force.sh) ran in the guest on kernels built with [`stall-runaway/tickdelay.patch`](stall-runaway/tickdelay.patch): once the stall load had ended it bound kswapd to processor 0, and when the load that makes progress brought MemFree under 1.2 GB it had processor 0's tick wait 5 ms in its handler for 20 s, so that each tick ended past the next, as the host's slow ticks did in task 6668's case 1. The soak's kernel was 2e44297c7 with a9dfe44b1 merged and the patch, the head 0423ce8fa with a9dfe44b1 merged and the patch.

* On the soak's kernel the delay ran from 150.95 s and free frames went under the min mark at 155.2 s. kswapd looked at nothing until the delay ended at 171 s, and direct reclaim alone looked at some 119,000 anonymous pages a second from 155.2 to 171.2 s, at which a pass of 3.9 million takes half a minute. A second later processor 0's ticks ran back to back with no delay, from 172.2 to 182.4 s, while no counter of reclaim moved: four snapshots found kswapd processor 0's thread with the big lock, and processor 0 in the tick's work, in `psi_groups_sample`'s walk of every thread and in `rtc_mono_held`, while the other three spun in `bkl_acquire`. bkl/long's longest hold was kswapd's 11.45 s on processor 0, at the `kirq_restore` under `rmap_referenced` as in the soak, and ping's longest gap 11.64 s. Pages went out from 183.5 s, 28 s after free frames went under the min mark, 24 of those seconds marked with nothing out, and at 185.72 s the rule killed a worker of the load that makes progress: `memory: oom: stall: full 90% over 10 s, held 20 s, 2214 pages of the working set read back, 8200 frames free, the min mark 20476`, where the soak's run 1 wrote `full 72% over 10 s, held 20 s, 4504 pages of the working set read back, 8311 frames free, the min mark 20476`.
* On the head the delay ran from 220.82 s and free frames went under the min mark at 224.5 s. kswapd ran on processor 0 between the timer's hold-offs and looked at 3.84 million anonymous pages from 224.0 to 229.1 s, a third of its pace without the delay, and pages went out from 229.1 s, with one second, 227.8 s, with nothing out. The load that makes progress lost no worker; ping's longest gap was 0.72 s and the longest hold kswapd's 0.52 s.

In the head's forced run case 2 failed on the stall load, before the delay began: the rule killed its worker at 175.73 s, 0.6 s before the touches began. From 155.8 s the rule's window held 131,800 to 133,500 pages sent out against 8,750 to 16,148 of the working set read back, under the 16 to 1 that `stall_progress` counts as progress, so its 20 s ran through the fill: the ratio of 9 to 11 that queued commands gave case 3 in task 6669's soak. The three runs of the proof below killed the stall worker 28.7 to 37.7 s after the touches began.

Loop s's counting kernel, not committed, which ran case 2 once at a1c348235 with a9dfe44b1 merged, found kswapd's waits for the swap writer (`swap_writeback_wait`) no part of a pass: 3 waits in the stall load's pass and none that ended without the writer's progress. Its output is not among the records below.

## Proof

Case 2 three times on the head 0423ce8fa with task 6663's a9dfe44b1 merged in, kernel SHA-256 e7c73c776dc3, on 20 December from 19:00 to 19:17 (UTC+6): `case2.sh` with `GDBPORT`, so that [`first-pass/stopwatch.py`](first-pass/stopwatch.py) would have taken snapshots of any stop of the load that makes progress. It took none. The milestone head since, fb5f6d2d5, differs from 0423ce8fa in the kernel only in `TCP_DEFER_ACCEPT` (`syscall_net.c`).

| Run | Case 2 | Load that makes progress | Ping, longest gap | SSH probes, failed, longest | Longest hold |
|---|---|---|---|---|---|
| 1 | PASS | deaths 0, least pages written in 5 s 19,013 | 0.65 s | 139, 0, 13.58 s | sleep 0.17 s |
| 2 | PASS | deaths 0, least 17,091 | 0.49 s | 139, 2, 10.20 s | systemd 0.23 s |
| 3 | PASS | deaths 0, least 19,542 | 0.51 s | 127, 0, 20.38 s | sshd 0.57 s |

## Running

From a worktree on the testing host, after `make ARCH=x86_64 rach2 nix-init`, `dryrun.sh build` and `ahci.sh disk` as [stall-runaway.md](stall-runaway.md) says, with `ahci.sh hold` up under etude-launch:

    GDBPORT=16674 sh dev-log/92-apps/first-pass/case2.sh NAME

`KDIR` names a directory with another kernel and its kernel.debug, and `FORCE="5000 20 1"` runs the forcing load on a kernel built with `tickdelay.patch`. The records of these runs, a directory each with `lru.log`, the run's files, `serial.log`, `bkl-long.log`, the kernel.debug and the snapshots, are in /var/tmp/6674 on the testing host: old-1 to old-5 on the soak's kernel, which is in /var/tmp/6669/kernel-a2435c3fb; base-1 and base-2 at a1c348235; force-old-2 and force-new-1, whose kernels are `kernels/old-tick` and `kernels/new-tick`; proof-1 to proof-3. force-old-1 was a first try of the force on the soak's kernel that this record does not use.
