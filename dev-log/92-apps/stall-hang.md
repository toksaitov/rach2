# Case 2's stall on the Lenovo

[Issue #6646](https://github.com/toksaitov/rach2/issues/6646): in task 6628's case 2 on the Lenovo, from about 07:55 UTC+6, the machine answered ping while SSH timed out in the banner exchange for more than ten minutes. The netconsole held 14,000 lines of the request pool's wait, of user pages refused at the reserve and of kheap's refused cache pages, and no kill and no line of the stall rule. The block layer's share, the pool's slots and its wait line, is [pool-waits.md](pool-waits.md) (#6647): the slots drain, and the line is now written at most once in five seconds.

Two faults of the memory side made the hang, two more showed once they were fixed, and the block layer's wait line filled the consoles:

* The swap writer wrote two pages a request. Reclaim takes a slot for each page it evicts, in the order it evicts them, and the pool keeps the pages it can compress under its slots. memload's pages, like most programs', mix pages the pool keeps with pages it refuses, so the slots the writer had to write came in pairs between the pool's, and a request took a run of neighbouring slots only. The writer spent 98% of its time in requests and wrote about 4,000 pages a second, and the fill took 235 and 313 s where it now takes 37 to 68. While a load fills memory the free count sits at half the reserve, where user pages are refused, so the slow writer made that state last minutes, and sshd's faults were among those refused.
* The eviction history forgot the touches. It held 262,144 evictions, 1 GiB, beside a working set of 24 GiB, so a page the touches read back was rarely a recent refault: of 188,269 pages read from swap in one run, 15,821 counted. The rule asks that the working set read back at a 256th of memory over its 20 s, 819 pages a second on 16 GiB, and it counted 150 to 390 a second, so the rule held for the whole touching and never chose a victim.
* The rule's time ran through the fill. A load that fills memory holds full pressure over 50% while it writes memory out and reads back a little of the programs beside it, so once reads counted the rule held from the fill and killed 8.4 s after the touches began, before their own stall had lasted the rule's 20 s.
* The rule's sign that memory is short failed while kswapd kept up. It asked for a tick that found the free count under the low mark within every 10 s. The allocation that takes the count under low wakes kswapd, which reclaims it to the high mark, so a tick seldom saw it under low: on i686 under KVM, six seconds of 90 had such a tick, and the rule let go of each hold before its 20 s ([stall-i686.md](stall-i686.md), #6649).
* The wait line went to the consoles once a wait, 66,851 times in one run's touching; that is #6647's fix.

## The reproduction

On the testing host on 20 December, from 08:25 UTC+6, under KVM, on the guest of [pool-waits.md](pool-waits.md): task 6634's dry-run system with 16 GiB, four processors, the disk on QEMU's AHCI controller, a 16 GiB swap partition on it, zswap LZ4 at 20%, and the trial's settings applied after each boot. `dryrun.sh in sh tools/lenovo/memaccept/accept.sh run -x rdp -c 2 -s 6 -k KEY -o OUT 10.77.0.2` ran case 2, with 6% of its memory files for lack of room on the guest's `/data`. A trace kernel logged each second the rule's reading, the writer's requests, pages and time in requests, and the state of the processes in SSH's path.

| Run | Kernel | Kill after the touches began | SSH probes failed | Longest wait for a slot |
|---|---|---|---|---|
| 1 | the milestone head, 0f0a40cdf | none | 112 of 135 | |
| 2 | the head | none | 64 of 97 | 290 ms |
| 3 | runs across spare slots | 82.6 s | 6 of 79 | |
| 4 | and the history sized by memory | 8.4 s, the fill's hold | 7 of 43 | 581 ms |
| 9 | the fix, 037bf86cd | 54.7 s | 4 of 62 | 24 ms |
| 10 | the fix | 57.7 s | 4 of 64 | 22 ms |
| 11 | the fix | 61.4 s | 5 of 67 | 24 ms |

Runs 3 to 8 also carried a credit of the reserve to processes that reclaim, which changed neither the kill's time nor SSH's failures and was dropped; runs 5 to 8, with the rule's progress window, killed 57.6 to 61.6 s in. Each run of the fix killed one worker, reason stall, with swap to spare; the load that makes progress had no death.

## What changed

* A swap write crosses up to 8 spare slots between two of its pages, written as zeroes (`run_gap` in `rach2/sys/mm/swap.c`). A spare slot is free, or the pool holds its page, whose copy on the disk nothing reads: the pool takes only a dirty page, a fault never falls back to the disk for a page the pool held, and only the writer writes slots. The writer now takes about 15 pages a request and 15,000 to 22,000 pages a second.
* The eviction history has two slots for each frame within a sixteenth of the heap's region (`shadows_init` in `rach2/sys/mm/lru.c`), 64 MiB on 16 GiB. Of 155,949 pages read from swap in run 8, 134,908 counted as refaults.
* A 10 s in which reclaim sent out 16 times as many pages as the working set read back, or more, with no second that left the working set without a frame, starts the rule's time again (`stall_progress` in `rach2/sys/mm/pressure.c`). In run 8 the fill sent out 37 to 41 pages for each page read back over 10 s, and the touches 2 to 7.
* A tick that finds the free count under the high mark while kswapd is in a turn's reclaim counts as memory short, beside one under the low mark (`kswapd_busy` in `rach2/sys/mm/pressure.c`). kswapd reclaims from the low mark to the high one, so the sign holds through each of its turns. The rule's log line gives the free count and the mark without saying the count is under it: `N frames free, the low mark N`.

## Case 2 with the sign

On the testing host on 20 December, 10:18 to 10:45 UTC+6, under KVM, on the kernel of eafae451d, which is 03233e49c on the milestone branch, a fresh boot for each run.

On i686, in loop d's guest of [stall-i686.md](stall-i686.md), with 3583 MiB, the disk on IDE, a 4 GiB swap partition and the list's settings, and its monitor reader:

| Run | Verdict | Kill after the touches began | Hold began | Free frames in the hold, low 29,557, high 40,831 | SSH probes failed, longest |
|---|---|---|---|---|---|
| 1 | PASS | 34.6 s | 13.0 s in | 30,487 to 41,555 | 0 of 65, 0.38 s |
| 2 | PASS | 33.9 s | 13.0 s in | 29,853 to 41,889 | 0 of 69, 0.27 s |
| 3 | PASS | 34.3 s | 13.0 s in | 29,982 to 41,909 | 0 of 69, 0.36 s |

* Each run killed one worker, reason stall, held 20 or 21 s, and the load that makes progress had no death. No kheap line and no wait for a slot was logged.
* No reading of the hold found the free count under the low mark, and the sign was never older than 3 s.
* The hold began 13 s into the touches in each run, when the fill's 10 s of progress had passed.

On x86-64, in the guest of the reproduction, with 16 GiB, the disk on AHCI and swap on its partition, the first run after a boot and the others after a reboot. [`qmpread.py`](stall-hang/qmpread.py) read the rule's state twice a second in runs 2 and 3, as stall-i686's reader does on i686, and prep.sh's sampler counted the guest's pages once a second:

| Run | Verdict | Kill after the touches began | SSH probes failed, longest | Longest wait for a slot |
|---|---|---|---|---|
| 1 | FAIL | 61.3 s | 7 of 68, 10.0 s | 9 ms |
| 2 | FAIL | 72.7 s | 7 of 74, 10.0 s | 120 ms |
| 3 | FAIL | 59.6 s | 5 of 65, 10.0 s | 35 ms |

* Each run killed one worker, reason stall, held 20 s, and the load that makes progress had no death.
* Every failed probe fell in the stall load's fill or in the load that makes progress, none in the touches or at the kill.
* The sign held through the touches, never older than 4 s, while kswapd kept the free count near the marks, 72,809 and 125,142. The kill came late for the reasons the next section gives.

## Left as it is

* On x86-64 the kill comes 55 to 73 s after the touches began in this guest, past case 2's 40 s, so case 2's verdict is FAIL on that alone. In run 2 with the sign, the rule's reader and the sampler show two causes. The workers' fills overlap their first touches, so the sampler's 10 s windows sent out 33 to 47 pages for each page read back, windows of progress, until about 24 s into the touches. The rule's full pressure stood at 35 to 48% from 12 to 52 s in. A hold that began 14.7 s in ended 4 s later, and the hold that began 52.7 s in killed at 72.7 s. In run 8 before the sign the same fall, to 44 to 49% for 18 s, ended the hold. A swap read of a recent refault counts as a stall, the pool's load among it, as Linux's swap_read_folio counts it (`swap.c`), so the figure follows Linux's. The 50% is systemd-oomd's limit as Fedora sets it, and oomd's time starts again at a reading under it as the rule's does. On i686 the figure stayed at 51 to 68% through the holds and the kill came 34 s in. The Lenovo's run decides.
* SSH fails while a load fills memory: of the 13 failed probes of runs 9 to 11, 10 fell in the stall load's fill and 3 in the progress load's, none in the touches or at the kill. Case 2 sets no bound on SSH. The fill evicts sshd's pages with the rest, and each new session faults them back a page at a time behind the writer's requests, on a disk the AHCI driver serves one request at a time (pool-waits.md). In run 8 sshd, its sessions and the trace's sampler slept in faults on the disk about 1,000 times a second, seldom for a refused page.
* One request took 873 ms in run 9, 880 ms in run 10 and 1.07 s in run 6, on a host that other loops share. No run of the fix waited for a slot longer than 24 ms (`latency_diskwait_us` in `/proc/stat`).
* kheap was refused cache pages for want of a frame while the fill held the free count at half the reserve, 53 to 111 times in each run of the fix against 202 in run 1 on the head.
