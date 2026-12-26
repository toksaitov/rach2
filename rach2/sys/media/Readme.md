# `media/`: video capture

The media stack gives a camera to programs as Linux's V4L2 capture device, the node `/dev/videoN` of char major 81, so that `v4l2-ctl`, PipeWire, a browser or Zoom reads it as on Linux. `v4l2.c` is the core: it owns the nodes, serves the ioctls and keeps the queue of buffers that a driver fills. `uvc.c` is the driver for USB Video Class cameras, the kind a laptop's lid and most USB webcams hold, over the class drivers' calls of the [USB stack](../usb/Readme.md). `vtest.c` is a camera that needs no hardware, for tests.

## Interfaces

Programs use the nodes as [video4linux(4)](../../../man/man4/video4linux.4) describes them: Linux's structures and ioctl numbers, which `videodev2.h` holds as Linux 6.12 lays them out on each architecture; buffers of `V4L2_MEMORY_MMAP`, mapped with `mmap` and exported as dma-bufs with `VIDIOC_EXPBUF` ([`dmabuf/`](../dmabuf/Readme.md)); `poll`, and a blocking or nonblocking `VIDIOC_DQBUF`. Each node has a directory in the `video4linux` class of `/sys` below its device, with `name`, `index` and `dev`, and add and remove uevents with `MAJOR`, `MINOR` and `DEVNAME`. The kernel makes the node root:root, mode 0600; the GNU image's udev gives it group `video` and mode 0660, classifies it with `v4l_id` and links it under `/dev/v4l`.

A USB camera is [uvc(4)](../../../man/man4/uvc.4): its formats, its controls, its card name, and `uvc_discarded`, the count of frames the driver discarded, in the directory of its VideoControl interface. The test camera is [vtest(4)](../../../man/man4/vtest.4), made by a boot with `rach2.vtest=1`, with the file `connected` in `/sys/devices/platform/vtest.0` that unplugs it and plugs it in again.

A driver feeds the core through `v4l2.h`:

* `v4l2_register(ops, priv, name, bus_info, parent, key)` makes a device with the lowest free minor and one reference, the driver's. `parent(key)` returns the sysfs directory the node goes below, a USB interface's or a platform device's; kvideod calls it when it publishes the node, not at registration, since a USB device present at boot is attached before kinputd shows it in `/sys`, once the class drivers have waited a second for it. It does not sleep, so a USB driver calls it from the pump.
* `struct v4l2_dev_ops` are the questions only the driver answers: `querycap`, `enum_fmt`, `try_fmt`, `s_fmt`, `enum_framesizes`, `enum_frameintervals`, `g_parm`, `s_parm`, `queryctrl`, `g_ctrl`, `s_ctrl`, `stream_on` and `stream_off`. The optional `check_menu` checks an index against the items the device offers. These operations run in process context, one at a time for a device. An operation that races with `v4l2_disconnect` checks for removal. The optional `release` frees the driver's private record when the last device reference goes, and may run in the pump.
* `v4l2_buffer_next(dev)` takes the oldest queued buffer, with its kernel address and its capacity, or NULL; `v4l2_buffer_done(dev, kbuf, bytesused, sequence, timestamp_ns, error)` hands it to the program. Both may be called with interrupts off. A driver with a frame and no buffer drops the frame and still advances its sequence.
* `v4l2_queue_error(dev)` marks the active stream failed and wakes `VIDIOC_DQBUF` and `poll`. Queueing and dequeueing return EIO, and poll reports POLLERR, until the stream is stopped.
* `v4l2_disconnect(dev)` marks the device gone, and `v4l2_put(dev)` drops the driver's reference.

`kernel.c` calls `v4l2_start` as the first process starts, which starts the worker that publishes the nodes, and `vtest_init` at boot. The USB core offers a camera to `uvc_class_driver` through the table in [`usb/drivers.c`](../usb/drivers.c).

The stack logs under `v4l2`, `uvc` and `vtest`: `v4l2: registered: videoN: NAME` and `v4l2: removed: videoN` for each node, and `uvc: found UVC M.N device NAME, K formats, isochronous` or `bulk` for each camera taken.

## Design

| File | What it does |
| --- | --- |
| `videodev2.h` | Linux's V4L2 structures, constants and ioctl numbers, for the ioctls the core serves |
| `v4l2.h`, `v4l2.c` | The nodes, the ioctls, the buffer queue, `mmap`, `poll`, the export of a buffer, and kvideod, which publishes the nodes |
| `uvc.h`, `uvc.c` | The USB Video Class driver and the class's numbers |
| `vtest.c` | The test camera |

### The core

A device, `struct v4l2_dev`, is counted by its driver, by the table of minors and by each open file, and its memory goes with the last of them. One spinlock, `v4l2_lock`, taken with interrupts off, guards the table, each device's references, its `gone` mark, its stream state, its buffers and their owner, since a USB driver takes and hands back buffers from the pump on any processor. The ioctls, `mmap`, open and close of one device run one at a time under the device's sleeping lock, which `VIDIOC_DQBUF` lets go while it sleeps. A driver's operation is called with that lock held and the spinlock free, so it may sleep, as the camera driver does on a control request. `poll` and a fault on a mapped buffer take the spinlock alone or no lock.

The core answers what it can without the driver: `VIDIOC_QUERYCAP`'s card, bus, version and capabilities, the one input, the priority of each file, `VIDIOC_G_FMT` from the last format the driver set, and the extended control ioctls and `VIDIOC_QUERYMENU`, which it builds from the driver's `queryctrl`, `g_ctrl` and `s_ctrl`. A numeric control's value is clamped to its range and rounded to its step before the driver sees it. A menu item the device lacks is rejected in enumeration and before any control is applied in a batch. On x86-64 `dispatch_compat` translates the i386 arguments that differ and uses the same capture operations as the native path. Both kernels take i386 buffer requests with either width of `time_t`.

### The queue

A queue has at most 32 buffers (`V4L2_BUFFERS_MAX`), each the format's image size rounded up to a page, and belongs to the file that made it until that file frees it or closes. A call that finds no memory for all the buffers it was asked for frees those it made and runs again once reclaim has had a turn (`v4l2_ioctl`, by `mem_ask_again`), for four seconds at most; its last run keeps the buffers there is memory for, and the program reads their number in `count`, as on Linux. A buffer is the program's, queued, being filled by the driver, or done: `VIDIOC_QBUF` queues it, `v4l2_buffer_next` gives the driver the one queued longest, `v4l2_buffer_done` marks it done and wakes the sleepers of `VIDIOC_DQBUF` and `poll`, and `VIDIOC_DQBUF` gives the program the one done longest. The driver's `stream_on` is called once the stream is on and a buffer is queued, as Linux's videobuf2 starts a stream at its first queued buffer; when it fails the stream is off again, and the sleepers of `VIDIOC_DQBUF` and `poll` are woken to see it. One that fails for want of memory at `VIDIOC_STREAMON` or at the `VIDIOC_QBUF` that starts the stream leaves the call as if it had not been made, its buffer the program's again, so that it waits and runs again in the same way. `VIDIOC_STREAMOFF` calls `stream_off` and then gives every buffer back to the program.

A buffer's pages are an object of their own, `struct v4l2_pages`, counted by the queue while the buffer exists, by each mapping, by each exported dma-buf and by the driver while it fills the buffer. They are freed at the last of these, so a mapping or a dma-buf outlives the stream, the queue, the file and the device, and a compositor that imported a frame keeps it.

### Publishing and removal

`v4l2_register` and `v4l2_disconnect` may run in a pass of the USB thread, which must not sleep, as what makes a part of `/sys` or `/dev` may, so they only count a change and wake kvideod. That thread alone, with no lock of the cameras held, makes a node: its directory below the parent, or below `/sys/devices/virtual` for a device with none, its links in `/sys/class/video4linux` and `/sys/dev/char`, its node in `/dev`, and its add uevent; and withdraws it, with a remove uevent, before the minor is free for another device. The withdrawal waits for the opens and the reads of attributes under way. The parent, a USB interface that kinputd takes away, may go at any moment, so both uevents are sent by the path and the variables kept in the device.

`v4l2_disconnect` never sleeps. It marks the device gone, returns the queued and filling buffers with `V4L2_BUF_FLAG_ERROR` and wakes every sleeper. From then on each call on an open file fails with `ENODEV`, `poll` gives `POLLERR` and `POLLHUP`, and later ioctls are refused before dispatch. A buffer the driver still holds stays valid until the driver hands it back or the device's memory goes.

### The USB camera

`uvc_match` takes a function with a VideoControl interface, class 14, subclass 1, and `uvc_attach`, in the pump, reads the class-specific descriptors the USB core kept raw: the VideoControl header for the version, the camera terminal and the processing unit for their controls, and, for the formats, the first VideoStreaming interface that has an input header and a format the driver offers. It offers YUYV, NV12 and MJPEG with the frame sizes and intervals of their descriptors, and registers the video device below the VideoControl interface.

`VIDIOC_STREAMON` runs in process context and sleeps on the camera. It sends the probe with the chosen format, frame and interval, and reads back what the camera makes of it. A different format or frame index fails with EIO before commit, since the queue has already sized its buffers. The driver commits the agreed mode with Linux's fixups of the answer: an uncompressed format, or a camera that names no frame size, takes the frame descriptor's, and an isochronous camera that sets the high 16 bits of its payload size has them cleared. The probe is 26 bytes for UVC 1.0, 34 for 1.1 and 48 for 1.5. A camera with more than one alternate setting streams isochronously: the driver puts the streaming interface on the setting with the fewest bytes a service interval that still carry the committed payload (`usb_core_set_interface_wait`) and keeps eight transfers of up to 32 packets in flight. A camera with one setting streams on its bulk endpoint with two transfers. The transfers' buffers are taken before the change of setting, and the transfers are given to the controller after the last sleep, in one hold of the camera's lock, once the camera is seen not to have gone. When the controller takes none of them the stream is off again, on setting zero: with `ENOMEM` when it had no memory for them, by which `VIDIOC_STREAMON` waits and runs again, and with `EIO` otherwise.

Each transfer that completes is read in the pump and given back to the controller. A payload begins with a header whose FID bit toggles at each frame: a change of FID ends the frame being filled and advances the sequence, whether or not a buffer takes the new frame, so a frame lost shows as a gap. EOF ends a frame too. The monotonic timestamp is sampled when the driver detects the end. A buffer not yet in a frame waits for a change of FID, so every buffer starts with a frame's first payload. A frame is discarded, its buffer kept for the next, when a payload has the error bit, a packet was lost, the frame passed its buffer's end, or an uncompressed frame has another size than the committed one, as Linux's `uvc_video_validate_buffer` judges; `uvc_discarded` counts these. Where Linux advances the sequence before it ends the old frame, and so on a camera that sends no EOF counts the change twice, the driver ends the old frame first. A bulk payload spans transfers: its header is in the first, and it ends with a short transfer or at the committed payload size.

A stalled or failed transfer, or a refused resubmission, stops capture and marks the queue failed. Outstanding transfers keep their memory until they come back.

`VIDIOC_STREAMOFF` puts the interface back on setting zero, which cancels the transfers in flight; a bulk camera is also sent `CLEAR_FEATURE(ENDPOINT_HALT)` on its endpoint. Each stream gives its transfers a generation of their own, so a transfer of the last stream that comes back late is told from the new one's, and a new stream waits (`EBUSY`) until the old one's transfers have come back.

A control's range is read from the camera at its first use: `GET_INFO`, then the minimum, maximum, resolution and default, except for Auto-Exposure Priority, which UVC makes answer only `GET_CUR`, `GET_INFO` and `SET_CUR`, and which is a boolean whose default is 0, as Linux reports it. The Auto Exposure menu uses the supported modes from GET_RES. A control that does not answer is not offered, as Linux drops one whose `GET_INFO` fails. Each `VIDIOC_G_CTRL` and `VIDIOC_S_CTRL` is one request to the camera.

The camera's record is shared by the USB thread's passes and the V4L2 calls. A mutex in it, `lock`, keeps them apart: it guards the USB function, the `gone` mark, the stream with its transfers, and the frame being filled. A pass holds it for each of the core's calls into the driver, and a V4L2 call only for the pieces between its waits, so a pass never waits for the camera to answer. A V4L2 call that waits for the camera takes a hold of the USB function first (`usb_core_function_get`), as a Linux driver does with `usb_get_intf`, and waits with the lock let go. The order is the V4L2 device's lock, the camera's, then the spinlocks of the USB core, the controller and the V4L2 core. The V4L2 device owns the record. On removal the USB core calls `gone`, which calls `v4l2_disconnect`, and after the last transfer has come back `detach`, which frees the transfers and drops the USB function's video device reference. An open file keeps the camera record until it closes. A call that was asleep on the camera returns `ENODEV`.

### The test camera

`vtest` registers one device below `/sys/devices/platform/vtest.0`. Its thread, kvtestd, started at the first stream, fills a queued buffer every 33.3 ms with a YUYV 640x480 pattern whose first 32 pixels carry the frame's sequence, the low bit first, and drops the frame when no buffer is queued. Writing 0 to `connected` disconnects it as a USB camera's removal does, and 1 registers it again, so the core's removal path is tested without USB.

## Limits

| Limit | Value | Defined as |
| --- | --- | --- |
| Video devices | 64 | `V4L2_DEVICES_MAX`, `v4l2.c` |
| Buffers of a queue | 32 | `V4L2_BUFFERS_MAX`, `v4l2.c` |
| Controls in one extended control call | 1024 | `V4L2_CTRLS_MAX`, `v4l2.c` |
| USB cameras | 16 | `UVC_SLOTS`, `uvc.c` |
| A stream's transfers in flight | 8 isochronous, 2 bulk | `UVC_ISO_TRANSFERS`, `UVC_BULK_TRANSFERS`, `uvc.c` |

* The devices are single-planar capture devices. There is no output, overlay, radio or codec device, and no media controller (`/dev/media0`), which libcamera needs.
* Buffers are `V4L2_MEMORY_MMAP` alone: `V4L2_MEMORY_USERPTR`, the import of a dma-buf as a buffer and `read` are not served.
* The camera driver takes a camera whose interfaces an interface association joins, and streams from its first VideoStreaming interface. It offers no frame-based format, H.264 among them, and serves no still capture, status endpoint, payload clock or extension unit's control.
* A camera's card name is `UVC Camera (VVVV:PPPP)`, where Linux gives its product string.
* A bulk camera streams with two transfers in flight, where Linux keeps five.

## Tests

`tests/run host` runs `uvc_hosttest.c` under AddressSanitizer and UndefinedBehaviorSanitizer: the driver over models of the USB core, the V4L2 core and a camera, with the recorded configurations of the Lenovo EasyCamera and of the suites' emulated camera; [`tests/host/Readme.md`](../../../tests/host/Readme.md) lists its rows. The USB side's rows, isochronous transfers and the change of setting among them, are in [`usb/Readme.md`](../usb/Readme.md#tests).

`tests/run dmabuf` runs `v4l2probe` ([`tests/v4l2probe.c`](../../../tests/v4l2probe.c)) on both architectures and under the ia32 profile in a boot with `rach2.vtest=1`: the core's ioctls, 120 frames with no gap, a buffer exported to a DRM card, `VIDIOC_STREAMOFF` and close while streaming, and an unplug with one buffer mapped and another exported.

`tests/run camera`, on x86-64 with the GNU root, runs the cases of [`tests/cases/machine.camera.json`](../../../tests/cases/machine.camera.json), which [`camera_scenario.c`](../../../tests/cases/machine/camera_scenario.c) drives and [`camera.py`](../../../tests/graphics/camera.py) checks in the guest as the desktop user:

* `machine.camera.usb`: the emulated camera of [`tests/fixtures/uvcredir/`](../../../tests/fixtures/uvcredir/Readme.md), attached through QMP behind `qemu-xhci`, found by its driver and card names and its USB parent in `/sys`, with udev's capture capability and its link in `/dev/v4l/by-id`. Its first stream holds one frame the camera marks bad, which leaves one gap in the sequence and a discard count of 1; then `v4l2-ctl` takes 120 frames of YUYV 640x480 and 120 of MJPEG 1280x720, each frame's drawn counter read back and consecutive with its sequence, the discard count unchanged, while the camera's log shows the alternate setting chosen and left for each stream. A capture during which QEMU's `usb-redir` reported dropped packets, as it does on a loaded host under TCG, is judged instead by what Linux's numbering keeps across such a loss: frames in order, the sequence's step between two frames whose counters decode at least one, at most the counters' step and of its parity, the marked frame discarded and no discard undone. WirePlumber then lists the camera as a video source.
* `machine.camera.vtest`: the test camera, found by its names and its platform parent, 120 frames whose drawn counters equal their sequences.
* `machine.camera.unplug`: the emulated camera unplugged while one buffer is mapped, another exported and `VIDIOC_S_CTRL` waits on a request the camera holds. The ioctl and the next `VIDIOC_DQBUF` fail with `ENODEV`, `poll` reports the loss, and both buffers still hold their frames after the file is closed.

Each case fails on a fault in the kernel's log. The emulated camera is proven under Linux's `uvcvideo` first, as its Readme says, before the kernel's driver is judged against it.
