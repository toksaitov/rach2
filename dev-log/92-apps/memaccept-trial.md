# The memory list's trial on the Lenovo

Task 6628 boots the milestone head's kernel once on the Lenovo, from the candidate slot, on the installed root, gives that boot the memory list's settings, and runs the list's acceptance, all five cases of [`tools/lenovo/memaccept`](../../tools/lenovo/memaccept/Readme.md), from the testing host over Tailscale. The owner approved the list on 19 December with the Lenovo trial of the whole list against its acceptance, before the fresh install. The steps are [`memaccept-trial/trial.sh`](memaccept-trial/trial.sh), run from the task's worktree.

## The boot's settings

The installed root, af6bf17e5, predates `nix/memory` (task 6590), and its kernel refuses a swap file. [`memaccept-trial/settings.sh`](memaccept-trial/settings.sh) gives the trial boot what the module gives an installed system, as far as a running system takes it, and the boot back to the release has none of it:

| Setting | On the trial boot |
|---|---|
| swap at priority 10 | a 16 GiB file of zeros at `/data/trial/6628/swapfile`, which `stage` writes on the release and `settings` makes a swap area; the partition labelled `swap` in its place once task 6590's step has made one. p3 is not shrunk |
| zswap, LZ4, at most 20% | written to `/sys/module/zswap/parameters`, which hold these values from boot |
| `vm.swappiness` 100, `vm.page-cluster` 0, `vm.watermark_scale_factor` 125, `vm.overcommit_memory` 0 | written to `/proc/sys/vm` |
| systemd-oomd, earlyoom off | stopped for the boot, if they run |
| journald and tailscaled at -1000, logind and the system bus at -500 | written to each service's process |
| rdpd at -1000 | only where the remote session's launcher sets its programs back, `/etc/xdg/rach2-xfce/oom-score-adj`; af6bf17e5 has none, so every program of the owner's remote desktop would inherit -1000, and rdpd stays as it is. The run's own listener, which serves the probe's account alone, runs at -1000 |
| a session's compositor, Xwayland and session manager at -500 | not given: af6bf17e5's labwc and xfce4-session do not set their programs back to 0. Case 1's desktops are started at 0 by the runner |

On 20 December `settings.sh` ran on the Linux reference with `nix/memory/reference.nix`, once with its partition labelled `swap` and once with a 256 MiB file of zeros on an ext2 volume at `/data/trial/6628`: each area came on at priority 10, every value read back, and it exited 0.

## The writeback thread's holds

Case 5 judges the big lock's holds in reclaim and swap, the rows of `mem_lock`. The card also asks for the longest hold of the writeback thread, which task 6626 bounds: `trial.sh run` drains `bkl/long`, the last 32 holds of 16 ms or more with their thread, every second through the run, keeps the records as `bkl-long.log` beside the run's, and adds the writeback thread's longest hold and the longest of any thread to the table.

## The dry run in QEMU

Task 6634 ran the step in QEMU on the testing host on 20 December, so that the Lenovo's hour goes to figures and not to faults of the runner. [`memaccept-trial/dryrun.sh`](memaccept-trial/dryrun.sh) builds the installed system with `nix/memory`, `nix/python` and [`dryrun.nix`](memaccept-trial/dryrun.nix): the remote desktop with its Xfce sessions, `test` at 1099, an owner's account at 1000 and gcc, but none of the owner's programs. `tests/system/installed-desktop/run.sh` boots it under KVM on four processors with the milestone head's kernel. Its second network card is a tap in a network namespace of the testing host's account, so that ping, SSH and the remote desktop reach the guest as they reach the Lenovo. `qemu`, `show`, `settings`, `run`, `after` and `clean` ran as on the Lenovo; `stage`, `back` and `commit` need the Lenovo's boot slots and did not run, and `dryrun.sh reboot` stood in for its reboot.

* `qemu` passed. `show` printed the boot's state. `settings` exited 0 with every value read back, once with a partition labelled `swap` and once with a 4 GiB swap file at `/data/trial/6628/swapfile`, written in 1 GiB pieces by `stage`'s commands.
* `run` brought every case to its verdict, with the kernel's kills and stall readings, the probes over the guest's network and `bkl/long`'s drain. `after` passed on the boot after each run that had case 4. `clean` left `/data/trial` empty.
* When the guest's `owner` logged in over SSH during case 1, the run said so, stopped with status 3 and cleaned up, 1 s after the login once the fixes below were in.

The figures are QEMU's on a host other loops share. They are not the acceptance, and the Lenovo's decide.

| Case | 8 GiB, a swap partition of 8 GiB, at 310b2c0bf | 4 GiB, the 4 GiB swap file, at c2b875c8c |
|---|---|---|
| 1 workload, 600 s and 120 s | FAIL by its runners, whose programs the guest lacks; no kill and no swap used; ping's longest gap 1.00 s over 2977 replies; 302 SSH probes, none failed, the longest 0.32 s; 11 remote desktop connections, none dropped | FAIL by its runners; no kill, at most 2953972 kB of swap in use, PSI full 39.3 s of 224 s; ping 0.71 s over 1108 replies; 73 SSH probes, 9 failed at the 10 s connect limit; 4 connections, 3 dropped, and the clock ended |
| 2 stall | FAIL: no worker died; 12255 MiB in four workers on 8170 MiB with 8191 MiB of swap free, the least touches of a worker 3473 pages in 5 s, PSI full 44.2 s of 184 s; the same with zswap off | FAIL: the worker at 500 alone killed, reason stall, 46.8 s after the touches began, past the 40 s bound; the load that makes progress had no death. At 310b2c0bf the kill came 38.6 s in, a PASS |
| 3 exhaust | the runaway alone killed in each round, reason stall, 32.4, 26.4 and 26.3 s in; FAIL by 6 of 20 SSH probes | the same, 28.1, 20.6 and 20.6 s in; FAIL by 4 of 15 SSH probes; the clock ended |
| 4 data | PASS: 652,800 pages checked three times, none bad; swapoff left no area and SwapTotal 0. The next boot: PASS | PASS: 325,120 pages checked three times, none bad; swapoff left no area, no zswap page and SwapTotal 0. The next boot: PASS |
| 5 lock | FAIL: reclaim's and swap's longest hold 180 ms | FAIL: reclaim's longest hold 87.7 ms, swap's 362 ms. By the cycle counter they ran 12.5 and 25.1 ms, one hold over 16 ms; interrupt handlers took 86 and 361 ms of them |
| `bkl/long` | the writeback thread's longest hold 54.7 ms; the longest of any 177 ms, by `sleep` | over cases 4 and 5: no hold of the writeback thread of 16 ms or more; the longest of any 362 ms, by `swapwrite` |

What the dry run found in the runner and the step, and what changed:

* The remote desktop's connections ended at their 10th second: each waited for eleven pictures, which the clock gives in 10 s, so the probe watched 10 s of each minute. A connection now waits 54 times for a new picture within `-F` seconds of 0.9 s after the last, and lasts about 55 s.
* A connection that case 2's stall ended 17 s in counted as a drop in case 1, where it began. A probe now counts in the case in whose time it ended.
* The fetch of the run's directory failed where the testing host's tar could not give the files the machine's owners, and the run said its records could not be fetched.
* The table's `bkl/long` line read the rows of counts by place as holds and named a program counter as a thread.
* `show` left the volume as it was, since the installed root has no `mixer`. It sets the master volume through `/dev/mixer` with python3.
* The clock in the remote desktop ended under load in six runs at 4 GiB, and every connection after it counted as dropped. `accept.sh` now looks for the clock after each case, names one that ended in the case's row with its terminal's status and its loop's last words, and starts a new one; the clock's loop keeps its errors and status in `clock.err`. Its deaths were the kernel's, below.
* A run stopped during case 4, between its `swapoff` and `swapon`, left the next run with no swap. The case's exit turns the areas on again.
* A case went on for 45 to 49 s after the owner logged in: case 1 slept in steps of 30 s that the watcher's signal did not end, and `desktop.sh`'s sweep always waited its full 30 s, since the subshell of its command substitution was itself a member of the group it waited to empty. Both are fixed.
* `run` passes the words after it to `accept.sh`, as `run -c 2 -s 6`.

Two kernel faults went to cards of their own, with their traces:

* #6640: under memory pressure, a process that returns from a signal handler can die with SIGSEGV and no line in the kernel's log. rt_sigreturn takes an area from the kernel heap for the floating-point state, and the heap is refused a frame at the reserve. It ended the clock's shell, status 139.
* #6641: at the reserve, fork and the read of a file fail with ENOMEM in an unprivileged process, where Linux's wait for reclaim. It ended the clock's shell on a failed fork, status 254, and `date` could not read libc.

The dry run did not test `stage`, `back`, `commit` or the Lenovo's boot slots, the owner's programs, the netconsole listener, the Lenovo's disk, or the probes over Tailscale.

## Results

The acceptance failed on 20 December. The kernel ran was built before the fixes of the faults this run found: #6646, #6647 and #6648 were merged during the run, and #6653 is open.

**The run.** The boot was the milestone head a5ba6ea03 (kernel SHA-256 f6010f28d404a928ed5dd80f05357257fb58aad25689f495dddf474d6c182925), once from the candidate slot, on the installed root af6bf17e5.
* QEMU first: the kernel booted os-real's image and ran case 5, and it booted the NixOS desktop-check disk through `rach2.rootimage=` on a loop device, the LENOVO's root path, with every unit started.
* Swap was task 6590's partition labelled `swap`, 16777212 kB at priority 10, so `stage` wrote no file. The other settings are as above, each read back.
* `trial.sh run -s 6` ran from the testing host over Tailscale from 07:16 to 09:17 (UTC+6). Then the tool that ran it stopped it at its 2-hour limit, in case 4's first minutes, while the machine was not answering.
* Case 5 did not run as a case. Its row gives `mem_lock` read at the end of the boot.
* The boot back to the release took 4 minutes, and both slots then read b3f35e973a60.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | pgsteal kswapd, direct | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped | OOM kills | Debian (memaccept-debian.md) |
|---|---|---|---|---|---|---|---|---|---|---|
| 1 workload | FAIL | 2302 s | 19.5 s, 4.7 s | 7, 2710 | 1323734, 80002 | 1.86 s | 1143, 0, 3.97 s | 38, 1 | none | loads PASS in 906 s |
| 2 stall | FAIL | 1412 s | 1302.4 s, 104.4 s | 28183, 1097994 | 3249572, 7461594 | 257.86 s | 161, 142, 47.69 s | 9, 5 | none | FAIL by design in 201 s; full 52.1 s; ping 0.21 s |
| 3 exhaust | FAIL | 2652 s | 2567.6 s, 975.8 s | 87, 2040437 | 3296893, 16317611 | 229.41 s | 213, 206, 272.39 s | 6, 5 | 3 | PASS in 182 s |
| 4 data | no verdict | stopped | - | - | - | 131.56 s | 5, 0, 75.02 s | 6, 5 | - | PASS in 91 s |
| 5 lock | FAIL, from `mem_lock` | - | - | - | - | - | - | - | - | FAIL by design |
| 4, the next boot | PASS | - | - | - | - | - | - | - | - | e2fsck 0 |

* Case 1 failed by its programs and its probes. Its loads passed: no kill, the 2 GiB tmpfs read back with 0 bad pages, and the cycler made 32912 sweeps of 4096 MiB.
  * Unity's editor ended at 07:28 with status 139 on a null font asset (`Unable to load font face for [LegacyRuntime]`). The installed root lacks 0b4e945d4's fonts link, which the milestone has.
  * Rider, CLion and Steam ran to their runners' bound of 2100 s by the clock. The case counted its 1800 s as 30 s per wait, and under load that took 2302 s, so it read them as ended before its end; 47febe672 (#6643) counts the case by the clock.
  * Ping had gaps of 1.86 s at 07:21 and 1.59 s at 07:50. SSH probes took 3.68, 3.11, 3.97 and 3.45 s. One remote desktop connection had no new picture for 5 s at 07:25.
  * At 07:27 the load average was 63, with 88 runnable while the IDEs indexed, 5.7 GB available and no swap in use.
* Case 2 killed nothing, with 24296 MiB in 4 workers, 6% of it files, on 16245 MiB with 16103 MiB of swap free. Its least touches of a living worker in 5 s were 439. The load that makes progress wrote 20306 MiB with no death. Direct reclaim scanned 291541247 entries for those frames. The machine answered nearly nothing from 07:55:45 to 08:19. This is #6646's hang.
* Case 3 killed the runaway alone in each round. Rounds 1 and 3 ended with reason stall, 50.0 and 51.9 s in, at 15360 MiB with 37 and 64 MiB in swap. Round 2 ended with reason no progress after 2522.9 s, at 30976 MiB with 16210936 kB in swap. The case failed by one bad-access kill: the remote desktop's terminal ended on a null pointer at 08:33, after `memfd_create` failed with EFAULT while its pages were refused at the reserve (#6653). sshd, rdpd, journald and tailscaled lived.
* Case 4 wrote 1299200 pages, checked them with 0 bad and wrote them again. Then the run was stopped.
* Case 5: `mem_lock`'s reclaim row gave a longest hold of 145588 us at the site `i915`, which #6648 bounds. 137879 us of it ran, and 78 holds took 16 ms or more. Swap's longest hold was 5771 us.
* `bkl/long`: the writeback thread had no hold of 16 ms or more. The longest of any thread was 1742066 us, by a GLib `pool-spawner` thread in write.
* The kernel's log took 320637 lines of `block: request pool: waiting for a slot` in case 2 and 246853 in case 3, about 227 a second. klog writes each line to the framebuffer console and netconsole under the big lock. 438fd3afc (#6647) logs the wait at most once in 5 s.
* After the stall, logind stopped answering on the system bus, so every login waited 25 s for its session's scope. `trial.sh`'s ssh gave up after 15 s, and now waits 60 s. #6652's last comment has the readings.

The run's records are in /var/tmp/6628-m/run on the testing host, readable by every team account: each case's kernel log, the probes' logs, `bkl-long.log` and the counters at the end. The rerun boots a kernel with those fixes, which needs a new go. Start its `run` detached with `setsid nohup` and wait on its PID in background commands of under 2 hours each, since a stall can stretch the run past the tool's limit.

## The rerun

The rerun on 20 December failed too, by fewer cases. Case 2 and case 4 passed, the next boot passed, and the kills of case 2 and case 3 came from the kernel's rules. Case 1 failed by Unity alone, case 3 by its SSH probes, and case 5 by one hold of swapoff's.

**The run.** The boot was the milestone head a98409a8a (kernel SHA-256 44e0f22a8be71a2b464659ccdadf910df558f77a03a06f9c2b0c94d01b32d16a), with #6646's, #6647's, #6648's and #6653's fixes, once from the candidate slot on the installed root af6bf17e5.
* QEMU first: the kernel booted os-real's image and ran case 5, and booted the NixOS desktop-check disk through `rach2.rootimage=` on /dev/loop0 with every unit started.
* Swap was the partition labelled `swap`, 16777212 kB at priority 10, and the other settings as above, each read back.
* `trial.sh run -s 6` ran detached from the testing host over Tailscale from 11:20:49 to 12:23:42 (UTC+6), every case to its verdict. The boot back to the release took 50 s, both slots then read b3f35e973a60, and the lock was freed at 12:31.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | pgsteal kswapd, direct | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped | OOM kills | First run | Debian |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 1 workload | FAIL | 1836 s | 0.0 s, 0.0 s | 0, 0 | 0, 0 | 1.57 s | 916, 0, 1.92 s | 31, 0 | none | FAIL, 2302 s | loads PASS in 906 s |
| 2 stall | PASS | 356 s | 264.4 s, 89.0 s | 38113, 1153464 | 2824790, 1845053 | 79.91 s | 77, 24, 16.85 s | 4, 2 | 1 | FAIL, 1412 s, no kill | FAIL by design in 201 s |
| 3 exhaust | FAIL | 941 s | 869.8 s, 581.0 s | 1715, 4067334 | 6079589, 6024546 | 86.71 s | 121, 80, 18.26 s | 4, 3 | 3 | FAIL, 2652 s | PASS in 182 s |
| 4 data | PASS | 549 s | 407.0 s, 276.9 s | 661361, 1849751 | 3568087, 2191794 | 120.04 s | 112, 37, 19.38 s | 3, 3 | none | stopped | PASS in 91 s |
| 5 lock | FAIL | - | - | - | - | 0.20 s | 3, 0, 0.18 s | 0, 0 | - | FAIL | FAIL by design |
| 4, the next boot | PASS | - | - | - | - | - | - | - | - | PASS | e2fsck 0 |

* Case 1 failed by Unity. Its editor ended at about 11:27 with status 139 on the same null font asset as in the first run (`Unable to load font face for [LegacyRuntime]`, then SIGSEGV in `FontAsset::GetLineGap`), since the installed root still lacks 0b4e945d4's fonts link; on this root case 1 cannot pass. Rider, CLion and Steam lived to the case's end, status 0, now that the case counts its 1800 s by the clock (47febe672).
  * Ping's one gap over 1 s was 1.57 s, ending at 11:26:05. `bkl/long` has no hold of 16 ms or more within 7 s of it. SSH and the remote desktop kept to their bounds.
  * No swap was used. The least MemAvailable was 4638140 kB, the 2 GiB tmpfs read back with 0 bad pages, and the cycler made 31753 sweeps of 4096 MiB.
* Case 2 passed. The stall rule killed the worker at 500 33.5 s after the touches began, with 16383 MiB of swap free at the case's start, and the load that makes progress wrote 20306 MiB with no death. The probes over the case: ping silent up to 79.91 s, 24 of 77 SSH probes failed.
* Case 3 killed the runaway alone in each round, and sshd, rdpd, journald and tailscaled lived, but 80 of 121 SSH probes failed. Rounds 1 and 2 ended by no progress, 452.9 s and 424.6 s in, at 30976 MiB with the whole swap in use, 16180340 and 16182300 kB; round 3 ended by the stall rule 50.9 s in, at 15360 MiB. The manager read in MAC's netconsole that reclaim wrote nothing back and every user page was refused at the reserve through round 1 (#6657).
* Case 4 passed: 5075 MiB in five kinds, 1299200 pages checked three times with 0 bad. Its swapoff brought back 2372468 kB and left no area, no zswap page and SwapTotal 0, and the area came on again. The next boot found /data valid at the mount; it was the release's kernel, which has no #6627 check.
* Case 5 failed by swapoff's hold alone: 267177 us, 252917 us of it running, at the site `swapoff`, in case 4's read-back of shared pages from the zswap pool (#6660). Reclaim's longest hold was 3505 us; the first run's 145588 us at `i915` is gone with #6648.
* `bkl/long`: the writeback thread's longest hold was 17917 us. The longest of any thread was 1345606 us, at 357 s in case 1, by a `pool-spawner` thread whose process ended on a signal and closed an inotify instance (#6661).
* The probes: from case 2 to case 4 the machine answered ping in bursts with gaps of up to 120 s, and SSH failed in the connect or the banner, as in the first run. The remote desktop dropped 8 of 11 connections over those cases.

The run's records are in /var/tmp/6628-v/run on the testing host, readable by every team account: each case's kernel log, the probes' logs, the dropped connections' client logs, Unity's files and `bkl-long.log`. Cases 3 to 5 run again once #6657's fix has merged, with a new go; case 1 passes only on a root with the fonts link.

## Cases 3 to 5 again

Cases 3 to 5 ran again on 20 December, on #6657's swap writer and #6660's swapoff breaks. Case 4, case 5 and the next boot passed. Case 3 passed on the machine but failed by its SSH probes, since the machine answered neither ping nor SSH while a round's runaway filled the swap. Case 1 did not run: it fails on the installed root af6bf17e5 by Unity's missing fonts link, as in both runs above.

**The run.** The boot was the milestone head 96d0cb52a (kernel SHA-256 d3b3c2c4850237b95e370803391ce95c663c876b5e1d454b69631ca423f34036), with 0deeabb74 (#6657), 2072688c7 (#6660), 748de035d (#6656), f5b0683aa (#6659) and 150d1bbd0 (#6644), once from the candidate slot on the installed root af6bf17e5.
* QEMU first: the kernel booted os-real's image and ran case 5, and booted the NixOS desktop-check disk through `rach2.rootimage=` on /dev/loop0 with every unit started.
* Swap was the partition labelled `swap`, 16777212 kB at priority 10, and the other settings as above, each read back.
* `trial.sh run -c 3,4,5 -s 6` ran detached from the testing host over Tailscale from 13:49:42 to 14:10 (UTC+6). The boot back to the release took 38 s, both slots then read b3f35e973a60, and the lock was freed at 14:17.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | pgsteal kswapd, direct | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped | OOM kills | Rerun | Debian |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 3 exhaust | FAIL | 764 s | 696.8 s, 399.0 s | 2663, 6191065 | 11481181, 2407976 | 265.69 s | 82, 42, 266.64 s | 2, 1 | 3 | FAIL, 941 s | PASS in 182 s |
| 4 data | PASS | 384 s | 193.9 s, 132.1 s | 1218472, 1837042 | 3384489, 412824 | 66.18 s | 118, 18, 10.18 s | 5, 2 | none | PASS, 549 s | PASS in 91 s |
| 5 lock | PASS | - | - | - | - | 0.20 s | 3, 0, 0.18 s | 1, 0 | - | FAIL | FAIL by design |
| 4, the next boot | PASS | - | - | - | - | - | - | - | - | PASS | e2fsck 0 |

* Case 3 killed the runaway alone in each round, every time by no progress with the whole swap in use: 283.6, 224.7 and 245.5 s into the round, at 31232 MiB with 16474596, 16497664 and 16498312 kB swapped. sshd, rdpd, journald and tailscaled lived. The rerun's rounds took 452.9 and 424.6 s; #6657's writer shortened them, but a round still writes 16 GiB at about 58 MB/s, where QEMU ends a round in 54 to 68 s and Debian on this machine in 58 to 61 s (#6663's figures). While a round ran, the machine answered no ping and no SSH for up to 266 s. Case 3's kernel log has 1100 lines of `vm: user page: refused: free frames are the reserve's` and 486 of kheap's refusals. #6663 follows both the rate and the silence.
* Case 4 passed: 5075 MiB in five kinds, 1299200 pages checked three times with 0 bad. Its swapoff left no area, no zswap page and SwapTotal 0, and the area came on again. The next boot found /data valid at the mount; it was the release's kernel, which has no #6627 check.
* Case 5 passed: reclaim's longest hold 3229 us at `unmap-anon`, swap's 5758 us at `writer`. The rerun's swapoff hold of 267177 us is gone with #6660.
* `bkl/long`: the writeback thread had no hold of 16 ms or more. The longest of any thread over the run was 19301 us, by memload; no reading of the drain held more than 12 of its 32 records. `mem_lock`'s `bkl_hold_max_us`, kept since the boot, read 1113687 us at the end.

The run's records are in /var/tmp/6628-v/cases345 on the testing host, readable by every team account, without the run's password and rdpd's credentials. Case 3 runs again once #6663's fix has merged, with a new go. Case 1 passes only on a root with the fonts link.

## Cases 3 to 5 with queued commands

Cases 3 to 5 ran again on 22 December, on #6663's queued AHCI commands. All three passed, the next boot too. Case 3 passed for the first time: the machine answered every SSH probe through all three rounds. Case 1 did not run: it waits for the release's install, as the manager's go says.

**The run.** The boot was the milestone head c9599e4e8 with 2216e7781 and 640c5cd89, on the branch as 68794e741 and 069e3c94c, which change no kernel code (kernel SHA-256 57d48b8e1a6572fc1d630324110680026e73384ab07475c2582d96c71b338f5f), once from the candidate slot on the installed system, now 1687f4b54 with the kernel 63649415b5b3 in both slots.
* QEMU first: the kernel booted os-real's image and ran case 5, and booted the NixOS desktop-check disk through `rach2.rootimage=` on /dev/loop0 with every unit started.
* The installed line carries `rach2.noncq`, which turns queued commands off. The trial's line left it out (069e3c94c), and the trial boot logged `ahci: port 0: NCQ, 8 commands at once`. #6703's trial of queued commands had passed on this machine on 21 December.
* The owner's word of 22 December: stop if the owner connects anew or the console takes input. Each case now also reads the machine's keyboards and pointers and stops on their first event (68794e741). In QEMU the readers stayed quiet with no input and caught one key sent through QMP; on the LENOVO the four readers blocked with no event and no error.
* Swap was the partition labelled `swap`, 16777212 kB at priority 10, which the installed system now turns on at boot, and the other settings as above, each read back; rdpd is now at -1000 by itself.
* `trial.sh run -c 3,4,5 -s 6` ran detached from the testing host over Tailscale from 00:55:47 to 01:07:30 (UTC+6). The boot back to the release took 37 s, both slots then read 63649415b5b3 with `rach2.noncq` back on the line, and the lock was freed at 01:11.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | pgsteal kswapd, direct | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped | OOM kills | 20 December | Debian |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 3 exhaust | PASS | 348 s | 252.7 s, 234.1 s | 384, 5575233 | 5227701, 2398065 | 0.83 s | 176, 0, 2.52 s | 6, 0 | 3 | FAIL, 764 s | PASS in 182 s |
| 4 data | PASS | 263 s | 84.9 s, 78.2 s | 1015078, 1766522 | 2084989, 475658 | 0.58 s | 131, 0, 3.51 s | 5, 0 | none | PASS, 384 s | PASS in 91 s |
| 5 lock | PASS | - | - | - | - | 0.21 s | 3, 0, 0.19 s | 1, 0 | - | PASS | FAIL by design |
| 4, the next boot | PASS | - | - | - | - | - | - | - | - | PASS | e2fsck 0 |

* Case 3 killed the runaway alone in each round, every time by the swap rule at 29440 MiB, with 14845156, 14831768 and 14882704 kB swapped and 14785 to 14803 of 16383 MiB of swap used: 114.3, 115.0 and 111.9 s into the round, against 224.7 to 283.6 s on 20 December. sshd, rdpd, journald and tailscaled lived. The kernel's log of the case has no refusal at the reserve and no fault of the disk, where 20 December's had 1100 and 486 refusals.
* Case 4 passed: 5075 MiB in five kinds, 1299200 pages checked three times with 0 bad. Its swapoff left no area, no zswap page and SwapTotal 0, and the area came on again. The next boot, on the release's kernel, found /data valid at the mount.
* Case 5 passed: reclaim's longest hold 1238 us at `lru`, swap's 11946 us at `writer`. `mem_lock`'s `bkl_hold_max_us`, kept since the boot, read 680977 us at the end.
* `bkl/long`: the writeback thread had no hold of 16 ms or more. The longest of any thread over the run was 19365 us, by memload.

The run's records are in /var/tmp/6628-v/ncq-20261222 on the testing host, readable by every team account, without the run's password and rdpd's credentials. Of the list's acceptance, case 1 alone is left, for the installed root with the fonts link.

## Cases 2 and 1 with queued commands

At the manager's go of 01:14, cases 2 and 1 ran in a second trial boot of the same kernel, 57d48b8e1a65, on 22 December. Case 2 passed. Case 1 passed on the machine for the first time, every program alive to its end, but failed by its probes. Of the five cases at this kernel, case 1's probes alone are out of bounds.

**The run.** As above, with case 1 added since the installed 1687f4b54 holds 0b4e945d4's fonts link. The boot answered 32 s after its reboot with `NCQ, 8 commands at once`; the settings read back as in the first boot. `trial.sh run -c 2,1 -s 6` ran from 01:27:01 to 02:02 (UTC+6). The boot back to the release took 50 s, both slots then read 63649415b5b3, and the lock was freed at 02:08.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | pgsteal kswapd, direct | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped | OOM kills | Earlier runs | Debian |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 2 stall | PASS | 188 s | 81.7 s, 53.6 s | 233042, 1838151 | 2163049, 1022400 | 0.40 s | 94, 0, 2.97 s | 4, 0 | 1 | PASS at a98409a8a, 356 s | FAIL by design, 201 s |
| 1 workload | FAIL by its probes; PASS on the machine | 1862 s | 185.3 s, 30.7 s | 793953, 827528 | 4463529, 119982 | 1.28 s | 922, 0, 6.57 s | 31, 1 | none | FAIL at a98409a8a, 1836 s, Unity 139 | loads PASS in 906 s |

* Case 2 killed the worker at 500 alone, reason stall, 36.3 s after the touches began, with 8388124 kB of swap free; the least touches of a living worker in 5 s were 23886. The load that makes progress wrote 20306 MiB with no death.
* Case 1 ran Unity, Rider, CLion and Steam in the owner's account on headless desktops for 1800 s, with the 2 GiB tmpfs and the 4 GiB cycler from 903 s. All four lived to the end and every runner exited 0; Unity's editor no longer ends on the missing fonts link. Swap in use at most 7502940 kB, the least MemAvailable 559904 kB, the tmpfs read back with 0 bad pages, the cycler made 14552 sweeps, and nothing was killed.
* Case 1's probes: ping's longest gaps were 1.22 s at 01:46:51, as the tmpfs and the cycler started, and 1.28 s at 02:01:26, near the case's end. Two SSH probes of 922 took more than 3 s, 6.48 s at 01:36:59 and 6.57 s at 01:37:32, and one remote desktop connection, begun at 01:36:58, got no new frame for 5 s and was dropped at 01:37:38. In that minute the machine was not short of memory: the 5 s samples' MemAvailable fell from 5722968 to 3848244 kB, SwapFree stayed above 16470000 kB of 16777212, and reclaim took frames from the caches with nothing written back. The big lock's longest hold in it was 60503 us, by Rider's backend. The longest hold of the run, 171873 us by Unity's AssetImportWork, came about a minute earlier. What delayed the probes in that minute is not traced.
* `bkl/long`: the writeback thread had no hold of 16 ms or more.

The run's records are in /var/tmp/6628-v/cases21-20261222 on the testing host, readable by every team account, without the run's password and rdpd's credentials; Unity's files are in `target/w/unity/`, the dropped connection's client log in `rdp-1797881818.out`.

## Case 1 with the walk sequence's fix

The probes' delay was traced to two causes ([case 1's slow probes](case1-probes.md)). Case 1 ran again on 22 December in a trial boot of a9de164ed (kernel 0fcfebc47e32), which has the first cause's fix, 0f91604c0, and not the second's. It passed on the machine and failed by SSH alone.

**The run.** As above, with `sched.py` on the machine from the start and `faults.py` from the tenth minute. The boot was asked at 04:10:16 and answered by 04:10:48 (UTC+6); `trial.sh run -c 1 -s 6` ran the workload from 04:12:26 to 04:43. The boot back to the release was asked at 04:46:27 and answered by 04:47:04, both slots then read 63649415b5b3, and the lock was freed at 04:49.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | pgsteal kswapd, direct | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped | OOM kills |
|---|---|---|---|---|---|---|---|---|---|
| 1 workload | FAIL by SSH; PASS on the machine | 1883 s | 96.5 s, 1.5 s | 240815, 272988 | 3050083, 75730 | 0.29 s | 959, 0, 8.07 s | 31, 0 | 0 |

* Every program lived to the end and every runner exited 0. Swap in use at most 5754116 kB, the least MemAvailable 526136 kB, the tmpfs read back with 0 bad pages, and the cycler, from 918 s, made 5320 sweeps.
* Three SSH probes took more than 3 s: 4.23, 8.07 and 3.02 s. Their sessions waited in page faults on the lock of a mapped file.
* `bkl/long`: the writeback thread had no hold of 16 ms or more; the longest of any was 129477 us, by the main thread of one of the case's programs.

The run's records are in /var/tmp/6628-v/case1-20261222 on the testing host, readable by every team account, without the run's password and rdpd's credentials; the samplers and their logs are in `samplers/`.

## Case 1 with the lock change

Case 1 ran again on 22 December in a trial boot of 50d121037 (kernel 36a3ee17fbf0), which has the fixes of both causes, with the milestone's new system. It passed on the machine and failed by SSH and by the remote desktop.

**The run.** As above, with both samplers. `accept.sh` of f3aaeb612 ran the workload from 08:20:41 to 08:53 (UTC+6), and the machine then stayed on the same boot. The samplers' logs were deleted by mistake after a fetch that had failed, but for the minute from 08:37:20.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | pgsteal kswapd, direct | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped | OOM kills |
|---|---|---|---|---|---|---|---|---|---|
| 1 workload | FAIL by SSH and the remote desktop; PASS on the machine | 1930 s | 76.7 s, 0.7 s | 262451, 275228 | 2105135, 147286 | 0.60 s | 978, 0, 3.37 s | 34, 29 | 0 |

* Every program lived to the end. Swap in use was at most 3950516 kB, against 5754116 kB in the run before, so the load was lighter and the run does not count without a larger filler.
* Two SSH probes took more than 3 s, both in the seconds after the remote desktop ended. One, 3.01 s, waited for the processor. The other, 3.37 s, waited 2.2 s for pid 1, which was starting the helper that removes the ended session's directory. Neither waited for a mapped file's lock.
* From 08:25 the remote desktop showed no new picture: Xfce's screen saver, new in this system, had locked the session after five minutes without input. `memaccept` now turns the saver off in the account it makes.
* At 08:37:59, 100 s after the filler came, the desktop's compositor ended by SIGABRT. The kernel had refused the graphics driver a page with ENOMEM while 15 GB of swap were free.

**The refused pages.** The i915 driver took a page for a buffer only above the zone's min mark, asked reclaim for one batch, and then gave up. Linux gives up after 16 rounds in a row without progress. The compositor's Mesa driver aborts when a batch is refused, and crashes when a buffer's move is. `case1-probes/gemforce.c` forces the refusal beside a filler: in 45 s, 1194 of 5811 new buffers and 887 of 5811 batches were refused. The test's desktop beside a filler of 4 GiB in a tmpfs and 13 GiB of swept memory ended in five rounds of five, 40 to 55 s in. Task 6785 has the repair.

**A locked session.** A client that connects to a session the saver has locked gets a black picture until it sends a key or moves the pointer. The prompt then takes the account's password and opens the same session, and refuses a wrong one.

## The repaired graphics pages and a full swap

On 22 December from 10:35 the LENOVO ran 2f29b4e24 (kernel d2bf28c71c4c), the trial's kernel with task 6785's repair of the refused pages and task 6787's change of ext2, on the milestone's new system. An object's page now waits while reclaim or the swap writer makes progress, and `page refusals` in `/sys/kernel/debug/dri/0/i915_gem_objects` counts the calls it refuses.

* `gemforce 45`, whose four processes touch 2 GiB more than is available: 0 of 4653 new buffers and 0 of 4653 batches refused, against 1194 and 887 of 5811 before. The longest call, a new buffer's, took 3.55 s.
* The test's desktop beside a filler of 4 GiB in a tmpfs and 13 GiB of swept memory, five rounds of 90 s: the same compositor lived through all five, no call was refused, and all 8 connections of the remote desktop had each new picture within 5 s. The same rounds had ended it in five of five and failed all 14 connections. At most 2.8 GB of swap was in use, against 4.0 GB in the old rounds.

With swap full as well, beside the same desktop, which lived through each run with no page refused:

| Load | Time | Least swap free | Ended by the kernel | Longest gap of a half-second clock |
|---|---|---|---|---|
| a process that grows without end | 107 s | 1.6 GB | that process, reason swap | 1.27 s |
| the same again | 119 s | 1.6 GB | that process, reason swap | 1.94 s |
| gemforce, 17 GiB more than is available, 60 s | 65 s | 7.8 GB | none | 2.12 s |
| the same for 160 s | 162 s | 1.9 GB | two of its memory processes, reasons swap and stall | 2.31 s |

In the 60 s run two connections in a row had no new picture for more than 5 s. A graphics call may hold the driver's one lock while it waits for a page, and every other graphics call then waits for it. The 160 s run, with less swap left, had no such gap.

**A client of another size.** The test's desktop, made at 1280x720 and locked, was then taken by a client of 1600x900. The saver ended about 1 s later, and the client saw a dark, empty screen with no prompt. 24c063bfd, which this system does not have, repairs it.

**pid 1's helper after a large core file.** To look for the 2.2 s wait of the 08:20 run, a session of a test account wrote a core file of 410 MB into its home and was then ended by force, five times, with every thread of pid 1's children sampled every 20 ms. The step that removes the session's directory took 32 to 34 ms each time. No other load ran beside it, and the kernel had task 6787's change, so the wait's cause stays unknown.

**Case 1.** It ran from 11:04 to 11:37 with 4 GiB in the tmpfs, `cpu.py` as its only reader and `pictures.py` for the remote desktop's client. The table says FAIL for a ping gap that was the testing host's; the machine, SSH and the remote desktop passed.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | Ping, longest gap | SSH: probes, longest | Remote desktop: connections, dropped | OOM kills |
|---|---|---|---|---|---|---|---|---|
| 1 workload | FAIL by ping; PASS on the machine | 1896 s | 96.5 s, 0.7 s | 530151, 537347 | 4.43 s, the testing host's; 0.30 s without its standstills | 958, 2.88 s | 31, 0 | 0 |

* Every program lived to the end, swap in use was at most 7297848 kB, MemAvailable at least 768328 kB, and `page refusals` stayed at 0.
* The gap of 4.43 s at 11:25:56 lies between the echoes 6525 and 6526, which took 5 and 2 ms: ping sent nothing in that time. The login loop on the same host began its next login 3.6 s late, while the LENOVO's journal and the case's samples went on, and both clocks agreed before and after. A gap of 3.01 s at 11:18:31 has the same signs, and one of 1.74 s at 11:06:22 is the testing host's clock being set. Why the host stood still is not known.
* Of 1692 gaps between new pictures on a clock that draws one a second, the median was 1.08 s, 34 were over 1.5 s, 12 over 2 s and none over 5 s. The three longest, 4.91, 3.59 and 2.65 s, came at the three times above; the machine's own longest was 2.50 s.

**Cases 3 and 2.** On the same boot, from 11:38, cases 2 and 3 ran with the memory they ask for by default, and case 2 then again.

| Case | Verdict | Kill, or longest time to a kill | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped |
|---|---|---|---|---|---|
| 3 exhaust, three rounds | PASS | 121.4 s | 0.34 s | 182, 0, 2.05 s | 5, 0 |
| 2 stall, 50% files, 11:38 | FAIL by the kill's time | 88.5 s | 0.33 s | 123, 0, 1.94 s | 5, 0 |
| 2 stall, `-s 6`, 11:50 | PASS | 35.8 s | 0.50 s | 90, 0, 2.22 s | 3, 0 |
| 2 stall, 50% files, 11:55 | FAIL by the kill's time | 83.4 s | 0.32 s | 112, 0, 1.92 s | 4, 0 |

* Case 2 wants the kill within 20 to 40 s of the first touch. In both failures it came late, but it was the only kill, of the right process and for the right reason, the load that makes progress lost nothing, and SSH, ping and the remote desktop stayed within their bounds.
* No earlier run had half of its load in files. The default asks for half, and `target.sh` lowers it when the volume has less than twice the files' size free. The kept records of case 2 before this morning, on the LENOVO and in guests, have 3, 6 or 16%. The LENOVO's /data now has 31 GB free, so the case runs with its default for the first time, and no kernel is known to have passed it so.

**Where the time goes at half files.** The stall load ran twice more, alone, beside `case1-probes/stallsample.py`, and `stallseconds.py` replayed the kernel's rule on the samples. The kills came 84.1 s after the first touch at 50% and 22.3 s at 6%.

| | 50% files | 6% files |
|---|---|---|
| swap in use at the first touch | 0.1 GB | 8.0 GB |
| first page sent to swap, after the first touch | 8 s | before it |
| seconds of progress by the rule | 18, from 12.1 to 60.1 s, at most 5 s apart | the fill's, the last at 1.3 s |
| the rule's 20 s began | 64.1 s | 2.3 s |
| read back from swap, pages a second over 5 s | 170 at 12 s, 2,900 at 40 s, 6,400 at 64 s | 4,900 at 4 s |
| the machine's full pressure over 10 s | 12% at 20 s, 21% at 40 s, 27% at 64 s, 32% at the kill | 87% at 2 s, 38% at the kill |

* The rule starts its time again at a second that sends out 16 times the pages it reads back from swap. At half files the fill ends with the anonymous half in memory, most of the files out of it and swap empty. The touches then read the files in, and reclaim sends the anonymous pages out for the first time, in bursts of up to 53,000 pages in a second with a second or two of little between them. So few of those pages are wanted back in the first minute that each burst is a second of progress.
* At 6% the fill itself puts 8 GB in swap, and the touches want it back at once: from 2.3 s on no second sends out 16 times what it reads back.
* The test of progress is not all that held the kill back. The rule's own pressure, the time in which some processor was full, is not to be read from outside, but at 61.1, 62.1 and 63.1 s no second was one of progress, kswapd was reclaiming, which the rule takes for short memory, and pages were read back, and still the rule's time did not start. Only the pressure is left: it was under 50% then, when the machine's figure was 24%, and reached 50% at 64.1 s, with the machine's at 27%. The machine's figure had not been above 25.1% before, so without the test of progress the rule would probably have started only a few seconds sooner.
* The machine worked meanwhile: at 50% the four workers together touched 52,000 pages a second on average before the kill, against 35,000 at 6%.

**Case 1 with the old system.** To see whether the milestone's new system makes logins slower, case 1 began once more at 12:23:47 with the same kernel on `fj2cpdsn`, the system before it, `births.py` beside `cpu.py` for the first four and a half minutes. It was stopped at 12:40:50 on the owner's order, less than two minutes after its filler came, so it says almost nothing about the part with swap.

| Part | SSH logins | Median | Longest | Over 1 s |
|---|---|---|---|---|
| before the filler | 456 | 0.70 s | 2.00 s | 94 |
| from the filler to the stop | 56 | 1.06 s | 1.86 s | 39 |

* The new system does not make logins slower: before the filler its median at 11:04 was 0.68 s.
* No login failed, none of the 17 connections of the remote desktop was dropped, and of 926 gaps between new pictures the longest was 2.00 s.
* The processors were 94% busy before the filler. Programs that came and went took 80% of one processor: children that shells had waited for 59%, sshd's 14% and systemd's 7%. Many of those shells are the case's own, which start `sleep`, `date`, `awk` and `loginctl` every second or few.
* The stop first copied the case's directory to the testing host, and with it the 4 GiB file of its tmpfs, which held the cleanup up for four minutes. 319eabe93 leaves the file out.

## The last checks on the new system

From 12:52 on 22 December the LENOVO ran 38cd0bc97 (kernel 7a4924ffd4ce) with the milestone's system for the release, `hvzy0x0d`, and every check that was left ran on this one start; a second start at 13:49, of the same kernel and system, was the next boot of the acceptance's case 4.

**The release's checks of the system.** `nixcheck.sh running`, the 22 programs and five units that the release selects, and the workloads `packages`, `docker`, `fuse`, `apps` and `desktop` passed. The manager's run of the system's 35 native cases, from the MAC, passed too.

**The remote desktop's lock.** `release-system/lockcheck.py` passed in 24 s: a desktop of 1366x768, locked, showed its prompt with no key pressed to clients of 1280x720 (1.1 s after it began to connect), of 1600x900 made 1024x768 and of 800x1400 at twice the scale, by the same saver process; a wrong password was refused and the right one taken.

**The encoder's fall and return.** With `case1-probes/encfail.c` in the environment of the run's own listener, the GPU's encoder failed for 12 s in each of two connections.

| | First | Second |
|---|---|---|
| the encoder failed, and software coded the next picture after | 0.11 s | 0.13 s |
| the GPU coded again after the failures ended | 3.8 s | 6.2 s |

The server tries the GPU's encoder again after 1 s, and twice as long after each failure in a row. The shim gives the failure, so this shows the server's part and no fault of the GPU's.

**The graphics pages.** `gemforce 45`, 2 GiB more than is available: 0 of 19,292 calls refused, `page refusals` 0, the longest call, a pin of a new buffer, 3.04 s. Five rounds of 90 s with 4 GiB in a tmpfs and 13 GiB of swept memory beside the test's desktop: the same compositor through all five, no call refused, no process ended, 2.6 to 3.0 GB of swap in use at most, and 483 gaps between new pictures with a median of 0.93 s and a longest of 2.82 s.

**The pixels.** Through the encoder's failures and the five rounds `case1-probes/pixels.py` showed its windows, and none of the 84 and 483 pictures had a wrong square. While it ran it called 58 and 19 of them wrong: it had lost its place, first at a picture taken between the moving window's move and its drawing, then at a step that showed the same kept picture as another a few pixels away. Each was judged again from the kept pictures. In those runs a CRC gave the colours, which gave some pictures the same ones, so an older picture in place of such a one would not have been seen; the colours now come from SHA-256, and a black spot of 8x8 pixels, a line of 64x1, a black square and an older picture put into right pictures are each found.

**The acceptance.** Cases 6, 2, 3, 5 and 4 ran from 13:24 to 13:49 with the milestone's `accept.sh` at 26212bae0, and all passed.

| Case | Verdict | Time | PSI some, full | pswpin, pswpout | pgsteal kswapd, direct | Ping, longest gap | SSH: probes, failed, longest | Remote desktop: connections, dropped | OOM kills |
|---|---|---|---|---|---|---|---|---|---|
| 6 client | PASS | 540 s | 0.0 s, 0.0 s | 7, 0 | 0, 0 | 0.91 s | 271, 0, 1.49 s | 10, 0 | none |
| 2 stall, 50% files | PASS | 237 s | 45.0 s, 36.2 s | 220960, 1207157 | 3224640, 340974 | 0.23 s | 119, 0, 1.81 s | 5, 0 | 1 |
| 3 exhaust | PASS | 348 s | 252.4 s, 231.0 s | 398, 5590678 | 4445878, 2503396 | 0.34 s | 176, 0, 2.29 s | 6, 0 | 3 |
| 5 lock | PASS | - | - | - | - | 0.20 s | 3, 0, 0.18 s | 1, 0 | - |
| 4 data | PASS | 269 s | 87.2 s, 80.4 s | 1035397, 1768302 | 2012389, 495477 | 0.85 s | 135, 0, 2.01 s | 4, 0 | none |
| 4, the next boot | PASS | - | - | - | - | - | - | - | - |

* Case 6's client showed its sign-in window at 430 s, on an empty home, and no file of the real one was newer than the start.
* Case 2 killed its worker 90.2 s after the first touch, 9.8 s inside its bound of 100 s, and 20.0 s after the stall began, which is the rule's own time. Three kills at half files on the kernel before came at 83.4, 84.1 and 88.5 s, so most of the bound is used every time.
* Case 3 killed the runaway alone in each round, 116.1, 110.9 and 113.8 s in, by the swap rule at 29440 MiB. sshd, rdpd, journald and tailscaled lived.
* Case 5: reclaim's longest hold 1931 us, swap's 7274 us.
* Case 4: 5075 MiB in five kinds, 1,299,200 pages checked three times with 0 bad, and a swapoff that left no area and no zswap page. The next boot found /data valid at the mount, so no check ran.
* `page refusals` stayed at 0. The boot's fifth kill, at 12:54:14, is the `docker` workload's, which puts 200 MB under a limit of 64 MiB and requires it.

The run's records are in /var/tmp/6628-v/last-20261222 on the testing host, without the run's password and rdpd's credentials.

## Case 1 with the draws' change

On 22 December from 14:42 the LENOVO ran 77340076c636 (kernel 5322eaeb9721), the milestone's branch with task 6793's change of the i915 lock, on the system `hvzy0x0d`. The release took one more kernel after it, below.

**The release's checks of the system.** `nixcheck.sh running`, the 22 programs and five units, and the workloads `packages`, `docker`, `fuse` and `apps` passed. `desktop` did not run, since the release takes one more kernel.

**A sign-in window that asks for nothing.** Case 1 began at 15:01 and stopped itself at 653 s, since a window `Sign in to Steam` was there. Steam alone in the same view, with its windows' titles read once a second, showed that window from 125 s to less than 130 s after its start and then its main window, offline. The case looks once in 30 s, so it met those seconds by chance. 19cdd2d41 has it stop only once five looks in a row have found such a window.

**Case 1.** It ran again from 15:19:49 to its end, with 4 GiB in the tmpfs. The script printed FAIL for a kill, `24801 (bash)`, that the `docker` workload makes on purpose and that came 286 s before the case began: the case read the kernel's log from the boot's first begin marker, which was the stopped run's. Read from its own marker, the log has no kill, and the kernel's count did not move over the case. Everything else in the verdict was in bounds.

| Part | SSH logins, failed | Median | Longest | Over 1, 2, 3 s |
|---|---|---|---|---|
| before the filler | 458, 0 | 0.71 s | 1.89 s | 94, 0, 0 |
| from the filler on | 476, 0 | 1.17 s | 2.18 s | 353, 6, 0 |

* The six logins over 2 s began between 15:38:36 and 15:39:35, three to four minutes after the filler came.
* Of 1678 gaps between new pictures on a clock that draws one a second, the median was 1.08 s, 35 were over 1.5 s, 4 over 2 s and the longest was 2.33 s. None of the 31 connections was dropped.
* Ping's longest gap was 0.90 s. The testing host did not stand still.
* The four programs lived to the end, swap in use was at most 8236300 kB, MemAvailable at least 869352 kB, the tmpfs read back with 0 bad pages, `page refusals` stayed at 0, and none of the real home's 272,450 files was newer than the start.

**The encoder's fall and return.** The GPU's encoder failed for 12 s in each of two connections, with Steam's client running beside the first.

| | First | Second |
|---|---|---|
| software coded the next picture after | 1.16 s | 0.09 s |
| the GPU coded again after the failures ended | 5.3 s | 4.3 s |

`pixels.py` called 2 of 85 pictures wrong. In each, one line of pixels just outside the moving window's last place, in the window that stands still, had nearly the right brightness and a wrong colour; the moving window had not covered it in that step or the ones beside it, and the next picture was right. A lost or late page would change the brightness too, so this is the video's coding of colour at the edge of what changed.

The records are in `build/runs/case1-final` and `case1-final2` of the clone that ran them, on the testing host.

## The release's last kernel

On 22 December from 16:16 the LENOVO ran 1a170f6cff46 (kernel fb5712b9756a), the kernel's files of cd3517d0c, in which an i915 buffer may take up to 32 pages at or below the min watermark, on the same system. `draw-wait.md` has the draws' proof of 16:21 on this start. What follows ran after it.

**Case 1.** It passed, from 16:37:36 for 1883 s, with 4 GiB in the tmpfs.

| Part | SSH logins, failed | Median | Longest | Over 1, 2, 3 s |
|---|---|---|---|---|
| before the filler | 461, 0 | 0.73 s | 2.27 s | 109, 1, 0 |
| from the filler on | 476, 0 | 1.22 s | 2.29 s | 370, 8, 0 |

* Of 1679 gaps between new pictures the median was 1.08 s, 41 were over 1.5 s, 6 over 2 s and the longest was 2.29 s. None of the 31 connections was dropped.
* Ping's longest gap was 0.80 s. The testing host did not stand still.
* The four programs lived to the end, swap in use was at most 7664348 kB, MemAvailable at least 569604 kB, the tmpfs read back with 0 bad pages, no process was killed for memory, `page refusals` stayed at 0, and none of the real home's 272,450 files was newer than the start.
* Beside the run of 15:19 on 5322eaeb9721, one run of each, the figures differ little and both ways: the change of the buffers' pages neither shortens nor lengthens the pictures' gaps in this load.
* Nothing records how long a graphics call takes, so the run cannot say whether one took over 1 s. The kernel's log has no line of the i915 driver's from the case. The big lock's longest wait since the start was 0.57 s, behind a fork that held it.

**The release's checks of the system.** `nixcheck.sh running`, the 22 programs and five units, and the workloads `packages`, `docker`, `fuse`, `apps` and `desktop` passed. In `desktop` the GPU retired 1324 requests in 10 s, 300 frames of H.264 were coded and 279 decoded on the video ring, and none of the tone's 218 periods was short or missed.

**The encoder's fall and return.** The GPU's encoder failed for 12 s in each of two connections.

| | First | Second |
|---|---|---|
| software coded the next picture after | 0.11 s | 0.25 s |
| the GPU coded again after the failures ended | 4.6 s | 5.2 s |

`pixels.py` called 2 of 88 pictures wrong, at the same two steps, in the same squares and along the same lines of pixels as on 5322eaeb9721: the row under the moving window's lower edge and the column right of its right edge, up to 11 of 255 off in brightness and wrong in colour. A page lost by chance would not fall on the same lines in two runs, so what is on the screen decides them, as the video's coding of colour does.

The records are in `build/runs/case1-next` and `6762-next` of the clone that ran them, on the testing host.

## Case 2 with one command at a time

On 23 December from 03:42 the fix-up's last kernel, d951f8468473 (kernel f10c39b0fe56), failed case 2 on a trial boot: four workers touched 24367 MiB, 45% of it files, for 120 s, and no worker was ended. The installed release's kernel (5a2a9b70ff62) then failed in the same way. Task 6846 read why from the records.

**The line.** Both boots had `rach2.noncq`, twice, and logged `ahci: port 0: NCQ not used: rach2.noncq`. The runs of 22 December, whose times gave the case its bounds, had queued commands. `bootwords.sh` replaces only the words it knows and had left this one on the installed line.

**What it does to the load.** At half files the touches first read the files in, and the stall begins only once enough anonymous pages have gone to swap to be wanted back. That takes some three million touches, however long they take. The disk's rate is the block layer's own, from its `request pool` lines over the touches.

| Run | Requests a second | Touches a second | The rule's 20 s began | Touches by then | Fall of SwapFree by then | Kill |
|---|---|---|---|---|---|---|
| 7a4924ffd4ce, 13:33, queued | 18,700 | 42,100 | 70 s | 2.84 million | 4325 MiB | 90.2 s |
| d2bf28c71c4c, 11:55, queued | - | 48,700 | 63 s | 3.00 million | 3591 MiB | 83.4 s |
| d2bf28c71c4c, 11:38, queued | - | 47,700 | 68 s | 3.18 million | 3737 MiB | 88.5 s |
| f10c39b0fe56, one at a time | 9,200 | 20,200 | not in 120 s | 2.42 million at 120 s | 3162 MiB at 120 s | none |

* The rule was not late: when the touches ended the load had not come as far as any of the three had when their stalls began. On the installed kernel's run the machine's full pressure over 10 s was at most 26%, by the manager's record of each second, where it stood at 24 to 27% as the rule's time began on 22 December.
* The case has no measure of a stall of its own. `judge_stall` reads the kernel's line of the kill, and without a kill it can say only that none came.
* The watermarks were the same in all the runs, `vm.watermark_scale_factor` 125 and the low mark 72448 frames.
* No change of the fix-up under `rach2/` feeds the rule. `pressure.c`, `psi.c`, `swap.c`, `zswap.c`, `filemap.c` and `filecache.c` are those of 5abdd7f231, and between 38cd0bc97 and 5abdd7f231 `stall_note` and `stall_progress` did not change.

**The control**, case 2 on the LENOVO at 04:46 (UTC+6) on a line without `rach2.noncq`, passed: a worker was ended for `stall` 74.2 s after the first touch and 20.0 s after the stall began. Half its load was files, where the two failed runs had 45%, and its record does not name the kernel.

**Case 3 on the boot of the fix-up's failed run** passed, with ping's longest gap at 3.90 s, a login of 4.77 s and one connection of the remote desktop dropped. The three are one event, from 38.9 to 44.2 s into round 1. Its 18 echoes were lost and not answered late, as a tailscaled that waits for its pages answers them, and reclaim and the disk went on meanwhile. Where they were lost is not known. Outside it the logins' median was 0.69 s, against 1.12 and 1.15 s on 22 December with queued commands, so nothing here ties the event to `rach2.noncq`.

Two guests with the stall load, their disks held to the two rates, were stopped after 40 s of touches: on the loaded testing host they made 6,100 and 4,600 touches a second and could not have reached a stall.

**The two kernels in QEMU.** Task 6847 ran case 2 alone on the installed release's kernel (5a2a9b70ff62) and on the fix-up's (f10c39b0fe56) in the guest of `stall-runaway/ahci.sh`, 16 GiB on 4 processors, with the files on a 32 GiB volume and the disk's writes held to 60 MB/s. [`stall-compare/case.sh`](stall-compare/case.sh) runs the case, [`ruleread.py`](stall-compare/ruleread.py) reads each reading of the rule through QMP, and [`report.py`](stall-compare/report.py) makes the table. Rates are medians a second over the 120 s of touches, and the pressure is the figure the rule reads.

| Files, line | Kernel | Touches | Read back, anonymous and file | kswapd's scans for a page taken | Full pressure, greatest | Seconds at 50% or more | Rule held, longest | Seconds of progress |
|---|---|---|---|---|---|---|---|---|
| 45%, `rach2.noncq` | installed | 10,534 | 123, 53 | 17.9 | 37% | 0 | 0 s | 25 |
| 45%, `rach2.noncq` | fix-up | 11,110 | 126, 47 | 18.4 | 38% | 0 | 0 s | 30 |
| 45%, queued | installed | 17,667 | 523, 412 | 13.9 | 54% | 16 | 7 s | 34 |
| 45%, queued | fix-up | 17,551 | 533, 281 | 13.1 | 54% | 14 | 3 s | 28 |
| 50%, `rach2.noncq` | installed | 9,798 | 0, 13 | 13.5 | 27% | 0 | 0 s | 11 |
| 50%, `rach2.noncq` | fix-up | 6,057 | 10, 11 | 11.8 | 43% | 0 | 0 s | 16 |

* No run ended a worker. With `rach2.noncq` the pressure was missing at every reading; with queued commands the stall was only beginning when the 120 s ended.
* At 45% the two kernels do the same, and the word alone moves the touches from some 10,800 to 17,600 a second. At 50% the fix-up's one run fell from 16,000 touches a second at first to a median of 4,220 from 57 s on, which nothing here explains.
* Each row is one run. The three runs of each that were planned, and those at 6%, were not made: the LENOVO's control had answered, and the testing host's WSL restarted at 04:52.
