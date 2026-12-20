# The SSH probe's long answers in case 1 of #6628

Task #6644 asked what held the SSH probe's path for 3.1 to 4.0 s three times under #6628's case 1 on the Lenovo. Of the slow probes, only one, at 07:50:32, came with a stop of the machine: nothing answered ping for 1.4 s and the kernel stamped no record for 0.58 s. The two in the start-up, at 07:24:39 and 07:27:58, are the slowest of an even spread of logins under 88 runnable threads on 4 processors, with ping answered throughout. The stop's holder is named only by the trial's drain of `bkl/long`, which stays on the Lenovo in `/data/trial/6628/long.log` because case 2 left the machine unreachable (#6646). Three loads in QEMU did not bring back a stop.

## Results

The evidence is in `/var/tmp/6628-case1` on the testing host: `ssh.log` (each probe's start, end and status), `ping.log` (`ping -D` every 0.2 s), `netconsole.log` (the trial boot from line 21423) and `case-1.txt`. Case 1 began at kernel 105.948 s, 07:16:52 UTC+6, and case 2 at 2414.628 s, 07:55:21, so a wall time is 1797729306.05 + k s from the epoch, up to 1.3 s later. Times below are UTC+6.

| Probe | Wall time | Kernel time | Took | Ping | Kernel records |
|---|---|---|---|---|---|
| 1 | 07:24:39 | 573.9-577.6 | 3.68 s | no reply over 20 ms | none from 293 to 687 s |
| 2 | 07:27:58 | 772.2-775.3 | 3.11 s | up to 449 ms, 771.9-773.9 | Unity's gvfs mount detached at 773.724 |
| 3 | 07:50:32 | 2126.2-2130.2 | 3.97 s | none for 1.59 s | none from 2126.944 to 2127.528 |
| 4 | 07:52:01 | 2215.1-2218.6 | 3.45 s | none for about 0.8 s at 2213.97 | the desktops' mounts detached, 2214.86-2220.5 |

Probes 1 and 2 belong to the start-up of the four programs, when loop m saw a load average of 63 and 88 runnable processes. From 07:17 to 07:28 the 326 probes took 1.04 s on average, 29 over 1.5 s, 9 over 2 s, 5 over 2.5 s and 2 over 3 s, with 2.85 s at 07:21:14, 2.62 s at 07:25:39 and 2.95 s at 07:26:26 between them: one spread, not two outliers. Ping stayed under 20 ms through probe 1, and the Lenovo's network card is polled by the tick's part under the big lock, so no long hold of the big lock fell in it. A NixOS login wakes sshd, its session process, PAM, logind, systemd and D-Bus in turn, each waiting behind 22 runnable threads a processor. From 07:28 to 07:49 the probes took 0.3 to 0.4 s and after 07:52 0.19 s. Probe 2 comes 18 s after Unity ended, at about 07:27:40 with status 139 (#6643), while its desktop's mounts went.

Probe 3 has a stop. Ping's request 10311 was answered at 432.474, the next six went unanswered and all came back at 434.065 to 434.072 with times of 1392 ms down to 178 ms, so the machine answered nothing for 1.59 s. The kernel's records show the same stop. Before it, direct reclaim ran at about 250 passes a second, each taking 3 to 32 frames from the caches at 78,000 to 79,000 frames free. At 2126.628 to 2126.944, 138 threads began to wait for a request slot on the disk ("the device holds its share"). Then no record was stamped until 2127.528, when reclaim ran again with 112,232 frames free and 1,260 lines held back since 2122.6. At 2127.920, 293 more threads waited for a slot. Some 33,000 frames, 130 MiB, were freed during the stop, and no reclaim ran from 2127.75 to case 2's start, so whatever held the machine also gave back memory in one piece. Case 1's end steps came later: its loop ran to 2302 s, about kernel 2408, and only then were the cycler stopped and the tmpfs read back.

Probe 4 comes as the three desktops end on their own clocks, 2100 s after their start, as #6643 found.

## Design

The hold at probe 3 freed memory in one piece while it held the tick's work off. In the code, two paths fit that and give no way inside:

* The i915 shrinker (`i915_gem_shrinker_scan`) runs from reclaim under the big lock. It frees the deferred objects (`i915_gem_free_deferred_atomic`) and purges DONTNEED objects (`i915_gem_shrink_walk`) with `gem.no_yield` set. Each purge (`i915_gem_object_truncate`) makes four `paging_zap_device` walks, and each walk visits every thread record and every region of every address space (`walk_where`). The IDEs' JVMs and Steam's helpers have thousands of regions, and Mesa marks its cached buffers DONTNEED. reclaim-lock.md found a kswapd hold of 116 ms in this shrinker's walk.
* A process exit's teardown, which gives way after each leaf table (`free_user_pages`), cannot hold the lock this long by itself.

Neither is shown. The trial drained `bkl/long` every second into `/data/trial/6628/long.log` on the Lenovo, and its rows give the holder's command, vector, system call and eight return addresses, against kernel time.

## Building

`appload.c` is a static musl program: `RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -O2 -Wall -static dev-log/92-apps/ssh-holds/appload.c -o build/tmp/6644/appload -lpthread`. `run.sh up DIR` boots the x86-64 kernel under KVM with 16 GiB, 4 processors, an AHCI disk with a 12 GiB ext2 `/data` and 8 GiB of swap, zswap and case 1's settings, and copies `appload` and `memload` from DIR's parent; `run.sh load DIR SECONDS` runs case 1's stand-in with SSH probes from the host; `run.sh down DIR` stops the guest and removes its disk. `spin.sh DIR N SECONDS` times logins under N spinning shells.

## Tests

The x86-64 kernel at milestone head 0f0a40cdf, byte for byte the trial's (SHA-256 f6010f28d404), in QEMU under KVM on the testing host, with dropbear in place of NixOS's sshd:

| Load | SSH probes | Longest | Tick's longest wait | Longest hold of the big lock |
|---|---|---|---|---|
| `run.sh load`, 600 s: four 1.5 GiB programs of 16 threads, from 300 s 2 GiB in tmpfs and a 4 GiB cycler | 374, none failed | 0.36 s | 65 ms | 45 ms, appload |
| the same for 300 s with 22 threads each and a system call every 4 touches | 186, none failed | 0.19 s | 53 ms | 43 ms |
| 400 readers of a 1.5 GiB file, dropped from the cache each second, 60 s | 30 | 0.15 s | 24 ms | none of 16 ms |
| 88 spinning shells, 60 s, load average 58 | 30, none failed | 0.45 s, mean 0.37 s against 0.11 s idle | | |

The first load reclaimed directly (pgscan_direct 1.38 million), swapped through zswap (1.55 million pages out) and had 41 threads wait for a request slot at once, with no stop; reclaim's longest hold was 8.8 ms. dropbear's holds of 25 to 35 ms were writes to the serial console, which QEMU makes slow. Under 88 runnable threads a login took 3.4 times its idle time. None of the loads has a GPU, so the i915 paths above never ran.

## Limits

* The holder of probe 3's stop needs `/data/trial/6628/long.log` from the Lenovo, copied to `/var/tmp/6628-case1/bkl-long.log`, with `w/samples`, `w/cycler.out` and `w/tmpfs.out` of `/data/trial/memaccept-20261220T061559` beside it, and `build/x86_64/rach2/kernel.debug` of `make ARCH=x86_64 rach2` at a5ba6ea03 or 0f0a40cdf, whose `kernel` has the trial kernel's SHA-256, to resolve its addresses.
* A load that reproduces the stop in QEMU needs i915's objects, which only the Lenovo has; virtio-gpu's shrinker is a different path.
