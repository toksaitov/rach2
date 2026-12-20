# The SSH probe's long answers in case 1 of #6628

Task #6644 asked what held the SSH probe's path for 3.1 to 4.0 s three times under #6628's case 1 on the Lenovo. The longest, probe 3 at 07:50:32, waited for the disk. In 3 s, 431 threads began to wait for a request slot on the Lenovo's SSD. The request pool woke every waiter at each answer and gave the slot to whichever ran first, so a thread could lose any number of turns. The machine did not stop: the big lock was taken and given back throughout, and no hold in the probe's window reached 50 ms. The pool now gives each slot it frees to the caller that has waited longest and wakes that caller alone, as Linux's wait for a tag does. In QEMU, under 400 readers of the disk, the probe's longest read on the milestone's kernel fell from 1,140 and 1,533 ms to 192 ms in two runs of each. Probes 1, 2 and 4 met no such queue. Probe 1 is the slowest of the start-up's spread of logins. Probes 2 and 4 fell among holds of the big lock of up to 569 and 374 ms while the desktops ended. The trial's longest hold, 1,742 ms by pool-spawner, fell on a probe of 2.85 s at 07:21:14, not on any of the three.

## Results

The evidence is on the testing host: `/var/tmp/6628-case1` holds `ssh.log` (each probe's start, end and status), `ping.log` (`ping -D` every 0.2 s), `netconsole.log` (the trial boot from line 21423) and `case-1.txt`. `/var/tmp/6628-m/6644` holds `bkl-long.log`, the trial's drain of `bkl/long` each second, and `samples`. `/var/tmp/6628-m/run` holds `rdp.log` and `windows`. Times are UTC+6.

The logs keep three clocks. The host's logs stamp wall time, and the kernel's records stamp kernel time. `bkl/long`'s `clock_us` is the processor's time-stamp counter over its calibrated rate. It counts from the processor's reset, so it runs some 7.3 to 8.8 s ahead of kernel time, and it cannot be read as kernel time. Wall time is kernel time plus 1797729305.07 s, or up to half a second more: the host noted case 1's start at 1797729410.865, and one login later the kernel stamped the case's begin at 105.948. Wall time is the ring's clock plus 1797729297.8 s or a little less: each of RDP's connections exits on the ring at 160.233 and 221.882, 297.978 and 297.800 s before `rdp.log` notes its end. The windows on the ring's clock below reach one second past each end of a probe.

| Probe | Wall time | Took | Kernel time | Waits for a slot | Big lock's longest hold |
|---|---|---|---|---|---|
| | 07:21:14 | 2.85 s | 368.5-371.9 | none | 1,742 ms, pool-spawner |
| 1 | 07:24:39 | 3.68 s | 574.3-578.5 | none | under 50 ms |
| 2 | 07:27:58 | 3.11 s | 772.6-776.2 | none | 569 ms, labwc, among 7 of 50 ms or more |
| 3 | 07:50:32 | 3.97 s | 2126.6-2131.1 | 431 | under 50 ms |
| | 07:51:58 | 2.54 s | 2213.0-2216.1 | none | 572 ms, jetbrainsd |
| 4 | 07:52:01 | 3.45 s | 2215.6-2219.6 | none | 374 ms, .NET Server GC, among 12 |

Probe 3 waited for the disk. The kernel logged 431 first waits for a request slot on the SSD from 2126.628 to 2129.596, all "the device holds its share", a device's share being 8 of the pool's 16 requests. Of them, 138 came by 2126.944 and 293 from 2127.920. The rest of case 1's 2,300 s logged 110, at most 39 in any 10 s. The probe began at 2126.6 to 2127.2. Ping went unanswered from 1797731432.474 to 434.065, kernel 2126.9 to 2129.0, and the six requests sent in that time were answered together at its end, 1,392 ms down to 178 ms late. Tailscale, which carries ping, SSH and RDP to the Lenovo, runs in user space, so a fault of tailscaled's waits in the same queue as any other. Memory was short: between the samples at 2121.52 and 2127.00, MemAvailable was 0, 538 pages went to swap and 5,292 to zswap, and case 1 counted 495,595 file refaults in all. The probe's path is tailscaled, sshd, PAM and a NixOS shell, whose programs come from the root image, a file on the SSD's ext2 read through a loop device; each page it faulted back in took a request behind the queue.

The kernel did not stop. The ring holds DefaultDispatch's holds at 2134.258, 2135.374, 2135.937 and 2136.509 on its clock and kswapd's at 2134.645 and 2134.741, each 16 to 24 ms, inside ping's silence, 2134.7 to 2137.3 on that clock. The earlier reading of a stop rested on two signs that the disk explains. The 0.58 s with no record, 2126.944 to 2127.528, is reclaim's lines held back by their rate limit ("1260 records held back"). Some 33,000 frames came free in that half second, and the ring has no hold of 50 ms or more then, so whatever freed them did not hold the machine. The programs that watched the machine waited as the probe did. The drain of `bkl/long`, a shell loop that runs `cat` and `sleep` from the root image, collected 2.25 s of rows in one round there, where its rounds around it took 1.1 s. The sampler took 8.1 s for one round of 5.8 s on average, though its longest, 12.6 s, came in the start-up.

Probes 1 and 2 belong to the start-up of the four programs, where loop m's trial saw a load average of 63 and 88 runnable processes, as loop v's record at 23c56a525 reads it. From 07:17 to 07:28 the 326 probes took 1.04 s on average, 29 over 1.5 s and 2 over 3 s, with 2.85 s at 07:21:14, 2.62 s at 07:25:39 and 2.95 s at 07:26:26 between them. A NixOS login wakes sshd, its session process, PAM, logind, systemd and D-Bus in turn, each behind 22 runnable threads a processor. Probe 2 came 18 s after Unity ended with status 139 (#6643), while its desktop's mounts went, and met seven holds of the big lock of 50 ms or more, labwc's of 569 ms and Xwayland's of 338 ms among them. Probe 4 came as the three other desktops ended on their own clocks, 2,100 s after their start, as #6643 found, with 12 holds of 50 ms or more; the 572 ms hold by jetbrainsd fell on the probe just before it.

## Design

A caller that found no room in the request pool slept on one wait queue, `pool_wq`. Every answer, freed request and quarantine woke all of it, the interrupt's answers among them. With 431 waiters, each answer woke 431 threads. Each took the pool's lock to look, one found the slot, and the rest slept again, in the order the scheduler ran them. Under 88 runnable threads on 4 processors a caller could lose any number of rounds, and the herd's turns took processor time from the threads that had work. Linux's wait for a tag sleeps exclusively and wakes its waiters in turn (`lib/sbitmap.c`).

The pool now keeps a list of its waiters in the order they came, each asleep on a wait queue on its own stack (`rach2/sys/block/request.c`). Each event that may make room runs `turn_give`. It walks the list from its head, gives each waiter that the pool and its device's share have room for a turn, which holds that room for it, and wakes that waiter alone. A waiter whose device's share is full is passed over for one behind it whose device has room. A new caller of a device with waiters takes no room before them. The walk stops at the first waiter that finds the pool full, and passes over the rest of a full device's waiters by their count, so a wake costs about as much as the waiters it wakes, whatever the list's length. The rules that end a wait nothing else ends are kept: a stalled device's waiters, and every waiter when only a late answer could make room, are woken to look and leave with `EIO`. The waits for the reserved request and for `block_settle` stay on `pool_wq`.

A deeper share is not the answer. With `rach2.blockpool=64` on the trial's kernel, 400 readers did a fifth fewer reads, the probe's longest read grew from 836 to 1,091 ms, and the longest load from 11.6 to 15.4 s.

## Building

`appload.c` is a static musl program: `RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -O2 -Wall -static dev-log/92-apps/ssh-holds/appload.c -o build/tmp/6644/appload -lpthread`. Its disk loads are:

* `appload herd PATH THREADS SECONDS [DROP]`: THREADS readers, reader N reading file N of PATH, a file or a directory of up to 1,024 files, a random page at a time.
* `appload probe FILE MS SECONDS`: every MS ms, drop one random page of FILE from the cache, read it again and time the read; prints each read of 100 ms or more and a summary.
* `appload load FILE PAGES MS SECONDS`: every MS ms, drop FILE, map it and touch PAGES pages, as a program's start faults its pages in; prints each load of 500 ms or more and a summary.
* `appload boot DEV THREADS SECONDS`: as a guest's first program, mount ext2 DEV at `/data`, run `herd /data/herd THREADS`, and from 2 s `probe /data/probe 100` and `load /data/load 64 500` for SECONDS less 4; print `/proc/disk` and power off.
* `appload dead DEV GOOD THREADS SECONDS`: mount GOOD and run 100 herd readers on it, while THREADS readers each read one page of DEV; print how many got `EIO` and the longest wait, and power off.

The disk is 3 GiB with one ext2 partition holding `herd/`, 400 files of 4 MiB, `probe` of 256 MiB and `load` of 8 MiB, all random:

```
T=build/tmp/6644; mkdir -p $T/fill/herd
for i in $(seq -w 1 400); do head -c 4194304 /dev/urandom > $T/fill/herd/f$i; done
head -c 268435456 /dev/urandom > $T/fill/probe; head -c 8388608 /dev/urandom > $T/fill/load
dd if=/dev/zero of=$T/disk.img bs=1048576 count=0 seek=3073
build/tools/image/mkmbr --lba $T/disk.img 2048:6291456:83
. tools/setup/e2fsprogs_path.sh
mke2fs -q -F -t ext2 -b 4096 -E offset=1048576 -d $T/fill $T/disk.img 786432
```

The root is an 8 MiB KRFFS made with `mkfs.krffs` and staged with `stageimage.krffs` from the one manifest line `file 0755 /appload PATH`. The guest is `qemu-system-x86_64 -accel kvm -cpu host,invtsc=on -m 4096 -smp 4 -kernel KERNEL -initrd root.krffs -drive file=disk.img,format=raw,if=none,id=d0,cache=unsafe -device ahci,id=ahci -device ide-hd,drive=d0,bus=ahci.0 -display none -serial stdio -monitor none -no-reboot -nodefaults`, and 25 s after the start, `exec /appload boot /dev/disk0p1 400 60` at the shell on the serial line. The dead device's check adds a second partition of 64 MiB, `mkmbr --lba disk2.img 2048:6291456:83 6293504:131072:83`, boots with `rach2.blocklag=1 rach2.blockdead=2`, and runs `exec /appload dead /dev/disk0p2 /dev/disk0p1 200 40`.

`run.sh up DIR` boots the x86-64 kernel with 16 GiB, 4 processors, an AHCI disk with a 12 GiB ext2 `/data` and 8 GiB of swap, zswap and case 1's settings, and copies `appload` and `memload` from DIR's parent; `run.sh load DIR SECONDS` runs case 1's stand-in with SSH probes from the host; `run.sh down DIR` stops the guest and removes its disk. `spin.sh DIR N SECONDS` times logins under N spinning shells.

## Tests

The loads of loop v at 23c56a525, on the trial's kernel with dropbear in place of NixOS's sshd, brought back no long probe: case 1's stand-in for 600 s gave 374 probes, the longest 0.36 s; 400 readers of one 1.5 GiB file gave 0.15 s; and 88 spinning shells gave 0.45 s. One file's readers take turns on ext2's node lock, which a read holds across its transfer, so they never filled the pool.

One file per reader fills it. `appload boot` on the trial's kernel, which the task branch at 23c56a525 builds byte for byte, and on the same with this change, under KVM on the testing host:

| Kernel | Readers, seconds | Herd's reads | Probe's reads: mean, longest | Loads of 64 pages: mean, longest |
|---|---|---|---|---|
| trial | 8, 30 | | 2.7 ms, 31 ms | 186 ms, 219 ms |
| trial | 64, 30 | 166,416 | 38.8 ms, 467 ms | 3,583 ms, 5,270 ms |
| with the change | 64, 30 | 187,888 | 15.6 ms, 99 ms | 736 ms, 799 ms |
| with the change | 64, 30 | 160,240 | 18.5 ms, 102 ms | 842 ms, 956 ms |
| trial | 400, 60 | 133,936 | 173.1 ms, 836 ms | 9,642 ms, 11,619 ms |
| trial, `rach2.blockpool=64` | 400, 60 | 104,304 | 228.9 ms, 1,091 ms | 11,949 ms, 15,416 ms |
| with the change | 400, 60 | 224,032 | 167.8 ms, 512 ms | 6,050 ms, 6,855 ms |
| with the change | 400, 60 | 198,368 | 181.5 ms, 655 ms | 6,869 ms, 7,207 ms |

The milestone's head at 823cd694b, whose memory changes since the trial make every run faster, without and with this change, the runs taken in turn:

| Kernel | Readers, seconds | Herd's reads | Probe's reads: mean, longest; 90% within | Loads of 64 pages: mean, longest |
|---|---|---|---|---|
| head | 400, 60 | 297,760 | 107.7 ms, 1,140 ms; 404 ms | 4,943 ms, 5,588 ms |
| with the change | 400, 60 | 345,312 | 78.9 ms, 192 ms; 134 ms | 4,265 ms, 4,484 ms |
| head | 400, 60 | 310,944 | 145.6 ms, 1,533 ms; 503 ms | 5,316 ms, 7,123 ms |
| with the change | 400, 60 | 343,488 | 79.2 ms, 192 ms; 133 ms | 4,281 ms, 4,466 ms |
| head | 64, 30 | 160,656 | 25.7 ms, 348 ms; 290 ms | 1,800 ms, 3,356 ms |
| with the change | 64, 30 | 185,568 | 13.8 ms, 33 ms; none of 100 ms | 709 ms, 750 ms |

The 90% figure is of the probe's reads of 100 ms or more. With the change a read waits for the length of the queue before it at the disk's rate, so the probe's reads take nearly the same time each; without it the same mean hides reads that lost many turns. On the trial's kernel at 400 readers the mean did not fall, 168 and 182 ms against 173 ms, while the longest read and load did.

A dead device still releases its waiters. With 200 readers of a partition that answers nothing and 100 herd readers on the disk beside it, all 200 got `EIO`, the longest after 5,168 ms, one "device stalled: waiter released with EIO" was logged, and the herd went on to 20,800 reads at 40 s. The machine cases' `lagprobe pool`, `dead` and `queue`, run alone with their options from `tests/cases/machine.mount.json`, printed `LAGPROBE OK`; `pool` and `queue` logged "the device holds its share", and `dead` "1 slots quarantined" and "waiter released with EIO". Both kernels link.

## Limits

* The change has not run on the Lenovo. A trial of case 1 there would show the queue in the pool's wait lines, which now give the longest wait in each five seconds, and in the SSH probe's times.
* The AHCI driver uses one command slot, so the SSD serves one request at a time; Linux queues up to 32 with NCQ. With 431 waiters a read waits for some 431 commands before it, in any order.
* ext2 holds a file's node lock across a read's transfer, so the readers of one file take turns.
