# 89 camera

The second milestone of the stack on `milestone/88-desktops`. Its plan, tasks 89-1 to 89-7, is [`../88-desktops/plan.md`](../88-desktops/plan.md).

## Checkpoint

Passed. The QEMU half, as the manager recorded it on the Lenovo half's issue, at 05342adb6c: `machine.camera.unplug` and `machine.camera.usb` (usb-bad, usb-yuyv, usb-mjpeg, alternate, pipewire), under KVM on WSL, `run: result: all 1 suites passed`.

The Lenovo half, at 78392d8004, on 9 December from 00:50 (UTC+6): a one-shot trial boot of the branch's kernel, SHA-256 `642cff44...6e19`, with the trial root built at the same commit, `245e9d05...bb72`, through `rach2.rootimage=` and with `rach2.desktop=console`. The camera enumerated on the xHCI's port 6 and its node sat at `/sys/devices/usb/1-6/1-6:1.0/video4linux/video0`. 89-7d's probe, unchanged, as the desktop user:

    camera: device: /dev/video0 under /sys/devices/usb/1-6/1-6:1.0
    camera: lenovo: 1280x720 MJPG, 300 frames, sequence 1-300, 10.024737 s, 29.826 fps, discards 0-0, dynamic framerate 1 held at 0
    camera: result: lenovo

The rate is 0.58% below Linux's 29.999 fps, inside the probe's 5%; 89-7d's own run gave 29.996. The sequence had no gap and the discard count stayed 0. The kernel's log, over SSH and by netconsole, had no xHCI, UVC or fault line. The release is back in both slots, `08f12b91...8ca5` as its record says.
