# The sustained-stall rule: its figure and its proof

[Issue #6611](https://github.com/toksaitov/rach2/issues/6611) makes the kernel end a process on a sustained memory stall as the memory list asks: memory's full pressure at 50% or more for 20 s, free memory under the low mark and the working set thrown out. Two questions from the manager shaped the work: whether the "full" figure of 54 to 62% that [#6603](https://github.com/toksaitov/rach2/issues/6603) read at the end of every KVM run of the stall load ([stall-load.md](stall-load.md)) follows Linux's definition, and how the rule tells that load, which makes progress, from a stall. The file's figure follows Linux's definition, and it comes from one group's throttle, so the rule reads a figure that leaves a group's own limit out. Two faults in how that figure counted threads, and one in how the rule judged a starved working set, were found and fixed on the way. After them the rule ends the stall load's holder 31 to 32 s after the hold begins and ends nothing in its bursts, and stallkillmusl's thrasher dies 20.7 to 21.0 s into its stall while the progress row survives, on both architectures.

## The figure against Linux's definition

* In Linux a processor is full of memory's stall when every task on it that has work is stalled on memory, and `/proc/pressure/memory` weighs each processor by the time it was not idle. A task asleep in `memory.high`'s throttle (`mem_cgroup_handle_over_high`) is marked as a memory stall, so its sleep counts as stalled time with work.
* Rach2's `/proc/pressure/memory` counts the same way. At the end of each case the load's `stall-high` group, which `memory.high` throttles throughout, reads full 98 to 99% in its own `memory.pressure`. Under KVM that group's thread is for most of the time the only one with work, so the machine's weighted figure follows it. Under TCG the other programs keep the processors busy, and the figure reads near 0.
* The rule therefore reads `psi_mem_full_avg10`: the time in which some processor was full of the stall, leaving out the stalls a thread takes for its group's limit (`psi_memstall_limit_enter`), since the machine is not short of memory for those. The stall load's bursts keep that figure at 0% on i686 and at 3% at most on x86_64.

The last run, under KVM, read at the end of each case (avg10 of "full"):

| Case | Arch | Machine | stall-high | stall-load | stall-low |
|---|---|---|---|---|---|
| bursts | i686 | 54.01 | 98.72 | 0.00 | 0.00 |
| bursts | x86_64 | 40.81 | 98.13 | 2.58 | 3.32 |
| capacity | i686 | 44.92 | 99.07 | 0.29 | 0.30 |
| capacity | x86_64 | 44.42 | 99.14 | 0.26 | 0.27 |

## What held the figure down

* In the stall load's capacity case on x86_64 under KVM, the load's readers read nothing for about 65 s before the kill, and the holder lived 72 s from the hold; two more runs gave 75.9 s and 37.8 s. Through a phase in which the working set was read back 1,300 to 2,600 pages a second, the rule's figure read 1 to 2%.
* A log of the counts once a second, kept for the diagnosis and since removed, showed about 9.3 threads ready on 4 processors in that phase. About 4.4 to 4.8 of them were threads asleep in reclaim's throttle that kswapd's batch had woken all at once (`wq_wake_all` on the throttle's queue) and that had not yet run past their mark. psi.c counted them as threads with work, so no processor read full.
* Linux counts a woken task that is still inside its stall as stalled and runnable (`TSK_MEMSTALL_RUNNING`). psi.c now counts the threads woken from a throttle or a disk's wait that the tick finds ready as stalled, not as work (`psi_woken_sample`). With that alone the holder lived 37.7 s on x86_64 and 31.7 s on i686.
* The same log then showed 2.1 to 2.5 of the 4 processors spinning for the big lock through the freeze, about half of the threads still counted as work. Linux has no big lock; a task that waits for a lock held across reclaim sleeps. The tick now reads every processor's waits for the big lock (`waketime_lock_waits`) and leaves as many of the ready threads out as processors spun on average over the last tick (`psi_spin_sample`). With both changes the figure crossed 50% about 13 s after the hold began, and the holder lived about 31.5 s on both architectures.

## The thrasher that read back too little

* With the changes above, stallkillmusl's stall row on x86_64 ended its thrasher 36.5 s into the stall, near the test's limit of 40 s. The kill waited for the rule's floor of read-back: a 256th of managed memory in 20 s, 95 pages on the test's guest of 128 MiB, whose managed memory is 24,512 frames. The thrasher read back 172 pages in 36 s.
* Its four threads found no free frame at all in every second from the first page read back to the kill, 5,061 times, while a few pages a second still went to swap. The rule took a second for a starved working set only when nothing went to swap, so it never saw one. It also counted the starved seconds only for a hold that had begun on one, while its comment asks for one within every 10 s of the hold.
* A second in which a user page finds no free frame now counts as the working set left with no frame (`mem_frames_ran_out`), and the rule judges that over every 10 s of the hold from its start. Such a second keeps the rule's time but does not start it, so that a load that spends the reserve while it fills memory brings no time to a stall that follows. The progress row, which writes 1 MiB every 100 ms and sends it to swap, logged no page that found no frame on either architecture, and its free count read 1.5 MiB or more at each of its readings.

## Proof

All runs were under KVM on the testing host on 2026-12-19, with the kernels built from the task's last commit.

stallkillmusl, booted by hand with `exec /musl/stallkillmusl /dev/disk0p1` in a guest of 128 MiB and two processors, with a swap partition of 1 GiB:

| Arch | Stall row: kill into the stall | Pages read back by then | Reason | Progress row |
|---|---|---|---|---|
| i686 | 21.0 s | 355 | stall, under the min mark | survived, 101,418 pages written out, 0 read back |
| x86_64 | 20.7 s | 94 | stall, under the min mark | survived, 101,686 pages written out, 0 read back |

Both printed `STALLKILLMUSL OK`. On the branch before the three fixes above the same test gave 31.4 s on i686 and 20.3 s on x86_64, and with the two fixes to the figure alone 20.6 s and 36.5 s.

The suite `stall` of [#6602](https://github.com/toksaitov/rach2/issues/6602), as `RACH2_QEMU_ACCEL=kvm ARCH='i686 x86_64' tests/run stall`, in guests of 1 GiB and four processors:

| Case | Arch | Kills | Holder's life from the hold | sshd probes answered | Longest probe |
|---|---|---|---|---|---|
| bursts | i686 | 0 | | 39 of 39 | 0.070 s |
| bursts | x86_64 | 0 | | 39 of 39 | 0.054 s |
| capacity | i686 | 1, reason stall, oom_score_adj 500 | 32.1 s | 55 of 55 | 0.608 s |
| capacity | x86_64 | 1, reason stall, oom_score_adj 500 | 31.4 s | 54 of 54 | 0.527 s |

Each case fails only its `memory.high` check, as on the kernels before this task; [#6608](https://github.com/toksaitov/rach2/issues/6608) takes that up.
