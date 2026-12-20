# Ping's silence through case 3 on the LENOVO

In the LENOVO's run of cases 3 to 5 at 96d0cb52a ([memaccept-trial.md](memaccept-trial.md), "Cases 3 to 5 again"), the machine answered no ping and no SSH for up to 266 s in each round of case 3, while the QEMU runs before it ([stall-runaway.md](stall-runaway.md)) answered ping throughout. Task 6672 read the LENOVO's own kernel log for what ran and what waited, and made the silence happen in QEMU. The LENOVO's ping passed through tailscaled, a process. On 96d0cb52a, with the disk at the LENOVO's rate, reclaim takes the file pages of running processes again and again, and a process in a packet's path waits for minutes on reading them back, while the kernel itself answers.

## The LENOVO's log

The netconsole log of that boot, kept on the testing host at /var/tmp/6665-lenovo/netconsole.log, against task 6628's ping.log and ssh.err in /var/tmp/6628-v/cases345:

* The kernel and the card kept running through every silence. Netconsole sent the log to MAC through the rtl8168's own transmit ring at least every 4.8 s: reclaim's lines and the request pool's line every 5 s. Its longest gaps, 18.8 to 20.2 s, are the first 20 s of each round, before memory runs short, when nothing logs. No rtl8168 line and no network error appears from the link's start to case 4.
* Ping and SSH both went to the LENOVO's Tailscale name, so every echo and every SYN passed through tailscaled, a process in user space: the datagram from the card to tailscaled's socket, the packet written into tailscale0, the kernel's reply read back out of tailscale0 and sent on. SSH's failures were `connect ... Connection timed out`, a SYN with no answer. The QEMU runs before this one pinged the guest's kernel, with no process in the path.
* Ping stopped within a second of each round's first `vm: user page: refused` line, at 112.2, 399.9 and 627.7 s of uptime, and answered again 3 to 8 s after each kill, at 375.7, 604.1 and 852.5 s.
* Through each silence the free count in reclaim's lines sat at 8,120 to 8,230 frames, half the 64 MiB reserve, where 96d0cb52a stops a runaway that root started, for the first 25 s and the last 80 to 100 s of the round, and at 13,000 to 20,460 between, where nothing is refused. The silence went on through both.
* The reserve did not refuse the network's frames. rtl8168 delivers its frames under `irq_enter` (`r8168_run_poll`), where `mem_may_take` always gives a frame, and the tun device's ring is taken when the interface is made. In case 3 the kernel heap's 486 refusals are all `a cache page`, the buffer cache's (`kalloc_cache_page`), beside bcache's 152 `get: no free buffer`; the heap's own classes were refused twice, 2 and 3 pages at 707.8 and 764.6 s.
* The disk's request pool was full through each round: its 85 lines in case 3, one for each 5 s in which a request waited for a slot, read 8 of 8 in flight and up to 13,075 waits against 18,863 answers in 5 s.
* The big lock did not stop the machine. Case 5, later in the same boot, read `bkl_wait_max_us` 30889 and `bkl_hold_max_us` 1113687 in /proc/stat, and trial.sh's drain of bkl/long lost no record and kept none over 19.3 ms.
* The log cannot say what tailscaled waited on: the refusal lines are a sample, at most 10 in 5 s, and name threads.

## The guest

Task 6650's guest, its disk's writes held to 58 MB/s, the LENOVO's rate of swap, by QEMU's throttling: `WRITE_BPS=58000000 sh stall-runaway/ahci.sh up`, with `trial.sh settings`. Case 3 ran by `trial.sh run -x rdp -c 3`, three rounds, with three pings every 0.2 s from the tap's namespace:

* the kernel, by trial.sh's own ping, as before;
* a Python process in the guest, [ping-silence/tunfwd.py](ping-silence/tunfwd.py), that carries the echo between a UDP socket and a tun device as tailscaled does, pinged by [ping-silence/tunping.py](ping-silence/tunping.py);
* in runs 2 and 3, a WireGuard tunnel with wireguard-go at both ends, from the pinned nixpkgs, which is tailscaled's data path: [ping-silence/wg.sh](ping-silence/wg.sh).

Both processes ran as root with an oom_score_adj of -1000, as nix/memory runs tailscaled. Whenever one of these pings had no reply for 8 s, QEMU's gdb stub took six snapshots of every thread 10 s apart with [stall-runaway/threads.py](stall-runaway/threads.py), with `THREADS_RUNNABLE=1` and the processes' names in `THREADS_NAMES`, and [stall-runaway/ds.py](stall-runaway/ds.py) logged the caches and the disk in the guest twice a second.

## The runs

Runs 1 and 2 booted the milestone head 5246161df, the kernel's SHA-256 50025a06c75b, and run 3 the LENOVO's kernel, 96d0cb52a, built from that commit to the LENOVO's SHA-256, d3b3c2c48502; each was a fresh boot, on 20 December from 17:24 to 18:39 (UTC+6). An echo counts as answered when its reply came within 1 s; after a silence the forwarder answered the echoes queued on its socket in a burst.

| Run | Kernel | Rounds, s to the kill, reason | Kernel's ping, longest gap | Forwarder, echoes answered | wireguard-go, echoes answered | SSH probes, failed, longest |
|---|---|---|---|---|---|---|
| 1 | 5246161df | 477.9 out of memory, 401.8 stall, 364.7 out of memory | 24.52 s | 6,168 of 6,955 | - | 117, 45, 134.91 s |
| 2 | 5246161df | 341.3 no progress, 328.0 no progress, 330.9 out of memory | 24.08 s | 4,798 of 5,117 | 4,763 of 5,117 | 186, 166, 126.29 s |
| 3 | 96d0cb52a | 379.8 out of memory, 328.9 stall, 328.3 no progress | 17.97 s | 399 of 5,439 | 4,914 of 5,439 | 320, 290, 12.54 s |

* On 96d0cb52a the forwarder went silent. From 30 s into each round to its kill it answered 172 of 1,750 echoes in round 1, none of 1,497 in round 2 and 8 of 1,492 in round 3; its silences ran 25.7 to 115.3 s, and one reply took 332.1 s. wireguard-go answered 1,639, 1,374 and 1,369 of the same echoes.
* On 96d0cb52a sshd's listener stopped accepting. The kernel logged `tcp: accept: the backlog of port 22 is full and the connection is refused` at 312.7 s of uptime, 222 s into round 1. 227 of the 290 failed probes were refused that way, from 191 to 226 s into each round until up to 35 s after its kill, and 50 timed out in the banner exchange. On the LENOVO the SYNs went through tailscaled, and the same stop showed as timeouts.
* ds.py, a Python process, missed its readings for 156 to 321 s at a time on 96d0cb52a, through most of each round, and for at most 33.2 s at the head.
* At the head the forwarder and wireguard-go answered through the fills. Their gaps of over 6 s were stops of the whole guest, in which the kernel's ping stopped too, or, in run 1, the forwarder's stops of 10 to 28 s, in which bkl/long's holds of 16 ms or more covered 26.2 of 27.5 s, 9.7 of 10.3 s and 21.8 of 22.0 s. Those holds, and the whole guest's stops of up to 24 s in all three runs, are the testing host's pauses that task 6668's record describes: the guest read `bkl_hold_max_us` 14155578 at the end of run 2 and 17936910 at the end of run 3, where the LENOVO read 1113687.

## What the forwarder and sshd waited on

Run 3's 112 snapshots of the forwarder, taken through the silences of both its pings, found it asleep in 90:

* 48 for a slot of the disk's request pool, 47 of them to read a block of ext2's metadata into the buffer cache: `req_done` < `pool_lock` < `block_request` < `fill_victim` < `bcache_get_status` < `ext2_cache_get`, from `read_fetch`, `volume_get` or `read_piece`;
* 30 on a file's node lock in a page fault on a mapped file, which `filemap_disk_page` holds across the disk read: `ext2_lock_node` < `vfs_node_lock` < `filemap_around_disk` < `share_around` < `shared_fault`, or `filemap_disk_page` < `fault_share`;
* 10 in pselect, waiting for a datagram, and 2 refused a frame, in `reclaim_throttle`.

The other 22 found it runnable, 15 of them just woken from a wait on the pool or a node lock. The sshd listener, in 123 snapshots, slept in 93 on the pool or a node lock, 64 of them the node lock, and 20 in ppoll; its sshd-session processes, in 369, slept in 205 on the pool or a node lock and in 126 in poll.

Each of those waits is a read of what reclaim had taken. Over each run, with the same 25 GB sent to swap, 6.1 to 6.2 million pages:

| Run | Kernel | Read from the data partition | File pages read back (`workingset_refault_file`) | ds.py's longest gap |
|---|---|---|---|---|
| 1 | 5246161df | 1,332 MB | 57,216 | 33.2 s |
| 2 | 5246161df | 1,091 MB | 37,650 | 23.3 s |
| 3 | 96d0cb52a | 8,201 MB | 151,553 | 321.1 s |

On 96d0cb52a Cached fell from 298 MB to 6 MB and Buffers from 74 MB to 0 in the 1.6 s from 142.9 s of uptime, 52 s into round 1; ds.py's 40 readings from then to the case's end found Cached at 6.6 to 64.7 MB.

## The cause

96d0cb52a's reclaim is 9a4e3922d's, which stall-runaway.md's "SSH through case 3's fill" traces: each round asks the buffer cache, the file cache and the disk page cache for every frame it wants before any other source, and the file lists for half the rest, whatever the caches hold and however fast they refault. While the runaway sends pages to swap, reclaim takes the code and data that running processes map from files, and they read it back, 8.2 GB in run 3, each read waiting for one of the request pool's 8 slots behind the swap writes. A process that needs many such pages to answer one packet goes silent: the forwarder, with Python's interpreter and libraries, and sshd's listener, with libcrypto, made almost no progress from the first minute of each round to its kill. The kernel's own path, from the card to the echo's reply, maps no file and answered throughout.

On the LENOVO the same kernel logged the same reclaim at the same free count, and its pool waited through every round. Ping and SSH's SYNs reached its kernel only through tailscaled, whose program text is 30,036,010 bytes, tailscaled 1.106.5 as nix/tailscale builds it, against wireguard-go's 3,205,394. That is the silence. This guest did not run tailscaled, which needs its control server; wireguard-go alone, tailscaled's data path, answered 92 to 94% of the echoes in the same rounds, so the guest shows tailscaled's stop with the forwarder, a process that, like tailscaled, maps more than the caches kept.

The head differs from 96d0cb52a in reclaim by task 6667's balance (stall-runaway.md, "Task 6667's balance"), 4a7c83fd9 and 2faca1d67, which divide each batch between the caches, the file lists and the anonymous lists by Linux's `get_scan_count`, and by 47ca46fac, which counts a file cache page's return as a restore of the working set. With them the head read an eighth to a sixth as many bytes from the data partition, and the forwarder and wireguard-go answered through the fills.

## What is left

* At the head with the disk at the LENOVO's rate, SSH still failed through each fill: 166 of 186 probes in run 2. Its new processes waited, not its listener. Of the 95 snapshots of an sshd-auth, OpenSSH's pre-authentication process, which runs without privilege, 83 found it refused a frame: 33 in a fault (`fault_oom`), 26 in a fault's `mem_balance` and 24 in a system call (`mem_call_wait`), while the root runaway held the free count at half the reserve, below which every process without privilege is refused. Task 6665's 4b5155c77 stops root's faults at the reserve as any process's and gives a refused thread a turn at the frames kept above it.
* A trial on the LENOVO of the milestone head, with its ping through Tailscale, is the proof of both.

The records are in /var/tmp/6672 on the testing host: each run's console (`serial.log`), the runner's output (`out`), the pings (`tunping.log`, `wgping.log`), the snapshots (`threads.log`, `threads-fwd.log`), the guest's counters (`ds.log`, and in run 3 `guest.txt`, with /proc/stat's lock counters) and bkl/long's records, beside the LENOVO's log of case 3 cut out as `lenovo-case3.log`.


## The reserve kept from the runaway alone

Task 6676 keeps the whole reserve only from one address space, the one that ranks first, and only its lower half from every other process, and never ranks pid 1, a kernel thread or a process at an oom_score_adj of -500 or below: tailscaled, rdpd, journald and sshd's listener at -1000, logind and the bus at -500 ([nix/memory](../../nix/memory/Readme.md)). At the head every process without privilege, and every process's faults, stopped at the reserve. Its first ranking, a2af86d4b and 89b1f424d, counted the frames each space took or was refused, losing a sixteenth each second. d367c07a7 ranks instead by the stall rule's own measure, the pages a space holds in memory and in swap with oom_score_adj weighing a thousandth of memory each, among the spaces whose threads asked for a frame in the last 8 seconds, so that the space that waits at the reserve is the one the rule would end.

The guest is the one above, 16 GiB with 16 GiB of swap on the AHCI disk, its writes held to 58 MB/s by QEMU's throttling, with the list's settings (`trial.sh settings`) and wireguard-go started by [ping-silence/wg.sh](ping-silence/wg.sh) in each fresh boot. [ping-silence/proof.sh](ping-silence/proof.sh) runs a case of `trial.sh run -x rdp` beside wg.sh's ping every 0.2 s; with WATCH=1 [ping-silence/watch.sh](ping-silence/watch.sh) takes snapshots of every thread through QEMU's gdb stub when that ping has had no reply for 6 s. [ping-silence/u23.sh](ping-silence/u23.sh) is the user test's U23 in this guest: as `owner`, python3 keeping 1 MiB of os.urandom at a time, beside [ping-silence/u23beat.py](ping-silence/u23beat.py), a program of `owner`'s that runs `true` twice a second, as a desktop program needs frames for its work, and writes the time; SSH every 2 s and the WireGuard ping run from its start to 20 s after the kill. Case 1 ran beside the stand-ins of stall-runaway.md's "Case 1", which [ping-silence/standins.sh](ping-silence/standins.sh) starts.

The runs were on 20 December from 21:43 to 23:52 (UTC+6), two guests at once from two worktrees, beside another loop's guest of 16 GiB on the testing host. The head is c342dc620, whose kernel's SHA-256, 88e148419eb3, is the user test's; 89b1f424d is the task's first ranking merged with it, 5baf917fc334; d367c07a7 is the ranking by the stall rule's measure, 71ebeea66671. Each row is a fresh boot. SSH counts the probes over the run, those that failed, those over 3 s and the longest; WireGuard the ping's gaps over 1 s and the longest. The refusals are `vm: user page: refused` lines, which the kernel samples at 10 in 5 s.

| Kernel | Run | Kills, each round's time from its start | SSH | WireGuard | Refused |
|---|---|---|---|---|---|
| head | case 3 | the runaway: stall 395.7 s; no progress 334.1 and 335.1 s | 377, 3 failed, 76 over 3 s, 26.87 s | 17, 16.66 s | 70 lines, 28 processes |
| head | case 2 | none: FAIL | 173, 2 failed, 17 over 3 s, 17.44 s | 10, 13.78 s | none |
| head | U23 | python3: stall 469.1 s | 211, 5 failed, 9 over 3 s, 10.21 s | 10, 23.53 s | 50 lines, 15 processes |
| 89b1f424d | case 3, 1 | the runaway: stall 353.2, 321.1, 334.0 s | 380, 3 failed, 50 over 3 s, 25.26 s | 22, 11.45 s | 90, the runaway |
| 89b1f424d | case 3, 2 | the runaway: stall 363.9, 389.2, 352.8 s | 336, 1 failed, 77 over 3 s, 71.49 s | 38, 27.21 s | 100, the runaway; 10, systemd-timesyncd |
| 89b1f424d | U23 | python3: stall 408.6 s | 181, 5 failed, 9 over 3 s, 10.08 s | 10, 16.99 s | 40, python3 |
| d367c07a7 | case 3, 1 | the runaway: stall 358.3, 343.6, 358.7 s | 350, 7 failed, 69 over 3 s, 29.22 s | 27, 13.83 s | 124, the runaway |
| d367c07a7 | case 3, 2 | the runaway: stall 338.4, 350.0, 343.6 s | 317, 3 failed, 103 over 3 s, 29.95 s | 17, 15.69 s | 110, the runaway |
| d367c07a7 | case 3, 3 | the runaway: stall 416.0, 331.9, 298.5 s | 393, 5 failed, 57 over 3 s, 29.38 s | 22, 16.81 s | 110, the runaway |
| d367c07a7 | case 2, 1 | none: FAIL | 152, 2 failed, 19 over 3 s, 10.10 s | 9, 4.51 s | 10, a worker of the fill |
| d367c07a7 | case 2, 2 | none: FAIL | 151, 0 failed, 15 over 3 s, 10.72 s | 0, 0.78 s | none |
| d367c07a7 | case 2, 3 | none: FAIL | 153, 1 failed, 18 over 3 s, 10.08 s | 7, 4.75 s | none |
| d367c07a7 | U23 | python3: stall 432.2 s | 200, 3 failed, 5 over 3 s, 10.35 s | 11, 4.76 s | 30, python3 |
| d367c07a7 | case 4 | none: PASS, 1,308,160 pages checked each round, none bad | 204, 0 failed, 4 over 3 s, 8.86 s | 1, 8.72 s | none |
| d367c07a7 | case 1 | none: the case on the machine passed | 875, 7 failed, 15 over 3 s, 12.34 s | 33, 11.30 s | none |

* At the head the reserve refused the programs beside the runaway: 70 lines in case 3 named 28 processes, sshd's, journald's and wireguard-go's among them, and 50 in U23 named 15. With the task's change every refusal named the runaway, but for one: in run 2 of 89b1f424d, 15 s before round 2's kill with swap full, systemd-timesyncd ranked first by the frames it took reading its pages back, and was refused at 779.4 s of uptime while the runaway took the reserve's lower half, down to 14,721 free frames. d367c07a7 keeps the runaway first to its kill: in its runs the runaway alone was refused, or in case 2 a worker of the fill, at 15,570 to 16,384 free frames.
* Every round of case 3 and every U23 ended with the runaway alone killed, with 16.6 GB swapped: by the stall rule, but for rounds 2 and 3 of case 3 at the head, by no progress. Case 2 killed nothing at the head and at d367c07a7, as at task 6667's balance (stall-runaway.md): its 24,531 MiB in four workers stalled 124.7 to 131.7 s of some 340 s with 16 GB of swap free, and the rule's time never ran out.
* SSH still failed at the head and at both rankings, 1 to 7 probes a case 3 run and 3 to 5 in each U23, and U23's heartbeat stopped for 20 to 25.7 s. The figures do not separate the kernels: run to run they differ by more than between kernels. The failures fall in three stops of all of user space that the refusals do not explain, in each fill on every kernel:
  * 10 to 60 s after the runaway starts, as reclaim begins. In U23 at 89b1f424d the console logged nothing from 76.5 to 112.0 s of uptime, when reclaim logs a line each 5 s, and the heartbeat stopped for 25.45 s.
  * once or twice in the middle of a fill: snapshots 1 and 2 of run 2 at 89b1f424d, 286 and 296 s into round 1 with 21,310 and 22,402 frames free, found wireguard-go's and sshd-session's threads runnable but off the processors, which ran kswapd0 or swapwrite holding the big lock and threads waiting for it.
  * with swap full, from 20 to 40 s before the stall rule's kill, its 10 s average and its 20 s held: the free count sits between the reserve and the min mark, 20,476 frames, so every faulting thread reclaims for itself and reads its file pages back. Snapshots 5 to 7 of the same run, 342 to 362 s into round 2 with 17,316 to 17,380 free, found wireguard-go and sshd-session in direct reclaim's throttle or in a fault, and systemd, journald and gmain on a file's node lock or the request pool. No refusal is in that path.
* Case 1 at d367c07a7 killed nothing and refused nothing. Reclaim's lines found at least 72,737 frames free, the low mark, over four times the reserve, and no frame was refused; its check on the machine passed: swap in use at most 1,370,520 kB, PSI full 3.4 s over 1844 s, the tmpfs read back with 0 bad pages, gcstorm with 0 wrong values. From outside it failed: 7 of 875 SSH probes timed out in the banner exchange at 10 s, from 9 s after the case began to its last minutes, and WireGuard's longest gap was 11.30 s, while the kernel's ping had no gap over 1.34 s and no hold of the big lock passed 0.61 s. Case 1 failed from outside in this guest before this task too, at a2435c3fb by a ping gap of 13.58 s and two probes ([stall-runaway.md](stall-runaway.md)). What held user space here is not traced.

## What is left after task 6676

* The three stops are task 6665's kind and hold U23 and case 3's SSH probes on every kernel here. Task 6665's 9cde40758, which chooses a victim at once once no reclaim can reach the min mark with swap full, is not in these kernels; [runaway-stop.md](runaway-stop.md) gives what each stop was.
* Case 2 kills nothing in this guest, as before.
* Case 1 stops user space for up to 11 s with over 280 MiB free and no hold of the big lock over 0.61 s, which no record here explains.

The records are in /var/tmp/6676 on the testing host: each run's directory under its tag, with the runner's output (`TAG.out`, as accept.sh writes it), the console (`TAG.serial`), the WireGuard ping (`TAG.wgping`), the snapshots of run 2 at 89b1f424d (`c3-2.watch`), and for U23 the probes (`TAG.ssh`), the heartbeat (`TAG.beat`) and the summary (`TAG.sum`); the head's and d367c07a7's kernels and their debug files are in `kernel-c342dc620` and `kernel-d367c07a7`; 89b1f424d's was not kept.
