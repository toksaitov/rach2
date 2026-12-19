# The stall load before and after the memory work

[Issue #6603](https://github.com/toksaitov/rach2/issues/6603) ran the suite `stall` of [#6602](https://github.com/toksaitov/rach2/issues/6602), the load that stalled the Lenovo at 13:09 and 13:21 on 2026-12-19, on two kernels: the milestone branch's as it stood before the memory work of [#6584](https://github.com/toksaitov/rach2/issues/6584), at fa338af73, and the branch's head with that work, at 259f1632e. Each ran on i686 and x86_64, in QEMU under TCG and under KVM, in both of the suite's modes ([../../tests/kvm/Readme.md](../../tests/kvm/Readme.md), Stall).

The old kernel stalls in all four of its capacity runs. Under TCG the load printed nothing for 300 s once its holder had grown for 5 to 15 s, until etude ended the case; sshd's identification took up to 44.1 s on x86_64, and on i686 a probe was still unanswered after 300 s. Under KVM the i686 guest's sleep of 250 ms took 160 s, sshd waited 160.3 s, and the kernel killed the holder 163 s after it started; its processors waited 480 s for the big lock in those 163 s. Through every stall the old kernel reclaimed 150 to 335 times a second, nine times in ten or more freeing 16 frames or fewer, with free memory under its mark of 16,047 frames.

The new kernel ends the holder alone, 12 to 25 s after it starts, in all four capacity runs; every sshd probe is answered and the load reaches its readings. sshd's longest wait is 9.3 s on i686 and 6.2 s on x86_64 under TCG, 1.9 s and 0.38 s under KVM. Reclaim took 3.1 to 5.2 s in each. Under KVM on i686, one hold of the big lock lasted 2.10 s, in the buffer cache's reclaim, and the same run's longest echo wait was 2.07 s and its longest sleep 2.2 s. In bursts neither kernel stalls. memory.high and memory.low fail on both kernels, which [#6608](https://github.com/toksaitov/rach2/issues/6608) takes up.

## How it ran

* The testing host: 32 processors, WSL 2's kernel 6.18.58.1, QEMU 10.2.1. Four runs one after another on 2026-12-19, each `ARCH='i686 x86_64' RACH2_QEMU_ACCEL=tcg tests/run stall` or the same with `kvm`: the new kernel under TCG from 18:07:32 (UTC+6), the old under TCG from 18:11:51, the new under KVM from 18:19:03 and the old under KVM from 18:21:44, the last ending at 18:27. Each run's four cases ran at once, each in a guest of 1 GiB and four processors. Other accounts' work may have run beside them.
* The new kernel is the tree at 259f1632e. It has #6584's b385f9140 and d54d3b54b and the memory work merged after them, ace284257's judgement of a sustained stall among it.
* The old kernel is the same tree with `rach2/` as at fa338af73, the commit before #6584's four (300dc26a1, af016fb2d, b385f9140, d54d3b54b): `git worktree add --detach DIR 259f1632e` and `git -C DIR restore --source=fa338af73 --staged --worktree rach2`. Everything outside `rach2/` is the head's: the load, the peer, BusyBox, dropbear, the images and etude. Neither old kernel holds the string `kswapd`.
* The old kernel has no `/proc/pressure`, no reclaim table in debugfs and no `pgscan_` counts; its memory.high only counts an event and its memory.low protects nothing. It has the big lock's counts in `/proc/stat`, `oom_kill`, `pgsteal_direct` and `workingset_refault_file`, and it logs a line for every reclaim. A case it stalled until etude's gap bound of 300 s has no readings at the end, so its figures are the peer's, the load's records before the stall and the kernel's log.
* Under TCG the big lock's times read 0, since their clock runs only under KVM; the KVM runs give them. `bkl_wait_us` counts every processor's wait, so it can exceed the time that passed.

## Capacity

The holder starts at the hold and grows by 1 MiB every 10 ms until the kernel ends it. Times are seconds; the holder's life runs from the hold's start to its death.

| Kernel | QEMU | Arch | End of the case | sshd answered | Longest sshd wait | Mean | Longest echo wait | Longest 250 ms sleep | Holder's life | OOM kills |
|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| old | TCG | i686 | stopped: no record for 300 s after 15.4 s of the hold | 24 of 25 | over 300, unanswered | 0.073 of 24 | 0.479 | | not killed | |
| old | TCG | x86_64 | stopped: no record for 300 s after 5.0 s of the hold | 70 of 70 | 44.131 | 4.216 | 0.490 | | not killed | |
| old | KVM | i686 | readings | 10 of 10 | 160.338 | 16.040 | 0.171 | 160.086 | 163.3 | 1 |
| old | KVM | x86_64 | stopped: no record for 300 s from the hold's start | 135 of 135 | 22.452 | 1.025 | 0.063 | | not killed | |
| new | TCG | i686 | readings | 57 of 57 | 9.308 | 0.257 | 0.420 | 10.675 | 24.9 | 1 |
| new | TCG | x86_64 | readings | 56 of 56 | 6.160 | 0.250 | 0.171 | 5.972 | 18.2 | 1 |
| new | KVM | i686 | readings | 53 of 53 | 1.895 | 0.046 | 2.074 | 2.202 | 12.2 | 1 |
| new | KVM | x86_64 | readings | 52 of 52 | 0.378 | 0.014 | 0.016 | 0.422 | 11.9 | 1 |

On the old kernel under TCG, x86_64's probes took 2.9 to 3.9 s each for the last two minutes of the case, and the echo stream carried 26 KiB a second through the stall against 285 KiB a second before it. On i686 the peer printed no result, since etude ended the case while its 25th probe waited; its last 31 summaries, 10 s apart, all say 24 answered. Under KVM, x86_64's probes came back under 1 s from the 30th on, while the load's controller printed nothing for the whole 300 s.

The kernel's work over the same runs. The time in reclaim is the sum of the reclaim table's `time_us`, and a hold or wait no longer than the boot's (about 0.32 s and 0.038 s) is given as that bound.

| Kernel | QEMU | Arch | Time in reclaim | Reclaim lines in the log | Waits for the big lock | Longest wait | Longest hold | pgscan_direct | pgscan_direct_throttle | PSI memory some / full avg10 at the end |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| old | TCG | i686 | | 51,028 | | | | | | |
| old | TCG | x86_64 | | 46,707 | | | | | | |
| old | KVM | i686 | | 50,389 | 479.93 s | 0.035 s | under 0.32 s | | | |
| old | KVM | x86_64 | | 99,481 | | | | | | |
| new | TCG | i686 | 5.17 s | 103 | | | | 853,316 | 4,516 | 24.71 / 3.16 |
| new | TCG | x86_64 | 4.99 s | 112 | | | | 602,783 | 3,990 | 24.95 / 5.20 |
| new | KVM | i686 | 3.13 s | 143 | 15.02 s | 2.09 s | 2.10 s | 1,708,449 | 40,209 | 62.33 / 62.01 |
| new | KVM | x86_64 | 4.72 s | 137 | 30.82 s | under 0.038 s | under 0.32 s | 5,122,221 | 175,294 | 59.28 / 58.88 |

* The old kernel's log is the stall itself. Every reclaim line says the allocator found free memory under the mark, a sixteenth of managed memory, 16,047 frames, and took what the caches gave, which after the hold's first 10 s was 16 frames or fewer in 93 to 99% of the reclaims. Over the x86_64 run under KVM 99,481 reclaims freed 584,504 frames, 5.9 a reclaim, with free memory between 13,887 and 15,755 frames after the hold's first 10 s. On i686 under KVM free memory fell to 8,021 frames, and 1,027 lines say that a request waited for a slot of the block layer's pool.
* On the old kernel under KVM, the longest wait for the big lock during the hold was 35 ms and no hold passed the boot's, yet the processors waited 479.93 s in 163 s: many short holds, not one long one. Of the five holds that ended during the longest wait, four were page faults (vector 14) and one a write(2).
* When etude stopped the old i686 guest under TCG, three processors were in `arch_relax` (`rach2/sys/arch/x86/cpu.c:102`) and the fourth in `outb` writing to the serial port (`guest.1.capture`).
* The new kernel's log holds 103 to 143 reclaim lines and their `records held back`, since it limits that line's rate.
* The new kernel's 2.10 s hold on i686 under KVM is `take 1`, a take of the big lock after a switch, and its sampled stack is `reclaim_batch` (`rach2/sys/mm/pressure.c:502`), `sources_round`, `source_ask`, `bcache_source`, `buffers_reap` (`rach2/sys/fs/bcache.c:749`), `kfree_pages`, `spin_unlock_irqrestore`. The longest wait for the lock, 2.09 s, waited out that hold. In that run the buffer cache's source scanned 4,524,668 buffers in 22,983 calls and took 2.70 s; on x86_64 it scanned 812,135 in 128,689 calls and took 0.35 s.

Each source's line of the reclaim table, as calls, scanned, freed, written, fruitless, skipped and time in microseconds, is in the evidence below. For the new kernel's i686 run under TCG: bcache 7813/1479812/50538/0/5402/16047/578518, filecache 8875/162449/9617/0/8348/12792/1880246, i915 1048/254513/0/0/1048/20316/270889, lru 21364/227897/18338/0/13001/0/1974116.

## Bursts

The holder takes an eighth of what MemAvailable offers for 3 s in every 9, over 60 s.

| Kernel | QEMU | Arch | sshd answered | Longest sshd wait | Longest echo wait | Longest 250 ms sleep | OOM kills | Waits for the big lock | pgsteal_direct |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|
| old | TCG | i686 | 47 of 47 | 4.077 | 0.527 | 1.149 | 0 | | 66,724 |
| old | TCG | x86_64 | 44 of 44 | 0.223 | 0.471 | 0.608 | 0 | | 74,521 |
| old | KVM | i686 | 37 of 37 | 0.790 | 0.237 | 0.255 | 0 | 25.31 s | 580,949 |
| old | KVM | x86_64 | 37 of 37 | 0.022 | 0.026 | 0.281 | 0 | 24.17 s | 670,749 |
| new | TCG | i686 | 46 of 46 | 0.153 | 0.066 | 0.349 | 0 | | 3,870 |
| new | TCG | x86_64 | 44 of 44 | 0.153 | 0.066 | 0.347 | 0 | | 4,123 |
| new | KVM | i686 | 38 of 38 | 0.059 | 0.234 | 0.409 | 0 | 4.74 s | 7,135 |
| new | KVM | x86_64 | 37 of 37 | 0.034 | 0.027 | 0.255 | 0 | 5.16 s | 8,945 |

## memory.high and memory.low

Both fail in every run, on both kernels. The second program's group has memory.high at 76,771,328 bytes (76,763,136 on i686).

These are the runs before [#6616](https://github.com/toksaitov/rach2/issues/6616), whose causes and proof [stall-low-high.md](stall-low-high.md) records.

* On the old kernel the group ends at 128 to 135 MB, 67 to 76% over its limit, and memory.low counts no event; the protected program takes as many major faults as the others (361 against 350 in x86_64's bursts under TCG).
* On the new kernel the group ends 16 to 20% over the limit, at 89.1 to 92.3 MB, with one or two high events in the run. memory.low counts events in capacity, 887 to 22,351, but the protected program still takes 64 to 97% of the others' major faults: 1,071 against 1,108 in x86_64's run under TCG, 23,090 against 36,074 under KVM.

## Next to other readings

* The comment on #6603 that handed over the load (from #6602's loop, not this one) read the new kernel at d44ca7dad under TCG: sshd's longest wait 9.609 s on i686 and 5.120 s on x86_64 in capacity, the 250 ms sleep 5.995 s and 10.345 s. These runs, at 259f1632e, read 9.308 s and 6.160 s, and 10.675 s and 5.972 s.
* #6584's evidence (from its own loop) used an earlier load, without i915 objects, the echo stream or the groups: on master's kernel 17 probes with a mean of 20.9 s and two cut off at 120 s; on its fix the longest probe 0.88 s on x86_64 and 0.86 s on i686.

## What the new kernel still gets wrong

* At capacity under TCG sshd waits 6 to 9 s, and a sleep of 250 ms takes 6 to 11 s, in the seconds before the kill; under KVM 0.4 to 1.9 s and 0.4 to 2.2 s.
* On i686 under KVM the big lock was held 2.10 s in one take, in the buffer cache's reclaim, as above.
* PSI memory "full" reads 54 to 62% at the end of every KVM run, bursts among them, against 0.04 to 5.2% under TCG. It is the throttle of the group `memory.high` holds, counted as Linux counts it ([stall-rule.md](stall-rule.md)).
* memory.high and memory.low, as above.

## Evidence

[stall-load/](stall-load) has a file for each of the sixteen cases, named by kernel, accelerator, mode and architecture, as `fa338af73-kvm-capacity-i686.txt`. Each holds the guest's console, the load's records and the kernel's log interleaved, then the peer's output, then etude's lines for the case. The consoles are as etude kept them but for their CRs and the runs of four or more reclaim and request-slot lines, which [stall-load/condense.awk](stall-load/condense.awk) keeps as their first and last line with a count between them; the old kernel's capacity consoles were 4.4 to 9.4 MB before that.
