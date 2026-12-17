# The OBS cases' recording out of the guest

Both OBS cases failed in the full run of 17 December: every row of the probe passed, and the recording's fetch then ran to the gap bound of 15 minutes with some 3.35 MB of about 3.6 MB across, at some 8.7 KB of frames a second (the manager's figures, issue 6514). The cases' machine now has the virtio console, and both cases fetch their recording in under four minutes. Times are UTC+6.

## What holds the rate

QEMU's 16550 does not hold a guest to its baud. In QEMU 10.2.1, the testing PC's, a write to the holding register calls `serial_xmit` at once (`hw/char/serial.c`, lines 330-357), and `serial_xmit` writes that byte to the console's socket in the same exit (lines 232-289). The baud sets only the receive FIFO's timeout and the modem status poll (lines 180, 455, 487, 614).

Rach2's sender, `serial_out` in `rach2/sys/arch/x86/serial.c`, writes the data register once for each byte and reads the line status once for each 16 bytes, the transmit FIFO's size. So each byte the guest sends is one port exit to QEMU and one write to the socket, as `dev-log/84-locks/kvmslow-other.md` found for the fake API case, whose setup step, which sends a 665,600-byte archive, took 78 s over COM1 and 1.66 s over the virtio console.

`etude-guest` sends a file in `data` frames that each carry 78 bytes of it in base64, at most 255 bytes a frame, so the recording leaves the guest at some 2.3 times its size: the sway case's console below held 8,338,688 bytes for its recording of 3,599,850.

## Measured

On 18 December, 00:05 to 00:10, with the x86-64 kernel at `3dc260319`, an overlay of `gnu-test.disk` under KVM with four processors, 4 GiB, `-cpu host` and no display. Logged in as root on the console, the shell ran `yes PATTERN | head -c 262144`, and a reader on the host timed the bytes from the first line of output to the marker after it, 265,784 bytes with the terminal's carriage returns:

| Console | Time | Rate | Host load, 1 min |
|---|---:|---:|---:|
| COM1 | 11.57 s | 23.0 KB/s | 36.9 |
| virtio console | 5.85 s | 45.4 KB/s | 41.7 |

Then both cases on the virtio console, one guest at a time (`RACH2_WORKERS=1`), at `40b581a00`, from 00:29 to 00:39; the host's load, read every 30 s, is beside each:

| Case | Recording | Fetch | Rate of the file | Rate of the console | Load |
|---|---:|---:|---:|---:|---:|
| `machine.obs.sway` | 3,599,850 bytes | 215 s, 00:30:53 to 00:34:28 | 16.7 KB/s | some 39 KB/s | 29 to 61 |
| `machine.obs.xfce` | 3,628,148 bytes | 233 s, 00:35:26 to 00:39:19 | 15.6 KB/s | some 36 KB/s | 42 to 74 |

The console's rate is its whole console file over the fetch's time, so it counts the boot's output too. The full run's fetch over COM1 moved some 3.7 KB of the file a second. The case's console carried about what the shell's output did in the quiet guest, which waits for no acknowledgement, so the rate is the hvc terminal's and not that of `etude-guest`'s window of 32 frames.

## What the judge found then

With the recording fetched, both cases failed the judge's `steps` row; `tracks`, `marks` and `tone` held.

* Sway: 331 frames read, 288 distinct steps from 285 to 1028; the step went back once, at the 121st frame: 550, 553, 555, 558, 557, 562. While it recorded, OBS rendered 332 frames and skipped 13, by the probe's `record` row, and its profiler gave the session's longest `render_video` as 216 ms. The load was 31 to 35 while it recorded.
* Xfce: 339 frames read, 195 distinct steps from 148 to 552, short of the 270 required, with 144 frames repeating the step before; the step went back once, at the 184th frame: 369, 372, 372, 373, 371, 376. While it recorded, OBS rendered 336 frames and skipped 90, and its profiler gave the session's longest `render_video` as 522 ms. The load was 59 to 68 while it recorded.

A step that goes back by one frame at a tick that holds OBS's graphics thread is the race of [OBS draws a screen cast's DMA-BUF after giving it back to PipeWire](../91-obs/upstream.md#obs-draws-a-screen-casts-dma-buf-after-giving-it-back-to-pipewire), which the warm-up recording keeps out of the file's first frames only. The xfce recording's few distinct steps come with OBS's skipped frames.
