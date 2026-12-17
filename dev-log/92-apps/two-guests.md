# Two guests, io_uring and epoll

[Issue #6414](https://github.com/toksaitov/rach2/issues/6414) asked whether QEMU's main loop makes the 298 TCP timeouts that m1's Rach2 guest counted under Firefox's load ([#6407](https://github.com/toksaitov/rach2/issues/6407), [#6410](https://github.com/toksaitov/rach2/issues/6410)). Two Rach2 guests ran the same load side by side on the testing host, alike but for the main loop's wait: io_uring, which QEMU 10.2.1 takes when it may, and epoll, with io_uring refused as etude refuses it ([../../tools/etude/Readme.md](../../tools/etude/Readme.md)).

The main loop makes none of them. Every timeout either guest counted is in its capture. Before the repair of 0ac95a23b, all but 15 of 1,298 were SYNs to IPv6 addresses sent again after QEMU's user network had refused them with ICMPv6, which Rach2's TCP did not take; the other 15 were IPv4 SYNs that slirp's own connect outside had to send again, which is the line. Neither guest sent a segment of data twice. The two main loops took the host's connects alike, half of them within 0.2 ms. With the repair, each refused IPv6 connect ended at once, and the guests counted 5 and 3 timeouts in 4,974 and 5,231 opens, all of them IPv4 SYNs, where Linux counted 11 in 4,542 under the same load ([#6411](https://github.com/toksaitov/rach2/issues/6411)). Both guests slowed at times, for the most part together, so that a process asleep in either woke up to 20 s late, while QEMU's main loops and the host's own processes ran on: the host slows its guests, as #6200 and [loopback-timeouts.md](loopback-timeouts.md) found.

## How it ran

* The testing host: 32 processors, WSL 2's kernel 6.18.58.1, QEMU 10.2.1 and its libslirp under KVM, other loops' guests and builds beside. Pass 1 from 08:06:17 to 08:46:23 (UTC+6) on 2026-12-17, with the x86-64 kernel and the desktop disk of `milestone/92-apps` at 342a11896; pass 2 from 08:55:32 to 09:15:59, at a0c8a89d3, which has the repair of #6410 and Firefox's longer wait of e48f3861d.
* Two desktop guests at once, each on its own overlay of `build/nix/desktop.disk`, started by `tests/system/installed-desktop/run.sh` with its defaults: four processors, 8 GiB, `virtio-net-pci` on `-nic user`. g1's QEMU ran as the script starts it, and had three `anon_inode:[io_uring]` descriptors; g2's ran under [two-guests/nouring.c](two-guests/nouring.c), a seccomp filter that gives io_uring_setup(2) EPERM, and had three `anon_inode:[eventpoll]` in their place and none of io_uring. Each forwarded one more port of the host, to the guest's port 9, whose SYNs the guest's firewall drops.
* The load: [two-guests/load.sh](two-guests/load.sh), m1's rounds as #6410 and #6411 ran them: Firefox started with a new profile ([two-guests/user.js](two-guests/user.js)), a bridge, a veth pair and an nftables masquerade coming and going for ten seconds ([two-guests/churn.sh](two-guests/churn.sh)), Ctrl+Q once OpenH264 was on the disk. Both guests ran it until the same second.
* The card: QEMU's `filter-dump` on each guest's user network, both directions, 160 bytes of each frame ([two-guests/capture.py](two-guests/capture.py)). In pass 1 it wrote a file; in pass 2 a FIFO that [two-guests/pcapsink.py](two-guests/pcapsink.py) kept in memory, since a write to the host's disk can stall QEMU's main loop (below).
* Beside them, [two-guests/hostprobe.py](two-guests/hostprobe.py) on the host: a sleep of 20 ms at a time, with each wake over 200 ms late; a connect to port 443 of `ciscobinary.openh264.org` and of `aus5.mozilla.org` twice a second, with each over 1 s; and twice a second a connect to each guest's forwarded port. slirp turns that connect into a SYN to the guest once its main loop has taken it, so the SYN's time at the card less the connect's is the main loop's delay. In each guest [two-guests/guestgap.sh](two-guests/guestgap.sh) did the same 20 ms sleeps and wrote each wake over 200 ms late. [two-guests/threads.py](two-guests/threads.py) read every thread of both QEMUs, its state, processor time and wait, and the host's pressure, five times a second.
* [two-guests/analyze.py](two-guests/analyze.py) read each capture. A connection is the guest's when its first SYN is; a segment sent again is a SYN, data or FIN whose sequence was sent before, a keepalive (one byte below what was acknowledged) apart; segments sent again within 50 ms on one connection are one timeout. The capture's clock is QEMU's virtual clock from a whole second, so its offset from the host's is the markers' least delay. [two-guests/drive.sh](two-guests/drive.sh) runs all of it as pass 2 ran.

## Timeouts

| Pass | Guest | Main loop | Rounds | IPv4 connects | IPv6 connects | TCPTimeouts | IPv6 SYNs sent again after the refusal | IPv4 SYNs sent again | Data sent again |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 1, 40 min | g1 | io_uring | 69 | 4,509 | 1,694 | 651 | 645 | 6 | 0 |
| 1, 40 min | g2 | epoll | 70 | 4,827 | 1,813 | 647 | 638 | 9 | 0 |
| 2, 20 min | g1 | io_uring | 35 | 2,362 | 2,612 | 5 | 0 | 5 | 0 |
| 2, 20 min | g2 | epoll | 37 | 2,520 | 2,711 | 3 | 0 | 3 | 0 |

`TCPTimeouts` is the guest's own count over the load, and `ActiveOpens` matched the connects at the card: 6,203 and 6,640 in pass 1, 4,974 and 5,231 in pass 2, whose kernel also counts `TCPSynRetrans`, 5 and 3. #6411 measured Linux on the same disk, emulator and line: 11 timeouts in 4,542 opens, every one a SYN, and the testing host alone, with 20 downloads at once, 29 in 628. Rach2's IPv4 SYNs sent again are as few as Linux's: with the repair, 8 in 10,205 opens.

**IPv6.** The host has no IPv6 route. slirp gives the guest an IPv6 address all the same, and answers each SYN to an IPv6 address with ICMPv6 destination unreachable, code 0, at once: 2,339 and 2,451 answers in pass 1, one for each SYN. Before the repair Rach2 counted them in `Icmp6InDestUnreachs` and sent the SYN again a second later, and again, until Firefox closed the attempt, which it does once IPv4 has connected: 645 and 638 SYNs more for 1,694 and 1,813 connects. With the repair each connect ended at its refusal: in pass 2 no SYN went to an IPv6 address twice, and `AttemptFails` rose by 2,612 and 2,710, for 2,612 and 2,711 refusals.

**IPv4.** Every IPv4 timeout was a SYN: 15 in 13 connects in pass 1, 8 in 8 in pass 2. slirp answers a SYN only when its own connect outside has been answered. In 19 of the 21 connects the answer came 1.07 to 2.08 s after the guest's first SYN, so slirp's connect outside had needed more than its first SYN, and the guest's copy at 1.00 s went out before the answer. One waited 19.6 s and sent three, and one 26.9 s, the last 7.8 of them in the capture's stall below. Beside five of them the host's probe saw its own connects take 1.07 to 2.10 s. The SYNs were lost outside, on the line.

## The main loop

| Pass | Guest | Main loop | Markers | Median delay | 99th percentile | Most | Over 200 ms |
| --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| 1 | g1 | io_uring | 4,743 | 0.18 ms | 4.31 ms | 7,828 ms | 6 |
| 1 | g2 | epoll | 4,743 | 0.14 ms | 4.14 ms | 486 ms | 1 |
| 2 | g1 | io_uring | 2,464 | 0.17 ms | 3.45 ms | 1,855 ms | 6 |
| 2 | g2 | epoll | 2,464 | 0.15 ms | 3.15 ms | 1,887 ms | 8 |

Each of the seven markers of pass 1 delayed over 200 ms came while the host's disk held its writes, for 0.4 to 7.8 s. `threads.py` and the host's probe stopped then, waiting to write their records, and so did QEMU's disk threads, in ext4's journal (`jbd2_log_wait_commit`), and g1's main thread, which wrote the capture (`do_get_write_access`, `wait_transaction_locked`); g2's main thread, with no packet to write in those seconds, went on waiting in poll. The delays are the capture's own. The longest, 7.8 s, left g1's card silent in both directions, and then in 0.7 ms slirp passed on the SYNs and the SYN-ACK it had held, and in 9 ms more the guest sent its answers and IPv6 SYNs and slirp refused them. Loop a's gap of 2.7 s in #6410 looks the same, and its capture too wrote a file from the main loop.

Pass 2 kept the capture in memory and still had markers late by 0.2 to 1.9 s, six in g1 and eight in g2, all but two at the same moments in both. Then both main threads waited in the journal again, writing to the host's disk, where the one file of theirs that grew was `serial.log`, the console's record that `run.sh` keeps and the churn's kernel messages fill. g2's other two came while `threads.py`'s own samples stopped for 1.9 s. Whichever wait the main loop used, it was late only when the host held it.

## The guests' stalls

| Pass | Guest | Stalls over 1 s | In all | Longest | Of it, the other guest stalled too |
| --- | --- | ---: | ---: | ---: | ---: |
| 1 | g1 | 16 | 110.6 s | 20.3 s | 83% |
| 1 | g2 | 15 | 93.3 s | 20.8 s | 97% |
| 2 | g1 | 9 | 28.3 s | 6.1 s | 88% |
| 2 | g2 | 10 | 27.9 s | 6.2 s | 87% |

A stall is a wake of `guestgap.sh` over 1 s late, merged with the next where they touch. The stalls of one guest fell for the most part in the other's, some ending in the same millisecond, while slirp delivered the markers to them on time and the host's sleeps were never 200 ms late: neither the main loops nor the host's processes stood still. Through a stall of some 4.5 s at 08:28:40 that `threads.py` saw whole, all eight processor threads of the two guests ran without a pause on WSL's processors, where before and after they mostly waited halted. The guests' kernels went on meanwhile: in its longest stall, at 08:08:53, g2 sent an IPv6 SYN again 2, 4 and 8 s after the one before, and keepalives on two connections 10 s apart, each on time. #6200 traced such a stall to processors held at one instruction for 80 to 96 ms of each 100 while WSL's kernel runs them, the time lost below it, in Hyper-V. A guest so slowed keeps its timers and wakes a sleeping process late, and in the same stalls Rach2's processes woke late three times as often as Linux's ([loopback-timeouts.md](loopback-timeouts.md)). No IPv4 timeout fell in a stall, and no gap of both directions over 1 s, the markers left out, had an answer owed to the guest.

One quit of pass 1 hung as #6407 describes: g1's round 44, at 08:31:17, whose Firefox outlived Ctrl+Q by 20 s with every TCP connection of the guest's in TIME_WAIT but SSH's. It ran Firefox's old wait of 5 s. Pass 2, with the wait of 60 s, had no hang in 72 quits.
