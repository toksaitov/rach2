# Case 3's runaway past the stall rule, in QEMU

On the LENOVO's rerun of the memory list's acceptance (task 6628), at 44e0f22a8be7, each round of case 3 filled the 16 GiB swap partition and died by `no progress` after about 7 minutes, with no stall-rule line, and SSH answered nothing in that time. Before task 6646's changes the rule ended the same runaway 50 s in, and Debian's oomd 58 to 61 s in. Task 6658 reproduced this in QEMU and runs task 6657's fix there.

## The guest

[`stall-runaway/ahci.sh`](stall-runaway/ahci.sh) boots the dry run's system ([memaccept-trial.md](memaccept-trial.md)) with the LENOVO's disk: the system disk on AHCI, its second partition a swap area of 16 GiB labelled swap, which the kernel encrypts with XTS-AES-256 and takes at priority 10, and zswap lz4 at 20%. The guest has 16 GiB and 4 processors under KVM on the testing host, and `trial.sh settings` gives it the list's settings. `trial.sh run -x rdp -c 2,3 -s 6` runs cases 2 then 3 in one boot, as the LENOVO's rerun ran them after case 1, with ping and SSH from the namespace's tap.

[`stall-hang/qmpread.py`](stall-hang/qmpread.py) reads the rule's state through QMP twice a second, and the rule's last window of 10 readings: the pages sent to swap and zswap (`win_out`) and the working set read back (`win_back`), whose ratio `stall_progress` judges.

## At the head

The milestone head 748de035d, on 20 December from 12:25 (UTC+6), the kernel's SHA-256 051b1a3d1f23:

| Case | Result | SSH probes, failed, longest |
|---|---|---|
| 2 stall | killed by stall 84.1 s after the touches began, 3953372 kib resident and 2148784 kib swapped, as on the LENOVO; the load that makes progress had no death | 72, 0, 73.22 s |
| 3 exhaust | each round's runaway killed by `out of memory` with 16.6 GB swapped, 155.7, 136.5 and 132.5 s in; no stall line | 21, 14, 145.34 s |

The rule's state in case 3:

| Round | Holds | From 26 s in to the kill: readings, full pressure | Window's ratio of 16 or more | Progress by the rule's whole test |
|---|---|---|---|---|
| 1 | 13.3 to 18.4 s | 254, 70 to 89% | 253, 40 to 68 pages out per page read back | 253 |
| 2 | 0.3 to 4.4, 10.5 to 20.2 and 135.5 s to the kill | 216, 87 to 96% | 216, 38 to 77 | 213 |
| 3 | 0.3 to 7.5, 9.5 to 19.8 and 115.0 to 129.9 s | 208, 71 to 96% | 208, 38 to 67 | 179 |

* From 26 s into each round, every reading had the rule's full pressure over 50%, a tick that found memory short in every second, with the free count at 8,200 to 16,400 frames under the min mark, and the working set read back in every second. The rule's own signs held throughout.
* The window of 10 s had the runaway's fresh pages sent to swap at about 27,000 a second, 38 to 77 times what was read back, where `stall_progress` needs 16. A window of progress also needs 10 s since the last second that found the free count under the min mark with nothing sent out, a scant second. So the rule's time started again at every reading but those within 10 s of a scant second.
* Scant seconds came in each round's first 11 s, before the runaway's writes began, and again as the swap filled: in round 3 at 114.5 to 119.7 s, in round 2 at 135.2 s, at the kill. Each hold that they allowed ended 10 s after the last of them, at most 14.9 s after it began, short of the rule's 20 s.
* bkl/long's longest hold was kswapd0's, 4.75 s, in `shrink_inactive` under `kswapd_main`'s reclaim. Ping's longest gap was 4.79 s.

## Task 6657's fix

Task 6657 closed on the swap writer's fix, one write of up to 256 slots, 1 MiB, and left the stall rule as it was. Its commit before the rebase, 5281cea07, ran cases 2 then 3 twice from 13:21 (UTC+6), the kernel's SHA-256 8b5c85ad38eb; the milestone head 9a4e3922d, which holds it, ran them three times from 13:44, the kernel's SHA-256 1dace2c65539. Each run was a fresh boot of the same guest.

| Kernel, run | Case 2: a kill, the slowest worker's pages in 5 s | Case 2, SSH probes, failed, longest | Case 3: each round's kill, s after it began | Case 3, SSH probes, failed, longest | Case 3, PSI full |
|---|---|---|---|---|---|
| 748de035d | stall, 673 | 72, 0, 73.22 s | out of memory 155.7, 136.5, 132.5 | 21, 14, 145.34 s | 301.6 s |
| 5281cea07, 1 | none, 8,335 | 76, 0, 46.62 s | no progress 80.0, no progress 80.6, out of memory 75.9 | 34, 14, 69.85 s | 163.6 s |
| 5281cea07, 2 | none, 10,869 | 80, 3, 10.02 s | out of memory 70.5, no progress 74.0, out of memory 76.0 | 38, 18, 11.39 s | 155.3 s |
| 9a4e3922d, 1 | none, 8,461 | 79, 2, 33.87 s | no progress 72.7, out of memory 72.2, out of memory 72.7 | 38, 18, 10.02 s | 153.4 s |
| 9a4e3922d, 2 | none, 8,929 | 80, 4, 10.02 s | out of memory 69.1, out of memory 73.2, no progress 74.7 | 36, 18, 10.02 s | 157.3 s |
| 9a4e3922d, 3 | none, 11,705 | 81, 3, 10.02 s | no progress 71.8, out of memory 72.0, no progress 75.7 | 38, 18, 10.02 s | 145.8 s |

* With the faster writer each round of case 3 filled the swap and ended in 69 to 81 s, half the time at 748de035d, each by `no progress` or `out of memory` with the runaway alone killed. The rule read as before: full pressure over 50% from about 26 s into each round, and no hold longer than 10.7 s.
* Case 2 now kills nothing, as Debian's case 2 killed nothing: the fill ends sooner, and through the touches the rule's full pressure stays under 50%.
* Ping's longest gap in case 3 was 0.21 to 2.38 s.

## Long holds of the big lock

* 9a4e3922d, run 1, case 2: the writeback thread held the big lock 8.73 s from about 95.4 s of uptime, in `dshare_span_match` (filemap.c:832) < `walk_where` (paging.c:6061) < `paging_wrprotect_where` < `dshare_write_word` < `dshare_pass` < `dshare_sync` < `filemap_sync_all` < `flusher_main` (writeback.c:183), and the guest answered no ping from 95.03 to 103.77 s. Task 6666 takes it. Neither 748de035d nor 5281cea07 had a hold of the writeback thread over 26 ms, nor runs 2 and 3 at 9a4e3922d one over 1.93 s.
* 9a4e3922d, run 2, after case 3, at 452 to 458 s of uptime: dhcpcd 2.07 s, the writeback thread 1.93 s with its sample in `schedule` under `wq_wait_event_idle`, kueventd 1.12 s. Ping's gaps there were under 2.4 s.

## Case 1

Case 1 ran once at 9a4e3922d, 14:16 to 14:46 (UTC+6), with task 6650's stand-ins for the LENOVO's programs: `trial.sh run -x rdp -c 1 -u -`, the loads alone, beside [gcstorm](unity-segv/gcstorm.c) as `test` (uid 1099, oom_score_adj 0) with 24 workers, 4 GiB anonymous and a 2 GiB file, `gcstorm /data/t 2400 24 4096 2048`, and a cold tmpfs of 3300 MiB at /run/cold holding 1536 MiB from /dev/urandom and 1152 MiB more of it in base64.

* On the machine it passed: no kill, swap in use at most 270,048 kB, PSI some 13.3 s and full 0.9 s over 1804 s, the cycler swept 4 GiB 100,710 times, the tmpfs read back with 0 bad pages, and gcstorm found 0 wrong values in 1840 s.
* From outside it failed: ping had no reply from 1239.60 to 1247.79 s of uptime, and of 894 SSH probes the one that began at 1237.37 s timed out at 10.03 s.
* In that gap gcstorm's thread 818 held the big lock 8.0 s from about 1240.2 s, with its sample in `kirq_restore` (kirq.c:45) < `schedule` (sched.c:2464) < `sys_rt_sigsuspend` (syscall_proc.c:6514); the host's steal in it was 162 us and its longest time without a tick 83 ms. No other hold from 1236 s on was over 0.29 s. The rule's reader found the free count at 98,904 frames at every reading from 1240.2 to 1247.4 s, with full pressure at 0%, while the tick count went on. [Case 1's hold of 8 s](#case-1s-hold-of-8-s) gives its cause and fix.

## Case 1's hold of 8 s

Task 6668. From the moment gcstorm's thread turned interrupts on, each timer interrupt on its processor ran past the next tick, which then came before the thread ran another instruction, for 8 s.

* The thread had come back from the switch in `rt_sigsuspend`, retaken the lock, and reached the `kirq_restore` at the end of `schedule` (sched.c:2464), which turns interrupts on. The lock's sampler found it at that instruction, kirq.c:45, in 375 of the 516 samples of its read. `apic_hr_entry` arms the timer for the next tick at most 4 ms after an interrupt's entry, before the handlers run, so handlers that take longer have the next interrupt raised before their `iret`, and it comes at once, at the instruction the first interrupted. While the ticks took longer than 4 ms the thread ran nothing, and the three other processors waited for the lock, with ping, SSH and the rule's reader behind them.
* The ticks were slow because the host took the processor during them. Four runs of gcstorm in this guest at 9a4e3922d, two of them with case 1's loads, on a kernel that also timed each interrupt's entry and return (not committed), held the lock up to 0.4 s at instructions that turn interrupts on. In each such hold the tick before the sample had taken nearly all the time since it began, 59.6 of 59.8 ms in one, and the next tick entered at the same instruction within 0.1 ms. The time fell in whichever part of the tick was running, the clock 52.9 ms, the i915 part 42.9, netlink 50.4, the load average 49.8, accounting 49.0, where a whole tick takes some 130 us, and the guest's steal time stayed near 0. The testing host is WSL2: Hyper-V takes the processor from this KVM guest without KVM's steal time showing it.
* The fix follows Linux's `hrtimer_interrupt`, which runs its expired timers at most three times when it finds the next expiry already past, and then holds its device off for as long as the interrupt took, at most 100 ms (kernel/time/hrtimer.c:1891-1937, 6.12.115). `apic_hr_leave`, which the router calls after a timer interrupt's handlers, counts the timer interrupts in a row that end past the next expiry, and at the third holds the timer off for as long as the three took, at most 100 ms, and times asked meanwhile do not program it earlier. The interrupt the device raised before the hold-off is still pending, since reprogramming does not withdraw it, and `apic_hr_entry` serves nothing at it. The fix's first form lacked that, and its hold-off ended at once. The timer's host test checks both (`hr_late_rows`, `hr_late_cap_rows`).

Stopping QEMU's thread of processor 0 from the host by ptrace, for 0.5 to 20 ms after each 20 to 100 us it ran, did not force the fault: it either stopped the processor outright, with no tick for 8 to 30 s and holds of 10 to 30 s on either kernel, or let each tick end within its window, with holds at `schedule`'s end of at most 263 ms on either kernel. The tick itself has to be slow. [`stall-runaway/tickdelay.patch`](stall-runaway/tickdelay.patch), for tests only, lets a write of `d US SECONDS` to bkl/long make processor 0's tick wait US us in its handler for SECONDS. [`stall-runaway/tickstall.sh`](stall-runaway/tickstall.sh) boots os-real in QEMU with such a kernel, 4 processors and 6 GiB, pings it five times a second from a tap, drains bkl/long every second and runs a load; from 40 s on the guest has its tick wait 5 ms for 30 s, four times 50 s apart, later when a stall holds up the guest's own timer. The load is gcstorm, `gcstorm /data/t 240 24 1024 512`, on x86-64 and eight loops of `cat /proc/uptime` on i686. The kernels hold 12aa68c3a's code, with or without the fix, and the patch. Each run took 240 s, from 17:25 to 17:40 (UTC+6).

| Kernel | Bursts | Bursts without ping | Ping, longest gap | Longest hold | Holds over 16 ms at `schedule`'s end, longest |
|---|---|---|---|---|---|
| x86-64, without the fix | 4 | 2, 30.08 s each | 30.08 s | gcstorm 30.03 s, in a page fault | 31, 307 ms |
| x86-64, the first form | 4 | 4, 30.02 to 30.11 s | 30.11 s | gcstorm 30.00 s, in each burst | 24, 157 ms |
| x86-64, the fix | 4 | 0 | 0.28 s | gcstorm 132 ms on processor 2, all of it without a tick | 15, 36 ms |
| i686, without the fix | 3 | 3, 30.02 to 30.09 s | 30.09 s | busybox 30.00 s, in a page fault, in each burst | none recorded |
| i686, the fix | 4 | 0 | 0.69 s | dropbear 656 ms, 420 ms of it the host's steal | 24, 309 ms |

* Each of the nine holds of 30 s was on processor 0, at the instruction after `kirq_restore`'s `popf`, as in case 1, with ticks at most 181 ms apart; six were in page faults, none in `schedule`.
* With the fix, the longest hold at `schedule`'s end was on x86-64 36 ms, 29.5 ms of it without a tick, and on i686 309 ms, 307 ms of it without a tick, the host's pauses. Of the 39 there over 16 ms, three were longer than their longest time without a tick by more than 16 ms.

Without the force, `GC=1 LOADS=2048,4096 WARM=10000 tickstall.sh i2 KERNEL PORT 600` ran case 1's loads beside gcstorm on x86-64, and `ARCH=i686 GC=0` the loads alone on i686, on the fix's kernels without the patch, side by side from 17:37 to 17:50 (UTC+6). In 6 GiB the loads brought MemAvailable to 0, with full pressure 34.7 s on x86-64 and 205.8 s on i686.

* Ping's longest gap was 0.67 s on x86-64 and 0.64 s on i686.
* `schedule`'s end held the lock over 16 ms 53 times on x86-64, the longest 195 ms, 111 ms of it without a tick, and 34 times on i686, the longest 188 ms, 114 ms of it the host's steal. Holds anywhere went up to 223 ms without a tick. The traced runs without the fix held there up to 122 ms. So the task's mark, no hold over 16 ms at that place, is not met in this guest on this host with or without the fix: a hold that the host stops lasts as long as the host's pause, which no change in the kernel shortens. What the fix removes is the hold of seconds.
* SSH probes took up to 21.40 s on x86-64 and 20.15 s on i686, at the same moments in both guests, while ping answered.

## SSH through case 3's fill

In this guest no SSH probe that began from 6.4 to 23.5 s into a round of case 3, or later in it, answered before the round's kill, on every kernel and in every round here: each timed out at 10 s in the banner exchange, or, at 748de035d and once at 5281cea07, answered only after the kill, up to 145.34 s after it began. Ping answered, with gaps of at most 4.79 s. Loop m's guest, os-real, answered SSH through the same fill but for one probe of 11.24 s (task 6657). An outage of the whole fill hides any one slow probe, so these runs cannot say whether that probe comes again; they show why this guest's SSH stops.

Of the probes over 3 s at 9a4e3922d, in the three runs of cases 2 and 3 and in case 1:

| Where | Probes | The guest |
|---|---|---|
| Case 3, each round from 6.5 to 8.2 s in until its kill | 54 failed at 10 s; 8 at the kill, of 4.0 to 8.5 s; 1 of 9.34 s 5.7 s after the case's end | the fill; after the case, not traced |
| Case 2's fill, its first 30 s and from 170 s to its end | 8 failed; 5 of 6.1 to 33.9 s | the fill |
| Case 2, run 1, at 93.2 and 103.3 s of uptime | 10.04 s, failed, and 3.86 s | the writeback thread's hold of 8.73 s |
| Case 2, run 2, at 74.9 s | 5.47 s | free 123,000 frames, by the high mark; full 20 to 29%; sshd's holds under 95 ms; not traced |
| Case 1, at 487.7 s | 5.42 s | free 84,000 frames; full 0%; nothing sent out; holds under 0.7 s; not traced |
| Case 1, at 1237.4 s | 10.03 s, failed | gcstorm's hold of 8.0 s |

Three traced runs of case 3, one round each at 9a4e3922d from 14:49 (UTC+6), found where sshd waits. QMP's `gdbserver tcp:127.0.0.1:1234` started QEMU's gdb stub, and [`stall-runaway/threads.py`](stall-runaway/threads.py) took snapshots of every thread through it: its state, the waits for the disk it has finished and, for sshd's threads and those asleep without a signal's end, the kernel's calls it waits in. Trace 1 took nine snapshots 10 s apart, whose stops of the guest stretched its round to 125.6 s and a stall kill; trace 2 nine, each stopping the guest 0.3 to 0.7 s; trace 3 four, 5, 35, 65 and 96 s into the round, with [`stall-runaway/ds.py`](stall-runaway/ds.py) in the guest logging the disk's and reclaim's counters twice a second, though under the fill it missed readings for up to 13 s. In trace 2 the probes from 11.9 s into the round to its kill at 115.9 s failed, and in trace 3 those from 16.2 s to its kill at 90.1 s.

* In every snapshot taken in the outage, an sshd-session or sshd-auth of the probes then running, and in some the sshd listener, slept in a page fault on a file: on the file's node lock, which `filemap_disk_page` holds across the disk read (filemap.c:1277 to 1330) and `filemap_around_disk` takes to map the pages around a fault (filemap.c:1410), or in the read itself, in `req_wait`. Beside them systemd, systemd-journald, python3.14, loginctl and labwc slept the same way. In trace 2 the sshd-session 1172, first seen 20.7 s into the round, slept so at 20.7, 30.8 and 40.9 s and was in poll at 51.0 s, where the probe allows 10 s for the banner. No snapshot found an sshd thread waiting for a free frame; the console's sample of the reserve's refusals (`vm: user page: refused`, ten lines a burst) named other processes, the greeter's python3.14 most often.
* The disk answered quickly, and the reads waited mostly behind other reads. From 12 to 78 s into trace 3's round, the data partition, disk0p1, which holds /nix/store, took 3,014 to 5,706 reads a second, 67 to 139 MB a second, at 0.55 to 0.85 ms each, with up to 8 requests in flight, the block layer's share for the device; the swap partition took 400 to 886 writes a second at 0.46 to 0.76 ms. The AHCI port runs one command at a time from its queue, oldest first.
* What the disk read was the caches, again and again. Cached fell from 302 MB before the round to 4.4 MB 12 s in, and Buffers to 12 kB, and both stayed there at every reading to 65 s in, after which the logger missed readings for 12 s; file pages refaulted at 364 to 915 a second, each refault activated. A running sshd-session maps 21 files, 15.5 MiB in all, libcrypto.so.3 7.4 MiB of it. One new sshd-session in trace 3, started between the snapshots at 5 and 35 s, had finished 5,888 waits for the disk by the second, more than the 3,964 pages of those files, so it read again what reclaim had taken from the page cache and the buffer cache. All threads together finished 2,000 to 4,800 waits a second, about a sixth of them ds.py's own python3.
* The cause is how reclaim chooses its pages. Each round asks the buffer cache, the file cache and the disk page cache for every frame it wants before any other shrinker (`sources_round`, pressure.c:617), and then `lru_shrink` (lru.c:923 to 934) asks the file lists for `want * (200 - swappiness) / 200` of the rest, half of it at the trial's vm.swappiness of 100, and the file lists again for whatever the anonymous lists did not give. Neither step looks at how few file pages are left or how fast they refault. While the runaway sent 40,000 to 80,000 pages a second to swap and zswap, the caches and the file lists gave up all but 4.4 MB. Linux keeps the buffer and page caches on the file lists; its `get_scan_count` weighs the file lists against the anonymous ones by the cost of each kind's refaults and rotations (`lru_note_cost`), so that a cache that refaults moves reclaim to the anonymous pages, and `prepare_scan_control` scans the anonymous pages alone while the file and free pages together are under the high marks (`file_is_tiny`). Task 6667 takes it.

The records are in /var/tmp/6658 on the testing host: each run's files, the reader's `rule.log` and the guest's console, `serial.log`; the traces' snapshots in `threads.log`, and trace 3's counters in `counters.log`.

## Task 6667's balance

Task 6667 divides each batch of reclaim between the file pages, the caches among them, and the anonymous pages as Linux's `get_scan_count` does (`lru_file_share`, lru.c): by each kind's cost of refaults and rotations (`lru_note_cost`), with `file_is_tiny` and `cache_trim_mode`. Its second commit divides the file side's share among the buffer cache, the file page cache, the disk page cache and the file lists by their sizes, and carries what comes to less than a frame to the next batch (`sources_round`, pressure.c). The runs below were of its commits before the rebase, c138cced0 and 9731099c8, which the milestone branch has as 4a7c83fd9 and 2faca1d67; each was a fresh boot of the guest on 20 December from 15:43 (UTC+6), with ds.py logging the counters.

| Kernel | Case | SSH probes, failed, longest | Cached and Buffers | File refaults |
|---|---|---|---|---|
| c138cced0, the balance alone | 3 | 90, 2, 28.28 s | 306 MB and 85 MB before the fill; 4.4 MB and at most 1.8 MB from 10 s into each round to its kill | 122,541 over 406 s, about 500 a second |
| 9731099c8, the share divided by size | 3 | 86, 0, 7.16 s | 301 MB and 71 MB before; in round 1, 54 to 156 MB and 22 to 53 MB until its last 5 s; rounds 2 and 3 began with about 47 MB, which fell to 6 MB | 48,152 over 173 s; 2,434 in round 1 until its last 5 s |
| 9731099c8 | 2 | 90, 0, 9.69 s | not kept | 63,426 over 191 s |
| 9731099c8 | 1 | 884, 2, 11.62 s | 3.1 to 5.6 GB with both tmpfs and 1.0 GB through the case | 27,836 over 1812 s |

* At c138cced0 Cached fell by 247 MB and Buffers by 85 MB, to 0, in the 5 s in which the free count passed the high mark, with 61 pages sent to swap, as `cache_trim_mode` asks while nothing refaults; the buffer cache is asked first. From then on each batch of 32 asked the file side for a frame at least, since the share was rounded up, some 1,000 a second at the 33,000 frames a second that reclaim gave, whatever the caches held. Two probes timed out early in round 2, and in round 1 the probes from 40 s in took up to 28.28 s.
* At 9731099c8 each cache gives frames in proportion to its size, so a cache that shrinks gives fewer, and keeps the pages read again within the time the lists take to turn. Each round's runaway alone was killed: `out of memory` 62.3 and 59.2 s in and `no progress` 49.4 s in, against 69 to 81 s at 9a4e3922d. PSI full was 132.8 s over 173 s. The probe of 7.16 s and ping's longest gap, 6.87 s, came 26 s into round 1, in a hold of the big lock by memload of 5.88 s at 93 to 99 s of uptime, all 326 of whose samples were in `kirq_restore` (kirq.c:45) < `balance_unlocked` (paging.c:1504) < `vm_resolve_in` < `fault_resolve`; the logger missed its readings and pswpout stood still then.
* Case 2 killed nothing, as at 9a4e3922d, so the run reads FAIL on the machine. The slowest worker touched 16,285 pages in 5 s, against 8,461 to 11,705 at 9a4e3922d; ping's longest gap was 3.28 s.
* Case 1 ran with the stand-ins of the section above. On the machine it passed: no kill, swap in use at most 1,360,860 kB, PSI some 3.2 s and full 0.3 s over 1812 s, no direct reclaim, the cycler swept 4 GiB 98,891 times, the tmpfs read back with 0 bad pages, and gcstorm found 0 wrong values in 2400 s. From outside it failed by ping's gap of 13.58 s and two probes. Three holds of the big lock, each sampled in `kirq_restore` outside reclaim, made the gaps of over 6 s: gcstorm 13.39 s to 1338.9 s of uptime, in `page_fault` (paging.c:3945), over the gap of 13.58 s and the probe that failed 1255.4 s into the case; python3.14 10.27 s to 620.2 s, in `fd_teardown` (syscall_fs.c:7802) < `sys_close`, over the gap of 10.31 s and the probe of 11.62 s; gcstorm 6.50 s to 1649.0 s, in `isr_leave`, over the gap of 6.57 s. These are holds of task 6668's kind, with no memory pressure. The other probe that failed began 1807.7 s in, as the loads ended: the logger missed its readings from 1878.2 to 1892.4 s of uptime while ping answered, the free count stood at 430 MB and pswpout stood still until the cycler's 4 GiB came back at 1892.4 s, and the holds of 16 ms or more in that time came to 3.48 s.

## The head with queued commands

Task 6669 ran the cases at a2435c3fb, the milestone head 2e44297c7 with task 6663's queued AHCI commands (a9dfe44b1) merged in, on 20 December from 16:50 (UTC+6); the kernel's SHA-256 is cf8352c4e375, and it and its kernel.debug are in /var/tmp/6669/kernel-a2435c3fb on the testing host. Task 6667's balance and task 6668's fix, f8b384c16 and 55264817f, reached the milestone branch after these runs and are not in this kernel. The guest is this record's, its disk's writes held to 60 MB/s by QEMU's throttling, as task 6665's guest holds them near the LENOVO's 58 MB/s: `WRITE_BPS=60000000 sh stall-runaway/ahci.sh up`. Reads are not held. The driver took `ahci: port 0: NCQ, 8 commands at once`. Cases 2 then 3 ran three times, each run a fresh boot, and case 1 once beside them with the stand-ins of "Case 1" above. A control of each ran with `WORDS=rach2.noncq`, one command at a time. In the two controls the rule's reader started late, since two calls of ahci.sh at once read each other's half-written copies (now written aside and renamed), so their uptimes come from its later readings and may be a few seconds off.

Each column counts over the case's time: the SSH probes, those that failed, those over 3 s or failed, and the longest; ping's gaps over 1 s and the longest; bkl/long's holds of 16 ms or more and the longest. The rows at 9a4e3922d are task 6658's runs above, on the same guest with the disk not held.

| Kernel, run | Case 2: kills | SSH | Ping | Holds |
|---|---|---|---|---|
| 9a4e3922d, 1 | none | 79, 2, 5, 33.87 s | 4, 8.74 s | 33, writeback 8.73 s |
| 9a4e3922d, 2 | none | 80, 4, 6, 10.02 s | 1, 1.46 s | 36, memload 1.44 s |
| 9a4e3922d, 3 | none | 81, 3, 5, 10.02 s | 0, 0.22 s | 20, sshd-session 0.10 s |
| a2435c3fb, 1 | stall: the stall worker 2.6 s before the touches began; a worker of the load that makes progress at 215.1 s of uptime | 70, 7, 8, 10.14 s | 5, 1.52 s | 85, memload 1.29 s |
| a2435c3fb, 2 | stall: the stall worker 1.2 s before the touches began | 58, 12, 14, 10.56 s | 1, 3.08 s | 45, gmain 2.99 s |
| a2435c3fb, 3 | stall: the stall worker 89.8 s after the touches began | 99, 6, 8, 123.37 s | 3, 5.11 s | 120, memload 4.96 s |
| a2435c3fb, `rach2.noncq` | none | 103, 4, 6, 158.64 s | 11, 7.96 s | 132, sleep 7.86 s |

| Kernel, run | Case 3: each round's kill, s after it began | SSH | Ping | Holds |
|---|---|---|---|---|
| 9a4e3922d, 1 | no progress 72.7, out of memory 72.2, out of memory 72.7 | 38, 18, 21, 10.02 s | 0, 0.25 s | 13, memload 0.14 s |
| 9a4e3922d, 2 | out of memory 69.1, out of memory 73.2, no progress 74.7 | 36, 18, 21, 10.02 s | 3, 2.38 s | 38, dhcpcd 2.07 s |
| 9a4e3922d, 3 | no progress 71.8, out of memory 72.0, no progress 75.7 | 38, 18, 21, 10.02 s | 0, 0.21 s | 8, memload 0.04 s |
| a2435c3fb, 1 | stall 42.6, 66.4, 36.6 | 35, 6, 9, 27.02 s | 2, 10.56 s | 35, kswapd0 10.46 s |
| a2435c3fb, 2 | stall 34.6, 31.1, 33.1 | 26, 6, 9, 10.02 s | 0, 0.21 s | 3, memload 0.03 s |
| a2435c3fb, 3 | stall 35.3, 36.1, 35.6 | 29, 6, 9, 10.02 s | 0, 0.25 s | 20, gmain 0.05 s |
| a2435c3fb, `rach2.noncq` | out of memory 349.3, 348.4, 309.5 | 271, 261, 262, 12.13 s | 31, 11.04 s | 136, memload 10.96 s |

* With queued commands every round of case 3 ended by the stall rule with 1.0 to 1.9 GiB swapped, the runaway alone killed; with one command at a time at the same rate each ran to the full 16.6 GB of swap, as on the LENOVO at 58 MB/s, whose rounds took 224.7 to 283.6 s. The rule's window says why: with queued commands it held about 125,000 pages sent out against 11,000 to 14,000 of the working set read back, a ratio of 9 to 11, under the 16 that `stall_progress` counts as progress, so the rule's 20 s ran out; with one command at a time 122,212 against 1,221, a ratio of 100, so its time started again at every reading. SSH failed through each round as "SSH through case 3's fill" describes (task 6667), 6 probes a case with the short rounds and 261 of 271 with the long ones.
* Case 2 failed its verdict on every boot, with queued commands by a kill before the touches, after 89.8 s, or of the load that makes progress, and with one command at a time, as at 9a4e3922d, by no kill.
* In run 1's case 2, from 195.8 to 208.1 s of uptime, the rule's window had 0 to 6 pages sent out while free frames sat under the min mark and every user page was refused at the reserve; ping answered and no hold passed 200 ms. Pages went out again from 209.1 s, and at 215.1 s the rule killed a worker of the load that makes progress. [first-pass.md](first-pass.md) gives the cause, task 6668's slow ticks, which the head with its fix and queued commands no longer showed in case 2.
* kswapd0 held the big lock 10.46 s in run 1's case 3, from 303.54 to 314.00 s of uptime, in `shrink_inactive` (lru.c:811) under `lru_shrink`'s first call, on the file lists, from `kswapd_main`; all 309 of its samples in that reading are at one instruction, and its processor went up to 163 ms without a tick. Ping had no reply from 303.03 to 313.48 s. In run 2's case 2 gmain held it 2.99 s in a fault's direct reclaim in `take_tail` < `shrink_inactive`, while ping had no reply from 117.63 to 120.73 s. Task 6673 takes both, to be tried first on task 6668's fix.
* In run 3's case 2 dhcpcd held the big lock 2.17 s from 180.32 s in a refused fault, 104 samples at `fault_oom`'s `arch_irq_enable` (paging.c:3839), and from 178.94 to 189.56 s ping had replies only at 182.0 and 187.1 s, while it and four holds sampled in `schedule` ran one after another: .gnome-keyring-, dhcpcd and memload, 0.48, 0.67 and 4.96 s in `reclaim_throttle`, and swapwrite 2.19 s in `req_done`. The first is task 6665's; the rest, with kueventd's 2.50 s in `wq_wait_event_idle` in run 1 just after kswapd0's hold, are task 6668's.
* In the control's case 3 the runaway's exit held the big lock 10.96 s in `free_user_pages` < `mm_put` < `proc_exit_cleanup`, with 16.6 GB swapped, and the host's steal in it was 0.83 s (task 6665).
* In every run each hold of 1 s or more on processor 0 had ticks 52 to 163 ms apart, where the tick is 4 ms, and under 1 ms of the host's steal but for the control's 10.96 s: the slow ticks of [Case 1's hold of 8 s](#case-1s-hold-of-8-s).

Case 1 ran with gcstorm and the cold tmpfs, `trial.sh run -x rdp -c 1 -u -`, once with queued commands from 16:52 (UTC+6), while runs 1 to 3 of cases 2 and 3 ran on the host, and once with `rach2.noncq` from 17:41, with the control of cases 2 and 3 beside it for its first 4 minutes only.

| Kernel, run | On the machine | SSH | Ping | Holds |
|---|---|---|---|---|
| 9a4e3922d | passed: swap at most 270,048 kB, PSI full 0.9 s, 100,710 sweeps of the cycler, gcstorm 0 wrong | 894, 1, 2, 10.03 s | 2, 8.19 s | 119, gcstorm 8.00 s |
| a2435c3fb | passed: swap at most 280,188 kB, PSI full 0.6 s, 73,592 sweeps, gcstorm 0 wrong in 2400 s | 870, 1, 10, 24.08 s | 23, 9.12 s | 615, sleep 9.11 s |
| a2435c3fb, `rach2.noncq` | passed: swap at most 266,000 kB, PSI full 0.9 s, 76,107 sweeps, gcstorm 0 wrong in 2400 s | 892, 2, 8, 11.41 s | 3, 11.79 s | 943, sleep 11.76 s |

* Each long gap of ping came with a hold of the same length: with queued commands, sleep's 9.11 s in its exit (`rmap_remove` < `free_user_pages` < `mm_put` < `proc_exit_cleanup`) and a gap of 9.12 s, gcstorm's 8.60 s in `schedule` < `sys_rt_sigsuspend`, the stack of "Case 1" above, and a gap of 8.71 s; with one command at a time, sleep's 11.76 s sampled at a call's entry and a gap of 11.79 s, sh's 7.97 s in `spin_lock_irqsave` < `walk_check_ok` (vfs.c:1388) and a gap of 8.06 s. Other holds over 4 s with queued commands: gmain 4.87 s in `poll_fd`, sshd 4.51 s in `fork_copy_page`, and systemd 4.50 s in `kmalloc` under bpf's `prog_install` on processor 2, which had no tick for all of it.
* With queued commands, 125 s after the case's end: `watchdog: BUG: soft lockup - CPU#0 stuck for 24s! [kueventd:5]`, its RIP in `kirq_restore` under `schedule` < `wq_wait_event_idle`. The control had none.
* A hold's times are the kernel's count of processor cycles, and those of ping and SSH here come from the rule reader's tick count, which kept pace with the host's clock in every run. The two differ by an amount fixed through each boot, which the matched holds and gaps above measure: 1.3 s with queued commands and 9.0 s in the control, and under 0.6 s in the runs of cases 2 and 3.
* One run of each, on a host shared differently, cannot say whether queued commands make the gaps more frequent. The holds on processor 0 and the soft lockup are of task 6668's kind. Three holds elsewhere, all with queued commands, had no tick in nearly all their time and under 0.1 ms of steal: systemd's 4.50 s and sh's 2.13 s on processor 2 and gcstorm's 2.05 s on processor 3, the host's pauses as the i686 section below reads them.

The records are in /var/tmp/6669 on the testing host, a directory a run: c23-1, c23-2, c23-3 and c23-noncq for cases 2 and 3, c1 and c1-noncq for case 1, each with the run's files, `rule.log`, `serial.log` and `bkl-long.log`, and for case 1 `prep.log` and `after.log` with gcstorm's start and end.

## The head with queued commands, i686

Task 6671 ran #6669's soak on i686, beside loop d's x86-64 runs: the milestone head 35d04cecd with task 6663's queued commands, a9dfe44b1, merged in, 2f216036d, the kernel's SHA-256 6c23a6705f72, on 20 December from 17:13 to 17:47 (UTC+6). Task 6667's balance reached the milestone branch after these runs and is not in this kernel.

[`stall-runaway/i686.sh`](stall-runaway/i686.sh) gives task 6650's guest as i686 takes it. The dry run's system has no i686 build, so the guest is os-real's image, with 3583 MiB, which the kernel managed as 3,607,636 kB, and four processors with the LENOVO's floating-point state under KVM. The disk is on AHCI, where the driver logged `NCQ, 8 commands at once`, with its writes held to 60 MB/s by QEMU's throttling, a 4 GiB ext2 volume at `/data`, and a 4 GiB swap partition, memory's size as on the LENOVO, encrypted with XTS-AES-256 and taken at priority 10; zswap is lz4 at 20%, and [`swap-runs/prep.sh`](swap-runs/prep.sh) gives the list's other settings and samples the guest every second. Ping and SSH probe it from a network namespace's tap, and bkl/long is drained every second. Each run of cases 2 then 3, `accept.sh run -x rdp -c 2,3 -s 6`, had a fresh boot. Case 1 had a guest of its own, run beside the first two, with `-c 1 -u - -l 448,896`.

* Signals: five copies of [`sigreturn-heap/sigloop.c`](sigreturn-heap/sigloop.c) ran as `test` in every boot, each round a `date` read through a pipe and a `sleep 1`, BusyBox's, each child's end a SIGCHLD that the loop counts: two a round, or a signal was lost.
* Case 1's stand-ins: gcstorm runs on x86-64 alone, so task 6658's were scaled to this guest's memory: a cold tmpfs of 720 MiB holding 336 MiB from `/dev/urandom` and 252 MiB more of it in base64, and memload's busy load as `test`, four workers of 1344 MiB in all, a third of it files on `/data`, touching their last 25%. With the cycler and the tmpfs of `-l 448,896` they asked about 3.3 GiB of the guest's 3.4 GiB.

| Run | Case 2: the stall kill after the touches began | Case 2: SSH probes, failed, longest; ping's longest gap | Case 3: each round's kill, s after it began | Case 3: SSH probes, failed, over 3 s, longest | Case 3: ping's gaps over 1 s | Holds of 16 ms or more, cases 2 and 3 |
|---|---|---|---|---|---|---|
| 1 | 33.7 s, PASS | 70, 0, 0.53 s; 0.24 s | no progress 78.0, no progress 82.2, no progress 81.7 | 122, 0, 0, 1.13 s | 1.02 s | 19 and 71 |
| 2 | 70.6 s, FAIL | 81, 2, 10.29 s; 0.94 s | out of memory 79.0, no progress 117.3, no progress 80.4 | 124, 3, 4, 10.25 s | none; 0.58 s | 73 and 119 |
| 3 | 41.7 s, FAIL | 80, 0, 0.61 s; 0.85 s | out of memory 160.5, no progress 81.7, out of memory 84.3 | 137, 6, 8, 10.33 s | 1.10 s | 56 and 150 |

Case 1, from 17:15 (UTC+6): on the machine it passed, with no kill, no page sent to swap, no page scanned, PSI 0.0 s over 1831 s, the cycler's 247,877 sweeps of 896 MiB, the tmpfs read back with 0 bad pages, the busy load with no death and its slowest worker at 16,400 touches in 5 s, and MemAvailable at least 343,332 kB. From outside it failed: of 847 SSH probes none failed and 14 took over 3 s, 3.05 to 21.64 s, and ping had 3 gaps over 1 s, of 4.34, 1.03 and 1.38 s.

* No signal was lost. Each sigloop took exactly two SIGCHLDs a round in every boot: 260 rounds and 520 SIGCHLDs in run 1, 246 and 492 in run 2, 341 and 682 in run 3, and 2,139 to 2,143 rounds in case 1.
* No kill took a wrong target. Every kill named memload: in case 2 a worker of the fill, by stall, and in case 3 a part of the runaway, after which its controller ended the other parts and exited, and the case read each round's runaway alone dead. The sigloops, the sampler, dropbear and case 1's busy load lived through every case.
* Case 2's kill came past its 40 s in runs 2 and 3, as in [stall-i686.md](stall-i686.md)'s runs on i686.

### SSH through cases 2 and 3

Every SSH probe over 3 s in cases 2 and 3 fell in a stop of all of user space while ping answered: the sampler, a shell loop of root's at oom_score_adj -1000, missed its readings over the same seconds, from 78.6 to 104.4 s of uptime in run 2's case 2, from 310.7 to 322.4 and 337.7 to 366.9 s in run 2's case 3, and from 206.6 to 244.9 and 313.5 to 350.7 s in run 3's round 1. Through each the free count stood at 7,931 to 14,283 frames, under the min mark, 18,283, and the reserve, 16,384, and the kernel logged the reserve's refusals of user pages (`vm: user page: refused: free frames are the reserve's`) throughout; in run 3 the kernel heap also refused a cache page 116 times from 243.5 to 267 s. The big lock's holds of 16 ms or more covered 8 to 24% of each stop, the longest 492 ms. No hold of 16 ms or more and no heap refusal fell in run 3's ping gap of 1.10 s, 224.8 s into its uptime. os-real's programs are in its RAM root, so Cached stood at 4 to 192 kB through case 3, and reclaim had no file pages of sshd's to take: this guest's SSH stops at the reserve, which task 6665 takes, and not by the rereads that task 6667 fixed. Task 6665's fix, a turn at the frames above the reserve for a refused thread, is on its branch and not in this kernel.

### Holds of the big lock

bkl/long sampled 1,610 holds of 16 ms or more: 148 in case 2, 340 in case 3 and 1,122 in case 1, whose loads kept the four processors busy. [`stall-runaway/count.sh`](stall-runaway/count.sh) gives each with its stack. They are of two kinds by their samples.

* 217 were the kernel's own work: ticks came through them, with no stretch of half the hold without one, and the host's steal was under a quarter of it. The longest: dropbear's lines through the console terminal, 333 ms in case 1 (`console_unlock` < `console_putc_raw` < `console_sink` < `n_tty_output`), dropbear's 3 lines a probe going to the serial console, from which the guest's script starts it; the swap writer, 209 ms in `jobs_write` (swap.c:1187); reclaim's line on the serial port in direct reclaim, 206 ms (`serial_out` < `serial_record` < `klog` < `reclaim_log` < `direct_reclaim`); and 189 ms in `rmap_unmap_as` < `swap_reclaim_frame`. Each of these still had stretches of 77 to 94 ms without a tick. The console's records take the lock for each byte's port write ([reclaim-lock.md](reclaim-lock.md)).
* The other 1,393 had a stretch without a tick of half the hold or more, or steal over a quarter of it: time in which the processor did not run, or ran with interrupts off. The longest, 4,159.5 ms in case 1 from 188.6 s into the case, was a `sleep` of a sigloop's sampled in `_krffs_memcpy` (krffs.c:45) < `krffs_raw_head` < `krffs_head` < `krffs_read_node` < `kfs_read_locked`, the copy of a node's header from the RAM root with interrupts on, with no tick in the whole hold and 40 us of steal. A processor that runs that copy ends it in microseconds and takes the tick every 4 ms, so this one did not run for 4.16 s; KVM's steal counts the time the host's Linux did not run the processor's thread, and not Hyper-V's beneath it. Ping's gap of 4.34 s and the probe of 3.05 s fall in it.
* Case 1's other ping gaps fall in holds with no tick that end at an interrupt restore after a spinlock: 1,210 ms by `date` (`spin_unlock_irqrestore` < `kmap_temp` < `filemap_fill` < `file_fault`), over the gap of 1.38 s, and 706 ms by dropbear (`_tx_unlock` < `console_putc_raw` < `console_sink`), the serial port's lock in its console write, over the gap of 1.03 s. These samples cannot tell a processor that did not run from a spin for the spinlock with interrupts off. In case 2, run 3, a sigloop held the lock 681 ms in the same way at `kmap_temp`, in `exec_copy_strings`.
* The testing host ran eight guests of four processors through these runs; at 17:39 (UTC+6) its load average was 30, 25 and 21 over 1, 5 and 15 minutes, on 32 threads. Of case 1's 14 slow probes the first began just after the hold of 4.16 s took the lock; in each of the others the holds covered 32 to 61% of the probe's time.
* No hold with ticks was over 333 ms. This kernel lacks task 6668's fix, yet none of the 97 holds sampled at `schedule`'s end, the place of task 6668's 8.0 s, came near it: the longest was 139 ms, 139 ms of it without a tick, and the 5 with ticks were at most 89 ms; 53 were in case 1, the longest 133 ms, and none was in `rt_sigsuspend`. Without gcstorm this case 1 had no load of its kind. Its hold of 4.16 s is a pause of the host's, which [Case 1's hold of 8 s](#case-1s-hold-of-8-s) leaves to the host.

The records are in /var/tmp/6671 on the testing host: each run's files in `c23-1` to `c23-3` and `c1`, with the probes' logs, `bkl-long.log`, the sampler's `heap.log`, the guest's console in `serial.log` and count.sh's `counts.txt`, and the kernel, `kernel-2f216036d`, with its symbols.

### Use

From a worktree on the testing host, after `make ARCH=i686 rach2 os-real-image`, each guest in a directory of its own:

    RACH2_WORKERS=1 RACH2_MEMORY_MIB=4096 /usr/local/libexec/rach2/etude-launch legacy \
        sh dev-log/92-apps/stall-runaway/i686.sh hold build/tmp/6671/c23 &
    sh dev-log/92-apps/stall-runaway/i686.sh up build/tmp/6671/c23
    sh dev-log/92-apps/stall-runaway/i686.sh loads build/tmp/6671/c23
    sh dev-log/92-apps/stall-runaway/i686.sh run build/tmp/6671/c23 OUT -x rdp -c 2,3 -s 6
    sh dev-log/92-apps/stall-runaway/i686.sh counts build/tmp/6671/c23
    sh dev-log/92-apps/stall-runaway/count.sh OUT build/rach2/kernel.debug HOST_S CLOCK_US
    sh dev-log/92-apps/stall-runaway/i686.sh down build/tmp/6671/c23

`loads DIR c1` adds case 1's stand-ins, and `run DIR OUT -x rdp -c 1 -u - -l 448,896` runs case 1. HOST_S and CLOCK_US are OUT/clock.txt's host time and the guest's uptime then, in microseconds, which stands for bkl/long's clock within a second.
