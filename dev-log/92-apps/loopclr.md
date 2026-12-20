# LOOP_CLR_FD and udevd

[Issue #6675](https://github.com/toksaitov/rach2/issues/6675) asked why loopdevprobe's native rows `ext2` and `vfat` failed on the LENOVO with `LOOPPROBE FAIL: LOOP_CLR_FD did not detach the device`, in the release of af6bf17e5 on December 18 and in the owner's install of 12aa68c3a on December 20, both on the GNU root's trial boot, where udevd runs.

The kernel is right and the probe raced udevd. A udev worker held the node when the probe called LOOP_CLR_FD, so the kernel set the device to clear itself at the last close instead of detaching it, as Linux's `loop_clr_fd` does for a device with other openers. The worker closed the node within 16 ms, before the probe's look at `/proc/*/fd` for another holder, and the probe judged the deferral wrong. Commit 3be25d5a4 takes either answer on a native machine and then requires the device to go once no other process holds it; a QEMU run, where nothing else opens the node, still requires the detach at once.

## How it ran

* The testing host: WSL 2's kernel 6.18.58.1, QEMU 10.2.1 under KVM, other loops' guests beside. On 2026-12-20 from 18:45 to 18:57 (UTC+6), at `milestone/92-apps-rdpfix` cd27bf528.
* [loopclr/qemu.sh](loopclr/qemu.sh) boots the GNU root, `os-real-gnu.ext2` behind an MBR as `gnu-test.disk` is made, on an overlay, with four processors, waits for `systemd-udevd`, which `rach2-desktop` starts at boot, and runs each row as `tests/native/probes.cases` has etude-guest run it: in a workspace of its own with the three images, in a mount namespace of its own with a tmpfs of 20 MiB, as `loopdevprobe ROW images=tmpfs mount=l ro=r copy=copy`.
* The probe was first changed to say which check failed and what it read: the status of LOOP_GET_STATUS64 after LOOP_CLR_FD, the flags, and whether the scan found another holder.
* [loopclr/trace.patch](loopclr/trace.patch) is a scratch kernel, not for the branch: it logs each open and last close of a loop node with the process, and at LOOP_CLR_FD the count of openers and whether the device is mounted.

## Results

| Run | Kernel | Probe | ext2 | vfat | krffs |
| --- | --- | --- | ---: | ---: | ---: |
| x86-64, 50 of each | the branch | the branch's checks, naming what they read | 6 failed | 1 failed | 8 failed |
| x86-64, 20 of ext2 and krffs | trace.patch | the branch's checks, naming what they read | 3 failed | | 5 failed |
| x86-64, 50 of each | the branch | 3be25d5a4 | 0 failed | 0 failed | 0 failed |
| i686, 50 of each | the branch | 3be25d5a4 | 0 failed | 0 failed | 0 failed |
| x86-64, 30 of each | trace.patch | 3be25d5a4, before two output helpers moved up the file | 0 failed | 0 failed | 0 failed |

* Every failure read status 0, flags 5 (LO_FLAGS_READ_ONLY and LO_FLAGS_AUTOCLEAR), and no other holder: the deferred detach with nobody seen holding the node.
* In all 8 failures of the traced run, LOOP_CLR_FD found 2 or 3 openers: the probe and one or two descriptors of `udev-worker`, pid 148. In 7 the worker had opened the node just before the probe's LOOP_SET_FD, while the device was detached, so for an event of its earlier attachment; in 1 it opened the node just after. It closed every descriptor 0 to 16 ms after the call, before the scan could find it. The count of openers in the log rose and fell by one with each open and close, and after the worker's closes it was the probe's one.
* With the fix, 38 of the last run's 90 calls were deferred, with 2 or 3 openers, and 52 detached at once; every row passed, so each deferred device went once the probe and the worker had closed it.
* The krffs row met the same race here, 8 times in 50, though it passed on the LENOVO in both runs.

## The fix

* The check that the scan still sees the holder cannot be made without a race: the kernel judges the openers at the call, and the holder may close at any moment after it. Linux's loop_clr_fd marks a device with other openers LO_FLAGS_AUTOCLEAR and leaves it bound until lo_release at the last close (`drivers/block/loop.c:1187-1189`, `1707-1715`), which is what Rach2's `loop_ioctl` does.
* A native run takes the detach at once or the deferral, closes the node, and requires the device gone once no other process holds it, with `attached_after_holders` as after the unmount. A count of openers that never fell to zero would leave the device attached there and fail the row.
* The QEMU test image has no udevd or mdev, and only a process's open of the node counts, so a QEMU run requires ENXIO after LOOP_CLR_FD: the probe as the sole opener detaches the device at once.
