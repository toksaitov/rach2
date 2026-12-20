# Case 5 of #6628 in QEMU at the milestone head

Task 6655 ran #6628's acceptance, all five cases, in one boot of the dry-run guest at the milestone head 748de035d, with stand-ins for case 1's programs, to see what case 5 reads after the cases' loads: `mem_lock`'s longest holds of the big lock in reclaim and swap, and `bkl/long`'s holds of 16 ms or more, beside the Lenovo's first run at a5ba6ea03 ([memaccept-trial.md](memaccept-trial.md)). Case 5 failed, on one hold of 103.2 ms whose time the host took nearly all of; by the cycle counter, reclaim ran at most 19.1 ms in one hold and swap 18.0 ms, where the Lenovo's first run had 137.9 ms at i915. The first run's longest holds outside reclaim, up to 1,742 ms, were `filemap_release`'s walk, which the head no longer has. The longest holds here, up to 7.4 s, were the host's stops: the processor ran no instruction through them. The Lenovo's rerun at a98409a8a had no reclaim hold over 3.5 ms; its case 5 failed on swapoff's 267 ms hold, which QEMU, with swapoff's longest hold 16.4 ms, did not show.

## The run

On the testing host on 20 December, 12:24 to 13:20 UTC+6, under KVM.

* The guest is task 6634's dry-run system with the Lenovo's memory and disk, as [pool-waits.md](pool-waits.md) gives it: 16 GiB, four processors, and the system disk on QEMU's AHCI controller with a 16 GiB partition labelled swap beside `/data`. `build/nix/memaccept.disk` was grown in place to 32 GiB; `sfdisk --relocate gpt-bak-std` and `sfdisk --append` added the partition, and `mkswap -L swap -o OFFSET` made it an area. Copies of `dryrun.sh` and `tests/system/installed-desktop/run.sh` gave the disk as `-drive if=none,id=d0 -device ahci,id=ahci0 -device ide-hd,drive=d0,bus=ahci0.0`, 16G of memory and no second swap disk. `trial.sh settings` gave #6628's settings: swap at priority 10, zswap LZ4 at 20%, swappiness 100, page-cluster 0 and watermark_scale_factor 125.
* The kernel is the head's, SHA-256 051b1a3d1f23, with the fixes of #6646, #6647, #6648 and #6656 since the first run.
* [`case5-qemu/standins.sh`](case5-qemu/standins.sh) started four programs of appload ([ssh-holds.md](ssh-holds.md)) as the owner, uid 1000, for 1860 s, each a 1 GiB file mapped read-only, 256 MiB written, 768 MiB of heap and 16 threads, and read `mem_lock` every 5 s. Then `trial.sh run -s 6` ran the five cases, with ping, SSH and the remote desktop's probe from the namespace and `bkl/long` drained every second. Case 1's runners end at once, since the guest has none of the owner's programs, and its loads start at its half, as on the Lenovo. With the stand-ins, case 1 had at most 385,604 kB in swap, PSI some 15.9 s and full 0.0 s; the Lenovo's had 336,576 kB, 19.5 s and 4.7 s.
* The run's records, the samples, the summaries and both kernels' debug images are in /var/tmp/6655 on the testing host.

## Results

Run 1 is the same task's at a98409a8a, before #6656's fix: 6 GiB, the disk on virtio, an 8 GiB swap disk, case 1 and then case 5. Run 2 is the run above. The Lenovo's rerun is the one [memaccept-trial.md](memaccept-trial.md) records, at a98409a8a with the owner's programs; its figures are that record's and its case 5 line's, and its `bkl/long` by site is this task's, from its `bkl-long.log` and a build of a98409a8a that gives its kernel byte for byte.

| Case | Lenovo, a5ba6ea03 | Lenovo rerun, a98409a8a | QEMU run 1, a98409a8a | QEMU run 2, 748de035d | Debian 13 on the Lenovo |
|---|---|---|---|---|---|
| 1 workload | FAIL by programs and probes; its loads PASS, no kill; ping 1.86 s; SSH 1143 probes, none failed, the longest 3.97 s | FAIL by Unity alone; no swap used; ping 1.57 s; SSH 916, none failed, 1.92 s; 31 remote desktop connections, none dropped | FAIL by its runners; no kill; at most 911,592 kB in swap; ping 0.30 s; SSH 905, none failed, 5.95 s | FAIL by its runners; no kill, the tmpfs whole; ping 5.04 s; SSH 912, none failed, 7.91 s; 31 remote desktop connections, 1 dropped | loads PASS; ping 0.21 s, SSH 0.19 s |
| 2 stall | FAIL: no kill in 1412 s (#6646); SSH 142 of 161 failed | PASS: the worker at 500 killed by the stall rule 33.5 s after the touches began; ping 79.91 s; SSH 24 of 77 failed | - | FAIL: the worker at 500 alone killed, reason stall, 53.6 s after the touches began, past 40 s; the load that makes progress had no death; ping 7.49 s; SSH 13 of 68 failed | FAIL by design: no kill |
| 3 exhaust | FAIL: the runaway alone killed in each round, but one bad-access kill (#6653); SSH 206 of 213 failed | FAIL from outside: the runaway alone killed in each round; SSH 80 of 121 failed | - | PASS on the machine: the runaway alone killed at 31,488 MiB, 177.5, 163.3 and 179.1 s in, swap full; FAIL from outside: SSH 47 of 66 failed | PASS, 58.3 to 60.5 s in; SSH at most 1.53 s |
| 4 data | stopped; the next boot PASS | PASS: 1,299,200 pages checked three times, none bad; the next boot PASS | - | PASS: 1,308,160 pages checked three times, none bad; the next boot PASS; SSH 14 of 111 failed | PASS |
| 5 lock | FAIL, from `mem_lock` read at the end | FAIL: swap's longest hold 267,177 us, at swapoff | FAIL: swap's longest hold 192,669 us | FAIL: reclaim's and swap's longest hold 103,203 us | FAIL by design: no `mem_lock` |

`mem_lock` at case 5, since the boot. The most a hold ran in the work, by the cycle counter, is the bound that [the memory Readme](../../rach2/sys/mm/Readme.md) judges memory's work under the lock by.

| | Lenovo | Lenovo rerun | QEMU run 1 | QEMU run 2 |
|---|---|---|---|---|
| reclaim: holds | 23,683,118 | 23,349,759 | 293,834 | 22,432,241 |
| reclaim: longest, its site | 145,588 us, i915 | 3,505 us, outside | 5,082 us, outside | 103,203 us, lru |
| its time in interrupt handlers; its longest stretch without a tick | 1,674 us; 4.0 ms | - | 23 us; 2.8 ms | 101,181 us; 102.8 ms |
| reclaim: the most run in one hold, of the hold, its site | 137,879 of 145,588 us, kswapd | - | 2,711 of 2,711 us, lru | 19,064 of 24,617 us, lru |
| reclaim: holds that ran 16 ms or more | 78 | - | 0 | 20 |
| swap: holds | 15,814,532 | 12,581,483 | 432,759 | 13,067,268 |
| swap: longest, its site | 5,771 us, writer | 267,177 us, swapoff | 192,669 us, outside | 103,203 us, outside |
| its time in interrupt handlers | 54 us | - | 190,613 us | 101,181 us |
| swap: the most run in one hold, its site | 5,771 us, writer | 252,917 us, swapoff | 2,505 us, writer | 17,971 us, read |
| swap: holds that ran 16 ms or more | 0 | - | 0 | 5 |

The rerun's case 5 printed each row's holds and longest hold alone, and its record adds how long swapoff's hold ran; a dash is a figure neither gives. In run 2, case 1 put reclaim's longest hold at 46.1 ms, 46.0 ms of it in interrupt handlers, and case 2 left it there; case 3 brought it to 103.2 ms and its holds that ran 16 ms or more from 0 to 14, and case 4 to 20. Swap's longest hold was 10.9 ms to the end of case 2 and 103.2 ms from case 3, the same hold as reclaim's ([`case5-qemu/memlocksum.sh`](case5-qemu/memlocksum.sh)).

`bkl/long`'s holds of 16 ms or more, by the kind of work their sampled stack is in ([`case5-qemu/sites.sh`](case5-qemu/sites.sh), with each kernel's debug image; a build of a5ba6ea03 gives the trial's kernel byte for byte). A hold ticked on time when no stretch of it went 8 ms without a tick. No drain was full, so no hold was lost.

| | Lenovo | Lenovo rerun | QEMU run 2 |
|---|---|---|---|
| holds | 2,542, all on time | 2,025, all on time | 357, 132 on time |
| the longest | 1,742,066 us, pool-spawner, an exit's `filemap_release` | 1,345,606 us, pool-spawner, an exit's `inotify_close` (#6661) | 7,365,152 us, sshd, openat, the host's |
| exits | 105; 85 in `filemap_release`, up to 1,742,066 us | 73; 51 in `filemap_release`, up to 565,326 us by Loading.Preload | 47; 15 on time, up to 90,895 us by sleep in `rmap_remove` |
| faults | 14; 12 in `filemap_release`, up to 572,224 us by jetbrainsd | 4, all in `filemap_release`, up to 418,806 us by sshd-session | 37; 2 on time, up to 25,450 us |
| fork | 25, up to 175,071 us by Unity's main thread | 26, up to 162,446 us by Unity's main thread in `rmap_entry` | 20; 12 on time, up to 89,650 us by sshd-session in `entries_copy` |
| exec | 1, 27,006 us | none | 15; 9 on time, up to 53,650 us by awk in `rmap_remove` |
| reclaim | 68, up to 69,897 us by kswapd0 in i915's `zap_device_match` | none | 104; 48 on time, up to 57,789 us by python3 in direct reclaim |
| the writeback thread | none | 3, up to 17,917 us in `dshare_span_match` | 58; 35 on time, up to 46,077 us in `dshare_span_match` |
| the rest | 2,329, up to 830,534 us in i915's `drm_mmap_node_remove`; 1,499 in `vfs_named_mount` by Rider's DefaultDispatch, up to 42,669 us | 1,919; 11 in swapoff's `zswap_load`, up to 265,156 us; 1,347 in `vfs_named_mount` by DefaultDispatch, up to 40,267 us | 76; 11 on time, up to 48,927 us |

## What the run found

* The host stopped the guest's processor for seconds at a time. Five holds of 1.9 to 7.4 s, sshd's 7,365 ms in openat and 4,560 ms in write, sleep's 4,945 and 1,892 ms in exit_group and kueventd's 3,546 ms, were each on processor 0, and each one's samples sat at a single instruction: 200 at one load in `vfs_proc_dir_owner` for sshd's openat, and 123, 161, 42 and 109 for the others. Their ticks came every 31 to 45 ms where the kernel ticks every 4 ms, the longest stretch without one 79 to 97 ms, with a steal time of 0.02 to 27 ms. A processor that runs no instruction between ticks was not running the guest. Each stopped ping for its length: set on one clock by the first, the gaps of 5.04, 1.89, 3.55, 7.49 and 4.62 s at 12:36:33, 12:36:38, 12:44:12, 12:58:59 and 12:59:07 UTC+6 begin within 0.1 s of those holds. The memory Readme gives a smaller case of the same: 34 ms in a hold whose processor ran a few hundred instructions.
* Case 5's figure in QEMU is the host's too: its 103.2 ms hold went 102.8 ms without a tick, and 101.2 ms of it was in interrupt handlers. By the cycle counter, reclaim ran at most 19.1 ms in one hold and swap 18.0 ms, 2 to 3 ms over 16 ms, and on this host the counter counts some of the hypervisors' time as well. Neither figure proves a fault; the Lenovo's rerun decides.
* The Lenovo's longest holds outside reclaim were `filemap_release`'s walk of every file mapping, made once for each mapping of the process: 103 holds, 85 of them at exits, up to 1,742 ms. #6656 removed the walk in 22aeae5bf, and run 2 has no hold in `filemap_release`.
* QEMU did not show the rerun's swapoff hold. Case 4's swapoff began with 2,215,616 kB in swap and 2,630,988 kB in zswap in run 2, and 2,372,468 kB and 3,013,420 kB in the rerun; run 2's swapoff held the lock at most 16,437 us, in `swap_read_slot`, where the rerun's held it 267,177 us reading pages back from zswap, 11 holds in `zswap_load` up to 265 ms. #6660 since lets the lock go every 16 pages there. On the Lenovo, reclaim's longest hold at a98409a8a was 3.5 ms in all, where run 2's ran 19.1 ms by the cycle counter on this host.
* QEMU cannot show what the first run's other long holds came from: 830 ms in `drm_mmap_node_remove`, which #6648's list of the spaces that map a device object changes, and 1,499 holds of 16 to 43 ms in `vfs_named_mount` by Rider's DefaultDispatch thread. Run 2's longest holds that ticked on time were an exit's and an exec's `rmap_remove`, 90.9 and 53.7 ms, and fork's `entries_copy`, 89.7 ms; the ticks cannot tell how much of them was the host's.

## Use

With the guest up and `trial.sh settings` run, from the worktree's root, where DRYRUN is the copy of `dryrun.sh` that boots the guest:

    APPLOAD=build/tmp/6644/appload sh DRYRUN in sh dev-log/92-apps/case5-qemu/standins.sh -s 6
    sh dev-log/92-apps/case5-qemu/sites.sh OUT/bkl-long.log build/x86_64/rach2/kernel.debug
    sh dev-log/92-apps/case5-qemu/memlocksum.sh OUT/memlock.log

OUT is the run's directory, which `build/tmp/6628/out` names. `sites.sh` reads the Lenovo's `bkl-long.log` with the debug image of the kernel that ran there.
