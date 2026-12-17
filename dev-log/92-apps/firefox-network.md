# Firefox shutdown on the Linux reference

[Issue #6411](https://github.com/toksaitov/rach2/issues/6411) compares the Firefox shutdown in [issue #6407](https://github.com/toksaitov/rach2/issues/6407) with Linux on the same testing host, and measures downloads from the host itself.

The guest ran Firefox 162.0 from the same desktop disk that m1 used, on a fresh overlay. `nix/reference/installed.nix` supplied NixOS's Linux 6.18.67 and the initrd. The initrd hid virtual terminals as `nix/reference/hide-vt.nix` does, so that the installed greeter could create its session. `tests/system/installed-desktop/run.sh` used QEMU 10.2.1 under KVM, libslirp 4.9.1, four guest CPUs, 8 GiB of memory and `-nic user,model=virtio-net-pci`. The boot health service was masked in this disposable guest.

Each round made a fresh profile with m1's preferences, `app.update.timerFirstInterval` at 10000, `app.update.timerMinimumDelay` at 30 and GMP trace logging enabled. A bridge, a veth pair and a masquerade rule came and went for ten seconds starting seven seconds after Firefox launched. Ctrl+Q followed the appearance of `libgmpopenh264.so`, or the end of a 120-poll wait for it at half-second intervals. `browser.warnOnQuitShortcut` was disabled in the disposable profiles to submit the quit immediately. The process check matched the command line of the browser that used the profile. Linux's counters are `nstat -az` deltas across the run and include the guest's background traffic and SSH control connections.

In Linux round 8, OpenH264 appeared on poll 49, after Firefox had tried one Widevine URL and moved on to another. Ctrl+Q closed the window. The process stayed alive, and the journal named GMPProvider under the add-on manager's shutdown barrier. The journal recorded a fatal `AsyncShutdown` timeout in `profile-before-change` 60 seconds after the provider began shutting down. [The first comparison](https://github.com/toksaitov/rach2/issues/6411#issuecomment-7791852821) records the partial TCP counters.

In Linux round 39, OpenH264 also appeared on poll 49. The journal recorded a fatal timeout of `AddonRepository Background Updater` before provider shutdown. OpenH264 appeared in all 40 rounds, between polls 23 and 66. In the other 38 rounds the browser process was gone within 39 fifth-second polls of Ctrl+Q.

| Guest | Rounds | Quits still alive after 20 seconds | Active opens | Segments sent | Retransmitted segments | Timeouts | SYN retransmissions | Fast retransmissions |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Linux 6.18.67 | 40 | 2 | 4,542 | 154,421 | 11 | 11 | 11 | 0 |
| Rach2, m1's figures from #6411 | 38 | 1 | 1,487 | 172,779 | Unreported | 298 | Unavailable | 0 |

The same Firefox wait can happen on Linux. All 11 Linux retransmissions were SYN retries. Rach2 counted 298 timeouts in a similar number of sent segments. Its `/proc/net/netstat` has no `TCPSynRetrans` field. The runs were at different times and the guest counters include other connections. Locating Rach2's losses requires matching packet traces.

On quit, Firefox should cancel its background requests, wait for local cleanup, and retry the updates on a later launch. A failed or slow connection should leave the profile usable and let the user quit without a shutdown timeout. [Firefox's AsyncShutdown documentation](https://firefox-source-docs.mozilla.org/toolkit/modules/toolkit_modules/AsyncShutdown.html) describes the barrier's crash timeout.

## The two TCP connections in QEMU

libslirp 4.9.1 starts a nonblocking host `connect()` on the guest's SYN. While it waits, it discards repeat SYNs from the guest. It sends a SYN-ACK when the host connection opens. A lost SYN or SYN-ACK on the host's side can therefore leave the guest in SYN-SENT long enough for its own SYN timer to fire. After the handshake, the two connections count their own data retransmissions. [libslirp's TCP input](https://qemu.googlesource.com/libslirp/+/9c744e1e52aa0d9646ed91d789d588696292c21e/src/tcp_input.c) and [socket polling](https://qemu.googlesource.com/libslirp/+/9c744e1e52aa0d9646ed91d789d588696292c21e/src/slirp.c) show the handoff.

A separate Linux guest connected to a test listener on the host loopback through the same `-nic user` backend. The listener's accept queue was full. Before the host drained it, `ss` showed SYN-SENT on both legs and three retries on the host socket. The guest counted four SYN retransmissions and read the listener's reply 4.11 seconds after starting the connection. This establishes what a delayed outer handshake looks like at the guest, even with no physical link in the path.

## Direct downloads from the testing host

With the comparison guest off, `curl` fetched the 589,006-byte OpenH264 archive from `ciscobinary.openh264.org` and the 21,970,001-byte Widevine component from `dl.google.com`. Each batch opened 20 independent IPv4 HTTPS connections without a proxy. The OpenH264 batches had a 25-second limit per transfer and the Widevine batch had 120 seconds. The TCP columns are machine-wide `nstat` deltas. The download counts and failure stages come from each `curl` process.

| Download | Complete | Timed out before connect | Timed out during response body | Active opens | Segments sent | Retransmitted segments | Timeouts | SYN retransmissions | Fast retransmissions |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| OpenH264, 12 batches | 229/240 | 4 | 7 | 628 | 160,678 | 39 | 29 | 21 | 0 |
| Widevine, 1 batch | 20/20 | 0 | 0 | 98 | 207,724 | 13 | 9 | 8 | 0 |

The direct run took place from 07:52:02 to 07:55:17 on December 17, UTC+6. An earlier batch with a 120-second limit had a request complete the TLS handshake, get HTTP 200, and then time out after receiving 226,224 of the expected 589,006 bytes. In the 12 measured batches, all seven failures after connecting had received HTTP 200 and part of the archive. The direct path from the testing host to the OpenH264 server can stall without a QEMU guest. The Widevine batch completed and the host results leave open where the earlier Widevine attempt stalled.

## Linux on e1000 with passt

[Issue #6417](https://github.com/toksaitov/rach2/issues/6417) compares the e1000 run of [issue #6410](https://github.com/toksaitov/rach2/issues/6410) with Linux. QEMU 10.2.1 ran Linux 6.18.67 under KVM on an overlay of m1's rebuilt desktop disk, with four guest CPUs, 4 GiB of memory, the `e1000` model and passt 2026_07_16.090d739 over a Unix socket. QEMU's `filter-dump` recorded both directions at the card. The guest took its commands over a second serial port.

The first Linux start used passt's default DHCP MTU of 65,520 bytes and advertised a TCP MSS of 65,480. The measured run used `passt -m 1500`; the Linux SYNs then advertised MSS 1,460, as Rach2's did. Ten rounds each started ten OpenH264 downloads, five plug-in list requests and five settings requests at once, with a separate `curl` process for each. Linux's e1000 driver defaults to 256 receive descriptors. Its `rx_missed_errors` reports the card's missed-packet count separately from `rx_dropped`. [Linux e1000 ring defaults](https://github.com/torvalds/linux/blob/v6.18/drivers/net/ethernet/intel/e1000/e1000.h#L60-L68), [Linux e1000 receive counters](https://github.com/torvalds/linux/blob/v6.18/drivers/net/ethernet/intel/e1000/e1000_main.c#L3451-L3463).

Wireshark 4.6.10 decoded the TCP headers. For each port 443 connection observed from its SYN, a data segment sent to the guest counted as already acknowledged when its last byte was below the highest cumulative ACK already seen from the guest. A repeated ACK was a second or later consecutive pure ACK from the guest with the same cumulative number on that connection. The counts include ACKs that changed only the window or options. Payload lengths came from the IP and TCP headers.

| Guest and capture | HTTPS connections | Incoming data segments | Already acknowledged | Repeated guest ACKs |
| --- | ---: | ---: | ---: | ---: |
| Linux, ten rounds | 203 | 60,817 | 7,446 (12.2%) | 805 |
| Rach2, loop a's e1000 snapshot | 694 | 1,379,037 | 1,141,394 (82.8%) | 854,007 |

From 08:23:23 to 08:25:42 UTC+6 on December 17, Linux completed 198 of the 200 requests and read 58,480,273 application bytes. Two requests timed out. The capture includes connections opened outside the load. Linux reported zero `rx_dropped` and 289,008 new `rx_missed_errors` over 88,937 frames in both directions. QEMU leaves its `MPC` register set on reads, so Linux accumulated its previous value at each update. The ten-round run gives no exact packet-loss count. Rach2's e1000 driver counts one drop on each overrun notification from the card. Loop a reported 41,017 receive drops on e1000 with passt. [Issue #6417](https://github.com/toksaitov/rach2/issues/6417#issuecomment-7792817870), [the QEMU counter fault](upstream.md#qemus-e1000-keeps-missed-packets-in-the-counter-after-a-read).

In the first affected Linux connection, passt began a resend at sequence 353,386 after an ACK for that number. It started again at 353,386 after repeated ACKs with the same window. Linux advanced its ACK to 407,418 in this burst, and the next data segment started at 392,806. In the first affected Rach2 connection, the resend began at 220,761. Rach2 advanced its ACK to 257,601, and the next data segment started at 242,661. These sequence numbers are relative to each SYN. The two advancing ACKs had valid TCP checksums, nonzero scaled windows of 769,536 and 487,440 bytes, no timestamps or SACK blocks, and 60-byte Ethernet frames containing 40-byte IPv4 packets. Passt trims the padding before it gives the packet to TCP. [Passt IPv4 input at 090d739](https://passt.top/passt/tree/tap.c?id=090d739#n742).

The first resends therefore started before those newer ACKs. The card capture establishes what crossed the link and leaves open when passt processed each ACK. Repeated fast retransmit without ACK progress is fixed in passt 2026_12_04.a39d958. The ten-round comparison used the July build on both guests. A separate traced batch completed all 20 requests without repeated ACKs, resends of acknowledged data or e1000 overruns, so it did not record the paths that ran during the ten-round repeats. The manager removed this symptom from the release's blockers after the Linux comparison. [The passt fault](upstream.md#passt-repeats-fast-retransmit-without-ack-progress), [issue #6417](https://github.com/toksaitov/rach2/issues/6417).
