# Boots of the configured system on the repaired kernel

[Issue #6532](https://github.com/toksaitov/rach2/issues/6532) asked for a trial, not a reading, of the repair of [#6530](https://github.com/toksaitov/rach2/issues/6530): the configured system's PID 1 had died once in some nine boots on a page fault at 0x14C in `fstat(2)` of a `devpts` mount that was still being made. The system was booted up to its login window again and again for an hour, with its ordinary work between, on four processors.

On 7057f2effe, loop d's final commit of `task/6530`, 44 boots, 22 on each of its kernels, ran with no crash, no report of the lock-order checker and no lockup; on c9eb0fc667, m3's commit before it, two more did. The kernel before the repair, 00616a6927, run the same way beside the hour as a control, died in its 8th boot on the fault m3 saw, so the load finds it. Steps of 8 to 36 s came on both kernels, the control's too. They are the host's: in the ten minutes both guests ran, each stopped once, the two in the same second for the same time. [systemd-stops.md](systemd-stops.md) traces these stops to the testing host, as [two-guests.md](two-guests.md) and [loopback-timeouts.md](loopback-timeouts.md) found it stops its guests.

## How it ran

* The testing host, 32 processors, WSL 2's kernel 6.18.58.1, QEMU 10.2.1 under KVM, with other loops' guests and builds beside it and a load average of 24 to 41, on 2026-12-18; times are UTC+6.
* The kernels: x86-64 `rach2` and `rach2-lockdep`, built from `task/6530` at c9eb0fc667 (04:10 to 04:15) and at 7057f2effe (04:15 to 05:16), and from 00616a6927, the commit the repair starts from (04:45 to 04:55). One desktop disk, `make ARCH=x86_64 nix-desktop` at c9eb0fc667, served all of them; the kernel is the only difference.
* Each guest: `tests/system/installed-desktop/run.sh` with four processors, 5 GiB and no sound, on an overlay of its own, made new at the start of the loop, and booked through `etude-launch` with `RACH2_WORKERS=1 RACH2_MEMORY_MIB=5120 RACH2_CPUS=4`. The control ran as a second guest beside the hour.
* [boot-loop/drive.sh](boot-loop/drive.sh) boots the guest up to its login window, which `run.sh start` waits for, runs the load, switches the guest off and boots it again. Odd boots take the plain kernel, even ones the lockdep kernel. A boot goes wrong on a panic, a crash record, a `BUG:`, a lockup, a hung task, a lockdep report, systemd's `Caught <` or `Freezing execution` on the console, on a step of the load that fails, or on a start, load or stop that does not end. A step over 5 s is recorded and the loop goes on.
* [boot-loop/load.sh](boot-loop/load.sh), 60 s in each boot, in turns: a transient service with `PrivateDevices=yes` and `PrivateTmp=yes` started and the one before stopped, a second such service run to its end that stats `/dev/null`, `/dev/pts` and its own descriptor, `hostnamectl`, `timedatectl` and `localectl` started by their commands and their services stopped, and `systemctl daemon-reexec` every fourth turn; `ls -l /proc/*/fd` in a loop beside them all the while. Around a step over 5 s it prints its own samples of `/proc/stat` and of the running processes, twice a second, the big lock's long holds and the kernel's profile.
* [boot-loop/hostprobe.py](boot-loop/hostprobe.py) noted on the host, twice a second from 04:27, how late it woke and how many ticks each of the repaired guest's QEMU threads ran.

## Results

| Kernel | Commit | Boots | Turns | Re-executions | Listings | Up in | Crashes | Lockdep reports | Steps over 5 s |
| --- | --- | ---: | ---: | ---: | ---: | --- | ---: | ---: | ---: |
| plain | 7057f2effe | 22 | 1,265 | 310 | 8,220 | 10 to 36 s | 0 | | 6 |
| lockdep | 7057f2effe | 22 | 897 | 216 | 5,610 | 12 to 43 s | 0 | 0 | 6 |
| plain | c9eb0fc667 | 1 | 51 | 12 | 334 | 12 s | 0 | | 0 |
| lockdep | c9eb0fc667 | 1 | | 6 | | | 0 | 0 | 1 |
| plain | 00616a6927 | 4 | 265 | 65 | 1,730 | 10 to 14 s | 0 | | 0 |
| lockdep | 00616a6927 | 4 | 172 | 42 | 1,071 | 12 to 26 s | 1 | 0 | 1 |

c9eb0fc667's lockdep boot was stopped in its sixth re-execution by a step of 16.4 s, under the loop's first rule, which ended the loop on a step over 15 s; it showed no fault. The control's 4th lockdep boot is the one that died, and its turns are not counted. Up in is the time from QEMU's start to the login window.

The control's boot 8, at 04:55, under the load, in PID 1:

```
<6>[50.464000] vfs: mounted: tmpfs on /run/systemd/namespace-fzoxfo/dev (tmpfs)
<2>[50.464000] vm: fault: in kernel mode at 0x14C (err 0x0), pc 0xFFFFFFFF802C7321
<2>[50.464000] panic: stopped: Unrecoverable error: page fault while in kernel mode.
<2>[50.464000] panic: report: cpu 2  pid 1
<2>[50.464000] panic: report: cmd systemd
```

By that kernel's symbols the trace is `synth_mount_of` (procfs.c:5749) under `procfs_synth_mount_id` (procfs.c:5766), `fstat_fill`, `fstat_getattr` and `sys_fstat64`: m3's crash, at 1 in 8 boots where m3 saw 1 in 9.

## The stops

Of the 54 boots, 14 had a step over 5 s, from 8.2 to 36.1 s: starting hostnamed, timedated or localed by their commands, stopping them, stopping a transient service, or `daemon-reexec`. In each the console logged nothing, and the guest's own sampler wrote no sample or one, so every process of the guest stood still, not systemd alone.

The repaired guest's boot 27 and the control's boot 6 stopped together. Their samplers wrote their last samples before the stop at 04:52:49.33 and 04:52:49.49, and the steps took 19.6 and 19.8 s. Two guests with different kernels, each in its own QEMU, do not stand still in the same second by their own doing; [systemd-stops.md](systemd-stops.md) found every guest on the host slowing at once in such stops, an idle one among them. Through the stops of boots 12, 13, 14, 18, 27, 30, 34 and 41 the host's probe woke at most 0.05 s late, and in nearly every half second all four of the guest's processor threads ran 40 to 50 ticks, where between stops they mostly waited halted. [two-guests.md](two-guests.md) saw this, two guests stopped together for up to 20.8 s with all their processor threads running, and #6200 traced it to processors held at one instruction while WSL's kernel runs them, the time lost below it, in Hyper-V.

Inside, the guest counts the time it lost as system time of whatever its processors were doing: over boot 13's stop of 18.9 s its four processors counted 6,882 ticks of system time, 483 of user time, 78 idle and 137 stolen, and PID 1 gained 6.6 to 9.1 s of system time in each stop. The kernel's profile in the stops of boots 17, 18 and 30 had a kernel thread, in boot 30 the writeback thread, dropping the file cache's pages of a written range (`fc_drop_step` under `fc_drop_range`), and the rest waiting for the big lock. [boot-loop/walk.sh](boot-loop/walk.sh) timed that drop alone: 500 writes of 4 KiB into a file of 400 MiB took 13 ms with none of its pages cached and 179 to 189 ms with all of them, and with three loops of `ls -l /proc/*/fd` beside, 29 ms and 316 to 405 ms, while a reader of `/proc/loadavg` every 20 ms never waited over 65 ms. Each write walks every cached page of its file, which costs 0.4 to 0.8 ms a write at 400 MiB, not seconds.

## Files

* [boot-loop/drive.sh](boot-loop/drive.sh): the loop of boots. `sh dev-log/92-apps/boot-loop/drive.sh 60` from the top of a clone, with the kernels in `build/tmp/boot-loop/kernels`.
* [boot-loop/load.sh](boot-loop/load.sh): the load inside the guest.
* [boot-loop/hostprobe.py](boot-loop/hostprobe.py): the host's probe of the guest's QEMU threads.
* [boot-loop/walk.sh](boot-loop/walk.sh): small writes into a large file, with its pages cached and not.
