# The 10.23 s probe in the load's teardown

Task 6770 looked for the cause of the one SSH probe of 10.23 s that run r7 of [case 1's slow probes](../case1-probes.md) had as its load ended, with the walk sequence's fix in. The teardown is not the cause. Two things reproduce such a probe on the same kernel: processors the host does not give, which stretch every probe in proportion, and the lock of a mapped file, which every page fault of a disk file takes and which passes in order to threads that must first be scheduled. Only the second gives r7's pattern, slow starts of programs beside fast stats. r7 took no snapshot of the probe's threads, so that its own wait was this one is inferred from that pattern, not read.

## The load

`teardown.sh` runs run.sh's four programs for 20 to 60 s with full heaps, ends them together and repeats, beside an SSH probe every half second (`steps.py`). It can hold QEMU and a number of busy loops on the same four processors of the host (HOGS), throttle the guest's disk (IOPS) and start programs one after another on the guest (STARTERS). `share.py` sets each probe's time against the share of its processors the host gave the guest, by the guest's steal time; `waits.py` reads the threads' waits from `bkl/trace`. The guest is `guest.sh`'s, on 22 December, at a9de164ed's kernel code on 7ee0a65f4.

## Runs

| Run | Host | Load | Probes | Longest probe | Longest stat |
|---|---|---|---|---|---|
| q1 | not held | two teardowns | 170 | 0.44 s; 0.18 s in the teardown | 202 ms |
| s0 | not held | heaps of 3100 MiB, 180,000 pages to zswap | 130 | 0.64 s; 0.18 s in the teardown | under 100 ms |
| d400 | not held | the same, the disk at 400 requests a second | 99 | 0.83 s; 0.16 s in the teardown | 14 ms |
| h4 | 4 busy loops | one teardown | 63 | 1.53 s | under 100 ms |
| n8 | 8 busy loops | two teardowns | 55 | 3.46 s; 2.53 s in the teardown | 370 ms |
| sq | not held | 6 loops that start `true` | 37 | 1.65 s; 0.40 s in the teardown | under 100 ms |
| st | 4 busy loops | 6 loops that start `true` | 13 | 4.85 s; 1.99 s in the teardown | 101 ms |
| st-snap | 4 busy loops | the same, with snapshots | 13 | 8.88 s, five snapshots in it | not read |

## The host's share

Without the starts, a probe's time multiplied by the share changes little: over q1, s0, h4 and n8 its median is 0.12 to 0.16 s at a full share, 0.13 to 0.16 s at a share of 5 to 10%, and at most 0.29 s between them, and the teardown's probes are no slower than the load's. The big lock's waits, 535 ms of a 2.5 s probe in n8, are of holders the host had stopped, 43 ms at the longest. Such a probe is slow by the host's share alone.

r7 does not fit it. At this rate 10.23 s needs a share under 2%, and n8, at a share of 5 to 15%, already had a stat of 370 ms, where r7's longest in those seconds was 138 ms.

## The file's lock

With six loops that start programs and a share of 25 to 40%, the median rose from 0.54 to 2.88 s, and time multiplied by share from 0.20 to 1.05 s, while the longest stat was 101 ms. Some of the rise is the loops' own processor time: with the host not held the median went from 0.16 to 0.28 s.

st-snap's ten snapshots, five in each of its two slow probes, found sshd's new session in a page fault on the file's lock in nine, asleep in eight and runnable in one: `vfs_node_lock` under `filemap_disk_page` or `filemap_around_disk`. In all ten, 66 threads slept there and 52 more were in the same path runnable and off their processors. h8, a run like n8 with snapshots, had none there in its ten.

This is the wait v's sampler found on the LENOVO, on task 6762, where a new session slept and woke about 900 times in page faults. The change is task 6762's: Linux's `filemap_fault` and `filemap_map_pages` look up a resident page with no lock of the inode.
