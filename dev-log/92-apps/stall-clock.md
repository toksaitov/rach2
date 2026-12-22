# Case 2's clock when half its load is files

[Issue #6795](https://github.com/toksaitov/rach2/issues/6795) asked why the kernel's stall rule ended the load of case 2 of [`tools/lenovo/memaccept`](../../tools/lenovo/memaccept/Readme.md) 88.5 s after its first touch on the LENOVO on 22 December, when the case allowed 40 s and the run of the night before had passed. No commit between the two runs is the cause. The load is: the morning's had 50% of its memory in files, the night's 6%.

At 50% files the first touch comes with 2 GB free and none of the files in memory, since a write drops a file's pages on Rach2, so the kernel's 20 s of pressure cannot begin until the load has read enough of its files to fill memory, and the case's 40 s have run out by then.

The owner decided that the 50% stay and that the clock starts when the stall starts. The kernel's rule is as it was.

## The runs

The guests ran on 22 December under KVM, with 16 GiB of memory, 16 GiB of swap on the same AHCI disk, four processors and writes held to 60 MB/s; the load read its files at about 22 MB/s. The old kernel is c9599e4e8, which the LENOVO ran at 01:27 (UTC+6), and the new one 2f29b4e24, which it ran from 11:38. A login ran every 2 s; the last column counts those from the first touch on.

| Guest | Files | Kill after the first touch | The rule's 20 s began | Highest pressure over 10 s, the rule's figure or on Debian the load's | Logins, failed, longest |
|---|---|---|---|---|---|
| new | 6% | 21.5 s, stall | 1.5 s | 98.7% | 11, 0, 0.31 s |
| old | 50% | none in 90 s | - | 44.8% | 45, 0, 0.28 s |
| old, again | 50% | none in 90 s | - | 36.7% | 45, 0, 1.26 s |
| new | 50% | none in 90 s | - | 43.3% | 45, 0, 0.44 s |
| new, touching for up to 600 s | 50% | 261.0 s, stall | 241.0 s | 60.1% | 129, 0, 0.89 s |
| Debian 13, Linux 6.12.115, 600 s | 50% | none, as Linux has no such rule | - | 78.0% | 295, 0, 5.88 s |
| Debian 13 with systemd-oomd 257, 60% for 20 s | 50% | 45 s, the whole load | - | 75.4% | 23, 0, 1.29 s |

* The old kernel and the new one do the same at 50%. The old one did not run at 6% here; the LENOVO's pass at 01:27 is that run.
* In the long run the rule's pressure first reached 50% at 150.9 s. Its 20 s began ten times. Eight ended at a reading under 50% and one at a second of progress, and the tenth, from 241.0 s, held.
* `/proc/pressure/memory` cannot give the clock. It weighs each processor's share, while the rule takes the time in which some processor was full, so it showed at most 24.7% in the guest and 33.8% on the LENOVO.
* Linux keeps the pages of a file it has just written, so its load meets full memory at the first touch: the group's pressure passed 50% at 8.7 s. Even there systemd-oomd killed after 45 s, so 40 s from the first touch was too short for this load on Linux too.

The LENOVO's five runs at 2f29b4e24 are #6762's, in [memaccept-trial.md](memaccept-trial.md):

| Run | Files | The rule's 20 s began | Kill after the first touch |
|---|---|---|---|
| the case, 11:38 | 50% | 68.5 s | 88.5 s |
| the case, 11:55 | 50% | 63.4 s | 83.4 s |
| the load alone, 12:01 | 50% | 64.1 s | 84.1 s |
| the case, 11:50 | 6% | 15.8 s | 35.8 s |
| the load alone, 12:04 | 6% | 2.3 s | 22.3 s |

## What the case checks now

1. The kill comes 20 to 40 s after the stall began, of one worker, alone, with the reason `stall`. The stall began at the time of the kernel's line `oom: stall: ... held N s` less N. This catches a kill that follows its line late, and a rule that holds longer than 40 s.
2. The kill comes within 100 s of the first touch, or within 40 s, as before, when at most 10% are files. The first check cannot see a rule that starts its 20 s late, since the line then says `held 20 s` all the same; this one does. 100 s lie between the longest of the three kills at 50%, 88.5 s, and the shortest with 20 s added, 103.4 s, so a rule that starts 20 s late fails. At 6% the LENOVO's kills took 22.3 to 36.3 s over four runs.
3. Every login over the case's time is answered, and there is one. A login fails when the machine does not take the connection within 10 s.

The load touches its memory for 120 s in place of 90, past either bound, so that a late kill shows its time and is not read as none.

The old check also failed a kill sooner than 20 s after the first touch. A stall that begins while the load still fills memory, with its kill after the first touch, now passes; a worker that dies during the fill still fails the case.

## The proof

[`stall-clock/judge.sh`](stall-clock/judge.sh) takes the judgement out of `target.sh` and `accept.sh` as they stand and gives it logs, with no machine. Every row came out as wanted.

The LENOVO's own logs are not readable from the account that did this work, so its five rows are made from the figures above, with logins that were all answered. The guests' rows are their own logs, kernel's and logins'.

| Logs | Verdict |
|---|---|
| the LENOVO's five runs | PASS, each 20.0 s after the stall began |
| new, 6% | PASS: 20.0 s after the stall began, 21.5 s after the first touch |
| new, 50%, up to 600 s | FAIL by the second check alone: 261.0 s after the first touch, 20.0 s after the stall began |
| the three guests with no kill in 90 s | FAIL: no worker died |
| made up: no kill | FAIL: no worker died |
| made up: sshd killed | FAIL: pid 42 is no worker |
| made up: reason `swap` | FAIL: no reason `stall` |
| made up: a kill with no line of a stall | FAIL: no stall logged before the kill |
| made up: held 45 s | FAIL: 45.0 s after the stall began |
| made up: the kill 21 s after its line | FAIL: 41.0 s after the stall began |
| made up: held 20 s, the kill at 103.4 s | FAIL: over 100 s |
| made up: 6% files, held 20 s, the kill at 55.8 s | FAIL: over 40 s |
| made up: one login refused | FAIL: 1 SSH probe failed |
| made up: no login ended | FAIL: no SSH probe ended |

## Limits

* The bound of 100 s is the LENOVO's. The guest of these runs read its files more slowly and fails it at 50%, so case 2 runs in such a guest with `-s 6`.
* The changed case has not run on a machine; its judgement ran on the logs above alone.
* A kernel without the rule was not booted. It kills nothing for a stall, so the load runs its 120 s out and the second check fails it, as it fails the three guests with no kill.
