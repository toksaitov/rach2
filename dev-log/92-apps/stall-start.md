# When the stall rule starts its time

Task 6693 made the rule of a sustained stall ([rach2/sys/mm/Readme.md](../../rach2/sys/mm/Readme.md)) start its 20 s within a second of a thrash's beginning, and added systemd-oomd's other limit, swap 90% used, so that a runaway is ended before swap is full and before the desktop beside it stops. In #6628's case 2 the rule started 26 to 27 s after the touches began, and in U23 of the user test's round 6 the desktop took no input from swap full to the kill, 22 s later. The two commits are 4f41b50f6 and cde3d31ba.

## What the old test counted

The rule held its time off while the last 10 s had sent out 16 pages or more for every page of the working set activated on its way back (`workingset_activate_anon` and `_file`). [qmpcounts.py](stall-start/qmpcounts.py) read the counts every half second from case 2 and case 3 at the milestone head 06aac8bea, in stall-runaway/ahci.sh's guest at the LENOVO's disk rate (/var/tmp/6693/base on the testing host):

* Over 10 s windows, the pages sent out over all the working set's refaults ran 15.2 to 45.4 while case 2's workers filled memory and 2.5 to 8.8 while they touched it. The ten seconds after the touches began still held the fill's writes, and the file pages the fill read back, 100 to 2,800 a second, come back as often as a thrash's, 1,300 to 5,900 a second. So the window's figure crossed 16 at a time set by the file pages: 26 s after the touches in #6628's run, and 0.3 s before them in this one, whose kill came 19.7 s after the touches and failed the case's 20 to 40 s.
* Each second's own figure, the pages sent out over the pages read back from swap and the pool (`pswpin` and `zswpin`), was 35.2 or more through the 118 s of case 2's fill, with no second under 16, and 3.5 to 6.8 in every second of the first 17 of the touches. The progress load that follows read back so few pages that the figure was 437 or more; case 3's runaway, 55.5 or more.
* Once swap was full, a few pages a second still went out to the slots that pages read back had freed, every second under 1,638, a 2560th of the guest's memory, where a fill sent some 14,000 a second.

## Progress judged each second

4f41b50f6 calls a second one of progress when it sent out a 2560th of memory or more, and 16 times as many pages as it read back from swap or the pool, with no second of the last 10 s that left the working set without a frame (`stall_progress`). 16 lies between the fill's 35 and the thrash's 7; the 2560th lies between the fill's rate and the trickle into a full swap. A page counts once as it leaves for swap, stored in the pool or written to a slot, and not again when the pool writes it to its slot (`zswpwb`). The file pages read back do not count, for the reason above.

## Swap nearly full

A runaway's writes are progress by any such test until swap is full, so the stall rule starts its 20 s only then, and in them the runaway takes every frame reclaim gives back: U23's desktop stopped from swap full to the kill. systemd-oomd ends the unit with the most swap once swap is 90% used and memory 90% used (`SwapUsedLimit`), which Fedora's desktop takes as it comes. cde3d31ba does the same in the kernel's rule (`swap_note`): a second's reading that finds 90% of swap's slots used, with memory short in that second, makes a victim due at once, chosen as the stall's is, with the reason `swap` and the count `oom_kill_swap` in /proc/vmstat. Short is the kernel's sign of memory used, so a machine with memory to spare loses nothing to the rule, whatever its swap holds. After a victim the rule waits for a reading under 90% again, so that a tmpfs file's pages in swap, which no process owns, do not end a process each second.

At the LENOVO's rates the last tenth of its 16 GiB of swap takes a runaway some 14 s to fill; U23's 8 GiB took 6 s.

## Runs

The guest is stall-runaway/ahci.sh's, 16 GiB and 4 processors under KVM on the testing host, its system disk on AHCI with writes held to 60 MB/s and a 16 GiB swap partition, each boot by `V=/var/tmp/6693 READER=dev-log/92-apps/stall-start/qmpcounts.py sh dev-log/92-apps/stall-runaway/soak.sh NAME:CASES`, on 21 December (UTC+6). The records are in /var/tmp/6693/NAME on the testing host; hv.csv there has Hyper-V's share of the PC each second from 01:53. The milestone head was 06aac8bea; 4f41b50f6 is the test of each second alone, and cde3d31ba adds the swap rule. fa884299e, which only narrows the swap rule's victims, came after the boots of cases 2 and 3.

Case 2, from the console's `memaccept: load: touching` and kill lines and the reader's `stall_since_tick`:

| Boot | Kernel | Touches began | The rule's 20 s from | Killed | After the touches | Case 2 | SSH, longest |
|---|---|---|---|---|---|---|---|
| base | 06aac8bea | 206.44 s | 206.13 s | 226.14 s | 19.7 s | FAIL, under 20 s | 7.38 s |
| fix-c23 | 4f41b50f6 | 184.86 s | 186.00 s, and 222.56 s | 242.56 s | 57.7 s | FAIL, over 40 s | 10.04 s, 1 failed |
| fix-c2b | cde3d31ba | 201.68 s | 203.06 s | 223.13 s | 21.4 s | PASS | 9.35 s |
| fix-c2c | cde3d31ba | 193.26 s | 194.30 s | 214.36 s | 21.1 s | PASS | 7.42 s |
| fix-c23d | cde3d31ba | 203.86 s | 206.9 s | 241.19 s | 37.3 s | PASS | 22.55 s, from 02:18:11, in a stand of the host |

* In every boot the progress load that follows wrote its 20,442 MiB with no death.
* fix-c23's first 20 s ended at 205.6 s, when the average under them fell below 50% in a stop of all user space (below). The rule began again at 222.56 s.
* fix-c23d's touches began just after a stand of the host (below), in which the average fell to 16%. It took 3 s to pass 50%. The kill then waited 34 s, not 20 s, until the working set read back reached a 256th of memory over the rule's time: 29,106 pages in 34 s, against 47,921 in 20 s in fix-c2b, with the workers' touches at the same pace.

Case 3, with the runaway at oom_score_adj 0 taking memory until the kernel ends it; the end of the writes is the last second that sent out a 2560th of memory:

| Boot | Kernel | Round | Writes end | The rule's 20 s from | Killed | Reason |
|---|---|---|---|---|---|---|
| base | 06aac8bea | 1 | 588.4 s | 591.3 s | 611.3 s | stall |
| base | 06aac8bea | 2 | 910.9 s | 911.5 s | 931.5 s | stall |
| base | 06aac8bea | 3 | 1229.3 s | 1230.5 s | 1250.5 s | stall |
| fix-c23 | 4f41b50f6 | 1 | 643.3 s | 644.8 s | 664.8 s | stall |
| fix-c23 | 4f41b50f6 | 2 | 985.8 s | 986.7 s | 1007.1 s | stall |
| fix-c23 | 4f41b50f6 | 3 | 1315.3 s | 1316.5 s | 1336.8 s | stall |
| fix-c23d | cde3d31ba | 1 | still writing | - | 578.2 s, 267.1 s into the round | swap, 14,782 of 16,383 MiB used |
| fix-c23d | cde3d31ba | 2 | still writing | - | 842.2 s, 263.0 s into the round | swap, 14,770 of 16,383 MiB used |
| fix-c23d | cde3d31ba | 3 | still writing | - | 1106.2 s, 263.1 s into the round | swap, 14,754 of 16,383 MiB used |

* At the head and with the test of each second alone, the rule ended each runaway 20.6 to 22.9 s after swap stopped taking pages, and in those seconds SSH's probes took up to 23.98 s at the head and failed 4 times with 4f41b50f6 (30.06 s at most).
* With the swap rule each round ended while the runaway still sent out 14,000 pages a second, 49 to 56 s sooner than at the head (315.8 to 319.1 s), and only the runaway died, with sshd, rdpd and journald kept. SSH's 395 probes of fix-c23d's case 3 had no failure, the longest 5.90 s, and ping no gap over 0.40 s.
* fix-c2b's longest probe, 9.35 s from 02:07:13, fell in u23-1's stand of the host, below.

Case 1, boot fix-c1 at 75344044d (fa884299e's kernel), with `-u -` and the LENOVO's stand-ins of [c1prep.sh](stall-start/c1prep.sh): a cold tmpfs of 2.7 GiB, and gcstorm as `test` with 24 workers, 4 GiB anonymous and a 2 GiB file, beside the case's 2048 MiB tmpfs and 4096 MiB cycler for 1821 s. The PREP of that boot did not start gcstorm, so it was started by hand some 2 minutes into the case; c1prep.sh now starts it.

* No process was ended, and the rule never began its time: the full stall's average was 1.81% at most, and 1.9 s of full stall in the 1821 s. gcstorm ran 1730 s, 187,724 collections, with no wrong page. On the machine the case passed.
* From outside the case failed, on a ping gap of 1.72 s from 02:44:49.5 and an SSH probe of 6.74 s from 02:44:55 (UTC+6). Both were the host's: the U23 machine of u23-both, below, ran at the same time, and its keys stopped for 1.67 s from the same instant and for 5.40 s from 02:44:56, while Hyper-V ran 43 to 47% of the PC from 02:44:55 to 02:45:02.

U23, on the user test's QEMU machine ([u23.sh](stall-start/u23.sh)): the installed system with 8 GiB, 4 processors under KVM and an 8 GiB swap disk, logged in as `desktop` with Firefox on three pages, Writer and Mousepad with lines typed and not saved, VS Code on `~/user-test/c` and Telegram, and a terminal in front running keylog.py. Two runaways, `python3 -c 'import os; a = [os.urandom(1 << 20) for _ in iter(int, 1)]'`, 30 s apart. A key went to the terminal every 0.25 s, and SSH probed every 2 s. The records are /var/tmp/6693/u23-1, u23-2 and u23-both. u23-both tried the two changes together: its kernel, 175eb038b, merges task 6665's a9659453f, whose kernel source is the milestone's at 259344b6f, into this task's 75344044d.

| Run | Kernel | Runaway | Killed after its start | Swap used then | Longest gap between keys | Longest key | SSH, longest |
|---|---|---|---|---|---|---|---|
| u23-1 | cde3d31ba | 1 | 103.8 s | 7,498 of 8,190 MiB | 7.26 s, in a stand of the host | 6.91 s, in the stand; 0.06 s outside it | 7.67 s, in the stand |
| u23-1 | cde3d31ba | 2 | 50.7 s | 7,411 of 8,190 MiB | 0.46 s | 0.12 s | 0.53 s |
| u23-2 | fa884299e | 1 | 63.5 s | 7,482 of 8,190 MiB | 0.38 s | 0.05 s | 0.70 s |
| u23-2 | fa884299e | 2 | 40.5 s | 7,402 of 8,190 MiB | 0.29 s | 0.04 s | 0.36 s |
| u23-both | 175eb038b | 1 | 51.5 s | 7,488 of 8,190 MiB | 0.26 s | under 0.1 s | 0.42 s |
| u23-both | 175eb038b | 2 | 57.6 s | 7,476 of 8,190 MiB | 5.40 s, in a stand of the host | 6.31 s, in the stand; under 0.1 s outside it | 7.37 s, in the stand; 0.71 s outside it |

* Each runaway was ended by `swap`, before swap was full, and alone: every window of the load stayed open with its unsaved lines, and the kernel refused no page.
* No probe failed in any run. In u23-1 the 17 keys sent from 65.1 to 69.1 s into the first runaway never reached the terminal; they were sent in the host's stand.
* In u23-both the swap rule ended both runaways before swap was full, so task 6665's victim of a reclaim without progress, which comes with swap full, had no part. The stand of its second runaway, 02:44:55 to 02:45:02 (UTC+6), with Hyper-V at 43 to 47% of the PC, also stopped case 1's guest, above.
* In the user test's round 6, at addbb7455, the same load took no input for 22 s, from swap full to the stall rule's kill.

## On the milestone

The task was rebased onto the milestone, which holds task 6665's changes, and its kernel's source is then u23-both's. There 4f41b50f6, cde3d31ba and fa884299e are 109f3deee, 60f15cb17 and 735349b4e. Two boots of the rebased kernel, built at c69cbde46 with the same kernel source, ran in ahci.sh's guest, as above:

* fin-c23, cases 2 and 3. Case 2 passed: the touches began at 258.79 s, the rule's 20 s at 259.73 s, and the kill came at 279.75 s, 21.0 s after the touches; the progress load had no death. Case 3 passed: each round was ended by `swap`, at 14,762, 14,753 and 14,775 of 16,383 MiB used, 271.8, 283.2 and 264.6 s into the round, the runaway alone, with sshd, rdpd and journald kept. No SSH probe failed: 150 in case 2, the longest 14.54 s from 03:12:55, and 407 in case 3, the longest 11.80 s from 03:21:06, each in a stand of the host (03:12:56 to 03:13:09 and 03:21:08 to 03:21:19, Hyper-V at up to 48% of the PC). Ping's longest gap was 1.20 s and 0.42 s.
* fin-nc, with `rach2.noncq` on the kernel's line (ahci.sh's WORDS), so that the AHCI driver runs one command at a time, as it will on the LENOVO's next update; the console logged `ahci: port 0: NCQ not used: rach2.noncq`. [u23prep.sh](stall-start/u23prep.sh) ran the user test's U23 by [ping-silence/u23.sh](ping-silence/u23.sh), then case 3 ran.
  * U23: the runaway, python3 as `owner`, was ended by `swap` at 14,782 of 16,383 MiB used, 328 s after its start, and alone. Two of 159 SSH probes failed, from 03:32:14 and 03:34:16; at the same times the heartbeat stopped for 11.88 and 14.93 s and the WireGuard ping for up to 7.67 s. Both were stands of the host, 03:32:14 to 03:32:25 and 03:34:17 to 03:34:31, with Hyper-V at up to 48%. Outside them 153 probes had no failure and the longest took 1.34 s; the ping's longest gap was 0.35 s and the heartbeat's 1.21 s. Task 6665's U23 at 1ad08257d, with NCQ, had 1.14 s, 0.22 s and 1.01 s, its runaway ended by `no progress` at swap full.
  * Case 3 passed on the machine: each round was ended by `swap`, at 14,764, 14,769 and 14,800 MiB used, 284.6, 273.6 and 276.8 s into the round, the runaway alone, the services kept. It failed from outside on 2 of 378 SSH probes, from 03:39:03 and 03:50:16, each in a stand of the host, 03:39:04 to 03:39:20 and 03:50:16 to 03:50:26 with Hyper-V at up to 39%, as were its four other probes over 3 s. Outside the stands 372 probes had no failure and the longest took 2.97 s; ping's longest gap was 0.56 s.

## The stops of all user space

Four times in these runs all of a guest's user space stood while its kernel answered ping:

* fix-c23, 197.9 to 215 s of uptime, 01:45:06 to 01:45:24 (UTC+6), in case 2's thrash: the pages sent out and read back fell to 1 to 4% of their pace, the full stall's average fell from 96% to 18%, an SSH probe failed at its 10 s and the next took 8.9 s, and ping had no gap over 0.5 s. Hyper-V's share was not read then.
* fix-c23d, 02:18:14 to 02:18:33, as case 2's fill ended: Hyper-V ran 25 to 40% of the PC, against 2 to 4% before it.
* u23-1, 02:07:16 to 02:07:22, in the first runaway's fill: Hyper-V ran 35 to 37% of the PC, and both the keys and SSH stopped.
* u23-both and fix-c1 at once, 02:44:55 to 02:45:02, in the second runaway's fill and 9 minutes into case 1: Hyper-V ran 43 to 47% of the PC, against 3 to 4% before it.

The last three are the host's stand of [host-stand.md](host-stand.md), and the first has its signs. The host stood often that night: hv.csv holds 35 stands with Hyper-V over 20% of the PC from 01:53 to 03:50, of 1 to 29 s, 19 of them in the 41 minutes of the boots on the milestone. A stand longer than some 10 s in the rule's 20 s lets the average fall below 50%, and the rule begins again, which made fix-c23's kill 57.7 s after its touches. The kernel cannot tell such a stand from a time with nothing to do, since WSL counts its processors as running throughout.

## Tools

* [qmpcounts.py](stall-start/qmpcounts.py) reads the rule's state and the counts it may judge through QMP every half second; [stall-runaway/soak.sh](stall-runaway/soak.sh) takes it as `READER`, case 1's stand-ins as `PREP` ([c1prep.sh](stall-start/c1prep.sh)) and `-u -` as `RUNARGS`.
* [u23.sh](stall-start/u23.sh) drives U23's runaways on the user test's QEMU machine, with [keysend.py](stall-start/keysend.py) sending a key every 0.25 s through QMP to a terminal on the desktop that runs [keylog.py](stall-start/keylog.py); [u23gaps.py](stall-start/u23gaps.py) gives each runaway's longest gap between keys and longest key, with Hyper-V's share from host-stand/hv.sh.
* [u23prep.sh](stall-start/u23prep.sh), as soak.sh's `PREP`, runs the user test's U23 in ahci.sh's guest ([ping-silence/u23.sh](ping-silence/u23.sh)) in each boot before its cases.
