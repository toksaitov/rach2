# The mouse behind the Lenovo's hub

[Issue #6638](https://github.com/toksaitov/rach2/issues/6638) takes up the two questions that [the xHCI thread's trial](xhci-thread.md) left open on the LENOVO: what makes the owner's USB mouse leave the hub's port while the camera streams, and whether the camera loses more frames with kusbd than without it once every kernel runs the camera at the same frame rate.

## What the trial left

* The keyboard (port 2.1) and the mouse (port 2.2) are low-speed devices behind the hub on root port 2, which has one transaction translator. The camera, 0bda:579a, is on root port 6. With the camera streaming, both devices' interrupt endpoints took split transaction errors, code 36: the keyboard 161 to 466 in a run, the mouse 8 to 27. Each was recovered by Reset Endpoint and Set TR Dequeue.
* In 5 runs of the stall load on the trial and comparison kernels, the hub reported the mouse's port not connected (status 0x100, change 0x1) 5 times and connected again (0x301) 1.3 s later; the driver closed the mouse and enumerated it again. Without the thread it left as often as with it.
* In each of the four drops with a log, the mouse's last split error came 54.4 to 55.4 s before the drop. Other gaps of 80 to 256 s after a split error ended in no drop.
* The comparison boot's camera ran at 16.5 frames a second against 29.8 at every other boot, so its lost frames did not compare with the trials'.

## Against Linux, in the code

What the driver does with these devices is what Linux does, as far as the code shows:

* The interrupt endpoints' contexts: Interval from `bInterval` in frames, `fls(bInterval * 8) - 1`, Max ESIT Payload and Average TRB Length the packet size, CErr 3 (`ep_fill` and Linux's `xhci_endpoint_init`). The hub's slot context has the hub bit, its port count and its think time from the hub descriptor, and each device below it the hub's slot and port as its translator.
* After a split error the endpoint is halted, and both reset it with Reset Endpoint without keeping the toggle, then Set TR Dequeue. Neither sends Clear_TT_Buffer for an interrupt endpoint (`xhci_clear_hub_tt_buffer` skips them, after USB 2.0, 11.17.5), and neither sends the device CLEAR_FEATURE(ENDPOINT_HALT) for an error that is not a stall.
* Two differences. Linux's usbhid asks again after an error 13 ms later, then 26, 52 and 104 ms, and resets the device's port when errors go on for a second; Rach2 asks again at once. And Linux polls a mouse only while a program holds its event device open, and stops while USB autosuspend has it suspended; Rach2 polls it always.

Neither difference explains a port that reads not connected: the hub saw the mouse leave the bus, as a device does when it resets itself. A mouse whose firmware stops answering while its USB engine goes on refusing IN tokens with NAK takes no more errors and keeps the hub's keep-alives, until a watchdog resets it; a timer of about 55 s in the mouse would give the drops' timing. Linux under the same load settles whether the driver plays a part.

## Method

`mouse-hub/build.sh` builds what the step runs. The stall load is built as the trial's was, with its names under `/data/trial/6638` and `6638-*`, and `mouse-hub/rate.pl` holds its camera reader at MJPG 1280x720 and 30 frames a second through `mouse-hub/camfix.h`: before it streams, the reader sets the format and the frame interval and turns off Exposure, Dynamic Framerate, the UVC camera terminal's AE Priority, or where the camera refuses that, sets a manual exposure of 30 ms. A camera with it on lengthens its frames in a dark room. The load records what the camera took as its `camera fixed:` line.

`mouse-hub/camload.c` is the load that runs the same on Rach2 and on Linux: the camera at the same format and rate, every USB event device held open and read, so that Linux polls the keyboard and the mouse as Rach2 does, and a file of 3 GiB written, synced and removed again and again. `mouse-hub/camrun.sh` runs it on Rach2 over Tailscale or on p5's Debian from the Mac. On Debian it also sets each USB device's `power/control` to `on` for the run, records with usbmon every transfer but the camera's isochronous ones, and reads the controller's slot and endpoint contexts from debugfs, which gives Linux's Interval and Max ESIT Payload for each endpoint beside Rach2's. With `STOP=1` a run ends 20 s after the first device leaves its hub port.

On Rach2, `xhci-thread/measure.sh` and `camrun.sh` copy the kernel's USB and hub lines into `usb.txt` as they come, since in part 1 the release's lines of reclaim overran the kernel's ring before its run ended. Both find a program that holds the camera in `/proc`, since the installed root has no `fuser` and part 1's check passed without reading anything. `mouse-hub/qcheck.sh` boots a kernel under KVM with the step's loads, a keyboard and a mouse behind a hub, and uvcredir's camera, and keeps the guest's console.

* Part 1, Rach2, one session: the release, then the comparison kernel (task/6621-ab, 5d7f5330dd25), then the thread's kernel (task/6638-kusbd, eed1b540f, 521e82a31344), one run of the stall load on each through `xhci-thread/measure.sh`; then on the thread's kernel camload for up to 20 minutes, stopped 20 s after a drop.
* Part 2, Debian, from the Mac: camload for 20 minutes, under the same rule.

## Checks off the Lenovo

* On the testing host, under KVM, the thread's kernel 521e82a31344 booted with a keyboard and a mouse behind a full-speed hub and `tests/fixtures/uvcredir`'s camera, and powered off by itself. camload held the camera at MJPG 1280x720 and 1/30 s and took 602 frames in 20 s with none skipped and a longest gap of 40.8 ms; both input devices came. The fixture has no exposure control, so the fallback ran too and was refused with EINVAL, as it should be.
* The stall load that `build.sh` builds ran whole on the same kernel and machine with 2 GiB of memory and a 2 GiB ext2 disk: `camera fixed: format MJPG 1280x720 (0), interval 1/30 s (0)`, 301 frames in the 10 s baseline, 22,204 while it wrote its files and 1,801 in the 60 s hold, 7 frames dropped in all, and status 0.
* Debian 13's kernel 6.12.115, the Lenovo's, in a guest with the same hub and devices and `vivid`'s camera: camrun.sh's Debian half ran 40 s through, took 1,205 frames, recorded the mouse's interrupt transfer submitted when camload opened it and taken back when it closed it, and put each `power/control` back to `auto`. vivid has no MJPG, so camload said NOT HELD there, as it should.

## Part 1 on the LENOVO

Under the manager's go of 05:31, on December 20 from 05:52 to 06:54 UTC+6. `build.sh` gave the SHA-256 the handover named: the stall load 0d5fea3759d4, camload fc2f0552973f, kusbd.kernel 521e82a31344 and ab.kernel 5d7f5330dd25. Each trial kernel booted once from the candidate slot through a block with the release's line, from the installed release, whose kernel, b3f35e973a60, stayed in the fallback slot, and answered SSH within 40 s of its reboot. `/proc/usb` listed the keyboard (2.1), the mouse (2.2) and the camera (6) at both boots, and kusbd ran on the thread's kernel alone. Every run took `camera fixed: format MJPG 1280x720 (0), interval 1/30 s (0), exposure dynamic framerate off (0)`, and every baseline ran at 30 frames a second.

### The camera

| | Release | Comparison | Thread's kernel |
| --- | ---: | ---: | ---: |
| Kernel | b3f35e973a60 | 5d7f5330dd25 | 521e82a31344 |
| Camera, baseline of 10 s: frames, longest gap, dropped | 288, 36.3 ms, 0 | 299, 36.7 ms, 0 | 299, 36.4 ms, 0 |
| Start, the files written and the workers started, s | 333 | 818 | 466 |
| Camera, start: frames, longest gap, dropped | 6,486, 2.98 s, 2,214 | 21,022, 3.02 s, 2,215 | 8,592, 4.42 s, 3,322 |
| Camera, hold of 60 s: frames, longest gap, dropped | 1,624, 570.4 ms, 166 | 1,790, 177.9 ms, 5 | 1,771, 201.7 ms, 10 |
| memory.high of the load's group | kept | set to `max` 821 s into the load | set to `max` 471 s into the load |
| Frames in error | 0 | 0 | 0 |

* While the load wrote its files and started its workers, the thread's kernel dropped 3,322 frames against the release's 2,214 and the comparison's 2,215, and its longest gap was 4.42 s against 2.98 and 3.02 s. The files took about the first 300 s of the phase on each kernel; the rest of the trial kernels' phases was the throttle below, while no file was written, and the comparison's phase was the longer. #6621's trials had the same order: 3,210, 4,189 and 2,989 frames dropped against the release's 2,148.
* camload on the thread's kernel ran 984.8 s and wrote 36,757 MiB: 14,117 frames taken and 9,276 skipped, 40%, with a longest gap of 8.13 s. No other kernel ran camload in part 1.
* In the hold, kusbd waited up to 169.2 ms for the big lock (`usb/pump`'s `wait_max_us`), and its pass came up to 170.2 ms after its interrupt (`delay_max_us`). The camera's stream keeps 8 isochronous transfers of up to 32 packets in flight (`USB_ISO_IN_FLIGHT` and `USB_ISO_MAX_PACKETS`, `rach2/sys/usb/hcd.h`) and gives a transfer back to the controller only in the USB core's step, which kusbd runs under the big lock. A wait longer than those transfers last leaves the controller no buffer for the camera's packets. That is the lead; the camera endpoint's counts of missed service were not read.
* All 32 holds of the big lock in `bkl/long` at the end of the thread's run were the writeback thread's, 16 to 95 ms old when sampled: the file cache's drop of a written range (`fc_drop_range`, `fc_walk`, from `filecache_changed` under `dshare_sync`'s writes of a mapped file) and the buffer cache's sync passes (`sync_passes`, `write_run`, from `bcache_writeback`). [#6626](writeback-holds.md) shortened both on the milestone branch at 02:26, in 8b32e9f86, ee50bf3f5, a87ba72eb and 9ef4768b6, after both trial kernels were cut; neither has them.

### memory.high

* On both trial kernels the program in the load's memory.high group did not get below the limit. It held its two files mapped, RssFile 1,201,428 kB, unchanged over 30 s, while its heap grew by 150 kB/s on the comparison and 380 kB/s on the thread's kernel, which would have filled its 883 MiB in 75 and 33 minutes more. The group's high events rose by 11 and 25 a second, and on the comparison the memory pressure's `full` average stood at 93%. The release's group passed its limit with one event.
* memory.high was set to `max` by hand, and each hold began within 10 s. So both trial kernels' holds ran without the group's limit; they compare with each other and not with the release's.
* The milestone has had 3d702f5d1 since 00:56, which records the pages fault-around maps in the reverse map so that memory.high can take its group. Neither trial kernel has it.

### The mouse

* The comparison kept the mouse through its run, with no connection change on the hub. The keyboard had 176 split errors and the mouse 13 and one transaction error, each recovered.
* On the thread's kernel the hub reported the mouse's port not connected (0x100) at 205.4 s of uptime, while the load wrote its files, and connected again (0x301) at 206.7 s; the mouse was enumerated again at 207.1 s. Its one split error before the drop was at 128.1 s, 77.3 s before it.
* Under camload on the same boot the mouse left again at 1796.2 s, 949 s into the run: 0x100, then 0x301 at 1797.4 s, enumerated at 1797.7 s, and camload saw its event device come back 2.1 s after it went. Its last split error was at 1741.4 s, 54.7 s before the drop. In camload's run the keyboard had 1,031 split errors and the mouse 82 and one transaction error.
* The release's lines of reclaim overran its kernel's ring before its run ended, so its record of the run is MAC's netconsole log alone, which is not read here.
* Of the six drops with a log, five came 54.4 to 55.4 s after the mouse's last split error, and one 77.3 s after.

### Afterwards

The release is back in both slots, b3f35e973a60, read back after `bootctl commit` and `bootctl fallback`, with the menu emptied first and the root image as it was; `rach2-generation status` named the boot's generation healthy before the commit. `/data/trial/6638` is removed. The backlight was set to its lowest after each boot; no Weston ran on this root, and nothing played sound. No session of the owner's appeared.

## The milestone's kernel in QEMU

The milestone branch at 0f163d117 has the thread, #6626's writeback fixes and 3d702f5d1. `build.sh` built its kernel as head.kernel, SHA-256 fe667a8ede92, 4,843,440 bytes. `qcheck.sh` ran it whole: the stall load ended with status 0 and no frame dropped, 303, 72 and 1,804 frames in its baseline, start and hold; camload took 602 frames in 20 s with none skipped and a longest gap of 36.4 ms; and the guest powered off.

Part 3 ran the branch's head at its go, f87d5e81d, which adds memory and i915 work to 0f163d117; its USB code is the thread's, and its media code differs only by an empty member added to V4L2's mapping operations. `build.sh` built it as head.kernel, SHA-256 4205dc3a117c, 4,847,536 bytes, and `qcheck.sh` ran it whole: the stall load ended with status 0 and no frame dropped, 303, 146 and 1,802 frames in its baseline, start and hold; camload took 603 frames in 20 s with none skipped; and the guest powered off.

## Part 3 on the LENOVO

Under the manager's go of 10:29, on December 20 from 10:35 to 11:08 UTC+6. `build.sh` gave the stall load 0d5fea3759d4 and camload fc2f0552973f, as in part 1, and head.kernel 4205dc3a117c. The release, b3f35e973a60 in both slots, ran camload first, 40 minutes after its boot. The head's kernel then booted once from the candidate slot through a block with the release's line, and answered SSH 40 s after its reboot. The owner's sign-ins were copied to MAC before each reboot. `/proc/usb` listed the keyboard (2.1), the mouse (2.2) and the camera (6), and kusbd ran. Every run took `camera fixed: format MJPG 1280x720 (0), interval 1/30 s (0), exposure dynamic framerate off (0)`.

### The camera

Under the stall load, beside part 1's release and thread's kernel:

| | Release, part 1 | Thread's kernel, part 1 | Head |
| --- | ---: | ---: | ---: |
| Kernel | b3f35e973a60 | 521e82a31344 | 4205dc3a117c |
| Camera, baseline of 10 s: frames, longest gap, dropped | 288, 36.3 ms, 0 | 299, 36.4 ms, 0 | 299, 36.5 ms, 0 |
| Start, the files written and the workers started, s | 333 | 466 | 73 |
| Camera, start: frames, longest gap, dropped | 6,486, 2.98 s, 2,214 | 8,592, 4.42 s, 3,322 | 2,193, 52.9 ms, 0 |
| Camera, hold of 60 s: frames, longest gap, dropped | 1,624, 570.4 ms, 166 | 1,771, 201.7 ms, 10 | 1,808, 83.8 ms, 0 |
| memory.high of the load's group | kept | set to `max` 471 s into the load | kept |
| kusbd's longest wait for the big lock in the hold | no kusbd | 169.2 ms | 5.2 ms |

Under camload:

| | Release, part 3 | Thread's kernel, part 1 | Head |
| --- | ---: | ---: | ---: |
| Run, s | 607.7 | 984.8, stopped 20 s after the mouse left | 600.6 |
| Frames taken, skipped | 10,013, 4,887 | 14,117, 9,276 | 18,001, 0 |
| Longest gap | 8.53 s | 8.13 s | 69.7 ms |
| Written, MiB | 17,775 | 36,757 | 101,778 |
| Input devices held | 1, the mouse | 3 | 3 |

* The head dropped no camera frame in either load, against the release's 2,214 while the stall load wrote its files and its 4,887 skipped under camload, a third of the stream. Its longest gap in any run was 83.8 ms.
* The load's group passed its memory.high without help: the hold began 83.2 s into the load. The head has 3d702f5d1 and the memory work after it; part 1's trial kernels had neither.
* kusbd waited at most 5.2 ms for the big lock in the stall load's hold, and 5.3 ms in all by 11:02, during camload, against 169.2 ms on the thread's kernel. Every hold of the big lock in `bkl/long`, 22 samples, came after the hold's readings, while the load's processes exited: 13, 16.0 to 16.5 ms old, in the release of the load's 32,491 i915 objects (`drm_gem_release` from `drm_file_release`), and the rest, 17.5 to 22.0 ms, in the release of its shared files' pages (`shmem_free` from `filemap_release`). None was the writeback thread's.
* camload wrote 169 MiB/s on the head against 29 MiB/s on the release. The data partition counted 226,750,952 sectors written since the head's boot, 110,718 MiB, which holds camload's files and the stall load's, so camload's syncs reached the disk.

### The mouse

* The head kept the mouse through both loads, 13 minutes under load: no connection change on the hub, and camload held the mouse's event device from its start to its end.
* Neither run on the head logged a transfer error on any endpoint: no `transfer failed` line. Part 1's thread's kernel had 303 in its log after its stall load and 1,460 after camload on the same boot, and the comparison 190. The head's log takes that level: kusbd's line at its start, also KLOG_DEBUG, is there.
* Every drop of part 1 came 54 to 78 s after a split error of the mouse. The head had none, and the mouse stayed.
* The release kept the mouse under camload. It dropped the keyboard 0.5 s into the run, its halted endpoint not reset (`refused with code 19`), as in part 1.

### Afterwards

The release is back in both slots, b3f35e973a60, read back after `bootctl commit` and `bootctl fallback`, with the menu emptied first and the root image as it was; `rach2-generation status` named the boot's generation healthy before the commit. `/data/trial/6638` is removed and the lock was freed at 11:08. The backlight was set to its lowest after each boot; no Weston ran, and nothing played sound. No session of the owner's appeared.

## What is left

* Part 2, Debian under camload, which waits for the manager. Its question, whether Linux loses the mouse after split errors under the same load, needs split errors that the head did not produce in 13 minutes under these loads.
