# The freeze fixes with one AHCI command at a time

Task 6702, 21 December 2026, times UTC+6. The LENOVO's next update boots with `rach2.noncq`, so the freeze fixes of tasks 6665 and 6693 run there on the AHCI driver's path of one command at a time. This record runs case 3 of the memory list's acceptance and the user test's U23 on that path in QEMU under KVM, with the disk's writes held to 60 MB/s, near the LENOVO's 58 MB/s, and sets the figures beside loop d's with NCQ.

## Result

* Case 3 holds with one command at a time. Its three rounds ended by `swap`, the runaway alone, 266 to 291 s in, as d's with NCQ ended at 263 to 267 s. Each SSH probe over 3 s, the one that failed among them, and ping's one gap over a second fell in a stand of the testing host.
* U23's desktop holds. Both runaways of each run ended by `swap` before swap was full, nothing else ended, every window kept its unsaved lines, and outside the host's stands no key reached the terminal more than 0.48 s after the one before it.
* U23's SSH does not. In the second runaway of both runs with one command at a time, from some 45 s after its start to its kill, every new SSH login outside the host's stands took 2.2 to 4.0 s, and 7 and 4 of them took over U23's bound of 3 s. With NCQ, on the same machine and the same load, no login took over 3 s outside a stand.

## Kernel and machines

The kernel is ea922f28e, the milestone head c69cbde46 with task/6693 at 75344044d merged in; its x86_64 kernel's SHA-256 begins 3608fb9593151508. Both machines' consoles say `ahci: port 0: NCQ not used: rach2.noncq` for the runs with the word, and `ahci: port 0: NCQ, 8 commands at once` for the control.

* Case 3: the guest of `stall-runaway/ahci.sh`, 16 GiB on 4 processors, its system disk on AHCI with the 16 GiB swap partition on that disk, run by `soak.sh` as `WORDS=rach2.noncq V=/var/tmp/6702 READER=dev-log/92-apps/stall-start/qmpcounts.py sh dev-log/92-apps/stall-runaway/soak.sh c3-noncq:3`.
* U23: the user test's machine of round 6, the installed system with the LENOVO's memory settings, 8 GiB on 4 processors, as `stall-start/u23.sh` runs it, but with the swap on the system disk as on the LENOVO: the disk on AHCI with its writes held to 60 MB/s, and its 8 GiB of swap a partition of that disk in place of a second disk on virtio. The load: Firefox with three pages and the tabs it restored, Writer with a line typed and not saved, VS Code on `~/user-test/c`, Telegram, Mousepad with lines not saved, and in front the terminal of `keylog.py`. Each run starts from the same disk, logs in as `desktop` and opens the load by the same steps; `u23.sh` then starts two runaways 30 s apart, with an SSH probe every 2 s and a key every 0.25 s.

The machine was made from round 6's by these steps, from a worktree at the kernel's commit, with `M` the directory of that machine and `U` the new one:

```sh
qemu-img convert -O raw $M/disk.qcow2 $U/installed.disk
truncate -s $((18924699648 + 8 * 1024 * 1024 * 1024 + 2 * 1024 * 1024)) $U/installed.disk
sfdisk -q --relocate gpt-bak-std $U/installed.disk
echo "size=$((8 * 1024 * 2048)), type=swap" | sfdisk -q --append $U/installed.disk
start=$(sfdisk -q -l -o Start $U/installed.disk | tail -n 1 | tr -d ' ')
mkswap -q -L swap -o $((start * 512)) $U/installed.disk $((8 * 1048576))
cp -p $M/key $M/account $U/
echo "$(cat $M/cmdline) rach2.noncq" > $U/cmdline
sed 's|-drive file=disk.qcow2,format=qcow2,if=virtio|-drive file=disk.qcow2,format=qcow2,if=none,id=d0,throttling.bps-write=60000000 -device ahci,id=ahci0 -device ide-hd,drive=d0,bus=ahci0.0|' \
    tests/system/installed-desktop/run.sh > build/tmp/6702/run.sh
RACH2_DESKTOP=$U RACH2_DESKTOP_INSTALLED=$U/installed.disk RACH2_DESKTOP_KERNEL=KERNEL \
    sh build/tmp/6702/run.sh start $(cat $U/cmdline)
```

`run.sh reset` gives each run the disk as it was made. The copy of run.sh sits three directories under the worktree, where it finds the tree.

## The host's stands

Hyper-V stood every guest on the testing host for 4 to 20 s at a time through the runs, as `host-stand.md` describes, at 14 to 48% of the PC against 3 to 9% around them. `host-stand/hv.sh` logged its share once a second to `/var/tmp/6702/hv.csv`. `noncq/probehv.py` gives each SSH probe over 3 s the largest share in the seconds it spans, and `noncq/keyhv.py` each gap between keys; a share over 8% marks the host's stand. `stall-start/u23gaps.py` matches each key to its send by its letter, which after keys lost in a stand puts the match a whole alphabet late, 6.4 s in the control; `keyhv.py` reads only the arrivals.

## Case 3

| | One command at a time, this task | NCQ, d's fix-c23d |
|---|---|---|
| Rounds, s to the kill, reason | 291.2, 266.2, 274.4, `swap` | 267.1, 263.0, 263.1, `swap` |
| Killed | the runaway alone in each round | the runaway alone in each round |
| SSH probes, failed, longest | 409, 1, 10.49 s | 395, 0, 5.90 s |
| SSH probes over 3 s outside a stand | 0 of 4 | |
| Ping, longest gap | 1.11 s, over 4130 replies | 0.40 s, over 3913 replies |
| The big lock's longest hold | 923 ms, sshd | 193 ms, sleep |
| trial.sh's verdict | FAIL, 1 SSH probe failed | PASS |

* The four probes over 3 s: 6.96 s from 03:09:13, Hyper-V at 29.5%; 10.17 s from 03:12:56, `Connection timed out during banner exchange`, and 3.49 s from 03:13:06, at 47 to 48%; 10.49 s from 03:21:08, at 48%. Ping's gap was at 03:21:14 and the big lock's hold, sshd in clone at `sched_lock_give` < `events_kick` < `mem_charge` < `alloc_user_frame`, at 03:21:16, both in the last stand.
* PSI full was 754.8 s of 834 s, and the kernel wrote 5,632,225 pages to swap.

So case 3's failure is the host's, and the case passes on the one-command path as it does with NCQ.

## U23

| Run | Disk | Beside it | Runaway: s to the kill, swap used | Keys: longest gap, outside a stand | SSH: probes, failed, over 3 s, outside a stand |
|---|---|---|---|---|---|
| A, 03:14 to 03:20 | one command | case 3's guest | 1: 174.6 s, 7408 MiB; 2: 129.1 s, 7405 MiB | 0.39 s, 0.36 s; 2.83 s, 0.48 s | 177, 0, 14, 7 |
| B, 03:28 to 03:35 | NCQ | nothing of this task | 1: 136.0 s, 7378 MiB; 2: 135.2 s, 7382 MiB | 3.46 s, 0.42 s; 11.93 s, 0.35 s | 155, 0, 2, 0 |
| C, 03:39 to 03:46 | one command | nothing of this task | 1: 130.0 s, 7389 MiB; 2: 132.0 s, 7428 MiB | 0.32 s, 0.32 s; 8.02 s, 0.30 s | 153, 0, 5, 4 |
| d's u23-both | NCQ, virtio, writes not held | | 1: 51.5 s; 2: 57.6 s | 0.26 s; 5.40 s in a stand | 92, 0, 1, 0 |

* Every kill was `memory: oom: killed pid N (python3.14), reason swap`, the runaway, at 7378 to 7428 of 8191 MiB of swap. No `user page: refused` line was logged, and every program of the load ran on with its lines not saved.
* Outside the stands, no SSH probe of a first runaway took over 2.7 s, nor any of run B's second. In the second runaway with one command at a time the probes slowed together. In run A each probe from 48 s after its start to the kill at 129 s took 2.2 to 4.0 s, 14 of them over 3 s, one of those 7.48 s in a stand; 7, at 3.05 to 3.47 s, span no second of a stand. In run C each of the 23 probes from 45 s to the kill at 132 s took over 2.6 s, their median 2.86 s; 4, at 3.14 to 3.59 s, took over 3 s outside a stand, and one of 16.64 s was in a stand. In run B, with NCQ, the two probes over 3 s, 18.11 s in the first runaway and 16.50 s in the second, each lay in a stand, at 33 and 41%.
* Through run C's second runaway the free count sat at 19,262 to 19,275 frames, below the low mark of 45,421, and reclaim took the caches one frame at a time. The request pool's lines say its longest wait for a slot was 4 ms.

What slows a login and not the desktop, on one command at a time and not with NCQ, is for the card this record files.

## Records

On the testing host, under /var/tmp/6702: `c3-noncq` with the case's run.log, summary.txt, ssh.log, ping.log, bkl-long.log, rule.log and serial.log; `u23/run`, `u23-ncq/run` and `u23-alone/run` with u23.sh's files and each run's serial.log; the pictures of the load and of the desktop after the kills; `hv.csv`; the kernel and its kernel.debug as `kernel-ea922f28e`.
