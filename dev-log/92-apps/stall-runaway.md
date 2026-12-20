# Case 3's runaway past the stall rule, in QEMU

On the LENOVO's rerun of the memory list's acceptance (task 6628), at 44e0f22a8be7, each round of case 3 filled the 16 GiB swap partition and died by `no progress` after about 7 minutes, with no stall-rule line, and SSH answered nothing in that time. Before task 6646's changes the rule ended the same runaway 50 s in, and Debian's oomd 58 to 61 s in. Task 6658 reproduced this in QEMU and runs task 6657's fix there.

## The guest

[`stall-runaway/ahci.sh`](stall-runaway/ahci.sh) boots the dry run's system ([memaccept-trial.md](memaccept-trial.md)) with the LENOVO's disk: the system disk on AHCI, its second partition a swap area of 16 GiB labelled swap, which the kernel encrypts with XTS-AES-256 and takes at priority 10, and zswap lz4 at 20%. The guest has 16 GiB and 4 processors under KVM on the testing host, and `trial.sh settings` gives it the list's settings. `trial.sh run -x rdp -c 2,3 -s 6` runs cases 2 then 3 in one boot, as the LENOVO's rerun ran them after case 1, with ping and SSH from the namespace's tap.

[`stall-hang/qmpread.py`](stall-hang/qmpread.py) reads the rule's state through QMP twice a second, and the rule's last window of 10 readings: the pages sent to swap and zswap (`win_out`) and the working set read back (`win_back`), whose ratio `stall_progress` judges.

## At the head

The milestone head 748de035d, on 20 December from 12:25 (UTC+6), the kernel's SHA-256 051b1a3d1f23:

| Case | Result | SSH probes, failed, longest |
|---|---|---|
| 2 stall | killed by stall 84.1 s after the touches began, 3953372 kib resident and 2148784 kib swapped, as on the LENOVO; the load that makes progress had no death | 72, 0, 73.22 s |
| 3 exhaust | each round's runaway killed by `out of memory` with 16.6 GB swapped, 155.7, 136.5 and 132.5 s in; no stall line | 21, 14, 145.34 s |

The rule's state in case 3:

| Round | Holds | From 26 s in to the kill: readings, full pressure | Window's ratio of 16 or more | Progress by the rule's whole test |
|---|---|---|---|---|
| 1 | 13.3 to 18.4 s | 254, 70 to 89% | 253, 40 to 68 pages out per page read back | 253 |
| 2 | 0.3 to 4.4, 10.5 to 20.2 and 135.5 s to the kill | 216, 87 to 96% | 216, 38 to 77 | 213 |
| 3 | 0.3 to 7.5, 9.5 to 19.8 and 115.0 to 129.9 s | 208, 71 to 96% | 208, 38 to 67 | 179 |

* From 26 s into each round, every reading had the rule's full pressure over 50%, a tick that found memory short in every second, with the free count at 8,200 to 16,400 frames under the min mark, and the working set read back in every second. The rule's own signs held throughout.
* The window of 10 s had the runaway's fresh pages sent to swap at about 27,000 a second, 38 to 77 times what was read back, where `stall_progress` needs 16. A window of progress also needs 10 s since the last second that found the free count under the min mark with nothing sent out, a scant second. So the rule's time started again at every reading but those within 10 s of a scant second.
* Scant seconds came in each round's first 11 s, before the runaway's writes began, and again as the swap filled: in round 3 at 114.5 to 119.7 s, in round 2 at 135.2 s, at the kill. Each hold that they allowed ended 10 s after the last of them, at most 14.9 s after it began, short of the rule's 20 s.
* bkl/long's longest hold was kswapd0's, 4.75 s, in `shrink_inactive` under `kswapd_main`'s reclaim. Ping's longest gap was 4.79 s.

The records are in /var/tmp/6658 on the testing host: each run's files, the reader's `rule.log` and the guest's console, `serial.log`.
