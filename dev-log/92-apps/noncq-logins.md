# Slow SSH logins with one AHCI command at a time

Task 6704, 21 December 2026, times UTC+6. Task 6702 (`noncq.md`) found that in U23's second runaway with `rach2.noncq`, from some 45 s after its start, every new SSH login took 2.2 to 4 s, where with NCQ no login outside a host's stand took over 3 s. This record finds why and gives the fix and its proof, in QEMU under KVM on the testing host.

## Result

* In the second runaway reclaim takes a login's program pages within seconds of their use, so that each login reads sshd-auth, sshd-session and their libraries from the disk again: an sshd-auth took 129 major faults. A fault reads the pages of its 32-page window that the cache lacks (`disk_read_around`), and the cache lacked them in some four runs a window, which the fault read one at a time, starting the next only once the last had ended. With one command at a time the disk serves its requests in order, and the swap writer kept it 78% busy with writes of 122 KiB, 1.6 ms each on average, so each run waited behind a write. An sshd-auth waited for 578 reads, 767 ms of its 1.6 s, 596 ms of that in the queue. With NCQ the reads pass the writes, which is why the logins there were fast.
* The fix, be038e5e1, starts every run of the window with a completion before the fault waits for any (`around_read` in `rach2/sys/mm/filemap.c`), as Linux's readahead submits a window's bios together and then waits on the faulting folio (`read_pages`, mm/readahead.c). The runs then follow each other in the queue, and the fault waits once. An sshd-auth waited for 12 reads, 16 ms, and lived 816 ms. The fault also clears the bytes of the file's last page past its end, as the synchronous path did and as ext2's started reads leave to the device.
* U23 with `rach2.noncq` on the task's kernel: 166 SSH probes, none over 3 s, the longest 1.64 s; from 45 s into the second runaway to its kill the median probe took 1.10 s, against 3.05 and 2.85 s in task 6702's runs on the same machine. Only the two runaways were killed, by `swap`, every program of the load ran on, and no key reached the terminal more than 0.37 s after the one before it.
* Case 3 with `rach2.noncq` on the task's kernel passes. Its three rounds ended by `swap`, the runaway alone, 263 to 295 s in, no SSH probe failed, and both probes over 3 s fell in stands of the testing host.

## Kernels

* Control: task 6702's kernel ea922f28e. The milestone head d5ba64f3f, from which this task was cut, has the same `rach2/` tree, so task 6702's runs are this task's control.
* Trace: `noncq-logins/trace.patch` on that tree, without the fix for run D1 and with it for run D2. Its counters of the read-around came with the fix; D2's kernel did not yet clear the last page's tail.
* Proof: 24077bcd0, the fix merged with d5ba64f3f; its x86_64 kernel's SHA-256 begins 00161c7ff319b1d6. Every console said `ahci: port 0: NCQ not used: rach2.noncq`.

## Machine and runs

U23's machine is task 6702's, made as `noncq.md` says, with `rach2.noncq` on its line: the installed system of the user test's round 6, 8 GiB on 4 processors, its disk on AHCI with its writes held to 60 MB/s and its 8 GiB of swap a partition of that disk, as on the LENOVO. Each run starts from that disk (`run.sh reset`) with `RACH2_DESKTOP_KERNEL` naming the kernel, logs in as `desktop`, opens the load by the same steps, Firefox with three pages, Writer and Mousepad with lines not saved, VS Code on `~/user-test/c`, Telegram, and in front `keylog.py`'s terminal, and runs `RACH2_DESKTOP=$U sh dev-log/92-apps/stall-start/u23.sh DIR`: two runaways 30 s apart, an SSH probe every 2 s and a key every 0.25 s. `host-stand/hv.sh` logged Hyper-V's share of the PC once a second to `/var/tmp/6704/hv.csv`, and `noncq/probehv.py` and `noncq/keyhv.py` read the probes and the keys against it, a share over 8% marking a host's stand.

## The trace

`trace.patch` counts for each thread the disk reads it waited for alone, with their time and the part of it in the queue, its waits for a sleeping lock, its time in reclaim and in reclaim's throttle, its waits for swap reads and for the big lock, and, in `filemap.c`, the faults that read around and the runs they started. A thread's counts go to the console when it exits, as `dbg: exit: PID COMM life ... around FAULTS/RUNS`, for sshd, systemd, dbus, bash, unix_chkpwd and nscd, and for any thread that waited over 300 ms. Every 5 s the AHCI driver logs, for each kind of request on port 0, file reads and writes and swap reads and writes, told apart by the swap partition's first sector, the count, the KiB, the time queued and in service, and the port's busy time.

From 45 s into run D1's second runaway to its kill, 85 s, the port served 40,692 swap writes of 122 KiB on average, each in 1.63 ms, and was busy with them 78% of the time; it served 532 file reads a second, each queued 1.15 ms and served in 0.21 ms on average.

`noncq-logins/logins.py` takes from a console with the trace the medians of each kind of a login's process that ended from 45 s into the second runaway to its kill:

| Process | D1, without the fix: life, reads waited, ms, queued ms | D2, with the fix: life, reads waited, ms, queued ms | D2: faults read around, runs |
|---|---|---|---|
| sshd-auth | 1604 ms, 578, 767, 596 | 816 ms, 12, 16, 14 | 129, 543 |
| sshd-session, the monitor | 2118 ms, 342, 444, 352 | 1960 ms, 34, 49, 41 | 136, 552 |
| sshd-session, the user's | 462 ms, 122, 149, 111 | 464 ms, 0, 0, 0 | 24, 122 |
| unix_chkpwd | 102 ms, 25, 32, 23 | 96 ms, 5, 7, 6 | 8, 15 |
| bash | 270 ms, 30, 40, 31 | 322 ms, 26, 39, 33 | 1, 4 |

The monitor lives through the whole login. In D2 it spent 346 ms in reclaim's throttle and 229 ms reclaiming; that share of a login is left as it is, since the logins now meet U23's bound with room.

## U23

`noncq-logins/phases.py` gives the probes of each runaway, and of the second from 45 s after its start:

| Run | Kernel, disk | Probes, over 3 s, of those outside a stand | Second runaway from 45 s: median, longest | Longest key gap outside a stand |
|---|---|---|---|---|
| 6702's A | ea922f28e, one command, case 3's guest beside it | 177, 14, 7 | 3.05 s, 7.48 s | 0.48 s |
| 6702's C | ea922f28e, one command | 153, 5, 4 | 2.85 s, 16.64 s | 0.32 s |
| 6702's B | ea922f28e, NCQ | 155, 2, 0 | 1.66 s, 16.50 s | 0.42 s |
| D1 | the trace, one command | 142, 28 with 1 failed, 27 | 3.05 s, 3.53 s | 0.62 s |
| D2 | the trace and the fix, one command | 161, 0, 0 | 2.00 s, 2.34 s | 0.37 s |
| P1 | 24077bcd0, one command | 166, 0, 0 | 1.10 s, 1.45 s | 0.37 s |

* In P1 the first runaway's probes took 1.10 s at the median and 1.60 s at the longest, and the second's 1.09 s and 1.64 s. Its kills were `memory: oom: killed pid 2479 (python3.14), reason swap` at 7409 of 8191 MiB of swap and pid 2999 at 7381 MiB, and nothing else was killed or refused.
* D2's probes, on a kernel with the trace, took longer than P1's, and D1's took what task 6702's did without it; the proof's figures are P1's.

## Case 3

The guest of `stall-runaway/ahci.sh`, 16 GiB on 4 processors, its system disk on AHCI with the 16 GiB swap partition on that disk and its writes held to 60 MB/s, from 04:43 to 04:58, by `WORDS=rach2.noncq V=/var/tmp/6704 READER=dev-log/92-apps/stall-start/qmpcounts.py sh dev-log/92-apps/stall-runaway/soak.sh c3-noncq:3`.

| | This task, 24077bcd0 | Task 6702, ea922f28e |
|---|---|---|
| Rounds, s to the kill, reason | 295.1, 271.5, 263.3, `swap` | 291.2, 266.2, 274.4, `swap` |
| Killed | the runaway alone in each round | the runaway alone in each round |
| SSH probes, failed, longest | 408, 0, 11.52 s | 409, 1, 10.49 s |
| SSH probes over 3 s outside a stand | 0 of 2 | 0 of 4 |
| Ping, longest gap | 0.61 s, over 4090 replies | 1.11 s, over 4130 replies |
| The big lock's longest hold | 394 ms, sh | 923 ms, sshd |
| trial.sh's verdict | PASS | FAIL, 1 SSH probe failed |

* The two probes over 3 s: 11.52 s from 04:44:03, Hyper-V up to 32.5% of the PC, and 9.50 s from 04:52:07, up to 17.4%.
* PSI full was 752.7 s of 832 s, and the kernel wrote 5,627,160 pages to swap.

## Records

On the testing host, under /var/tmp/6704: `d1`, `d2` and `p1`, each with u23.sh's files and the console in `run`, the pictures of the load and of the desktop after the kills; `c3-noncq` with the case's run.log, summary.txt, ssh.log, ping.log, bkl-long.log, rule.log and serial.log; `hv.csv`; the kernels and their kernel.debug as `kernel-dbg1`, `kernel-dbg2` and `kernel-24077bcd0`.
