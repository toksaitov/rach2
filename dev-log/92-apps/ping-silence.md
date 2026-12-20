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
