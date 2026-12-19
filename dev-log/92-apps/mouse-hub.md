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

* Rach2, one session: the release, then the comparison kernel (task/6621-ab, 5d7f5330dd25), then the thread's kernel (task/6638-kusbd, eed1b540f, 521e82a31344), one run of the stall load on each through `xhci-thread/measure.sh`; then on the thread's kernel camload for up to 20 minutes, stopped 20 s after a drop.
* Debian, from the Mac: camload for 20 minutes, under the same rule.

## Checks off the Lenovo

* On the testing host, under KVM, the thread's kernel 521e82a31344 booted with a keyboard and a mouse behind a full-speed hub and `tests/fixtures/uvcredir`'s camera, and powered off by itself. camload held the camera at MJPG 1280x720 and 1/30 s and took 602 frames in 20 s with none skipped and a longest gap of 40.8 ms; both input devices came. The fixture has no exposure control, so the fallback ran too and was refused with EINVAL, as it should be.
* The stall load that `build.sh` builds ran whole on the same kernel and machine with 2 GiB of memory and a 2 GiB ext2 disk: `camera fixed: format MJPG 1280x720 (0), interval 1/30 s (0)`, 301 frames in the 10 s baseline, 22,204 while it wrote its files and 1,801 in the 60 s hold, 7 frames dropped in all, and status 0.
* Debian 13's kernel 6.12.115, the Lenovo's, in a guest with the same hub and devices and `vivid`'s camera: camrun.sh's Debian half ran 40 s through, took 1,205 frames, recorded the mouse's interrupt transfer submitted when camload opened it and taken back when it closed it, and put each `power/control` back to `auto`. vivid has no MJPG, so camload said NOT HELD there, as it should.
