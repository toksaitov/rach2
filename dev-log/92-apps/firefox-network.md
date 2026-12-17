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
