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
* In that gap gcstorm's thread 818 held the big lock 8.0 s from about 1240.2 s, with its sample in `kirq_restore` (kirq.c:45) < `schedule` (sched.c:2464) < `sys_rt_sigsuspend` (syscall_proc.c:6514); the host's steal in it was 162 us and its longest time without a tick 83 ms. No other hold from 1236 s on was over 0.29 s. The rule's reader found the free count at 98,904 frames at every reading from 1240.2 to 1247.4 s, with full pressure at 0%, while the tick count went on. Task 6668 takes it.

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
