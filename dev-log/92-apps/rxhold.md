# The long receive interrupt

[Issue #6421](https://github.com/toksaitov/rach2/issues/6421) forces the receive handler's long holds of the big lock that loop a found on [issue #6410](https://github.com/toksaitov/rach2/issues/6410), 60 to 90 ms in 40 of 50 rounds, and times what each pass of the handler does. Everything here ran on the testing host on December 17, 09:10 to 09:35 UTC+6, at milestone/92-apps a0c8a89d3 with `rxhold/rxprof.patch` applied: x86-64 under KVM, four processors, 4 GiB, `virtio-net-pci` on passt 2026_07_16.090d739, the guest's process 1 `rxhold/rxload.c` and the host's `rxhold/server.py` on the loopback. `rxhold/run.sh` makes one boot.

## The tracer

`rxprof.patch` is a scratch kernel, not for the branch. For each pass of the virtio receive queue's reap from its interrupt it records the frames taken, the pass's time, the wait for the big lock at the interrupt's entry, the steal time KVM reported for the processor during the pass, and, for every frame, a mark with the time-stamp counter at each stage: the driver, `ethernet_rx`, the packet sockets, `ip_rx`, each packet hook with its function, `tcp_rx` in and out, each send (`ethernet_tx_frame` to the card), each `kmalloc` and `kfree`, the heap's flush of every processor, `klog`, and the buffer's return. It sums each stage over the pass and prints, for a pass of 5 ms or more, the sums and the three largest steps of the pass's longest frame; every 2 s it prints the passes, frames, largest pass and a histogram. The guest's clock is the kvm-clock, so `timer_cycles_us` gives 0, and the tracer measures the counter's rate against the monotonic clock over its first second.

## Results

Each line is one boot. "Forced" runs QEMU's processors on the host CPUs 28 to 31 at nice 5, beside four CPU-only spinners on the same CPUs (`run.sh -p 28-31`).

| Load | Forced | Seconds | Most frames in a pass | Passes of 5 ms or more | 30 ms or more | 60 ms or more | Longest pass, ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 10x400 of 589,006 B and 10x2,000 of 20,000 B | no | 9 | 128 | 5 | 0 | 0 | 21.5 |
| 100x20 of 589,006 B | no | 4 | 128 | 0 | 0 | 0 | 7.3 |
| 20x200 of 200,000 B, written 100 B at a time | no | 46 | 128 | 70 | 17 | 6 | 84.3 |
| the same, again | no | 36 | 128 | 0 | 0 | 0 | 2.8 |
| 40x2,000 of 100 B | no | 13 | 50 | 14 | 2 | 1 | 63.7 |
| 10x400 of 589,006 B and 10x2,000 of 20,000 B | yes | 120 | 128 | 2,466 | 36 | 4 | 92.7 |
| the same, with the flush marked | yes | 526 | 128 | 12,436 | 206 | 37 | 210.7 |

* Unforced, the same load gave passes of up to 84 ms in one boot and none over 2.8 ms in the next. The load alone does not make the episode certain; the host's state does.
* Forced, every boot had them. In the passes of 30 ms or more, the pass's time less its own steal had a median of 1.6 ms in the second run and 1.8 ms in the first: the host had stopped the processor for the rest.
* In those 206 passes the longest frame's largest step was the heap's flush of every processor in 126, a send's notification to the card in 49, and other code in 31. Those flush steps took 8 to 32 ms. The longest pass of the first run, 92.7 ms, spent 90.2 ms in one `kfree`, of which its own steal was 67.9 ms; the rest was the flush waiting for other processors that the host was not running.
* Unforced, the long steps lay in code that has no wait and no walk: 21.7 ms in `raw_rx` with no raw socket open, 38 ms inside `ct_confirm`, 40 ms after a send had returned. Only a processor that did not run takes that long there.
* A spinning clock on every processor (`canary`) took the long passes of the 100-byte load away (6.9 ms the longest), and showed 16 moments in 9 s at which all four processors stood still together for 5 to 25 ms.
* No frame took long by itself unless the processor stood still. A pass of 128 frames took 6 to 21 ms of the guest's own time, 50 to 150 us a frame under this host's nested KVM; the packet hooks, `nft_packet` and `ct_confirm` with an empty ruleset, were a third of it.

## Where the time goes in the code

* No budget. `virtqueue_reap` (`rach2/sys/virtio/virtqueue.c`) takes every buffer the device returned before the reap began, up to the 128 of the ring (`VNET_RX_BUFS`), in the receive queue's interrupt, which virtio-pci registers under the big lock since `virtio_net` leaves `irq_unlocked` 0, with interrupts off. The e1000's `e1000_rx` takes up to its ring in one pass in the same way. Linux's NAPI takes 64 frames a poll and 300 frames or 2 ms a round, with interrupts on and no lock over the whole stack.
* An exit for each acknowledgement. Each frame runs to the end of `tcp_rx`, and the acknowledgement it sends leaves at once through `ethernet_tx_frame`, `vnet_tx` and `virtqueue_kick`, one notification of the device, and so one exit to the host, for each segment sent. Linux's driver notifies once for a batch (`xmit_more`).
* A wait for every processor. A connection's end in `tcp_rx` frees its rings, 64 KiB to send and up to 512 KiB to receive (`tcb_free`, and `tcp_time_wait_trim` on entering TIME_WAIT). `kfree` gives each run to the heap's lazy list, and when 512 pages or 64 runs wait there, `release_run` calls `lazy_purge`, whose `smp_kernel_flush` asks every other processor to drop the pages' translations and waits for each answer, in the receive interrupt, with the big lock held. A processor the host does not run then holds the receive path and every processor waiting for the big lock.
* The walks of a whole table in the handler are short: connection tracking is hashed (2,048 buckets, 32 swept a tick), TCP's lookup is hashed and walks every open block only for a segment that matches no connection (`tcp_find_listener`), and the packet and raw socket lists are walked once a frame.

## What is not shown

Loop a counted steal close to 0 in its episodes. A stop of WSL's own processors by Windows, below the KVM that runs the guest, shows no steal in the guest, as the stops of [#6413](https://github.com/toksaitov/rach2/issues/6413) showed none; this page does not show which of the two stopped loop a's guest.
