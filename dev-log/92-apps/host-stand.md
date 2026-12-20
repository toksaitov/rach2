# The 19 s stand of U23's load in QEMU

In round 6 of the user test (task 6639), at 00:26 on 21 December (UTC+6), an SSH probe of the QEMU machine took 18.1 s while U23's load had terminals opening, with 3 GiB of memory free. Task 6692 read the round's journal, ran the load again on the same disk and kernel with the testing host's counters running, and caught two stands of the same kind, of 13 and 4 s. In both the testing host stood: Hyper-V, under WSL's kernel, ran 17 to 26% of the PC's processors in place of its usual 3%, and every KVM guest on the host slowed to a few percent of its pace in the same seconds, while WSL counted their processors as running and the guests counted no steal. It is the stop below WSL that task 6200 found and [systemd-stops.md](systemd-stops.md) measured from the guests' side, read here in Hyper-V's own run time each second and in KVM's exits. The guest's kernel has nothing to fix here. What starts Hyper-V's work is not known.

## Round 6

The machine was the user test's (`tests/fixtures/user-test/qemu.sh`): 8 GiB and 4 processors under KVM with `-cpu host`, as `tests/system/installed-desktop/run.sh` starts it, its kernel's SHA-256 79a9b1bde7ce. Its journal, read with each sender's own time (`_SOURCE_REALTIME_TIMESTAMP`), kept in /var/tmp/6692/r6-journal.json:

* The probe before the stand ended at 00:26:33.064, with logind's `Removed session c83`, the journal's last line for 19.4 s. The next lines are eleven `q overrun` lines of the remote desktop's PulseAudio null sink at 00:26:52.491. PID 1 stamped `Stopping User Manager for UID 0...`, which falls due 10 s after the last session ends, at 00:26:52.498, some 9 s late, and sshd accepted the late probe at 00:26:52.648. PID 1 did nothing in those 19.4 s, and no other sender logged.
* The console logged nothing from 00:26:20 to 00:27:00 but the unmount and mount of /run/user/0 at the stand's end. A soft lockup is reported only after 20 s ([watchdog](../../rach2/sys/watchdog.Readme.md)), so a stand of 19.4 s prints nothing.
* Loop d's guest (task 6663, /var/tmp/6663/h2-c23 on the testing host) lost its SSH probes over the same seconds, 00:26:32 to 00:26:52, while its kernel answered ping every 0.2 s with no gap over 0.59 s. That guest was in the last 20 s of a runaway's hold, so its failures alone settle nothing.
* No reading of the host exists for that minute.

## The load again

A copy of the round's machine on an overlay of its disk, with the same kernel and QEMU command, on 21 December from 00:46 to 01:05. As `desktop`, step 2's load of U23: Firefox with three pages, Writer and Mousepad with a line typed and not saved, VS Code on `~/user-test/c` and Telegram (00:50:22 to 00:51:11); then terminals opened from the menu and the dock, sixteen by 00:54:20. Every SSH probe took 0.15 to 0.23 s while the terminals opened. The stands came later, with the desktop idle.

Beside it ran, from [host-stand/](host-stand/):

* in the guest, [gs.py](host-stand/gs.py), every 0.25 s: the processors' ticks with steal, runnable and blocked tasks, context switches, the big lock's wait total and longest wait and hold, the disk's requests and in-flight count, and PSI's totals;
* [watch.py](host-stand/watch.py), the SSH banner every second, and on a banner missing for 3 s up to four snapshots of every guest thread through QEMU's gdb stub with [snap.py](host-stand/snap.py);
* `qemu.sh probe`, an SSH login every 2 s;
* in WSL, [thr.py](host-stand/thr.py), every 0.1 s each QEMU thread's state, run time, run-queue wait and wchan;
* as root in WSL, [kvmhist.sh](host-stand/kvmhist.sh), each vCPU thread's KVM exits by reason and its most frequent guest RIPs each 1.35 s, with [kvmvms.sh](host-stand/kvmvms.sh) naming the VMs' threads; two VMs ran, this one and loop m's (task 6665, 16 GiB, run f1 of /home/toksaitov-m/rach2/build/tmp/6665-runs);
* from WSL through Windows' typeperf, [hv.sh](host-stand/hv.sh), Hyper-V's run time once a second.

Over the 913 s of Hyper-V's readings, its run time passed 8% only in the two stands, and the banner failed only in them.

## The two stands

| | Stand 1 | Stand 2 |
|---|---|---|
| Banner missing | 00:57:16.4 to 00:57:29.0 | 01:01:21.0 to 01:01:25.1 |
| Longest SSH probe | 13.330 s | 3.905 s |
| Hyper-V's run time | 2.2 to 3.2% before; 16.7 to 25.6% from 00:57:16 to 00:57:29; 9.2% at :30; 2.7 to 3.0% after | 2.0 to 4.3% before; 18.1 to 23.6% from 01:01:21 to 01:01:24; 7.5% at :25 |
| Hyper-V's and its guests' run time | 16 to 19% before; 27 to 41% | 13 to 20% before; 28 to 37% |
| This VM's exits a sample, halts among them | 39,000 to 58,000, 13,000 to 21,000 halts; 330 to 2,731, 0 to 4 halts | 46,815 to 54,423, 16,000 to 19,500 halts; 1,293 to 5,139, 10 to 905 halts |
| Loop m's VM's exits a sample | 26,000 to 34,000, 2,400 to 3,400 halts; 2,406 to 3,852, 0 or 1 halt | 30,629 to 38,300, 2,400 to 4,200 halts; 3,956 to 4,815, 0 to 183 halts |

Both VMs recovered in the same sample, at 00:57:30.5 and 01:01:26.2. Stand 2 came while QEMU held this disk's writes to 5 MB/s for a test that did not start; gs.py's readings of it were lost with the machine.

Stand 1 as each layer saw it:

* Windows: Hyper-V's own work rose from 3% to over 20% of the 32 logical processors in the second the stand began and fell in the second it ended.
* WSL: this QEMU's four vCPU threads ran 100 ms of every 100 ms, state R, with no run-queue wait, where before they ran 53 to 67% and slept in `kvm_vcpu_block`. Loop m's QEMU's guest time rose from 0.5 processors to all 4 (its hostvm.log), and WSL's busy ticks from 700 to 1,200 to 1,900 a second. Loop m's sampler counted 47, 69, 98 and 7 direct compactions in WSL from 00:57:18 to 00:57:22, inside the stand, and none from 00:57:08 to its start.
* KVM: both VMs' exits fell by 90 to 99% and their halts to none: the guests' processors made a few percent of their progress, with no idle left. This VM's exits in the stand were at `arch_relax` (`rach2/sys/arch/x86/cpu.c`, a waiter's spin for the big lock), `kcpu_wrmsr` and `kirq_restore`; before it at `kcpu_wrmsr` and the idle loop's HLT.
* This guest, over the 9.69 s from 00:57:16.19 to 00:57:25.88 between gs.py's readings, which came 0.39 to 2.92 s apart in place of 0.25 s: user 16%, system 83%, idle 1%, steal 0, against 17%, 27% and 56% before; 56 context switches a second against 37,236; the run queue at 8 to 42 against 3 to 10; the big lock's waits 24.9 s in all, its longest wait from 39 ms to 1.41 s and its longest hold from 315 ms to 1.34 s; no disk request and none in flight. The guest's clock kept the host's time. The snapshots found the processors running varied threads, the lock held by `.gvfs-afc-volum`, python3.14 and containerd, and 31 to 44 runnable threads off the processors, most in `schedule` from `sched_take_preempt` or `isr_leave_work`.
* Loop m's guest (its records, f1's hb.log and ping.log): its heartbeat, a fork and exec every 0.5 s, wrote nothing from 00:57:15.2 to 00:57:28.9, 13.75 s, while its kernel answered ping with no gap over 0.5 s.

A guest whose processors run at a few percent of their pace for 13 s, while its clock keeps the host's time, stands all of user space: the timer and the network are served from interrupts, but a thread that holds the big lock keeps it that much longer, and the other processors spin for it. In stand 1 the waits for the lock took 24.9 s of the guest's 38.8 s of processor time. Steal counts only the time WSL takes a vCPU thread off its processor, and WSL ran them throughout, so the guest cannot tell this stand from its own. Round 6's stand shows the same signs: no user process logged, the console was silent, the kernel of another guest on the host answering ping while that guest's SSH failed over the same seconds.

## What is not known

* What starts Hyper-V's work. No guest did anything new at either stand's start: this one was idle, and loop m's was 58 s into its case 3. The compactions in WSL came inside stand 1, not before it.
* Whether round 6's stand was Hyper-V's: nothing read the host then. Its signs are those of the two stands here, and no cause in the guest was found: no memory pressure, no disk request, no console line.
* Case 1 at d367c07a7 in [ping-silence.md](ping-silence.md) (task 6676), which stopped user space for up to 11 s with the kernel's ping answered and no hold of the big lock over 0.61 s, has the same signs; Hyper-V's readings over such a stop would tell.

## Records

On the testing host, /var/tmp/6692: hv.csv, in Windows' local time, UTC+6; kvm.log, thr.log, watch.log and gs.log, in seconds of the epoch, gs.log ending at 00:59:22, before stand 2; probe.txt and steps, in WSL's local time, UTC+5; the snapshots snap-01 to snap-04, the round's journal, and the picture of the load.

To read a stand of a guest on the testing host, run hv.sh beside it, and kvmhist.sh as root, which a team account reaches with `/mnt/c/Windows/System32/wsl.exe -u root -- bash kvmhist.sh OUT STOP` once `WSL_INTEROP` is set as hv.sh sets it. A stand in which Hyper-V's run time rises above some 8% and every VM's halts fall to none in the same seconds is the host's.
