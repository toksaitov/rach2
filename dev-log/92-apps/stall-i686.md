# Case 2 on i686 with the fix of the stall hang

[Issue #6649](https://github.com/toksaitov/rach2/issues/6649) ran case 2 of the memory list's acceptance three times on i686 on the fix of task 6646 ([stall-hang.md](stall-hang.md)), whose eviction history now takes its size from the heap, and once on the milestone head without it, for the comparison.

The fix passed once in three runs. In each run SSH answered every probe within 0.5 s, the heap refused nothing, and the history's table of 16 MiB fit the heap with room; but the stall rule killed a worker within case 2's 20 to 40 s only once, killed at 42.7 s once and not at all once. A fourth run read the rule's state as it ran: its sign that memory is short, a tick that finds the free count under the low mark in every 10 s, failed while kswapd kept the count between the low and high marks, with the rule's full pressure at 53 to 96%. The head killed nothing, as on the Lenovo.

## The guest

On the testing host on 20 December, 09:43 to 10:04 UTC+6, under KVM: os-real's image on i686 from memaccept's `guest.sh`, with 3583 MiB, the most QEMU's PC machine places below 4 GiB, which the i686 kernel managed whole as 3,607,832 kB; four processors; the disk on IDE with a 1 GiB ext2 volume at `/data` and a 4 GiB swap partition, encrypted. [`prep.sh`](stall-i686/prep.sh) gave each boot the list's settings: swap at priority 10, zswap LZ4 at 20%, swappiness 100, page-cluster 0, watermark_scale_factor 125, which put the marks at min 18,283, low 29,557 and high 40,831 frames, and overcommit 0. It also sampled the heap's pages, the free count, the working set's activations, the pages sent out to swap and zswap, and `/proc/pressure/memory` once a second. Each run had a fresh boot and ran `accept.sh run -x ping,rdp -c 2 -s 6`: 5284 MiB in four workers, 6% of it files.

## The runs

The fix was task 6646's 037bf86cd for runs 1 and 2 and the milestone's c90e39798 for runs 3 and 4; the two differ only in where a loop of the swap writer sets its span. The head is 47febe672.

| Run | Kernel | Verdict | Kill after the touches began | SSH probes failed, longest | Heap's most, of 65,536 pages | kheap lines |
|---|---|---|---|---|---|---|
| 1 | 037bf86cd | FAIL | 42.7 s, a worker alone, reason stall | 0 of 68, 0.32 s | 51,404 | 0 |
| 2 | 037bf86cd | FAIL | none in 90 s | 0 of 90, 0.36 s | 50,655 | 0 |
| 3 | c90e39798 | PASS | 35.9 s, a worker alone, reason stall | 0 of 66, 0.33 s | 52,259 | 0 |
| 4, the rule's state read | c90e39798 | FAIL | none in 90 s | 0 of 89, 0.50 s | 51,367 | 0 |
| head | 47febe672 | FAIL | none in 90 s | 0 of 93, 0.47 s | 48,609 | 0 |

* The load that makes progress had no death in any run.
* The history's table is 4,096 pages, 16 MiB, a sixteenth of the heap's region: at rest the fix's heap held 13,613 to 13,836 pages and the head's 10,256. The heap's most, about 52,000 pages, came while the workers wrote their files, before the touches; in the touches it held 17,000 to 26,000.
* Run 1's hold began 22.7 s into the touches and run 3's 15.9 s.

## The rule's state in run 4

[`monread.py`](stall-i686/monread.py) read the rule's statics, the free count and the rule's own full pressure (psi.c's `any`) twice a second through QEMU's monitor, which a copy of `guest.sh` opened on a unix socket. The i686 kernel's statics lie at their own physical addresses, and the monitor's `xp` reads guest memory by physical address without stopping a processor, so the reading leaves the guest's timing alone, as a stop for a debugger would not. The touches ran from 58.3 to 148.7 s of uptime.

* The rule's full pressure stood at 53 to 96% through the touches, and the working set was read back in every second: `stall_back_at` was never older than 0.6 s. `/proc/pressure/memory`'s full average, the machine's figure, read 41 to 86% over the same time.
* By the sampler's counts, a 10 s window of progress, 16 pages sent out for each read back, last ended at 70.4 s, and the rule held at 71.1 s. It held again at 101.1 and 133.1 s.
* Each hold ended 10 s after the last second in which a tick found the free count under the low mark, at 76.1, 111.4 and 143.6 s, before its 20 s. In the 90 s of touches six seconds had such a tick: 59.1, 60.1 and 61.1 s, while the count came back from the fill's shortage, and then only 66.1, 101.1 and 133.1 s.
* kswapd began 42 reclaims in the touches with the count 2 to 10 frames under low, one every 2 s or so, each taking it to about 40,800. The count crosses low only at the allocation that wakes kswapd and stays between the marks otherwise: of 180 readings, 4 were under low, all in the touches' first 2 s, and 31 at high or above.
* In runs 1 and 3 such ticks came often enough for a 20 s hold; in runs 2 and 4 they did not.

[`rule.awk`](stall-i686/rule.awk) gives the sampler's pages read back and sent out over each 10 s, and whether they make a window of progress.

## Use

The reader needs the guest's QEMU to have a monitor on a unix socket, which a copy of `guest.sh` adds to its command line:

    sed 's|-pidfile "\$dir/qemu.pid" -daemonize|-monitor "unix:$dir/mon.sock,server=on,wait=off" -pidfile "$dir/qemu.pid" -daemonize|' \
        tools/lenovo/memaccept/guest.sh > build/tmp/guest-mon.sh
    ARCH=i686 sh build/tmp/guest-mon.sh up build/tmp/guest 3583 4096 2649 4
    ssh -i krffs/rach2_demo_ed25519 -p 2649 root@127.0.0.1 'sh -s' < dev-log/92-apps/stall-i686/prep.sh
    python3 -I dev-log/92-apps/stall-i686/monread.py build/tmp/guest/mon.sock 330 build/rach2/kernel.debug > mon.log &
    sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -c 2 -s 6 -k krffs/rach2_demo_ed25519 -p 2649 -o build/runs/case2 127.0.0.1

The x86-64 kernel's statics are not at their physical addresses, so the reader serves i686 alone.
