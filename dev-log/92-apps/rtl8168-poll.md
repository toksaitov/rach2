# The RTL8168's poll on the Lenovo

[Issue #6620](https://github.com/toksaitov/rach2/issues/6620) moves the RTL8168's receive and transmit work from its interrupt, which took the big lock, to a poll in the kernel thread `krtl8168`, which takes the lock once for each batch of up to eight frames it gives the network stack, as Linux's NAPI polls a budget. This is the trial of that driver on the LENOVO's RTL8168GU, on December 19 from 22:46 to 23:47 UTC+6, under the manager's go of 22:35.

* Release: af6bf17e5, the installed system, kernel SHA-256 b3f35e973a60, its interrupt on MSI vector 52 under the big lock.
* Trial: task/6620 merged with milestone/92-apps-rdpfix 654a70800, acfe2c1f1, kernel SHA-256 44aba19c84ba, booted once from the candidate slot through a staged block with the release's line. It answered ssh 32 s after the reboot; its interrupt, on vector 52 too, only masks the card and wakes `krtl8168`.
* The trial kernel carries the milestone's 231 commits that the release does not, its reclaim and TCP changes among them, so a figure of the whole system compares more than the driver.

## Method

`rtl8168-poll/measure.sh` runs on the testing host and reaches the LENOVO over Tailscale (`L`). It starts a ping every 0.2 s from the LENOVO to MAC over `eth0`, and one from the testing host over Tailscale, then the stall load, `tests/kvm/stall-load.c` with its paths under `/data/trial/6620`, its groups named `6620-*` and its workers as `nobody`, a static musl build:

```
sed -e 's|/data/load|/data/trial/6620/load|g' -e 's|/stall-low|/6620-low|g' -e 's|/stall-high|/6620-high|g' \
    -e 's|/stall-load|/6620-load|g' -e 's|^#define LOAD_UID 1000$|#define LOAD_UID 65534|' \
    tests/kvm/stall-load.c > build/tmp/6620-trial/stall-load.c
RACH2_ARCH=x86_64 vendor/musl/muslgcc -std=c99 -Os -static build/tmp/6620-trial/stall-load.c -o build/tmp/6620-trial/stall-load
```

During the load's 60 s hold it downloads and uploads 16 MiB over ssh and runs an 8 s flood ping of 1400-byte packets from the LENOVO to MAC, each inside a 2 s interval of `bkl/trace` ([debugfs(5)](../../man/man5/debugfs.5)), which `rtl8168-poll/trace.py` reads. `bkl/calls` is zeroed at the start and read at the end. `rtl8168-poll/gaps.sh` gives the longest interval between ping replies. The second run on the trial kernel traced `krtl8168` alone through all three transfers (`start 18`, read by `rtl8168-poll/sched.py`) and sampled `/proc/net/dev` every second. `rtl8168-poll/flush.sh` forces the big lock's long holds: it writes 1 GiB and syncs it while three 64 MiB uploads and a 25 s flood ping run.

The load first writes 7.6 GiB of files at about 18 MB/s, seven minutes, before its hold. The first run on the release stopped there: its virtio-gpu worker found no device, exited, and the load took that for a worker that died before it was ready. That is fixed in `stall-load.c` on the task's branch, where the worker now idles.

## Under the stall load

| | Release | Trial, run 1 | Trial, run 2 |
| --- | ---: | ---: | ---: |
| Holds of the big lock by vector 52 | 25,006 | 0 | 0 |
| Holds by `krtl8168` | - | 23,131 | 14,749 |
| The driver's time holding the lock, s | 0.50 | 5.42 | 10.79 |
| The driver's time waiting for it, s | 45.4 | 19.6 | 33.2 |
| The driver's longest traced hold, us | 277 | 237 | 468 |
| Longest traced hold of any thread, ms | 13.9 | 192.3 | 369 (`bkl/long`) |
| 16 MiB download, s | 14.5 | 11.1 | 10.3 |
| 16 MiB upload, s | 10.2 | 9.6 | 11.0 |
| Flood ping, replies in 8 s | 4,399 | 4,185 | 3,316 |
| Flood ping, longest round trip, ms | 102.9 | 79.4 | 79.4 |
| Longest ping gap in the hold, LAN, s | 0.266 | 0.501 | 0.243 |
| Longest ping gap in the hold, Tailscale, s | 0.376 | 0.520 | 0.363 |
| Frames the card missed | 0 | 26 | 0 |

* The driver's traced holds in the release were 63 us with pings alone, 244 us in the download, 277 us in the upload and 90 us in the flood; in the trial's first run 58, 156, 237 and 97 us.
* In the second run, over 32 s of the three transfers, `krtl8168` ran a median of 24 us after its wake, 2.7 ms at the 99th percentile and 81 ms at most; its holds had a median of 39 us; its waits for the lock a median of 174 us and 77 ms at most.
* Writeback held the big lock for up to 150 ms in the release's run and 173 and 369 ms in the trial's (`bkl/long`). The ping gaps of a quarter to half a second in the hold come from such holds on both kernels.
* The trial's lock times count every hold the thread takes. The release's count for vector 52 leaves out the interrupt's work done inside a hold that the interrupted thread already had, so the difference in time held is not the driver's alone; the milestone's other commits are in it too.
* No receive error, no frame dropped on transmit and no lockup on either kernel. Over Tailscale the LENOVO answered throughout; on the LAN the ping from the LENOVO to MAC over `eth0` lost nothing in either kernel's runs.

## Without the load, and with the lock's long holds forced

On the trial kernel with no load, a 64 MiB upload ran at 11.2 MB/s beside a flood ping of 17,083 replies in 8 s, the longest round trip 3.8 ms; `krtl8168` ran a median of 8 us after its wake and 3.5 ms at most, its holds had a median of 30 us and 233 us at most, and the card missed nothing. The release took 16 MiB at 11.4 MB/s before its runs.

`flush.sh` on each kernel:

| | Release | Trial |
| --- | ---: | ---: |
| Writeback's longest holds, ms | 485, 336, 251 | 640, 583, 560 |
| Frames the card missed | 984 | 583 |
| Flood ping, replies in 25 s | 29,955 | 28,976 |
| Flood ping, longest round trip, ms | 465 | 662 |
| Uploads of 64 MiB, s | 9.0, 10.0, 6.2 | 10.4, 8.0, 6.2 |
| The driver's holds, time held, waited | 72,576, 2.48 s, 2.37 s | 104,103, 5.51 s, 5.45 s |

While writeback holds the big lock for half a second, both drivers leave the card without free receive descriptors: the stack cannot take frames without the lock, and the 64-entry ring fills. The trial's 26 missed frames came in its first run, in which writeback held the lock for up to 173 ms; no sampler ran then to place them.

## The machine

The fallback and candidate slots both held the release's kernel before the trial, and hold it again after the boot back at 23:45: `bootctl kernel` of the copy taken from the candidate slot, a boot, `bootctl commit` and `bootctl fallback`, with the menu emptied first. The root image stayed as it was. The backlight was set to its lowest after each boot; nothing played sound. MAC's netconsole listener, which the manager ran, holds the trial boot's kernel log.
