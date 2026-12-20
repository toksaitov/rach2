# Native command queuing on the AHCI disk

[Issue #6663](https://github.com/toksaitov/rach2/issues/6663): in #6628's case 3 on the Lenovo at 96d0cb52a ([memaccept-trial.md](memaccept-trial.md), "Cases 3 to 5 again"), each round filled the 16 GiB swap partition at about 58 MB/s and ended 283.6, 224.7 and 245.5 s in, where Debian on the same disk ends its rounds 58.3 to 60.5 s in ([memaccept-debian.md](memaccept-debian.md)). The disk was handed one command at a time. The AHCI driver now queues up to eight commands at once on a disk whose IDENTIFY reports native command queuing, as Linux's libata does, and keeps one command at a time on any other.

## What held the swap-out

The Lenovo's kernel log of that run, `target/kmsg-3.log` in /var/tmp/6628-v/cases345 on the testing host, has the request pool's line every 5 s through case 3's three rounds, 85 lines:

* The device held its whole share of the pool, 8 requests, all 8 in flight, in 61 lines, and 4 to 7 in the rest.
* The disk answered 1,742 to 21,544 requests in 5 s, 11,906 at the median: 0.42 ms a command, one at a time.
* The oldest request in flight was 3 ms old at the median and 9 ms at most, about eight commands' time: each request waited behind the others at the port.
* Callers waited for one of the device's slots 9,168 times in 5 s at the median, the longest wait 12 ms at the median and 57 ms at most.
* No request was overdue or quarantined, and the driver logged no error.

The disk was never idle and never slow to answer one command. The driver gave it one command at a time, so every caller, the swap writer among them, waited first for a slot of the device's share and then for the commands ahead of it at the port, and the disk's rate was one command's latency, about 2,400 commands a second. Linux's libata gives the same disk as many commands as it reports it can hold.

**The estimate.** With eight commands in flight a solid-state disk works on several at once, from different flash, so its rate is set by the flash and the 6 Gb/s link and not by one command's 0.42 ms. The writer's time per request is almost all wait, for a slot and for the port, and that wait shrinks with the commands the disk answers a second. At two to four times today's answers a second, a round would end in roughly 70 to 140 s. The rest of the way to Debian's 60 s is the writer's own: it encrypts a run with nothing of its own in flight, a third of its time in QEMU ([swap-runs.md](swap-runs.md)). This is an estimate from the log; the Lenovo's step below measures it.

## The change

The contract is in [the block layer's Readme](../../rach2/sys/block/Readme.md); in short:

* `ahci_ncq_depth` takes the depth from IDENTIFY as `ata_dev_config_ncq` does: the least of the device's queue depth, the controller's slots and 8, the pool's share of one device. A controller without CAP.SNCQ, a device without NCQ, a depth of 1, `rach2.noncq`, a model in libata's no-NCQ list, and a controller without 64-bit addressing on x86-64 keep one command at a time. The boot logs `ahci: port N: NCQ, D commands at once` or why not.
* A read, and a write that owes no flush, start as READ or WRITE FPDMA QUEUED in the lowest free tag, PxSACT before PxCI as `ahci_qc_issue` sets them. A request that shares a sector with a queued write, or a write that shares one with a queued read, waits, so that two transfers of a sector reach the disk in order. A flush, and a write that ends with one, wait until the queued commands have ended and then run alone, as `ata_std_qc_defer` defers them, so a flush covers every write answered before it.
* The interrupt completes each tag that has left PxSACT. A fatal error recovers the port and reads the device's queued-command error log, page 10h. The tag the log names ends with EIO, as a command that runs alone and fails does, and the others run again alone. With no log, or a log that names no command in flight, the port is reset with COMRESET, which ends every command the device still holds, and they all end with EIO.
* A polled command finishes the queued ones first, within five seconds. `/proc/disk` counts the queued commands, those issued beside others, the most at once and their errors.

Two faults were found and fixed on the way, both in QEMU:

* The command header type was 16 bytes where AHCI's is 32, so the driver wrote slot N's header 16N bytes into the list, where the controller reads it at 32N. Slot 0, the only one used before, hid it. QEMU then read another slot's table and logged `NCQ slot (1) did not match the given tag 2`, and seven reads were never answered. The header now has its four reserved words.
* The first failure handling ran every command in flight again alone, the failed one too. QEMU has no READ LOG EXT, and after one queued command fails it goes on with the others; stopping the engine does not end them, only a port reset does. In ahcisafe's `abort`, where QEMU fails writer 1's write 64 once, the retry succeeded, the write was acknowledged and its writer got no EIO. Run again alone, a write the disk had failed could also have been followed by QEMU's own late copy of a command still in flight. Both are gone with the handling above.

## Proof in QEMU

On the testing host on 20 December 2026, under KVM unless named, x86-64 unless named.

**The host test.** `tests/host/ahci_hosttest.c` models queued commands: the slot's header and table, PxSACT, Set Device Bits, a device's failure with its log, QEMU's failure without one, and a COMRESET that ends the queued commands. Its rows check the depth and every reason for none, eight reads in flight each in its tag's slot, completions out of order, the order of transfers of one sector, flushes alone, a failure the log names, one with no log, and the drain. It passes; with the 16-byte header 13 rows fail, and with the first failure handling 7.

**Reads under a herd.** appload ([ssh-holds.md](ssh-holds.md)) in a guest with no init, 4 GiB, four processors, its root a KRFFS image of appload alone and a 1.1 GB AHCI disk of 128 files of 4 MiB: `appload boot /dev/disk0p1 128 30`, 128 readers for 30 s beside a probe and a loader.

| | NCQ | `rach2.noncq` |
|---|---|---|
| The herd's reads in 30 s | 317,040 | 183,184 |
| The probe's read, mean and longest | 12.7 ms, 22 ms | 24.5 ms, 74 ms |
| The loader's loads, mean | 824.8 ms | 1,372.2 ms |
| Queued commands, beside others, most at once, errors | 311,239, 274,038, 8, 0 | none |

**A dead device.** The same guest with `rach2.blocklag=1 rach2.blockdead=2` and `appload dead /dev/disk0p2 /dev/disk0p1 200 40`, as #6644's lagprobe checks: with NCQ 200 readers, all 200 answered EIO, the longest in 5,166 ms; with `rach2.noncq` the same, 5,196 ms.

**The data-safety cases**, ahcisafe (#6664), `check.py abort stall reset cut`, under TCG: all four pass on x86-64 and on i686. In `abort` the console logs READ LOG EXT refused, `queued commands failed: ... no log; the port was reset, and 1 failed`, and writer 1's write 64 was answered EIO and not acknowledged; on x86-64 1,052 commands went queued, 274 beside others, at most 7 at once. In `stall` 8 slots were quarantined and every writer ended with EIO. `cut` judged 50 cuts of QEMU's write log on x86-64 and 51 on i686. The same `abort` on the first failure handling failed: writer 1 acknowledged all 4,000 writes and got no EIO.

**The memory list's cases 3 and 4** in the swap-runs guest ([swap-runs.md](swap-runs.md)): os-real's image, `CPU=host,invtsc=on,avx512f=off,pku=off`, the disk on AHCI with a 4 GiB ext2 volume at `/data` and an encrypted swap partition, [`swap-runs/prep.sh`](swap-runs/prep.sh)'s settings.

With the Lenovo's 16 GiB and 16 GiB of swap, each kernel on a fresh boot, `accept.sh run -x ping,rdp -c 3,4 -n 1` with NCQ and `-c 3 -n 1` without; the readers did not run, since the fresh guest had no `/data/ml`:

| | NCQ | `rach2.noncq` |
|---|---|---|
| Case 3, one round | PASS: the runaway alone killed 55.2 s in, by no progress, 16,776,772 kB swapped | PASS: the same 54.1 s in, 16,776,856 kB swapped |
| Case 3's SSH probes, failed, longest | 29, 0, 0.15 s | 28, 0, 0.94 s |
| Case 4 | PASS: 5095 MiB in five kinds, 1,304,320 pages checked three times, none bad; swapoff left no area, no zswap page and SwapTotal 0 | not run |
| Case 4's SSH probes, failed, longest | 136, 0, 0.14 s | - |
| `/data` after, `e2fsck -fn` | clean | clean |
| Queued commands, beside others, most at once, errors | 1,627,284, 230, 4, 0 | none |

* Alone, the swap writer is the disk's only caller and keeps one request in flight, so 230 of 1.6 million commands went beside another and the round took the same time either way. On the Lenovo it shares the disk with every process whose pages come back from swap or its files.
* With 8 GiB and 8 GiB of swap, beside [`swap-runs/readers.sh`](swap-runs/readers.sh)'s 64 readers once their files were written, one round each: with NCQ the round ended 58.8 s in, swap filled in 36.6 s and the readers read 6,056 times a second; with `rach2.noncq` 46.4 s, 31.5 s and 3,450 a second. The readers read three quarters more, and the swap-out was no faster. QEMU's disk is the host's page cache, so a command there costs the emulator's time and not a flash's latency, and QEMU cannot show what the Lenovo's disk gains.
* In an 8 GiB run with QEMU's trace of every queued command, 35.0% of 1,795,544 reads and 14.9% of 59,660 writes were issued beside other commands, at most 4 writes at once; case 4 checked 648,960 pages three times with none bad, and `e2fsck -fn` found `/data` clean.

**The suites on an AHCI disk**, the ext2 ones and the driver's own, `ARCH='i686 x86_64' tests/run grow large bootorder metal installer-repair diskpolicy queue stress-ahci disk-q35 parts bus fatwrite` under TCG: all 24 passed. save-update, which needs the GNU root's Wine, and assign, a suite of VFIO, did not run.

## At the milestone head, at the Lenovo's rate

Task 6674 found the cause of the early kills that task 6669's soak met in case 2 with queued commands: task 6668's slow ticks, not the driver ([first-pass.md](first-pass.md)). The task was then proved again on 20 and 21 December from 23:10 (UTC+6), merged into the milestone head 6b767654d as cb49e43e5, whose x86-64 kernel's SHA-256 is 35d8f4ac885b, and, for the last boot, into the head addbb7455 as 9d182d560, whose kernel's is 72f8d2105220, which adds task 6676's ranking of the reserve.

**The data-safety cases** at cb49e43e5, `ARCH='i686 x86_64' tests/run ahcisafe` under TCG: abort, stall, reset and cut passed on both. `check.py --keep abort` on x86-64 logged `NCQ, 8 commands at once` and `queued commands failed: status 0x40000000, no log; the port was reset, and 1 failed`, with 1,088 commands queued, 262 beside others, at most 5 at once and 1 queued error.

**The memory list's cases 2 and 3** in [`stall-runaway/ahci.sh`](stall-runaway/ahci.sh)'s guest, its disk's writes held to 60 MB/s, near the Lenovo's 58 MB/s, by [`stall-runaway/soak.sh`](stall-runaway/soak.sh), each boot fresh, with `ahci: port 0: NCQ, 8 commands at once`. The columns give the case's kill, ping's longest gap and the SSH probes, those failed and the longest.

| Kernel, boot | Case 2: the stall load's kill; the load that makes progress | Ping | SSH | Case 3: each round's kill, s after it began | Ping | SSH |
|---|---|---|---|---|---|---|
| cb49e43e5, 1 | its worker 21.6 s after the touches began, PASS; no death | 0.71 s | 121, 1, 24.18 s | the runaway alone: no progress 321.4, out of memory 308.5, no progress 335.3, each with 16.6 GB swapped | 1.63 s | 458, 4, 11.52 s |
| cb49e43e5, 2 | its worker 46.1 s after, FAIL on the case's 40 s; no death | 0.52 s | 138, 2, 19.96 s | | | |
| cb49e43e5, 3 | its worker 46.1 s after, FAIL on the case's 40 s; no death | 0.94 s | 148, 2, 10.13 s | | | |
| cb49e43e5, `rach2.noncq` | no kill, FAIL; no death; the stall load's least touches in 5 s 615 | | | | | |
| 9d182d560 | its worker 36.5 s after, PASS; no death | 0.60 s | 134, 0, 24.10 s | the runaway alone: stall 326.5, 315.1, 314.7, each with 16.6 GB swapped | 0.59 s | 447, 4, 22.42 s |

* No kill took a wrong process. In case 2 the stall rule ended a worker of the stall load each time with queued commands, and none of the load that makes progress died; in case 3 it ended the runaway alone in every round, and each round filled swap, where task 6669's soak with queued commands ended its rounds by stall at 1.0 to 1.9 GiB.
* The two late kills of case 2 are the stall rule's test of progress (`stall_progress`, pressure.c) at this disk's rate. From the touches on, its window held about 131,000 pages sent to swap against 3,300 to 7,500 of the working set read back, a ratio of about 36 falling to 16; each reading of 16 or more starts the rule's 20 s again, so its time began 27 and 26 s after the touches, when the ratio fell under 16, and the kill came 20 s later. With one command at a time the same window read 10.7 to 134.1 and the rule killed nothing, as at the head c342dc620 in task 6673's soak; with queued commands before this head, task 6673's soak killed 48.7 and 75.7 s after the touches.
* Case 3's failed SSH probes fell in the last 22 s of rounds 1 and 3 at cb49e43e5, and of rounds 2 and 3 at 9d182d560, as swap filled, and once 133 s into round 3 at cb49e43e5: the stops through case 3's fill that task 6665 owns.
* No guest logged a queued-command failure, an overdue request, a quarantine, a soft lockup or a BUG.

The records are in /var/tmp/6663 on the testing host: c23-1, c2-2 and c2-3 for cb49e43e5, c2-noncq for its control and h2-c23 for 9d182d560, each with the run's files, `rule.log`, `serial.log` and `bkl-long.log`.

## The step on the Lenovo

The step, a boot of the task's kernel and one round of case 3, is written on #6663. It reads the round's time against 224.7 to 283.6 s, the pool's answers in 5 s against 11,906, and `/proc/disk`'s queued counters, with no queued error, overdue request or quarantine. The change reaches the Lenovo with a later update, after its trial there.

## Left

* The writer keeps one request in flight and encrypts its next run while the disk is idle; a second request in flight would overlap the two ([swap-runs.md](swap-runs.md)).
* The queue is at most 8 deep, the request pool's share of one device, where SATA allows 32.
* A failure the device's log does not name fails every command in flight with EIO, where libata retries those it does not blame. Only QEMU, of the machines here, has no log.

## Use

From the repository's root on the testing host. The host test, alone:

    cc -std=c99 -D_DEFAULT_SOURCE -D_FORTIFY_SOURCE=0 -fsanitize=address,undefined -g -O1 \
        -DRACH2_HOSTTEST -Wno-empty-body -ffreestanding -I utils -I krffs -I tests/host/compat \
        -iquote rach2/sys -iquote rach2/sys/arch/x86 -iquote rach2/sys/arch/i686 \
        -iquote rach2/sys/lib -iquote rach2/sys/proc tests/host/ahci_hosttest.c \
        rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c tests/host/compat/spinlock_host.c \
        -o build/tmp/ahci_hosttest && build/tmp/ahci_hosttest

The data-safety cases on each architecture:

    make ARCH=x86_64 rach2 build/x86_64/images/ahcisafe-test.krffs
    make ARCH=i686 rach2 build/images/ahcisafe-test.krffs
    python3 -I tests/system/ahcisafe/check.py abort stall reset cut
    python3 -I tests/system/ahcisafe/check.py --arch i686 abort stall reset cut

The herd: appload built static with `RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -O2 -static dev-log/92-apps/ssh-holds/appload.c -o build/tmp/appload -lpthread`; an 8 MiB KRFFS root made by `build/krffs/mkfs.krffs` and `build/krffs/stageimage.krffs` from the manifest line `file 0755 /appload build/tmp/appload`; a disk whose first MBR partition is an ext2 volume of `herd/f001` to `herd/f128`, 4 MiB each, `probe`, 128 MiB, and `load`, 8 MiB, and whose second is 64 MiB; and at the console's prompt `exec /appload boot /dev/disk0p1 128 30`, under

    qemu-system-x86_64 -accel kvm -cpu host,invtsc=on -m 4096 -smp 4 \
        -kernel build/x86_64/rach2/kernel -initrd build/tmp/root.img \
        -drive file=build/tmp/disk.img,format=raw,if=none,id=d0,cache=unsafe \
        -device ahci,id=ahci -device ide-hd,drive=d0,bus=ahci.0 \
        -display none -serial stdio -monitor none -no-reboot -nodefaults

with `-append rach2.noncq` for one command at a time, and `-append "rach2.blocklag=1 rach2.blockdead=2"` with `exec /appload dead /dev/disk0p2 /dev/disk0p1 200 40` for the dead device.

The memory list's cases in the guest [swap-runs.md](swap-runs.md) gives, its script given a boot line from the environment by

    sed -i 's|-pidfile "$dir/qemu.pid"|${APPEND:+-append "$APPEND"} &|' build/tmp/guest-ahci.sh

and `APPEND=rach2.noncq` before `up` for one command at a time:

    sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -c 3,4 -n 1 -k krffs/rach2_demo_ed25519 -p 2657 -o build/runs/ncq 127.0.0.1
