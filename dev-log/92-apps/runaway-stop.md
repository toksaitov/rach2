# SSH and the desktop through case 3's fill

[Issue #6665](https://github.com/toksaitov/rach2/issues/6665): on the LENOVO at 96d0cb52a, ping and SSH stopped for up to 266 s while #6628's case 3 runaway filled swap. Loop a's #6672 traced that silence to reclaim emptying the caches first, which #6667's balance fixed, and #6676 keeps the reserve from the runaway alone ([ping-silence.md](ping-silence.md)). What was left, in QEMU at the LENOVO's disk rate, were the stops of all of user space in each fill that ping-silence.md lists: as reclaim begins, through the fill, and with swap full until the kill. The user test's U23 froze the desktop for 20 to 25.7 s in them. This record gives what each stop was and what the task changed.

## The guest

[stall-runaway/ahci.sh](stall-runaway/ahci.sh)'s guest on the testing host: 16 GiB of memory, four processors, 16 GiB of swap on the AHCI disk, its writes held to 60 MB/s by QEMU's throttling (`WRITE_BPS=60000000`), near the LENOVO's 58 MB/s, with the list's settings (`trial.sh settings`), each run a fresh boot under `etude-launch legacy` with 18 GiB claimed. Case 3 is `trial.sh run -x rdp -c 3 -n 1`, one round. U23 is [ping-silence/u23.sh](ping-silence/u23.sh) after `wg.sh keys` and `wg.sh guest`. Beside each case a heartbeat of `test`'s forked `true` every half second and logged how long the fork, exec and wait took, and a sampler on the host logged each second QEMU's processor time, its part in guest mode, and the host's own compaction and reclaim. The last runs had [host-stand/hv.sh](host-stand/hv.sh) beside them too, Hyper-V's own run time each second.

## Reads behind the swap writer

Before task #6663's queued commands, the AHCI driver ran one command at a time. The swap writer keeps one request in flight, up to 1 MiB, so a read waited for the write ahead of it: 17 ms for 1 MiB at 60 MB/s. A login reads its programs back from the disk once reclaim has taken them, and each of those reads waited for the part of a write still to go.

Debug builds of the task at 6b767654d, which logged each process's account at its exit, measured it. The sshd-auth of a login, which runs SSH's key exchange, lived 4.6 s at the median after reclaim began, 3.4 s of it in 590 disk waits, about 6 ms each, for about 130 major faults, and under 0.3 s waiting for a processor. Its key exchange counts against the probe's `ConnectTimeout=10`, so a stop of a few seconds on top of it failed the probe.

85e040b41 and 984af2c9a send a volatile write, swap's, in requests of at most 128 KiB while the disk has had a read in the last 100 ms, as Linux's writeback throttling lowers background writes while reads wait (`block/blk-wbt.c`), and only to a disk that runs one command at a time, which the AHCI driver now marks `BLOCK_ONE_AT_A_TIME` when it has no queued commands. A read then waits for one piece, about 2 ms. A disk with queued commands runs the read beside the write, and the write keeps its length. The contract is in [the block layer's Readme](../../rach2/sys/block/Readme.md).

## The stop with swap full

With swap full, every program that needed a frame waited in reclaim, and the stall rule ended the runaway only after its 20 s hold: v's U23 in the user test's round 6, at addbb7455, logged `memory: oom: stall: full 68% over 10 s, held 20 s` before the kill, and the desktop took no input for the 22 s before it. Task #6663's runs with queued commands failed their case 3 probes in the same last 22 s of a round.

957ee9eb6, v's, ends it: a direct reclaim without progress chooses a victim at once when the free count and every page reclaim could give back (`reclaimable_frames`) come to less than the min watermark, as Linux's `should_reclaim_retry` gives up when no zone could reach it. With swap full the runaway's pages can go nowhere, so the kill comes at the first such reclaim, logged as `reason no progress`. This is where U23's 20 s went.

## The stop as reclaim begins

On the debug builds, in four runs of six, and in four of the five case 3 runs with queued commands, f1, f3 and f4 at 1ad08257d and g1 with swap's 1 MiB buffer kept between writes, which changed nothing, user space stopped for 6 to 34 s, most often in the round's first two minutes, while the kernel answered ping. The two runs without queued commands, a1 and a2, had none. In each such stop:

* QEMU's four processors went from under one processor's time to all four, in guest mode, and back after.
* The big lock passed from holder to holder, each holding it 16 to 165 ms for an ordinary call, a fork's frame, an `mprotect`, an `open`, a `poll`, with ticks 20 to 60 ms apart on its processor. The heartbeat's fork and exec of `true` took up to 13.75 s.

The first of them with queued commands, run f1's from 00:57:15 to 00:57:29 on 21 December (UTC+6), was the testing host's. Task #6692 read it from the host's side ([host-stand.md](host-stand.md)): Hyper-V's own run time rose from 3% to 17 to 26% of the PC's processors in exactly those seconds, and both KVM guests on the host, f1's and #6692's, fell to a few percent of their exits with no halt left. A guest whose processors run at a few percent of their pace holds the big lock that much longer while the others spin for it, which is the picture above. The host's direct compaction that f1's sampler logged came inside that stop, not before it. The later runs, c2, the control, c2b, f4 and c1 below, had Hyper-V read beside them, and each of their heartbeat's 19 stops over 2 s fell in such a stand, Hyper-V's run time reaching 25 to 48% in it. Nothing read Hyper-V over f2's, f3's and g1's. The guest has nothing to fix in a stop of the host's, and none of these stops was shown to be the guest's own.

## Proof

The task's branch at 1ad08257d, with the milestone head 5263620c7 merged, in the guest above on 21 December (UTC+6). Its kernel source is that of 984af2c9a on the milestone, and differs from the milestone head 83a12e5a1's in the shorter writes and 957ee9eb6 alone. The disk has queued commands, so the shorter writes are off. Every case 3 ran one round, the control ran on 83a12e5a1's kernel, and c1 on 259344b6f's, the task as it landed on the milestone, whose kernel differs from 1ad08257d's in a comment. This guest has none of the owner's programs that case 1 runs, so c1 ran its loads alone, `-u -`, sized to the guest with `-l 8192,8192`, an 8 GiB tmpfs and an 8 GiB cycler; a first run without `-u -` could not start them. The heartbeat column is its longest fork, exec and wait of `true`.

| Run | Start | Case | SSH probes, failed, longest | Ping, longest gap | Heartbeat | The kill |
|---|---|---|---|---|---|---|
| f1 | 00:56 | 3 | 149, 1 failed, 10.06 s | 0.33 s | 13.75 s | the runaway, no progress, swap full |
| f2 | 01:15 | 3 | 153, 0 failed, 8.45 s | 0.29 s | 7.16 s | the runaway, no progress, swap full |
| f3 | 01:22 | 3 | 121, 0 failed, 9.26 s | 0.42 s | 8.46 s | the runaway, stall, 12.4 GiB swapped |
| f4 | 02:03 | 3 | 97, 1 failed, 10.06 s | 0.97 s | 6.23 s | the runaway, stall, 7.4 GiB swapped |
| u1 | 01:07 | U23 | 165, 0 failed, 0 over 3 s, 1.14 s | 0.22 s over WireGuard | 1.01 s | python3, no progress, swap full |
| c2 | 01:42 | 2 | 92, 1 failed, 10.02 s | 0.40 s | 4.58 s | a stall worker in the fill: FAIL |
| c2b | 01:57 | 2 | 130, 1 failed, 10.02 s | 0.85 s | 6.18 s | a stall worker 23.6 s after the touches: PASS |
| control | 01:50 | 2 | 134, 2 failed, 10.05 s | 0.77 s | 14.02 s | a stall worker 23.2 s after the touches: PASS |
| c1 | 02:45 | 1 | 930, 1 failed, 10.49 s | 1.74 s | 12.65 s | none; PASS on the machine, swap at most 1.2 GB in use, the tmpfs read back with no bad page |

Without queued commands, with the shorter writes on, case 3 failed no probe: a1 and a2, with 957ee9eb6's and 85e040b41's changes on the milestone head addbb7455, had 122 and 92 probes, the longest 3.24 and 2.51 s, ping's longest gap 0.21 and 0.23 s and the heartbeat's longest 1.03 and 0.87 s; n1, at 1ad08257d with `rach2.noncq`, had 47, the longest 2.65 s, its runaway killed by the stall rule at 84 s with only 4.2 GB swapped. Each killed the runaway alone.

* U23 meets its bar: no probe over 3 s and no ping gap over 1 s, where at d367c07a7 it had 3 failed probes, a 4.76 s gap and a 20.03 s heartbeat. Its kill came at the first reclaim with swap full, 957ee9eb6's.
* Every case 3 and U23 ended with the runaway alone killed, and no reserve refusal named another process.
* Every probe that failed or took over 4 s in the runs with Hyper-V read beside them fell inside a stand of the host, Hyper-V's run time above 8% against 3 to 6% between them, and so did every one over 3 s but two of c2's, of 3.42 and 3.11 s at 01:43:43 and 01:44:01, with Hyper-V at 4 to 7%, in the fill below whose free count sat at the reserve. The stands: in c2 at 01:45:06 to 01:45:24, up to 26%; in the control at 01:52:03 to 01:52:10 and 01:54:48 to 01:55:18; in c2b at 01:58:17 to 01:58:30 and 02:00:47 to 02:00:58; in f4 at 02:04:00 to 02:04:12, up to 47%, 02:04:50 to 02:04:53 and 02:05:46 to 02:05:48; in c1 at 02:44:55 to 02:45:02, 03:09:14 to 03:09:20, 03:11:07 to 03:11:43 and 03:12:56 to 03:13:09, up to 48%. f1's failed probe fell in task #6692's stand 1. f2 and f3, with none failed, had no reading of Hyper-V; their probes of 8.45 and 9.26 s fell in the seconds of their heartbeat's longest stop, 01:20:32 to 01:20:40 and 01:23:59 to 01:24:08.
* c1's three gaps of ping over 1 s were the host's too. Two were replies 1.39 and 1.57 s late, at 02:44:55 and 03:12:58, in the stands above. In the first, at 02:44:49 with Hyper-V at 2 to 4%, ping on the host sent nothing for 1.74 s, its requests 59 and 60 answered in 0.3 ms each, while the host's sampler skipped from 02:44:49.6 to 02:44:52.3 and then counted 180 to 293 direct compactions a second: WSL itself stood, a second after the loads began.
* c2's stall rule killed a worker 0.5 s before the touches began, with the free count at the reserve and 32,466 pages of the working set read back over its 20 s, 131 s into a fill that took 178 and 185 s in c2b and the control. Neither change acts in that fill: 957ee9eb6's test needs the free count and every reclaimable page under min, and with 14 GiB of swap free the anonymous lists alone are more; the shorter writes need a disk without queued commands. Loop d's guest ran its case 2 on the same host from the same minute. The kill of a worker that only fills memory is the stall rule's, at a load whose files were 16% of it, as the volume's room left them; loop d's runs give `-s 6`, 6%, and on the LENOVO the share is the default, half, unless its volume has less room.

## Records

On the testing host, /var/tmp/6665-m: each run's directory, NAME/, with the probes (ssh.log, ping.log), the heartbeat (hb.log: the epoch at a beat's end, the monotonic time at its start, and its seconds), the console (serial.log), the case's lines (run.log, case-N.txt, summary.txt), the host's sampler (hostvm.log) and the big lock's debugfs files; Hyper-V's readings, in UTC+6, in hv-0143.csv for c2 to f4 and in c1/hv.csv; u1.* for U23; c1-programs, the case 1 that could not start the owner's programs; and the debug runs d1 to d5 and p1, with the accounts of the processes at their exit. The debug builds' patches are not kept.
