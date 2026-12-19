# Memory PSI on a processor whose tick has stopped

[Issue #6624](https://github.com/toksaitov/rach2/issues/6624). psimusl ([#6618](https://github.com/toksaitov/rach2/issues/6618), `tests/musl/psimusl.c`) found one place where `/proc/pressure/memory` disagreed with Linux's definition: a lone thread asleep while stalled on memory lost part of the machine's "full", and on two processors part of "some" too. The rule of a sustained stall ([stall-rule.md](stall-rule.md)) reads that figure, so a real stall of a lone program read low. PSI now counts at every wake and every switch, as Linux does, and psimusl's rows agree on both architectures and both counts of processors.

## The cause

* psi.c read how many threads were ready only at a stall mark and in `psi_tick`, which runs in the boot processor's tick, and an idle processor stops its tick.
* #6618's trace, on i686 with one processor: through 40 s of a lone thread's sleep in memory.high's throttle, `psi_tick` ran at 976 ticks, and at 728 of them one thread was queued and none ran. The share counted that thread as work and set "full" to 0. The thread ran and slept again with no mark, the processor idled with its tick stopped, and the share stood until the next mark or tick.
* The tick's count of the threads woken from a throttle or a disk's wait, which count as stalled and not as work (#6611), stood in the same way between ticks.

## The change

* The scheduler notes every wake (`sched_ready_locked`) and every switch (`schedule`) to PSI (`psi_sched_note`), under `sched_lock`. PSI sets its states again from its counts and the threads ready, and when the states move, adds the time since the last change to those that held, as Linux's `psi_group_change` counts at each enqueue, dequeue and switch. A note that changes nothing takes no lock and reads no clock.
* The threads ready are those running or queued on every processor less those whose sleep EEVDF delays (`sched_nr_runnable`), as Linux's PSI takes a delayed task as asleep.
* A thread stalled on memory and marked asleep in a throttle or waiting for a disk carries `PSI_TF_WOKEN` while it is ready or running: its wake and its own mark set it, and its switch away and its leave clear it. This replaces the tick's walk of the process list.

## Proof

All runs were under KVM on the testing host on 2026-12-19, with kernels built from the change on bfca5084f, the milestone's head then.

psimusl, booted as the one program of a RAM root, `/musl/psimusl /dev/disk0`, in a guest of 128 MiB with a disk of 512 MiB holding ext2 with 4 KiB blocks. Seconds the machine's file counted, of what the load's own counts give by Linux's definition:

| Arch, processors | half: full | all: some | all: full | limit: some | limit: full | Result |
|---|---|---|---|---|---|---|
| i686, 1 | 0.00 of 0 | 9.99 of 9.99 | 9.98 of 9.99 | 30.00 of 30.00 | 29.99 of 30.00 | PSIMUSL OK |
| x86_64, 1 | 0.00 of 0 | 10.00 of 10.00 | 9.98 of 10.00 | 30.00 of 30.00 | 29.95 of 30.00 | PSIMUSL OK |
| i686, 2 | 4.99 of 5.00 | 9.97 of 9.97 | 9.97 of 9.97 | 29.99 of 30.00 | 29.99 of 30.00 | PSIMUSL OK |
| x86_64, 2 | 5.00 of 5.00 | 9.99 of 10.00 | 9.99 of 10.00 | 29.99 of 30.00 | 29.99 of 30.00 | PSIMUSL OK |

Before the change, #6618's runs of task/6611 read "all: full" at 7.62, 1.68, 8.14 and 7.65 s of 9.99 and "limit: full" at 22.90, 26.04, 27.08 and 25.56 s of 30.00, in the order of the table, and on two processors "some" as "full". Every other row of psimusl passes as before: "none" reads 0, the group's figures agree, and in "asleep" the machine's "full" reads 0 to 0.05 s against a floor of 1% of the row.

stallkillmusl, booted the same way, `/musl/stallkillmusl /dev/disk0p1`, in a guest of 128 MiB and two processors with a swap partition of 1 GiB:

| Arch | Stall row: kill into the stall | Pages read back by then | Reason | Progress row |
|---|---|---|---|---|
| i686 | 20.6 s | 504 | stall | survived, 113,398 pages written out, 0 read back |
| x86_64 | 20.6 s | 569 | stall | survived, 114,954 pages written out, 0 read back |

Both printed `STALLKILLMUSL OK`.

The suite `stall`, as `RACH2_QEMU_ACCEL=kvm ARCH='i686 x86_64' tests/run stall`, and the same run of the milestone's head without the change at once after it:

| Case | Arch | Kernel | Kills | Holder's life from the hold | sshd probes answered | Longest probe |
|---|---|---|---|---|---|---|
| bursts | i686 | this change | 0 | | 38 of 38 | 0.031 s |
| bursts | x86_64 | this change | 0 | | 39 of 39 | 0.022 s |
| capacity | i686 | this change | 1, reason stall, oom_score_adj 500 | 31.3 s | 53 of 53 | 0.794 s |
| capacity | x86_64 | this change | 1, reason stall, oom_score_adj 500 | 31.5 s | 53 of 53 | 2.322 s |
| bursts | i686 | the head | 0 | | 38 of 38 | 1.359 s |
| bursts | x86_64 | the head | 0 | | 38 of 38 | 2.033 s |
| capacity | i686 | the head | 1, reason stall, oom_score_adj 500 | 51.4 s | 49 of 49 | 9.107 s |
| capacity | x86_64 | the head | 1, reason stall, oom_score_adj 500 | 55.9 s | 49 of 49 | 8.832 s |

On both kernels each case passes its load, answered and victim checks and fails memory.high, as #6611 recorded, and memory.low, which passed in #6611's runs: the protected program took 175 to 3,315 major faults against 174 to 5,985 of the others with the change, and 178 to 60,623 against 177 to 83,782 on the head.
