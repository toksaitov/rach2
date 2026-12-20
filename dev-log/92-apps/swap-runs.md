# Case 3's runaway: the stall rule and the swap writer's requests

[Issue #6657](https://github.com/toksaitov/rach2/issues/6657): in the rerun of the memory list on the Lenovo at a98409a8a (#6628, [memaccept-trial.md](memaccept-trial.md)), rounds 1 and 2 of case 3 filled the whole 16 GiB swap partition and ended by `no progress` 452.9 s and 424.6 s in, while 80 of 121 SSH probes failed; round 3 ended by the stall rule 50.9 s in. The card asked why reclaim wrote nothing to swap and why the stall rule ended nothing. Reclaim did write to swap: `0 written back` in reclaim's lines counts the caches' pages, and the round-1 kill logged 16180340 kB swapped. The stall rule ended nothing because the runaway is, to every reading the rule takes, the same load as case 2's fill, which the rule must spare; that is left as it is. What made each round last minutes is the swap writer's rate: a request spanned 32 slots and carried about 15 pages, and the writer keeps one request in flight. A request now spans up to 256 slots, 1 MiB, and in QEMU the runaway beside 64 readers of files fills swap in 63 s where it took 115 to 127 s.

## Why the stall rule spares the runaway

[Issue #6658](https://github.com/toksaitov/rach2/issues/6658) read the rule's state twice a second in QEMU at the milestone head 748de035d, on #6650's guest. In every round of case 3, `stall_progress` (`rach2/sys/mm/pressure.c`) found the last 10 s a window of progress, 38 to 77 pages sent out for each page read back, and started the rule's time again. Its records, /var/tmp/6658/748de035d-20261220T112539 on the testing host, show case 2's fill giving the same readings:

| Each second | Case 2's fill, 92 to 147 s of uptime | Case 3's runaway, 317 to 459 s |
|---|---|---|
| Full pressure | 52 to 73% | 70 to 89% |
| Free frames | 8,189 to 12,846 | 8,189 to 16,550 |
| Pages sent out in 10 s | 180,000 to 330,000 | 220,000 to 287,000 |
| Pages read back in 10 s | 3,000 to 8,500 | 4,000 to 6,400 |
| Processes refused a user page at the reserve | at the log's limit, 20 lines in 10 s | at the log's limit |

* Both are memload's `fill_pages` in processes of root's, which take user pages down to half the reserve, and both write their own fresh pages out while the programs beside them are refused at the reserve and read some of their pages back.
* The fill held full pressure over 50% for 55 s there, and lasts longer on a slower disk. A rule on these readings that ended the runaway within 60 s would end a worker of case 2's fill, or bring the fill's time to the touches, the fault 037bf86cd fixed ([stall-hang.md](stall-hang.md)).
* The runaway read back 400 to 640 pages a second, under the rule's floor of a 256th of memory in 20 s, 819 a second on 16 GiB, and no second left the working set without a frame (`stall_bare_at` stayed 0). Without the window of progress the rule would not have ended it either.
* On the Lenovo, round 3 ended by the rule 50.9 s in, so at least 20 s of it read as no window of progress there.

Linux has no such rule. On the Lenovo, Debian's OOM killer ended the runaway alone 60.5, 60.2 and 58.3 s into its three rounds, holding 31744 MiB, once its swap was full ([memaccept-debian.md](memaccept-debian.md)).

## The writer's rate

A trace of the writer, [`swap-runs/trace.patch`](swap-runs/trace.patch), logs every 5 s the writer's passes, its requests and their pages and slots, and its time encrypting, in requests, giving way between passes and asleep. Under case 3 beside 64 readers of files, in the guest below, on the kernels of runs 6 and 7, which carry it, from 10 s into the round to its end:

| Requests span at most | Requests a second | Pages a request | Slots a request | Pages a second | Time in requests | Time encrypting | Time asleep |
|---|---|---|---|---|---|---|---|
| 32 slots | 1,030 to 1,420 | 15 | 28, by the disk's counts | 15,000 to 21,000 | 84 to 87% | 11 to 13% | 0 |
| 256 slots | 310 to 380 | 85 to 108 | 168 to 213 | 30,000 to 36,000 | 63 to 70% | 24 to 33% | 0 to 5% |

* The writer was busy the whole time. It keeps one request in flight, so its rate is the pages a request carries over the time a request takes, about 0.67 ms at 32 slots.
* The runaway's pages are a quarter one repeated word and a quarter text, which the pool keeps, and half random bytes, which go to the disk. Reclaim takes slots in the order it evicts pages, so the disk's pages lie about every other slot, and a request crossing the pool's slots (`run_gap`) filled half of its 32 with pages.
* On the Lenovo, round 1 of the rerun sent about 2.0 million pages to the disk in its 453 s, under 5,000 a second. Its netconsole's wait line gave the disk's share of the request pool full, 8 in flight, with 17,700 to 22,900 answers and 2,300 to 7,100 waits for a slot every 5 s.

`RUN_MOST` in `rach2/sys/mm/swap.c` is now 256 slots, 1 MiB, the most an AHCI or NVMe request moves (`BLOCK_REQ_MAX_SECTORS`); a device that takes less splits the request in `transfer`. The writer's buffer is 1 MiB, taken at the first swapon (`swap_setup`) beside the swap cache's tables of about 10 bytes a frame. A request of more than 32 pages takes heap pages of its own for the copy, and `transfer` halves it when the heap refuses them.

## Proof in QEMU

On the testing host on 20 December 2026, from 11:20 to 12:30 UTC+6, under KVM: os-real's image on x86-64 from memaccept's `guest.sh` changed by [`swap-runs/guest.sed`](swap-runs/guest.sed), with 16 GiB, four processors, `CPU=host,invtsc=on,avx512f=off,pku=off`, the disk on AHCI, a 4 GiB ext2 volume at `/data` and a 16 GiB encrypted swap partition; [`swap-runs/prep.sh`](swap-runs/prep.sh) gave each boot the list's settings and a sampler. Each run of case 3 alone was one round, `accept.sh run -x ping,rdp -c 3 -n 1`, started 45 s after [`swap-runs/readers.sh`](swap-runs/readers.sh) started 64 readers of files as the account `test`, on a fresh boot.

| Run | Kernel | Killed after the round began | Swap 16.4 GB to 0.3 GB | Reads, writes a second | Slots a write | SSH probes, failed, longest |
|---|---|---|---|---|---|---|
| 3 | head 748de035d | 164.4 s, out of memory | | 2,392, 1,098 | 27 | 92, 0, 0.77 s |
| 4 | head, reclaim's writes first in the pool's list | 145.4 s, no progress | 114.8 s | 2,792, 1,231 | 28 | 82, 0, 0.41 s |
| 5 | as 4, and first in the AHCI port's queue | 157.1 s, out of memory | 127.3 s | 2,756, 1,101 | 28 | 83, 1, 10.02 s |
| 6 | as 5, with the trace | 150.3 s, out of memory | | | | 84, 0, 0.70 s |
| 7 | as 4, 256 slots, with the trace | 87.0 s, no progress | | | | 52, 0, 0.19 s |
| 8 | head, 256 slots: 5281cea07 | 88.2 s, out of memory | 62.8 s | 2,974, 492 | 131 | 53, 0, 1.03 s |

* Each run killed the runaway alone, at 31,744 MiB with the whole swap in use.
* With 256 slots the readers read as much as before, and the writes took a seventh of the disk's requests where they took nearly a third.
* Neither change to the order of requests made the writer faster in QEMU, and both were dropped. With the port's queue reordered one SSH probe timed out.
* Before the readers, at the head, case 3's three rounds in the same guest ended 51.0, 62.8 and 58.9 s in, by no progress, no progress and out of memory, with swap filled in about 31 s.

Cases 2 then 3, `accept.sh run -x ping,rdp -c 2,3 -s 6`, in the same guest without the readers, each on a fresh boot:

| Case | Run 1, head 748de035d | Run 9, 5281cea07 |
|---|---|---|
| 2 stall | FAIL: one worker killed by `stall` 53.4 s after the touches began; the load that makes progress wrote 20385 MiB with no death | FAIL: the same at 70.0 s; the same 20385 MiB with no death |
| 3 exhaust | PASS: the runaway alone killed 51.0, 62.8 and 58.9 s into the rounds | PASS: the runaway alone killed 54.0, 55.0 and 67.6 s in, each by `out of memory` |
| SSH in case 3: probes, failed, longest | 87, 0, 1.49 s | 85, 0, 11.24 s |

* Case 2's kill comes late on x86-64 in QEMU at the head as well: 53.4 s here, 84.1 s in #6658's guest and 55 to 73 s in [stall-hang.md](stall-hang.md)'s runs. The Lenovo's rerun at the head passed case 2 at 33.5 s.
* The probe of 11.24 s fell 17 to 28 s into round 3. Through those 11 s the free count stood at the min mark, kswapd was in a turn and took no page, nothing went to swap and the writer's ring was empty, so the writer had no part in it. `bkl/long` kept only its last 2.3 s: 30 holds of the big lock of 18 to 78 ms, one after another from 318.3 to 320.6 s of uptime, by kswapd0, dropbear, busybox, memload and the writer, each with 13 to 66 ms on its processor without a tick.

## Left

* The Lenovo's rate under its desktop with 1 MiB requests is not measured; its trial decides. The rounds should now end at swap full by `out of memory` or `no progress`, as Debian's do.
* The writer encrypts a run and then waits for it, so a third of its time now goes to encryption with the disk idle. Linux's swap writes are asynchronous; a writer with a second request in flight would overlap the two.
* The AHCI driver runs one command at a time where Linux queues up to 32 on a disk with native command queueing ([pool-waits.md](pool-waits.md)).
* The pause of run 9's round 3 is not traced to its cause.

## Use

From the repository's root on the testing host, with memload built static on the guest at `/data/ml` (`cc -O2 -static -o /data/ml memload.c`, as TinyCC's dynamic link fails there):

    make ARCH=x86_64 rach2 os-real-image
    sed -f dev-log/92-apps/swap-runs/guest.sed tools/lenovo/memaccept/guest.sh > build/tmp/guest-ahci.sh
    CPU=host,invtsc=on,avx512f=off,pku=off sh build/tmp/guest-ahci.sh up build/tmp/g 16384 16384 2657 4
    ssh -i krffs/rach2_demo_ed25519 -p 2657 root@127.0.0.1 'sh -s' < dev-log/92-apps/swap-runs/prep.sh
    ssh -i krffs/rach2_demo_ed25519 -p 2657 root@127.0.0.1 'sh -s' < dev-log/92-apps/swap-runs/readers.sh
    sh tools/lenovo/memaccept/accept.sh run -x ping,rdp -c 3 -n 1 -k krffs/rach2_demo_ed25519 -p 2657 -o build/runs/case3 127.0.0.1
    sh build/tmp/guest-ahci.sh down build/tmp/g

`git apply dev-log/92-apps/swap-runs/trace.patch` adds the writer's trace, `swap: trace: ...` in the kernel's log every 5 s while it writes.
