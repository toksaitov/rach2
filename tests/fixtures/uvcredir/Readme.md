# The emulated USB camera

QEMU 10.2 has no emulated camera, so the camera suite's USB camera is this one: `uvcredir.py`, a usbredir server that presents a high-speed UVC 1.1 camera to QEMU's `usb-redir` device on `qemu-xhci`. It offers YUYV 640x480 and MJPEG 1280x720 at 30 frames a second over an isochronous endpoint, or with `-b` over a bulk one, and each frame carries its counter, which `frames.py` draws and reads back. On request it sends a frame with the UVC error bit, holds control requests and unplugs. `linux.sh` proves it under Linux's `uvcvideo` in the Debian reference guest before Rach2's driver is judged against it.

## Use

Start the server on a Unix socket, then QEMU with the device connected to it:

    python3 uvcredir.py -e 10 /tmp/camera.sock &
    qemu-system-x86_64 ... -device qemu-xhci,id=xhci \
        -chardev socket,id=cam,path=/tmp/camera.sock -device usb-redir,chardev=cam,bus=xhci.0

QMP attaches the same camera to a running machine with `chardev-add` of a socket backend at the path and `device_add` of `usb-redir` naming it, and `device_del` detaches it. The server takes one connection and exits when it closes. Its options:

* `-b`: stream over a bulk endpoint, with alternate setting 0 alone, instead of the isochronous one;
* `-e COUNTER`: send the frame of COUNTER with the error bit;
* `-v`: report each frame sent.

Standard input takes commands, one a line: `bad` gives the next frame the error bit; `hold` leaves every later VideoControl request, the processing unit's controls among them, unanswered until the unplug, so that a control ioctl waits on its transfer; `unplug` sends usbredir's device disconnect, which QEMU passes to the guest as an unplug, and `plug` connects the device again; `quit` ends. The server prints its events on standard output as `uvcredir: EVENT: DETAIL`, flushed at once, so a scenario can wait for them: `listening`, `connected`, `plugged`, `configured`, `commit`, `alternate setting`, `stream on`, `bad frame`, `stream off` with the first and last counters sent, `control`, `held`, `unplugged` and at the end `result: closed` with the frames sent and any isochronous packets dropped because QEMU did not read them.

`frames.py` makes and reads the frames:

    frames.py yuyv 640 480 7 > f.yuyv
    frames.py mjpeg 1280 720 7 > f.jpg
    frames.py decode yuyv 640 480 capture.raw
    frames.py decode mjpeg capture.raw
    frames.py stream -b 10 yuyv 640 480 capture.raw v4l2-ctl.log

`decode` prints each frame's index and counter, or `invalid`, from a file of frames as `v4l2-ctl --stream-to` writes them. `stream` judges a capture against `v4l2-ctl --verbose`'s output, whose `cap dqbuf:` lines give each buffer's sequence number: it passes when every counter decodes and the counters and sequence numbers rise by one; with `-b COUNTER`, when the frame of COUNTER is the one exception, missing with one gap in both or delivered flagged as an error.

`linux.sh OUT`, run on a machine with the reference guest prepared ([debian-ref](../../graphics/Readme.md)), starts the server with `-e 10`, boots the guest with `debian-ref.sh run -u`, and runs `linux-guest.sh` there, which installs `v4l-utils` for that boot, finds the camera's capture node by its card name, sets and reads brightness, and takes 30 frames of YUYV, which hold the bad frame, then 120 of YUYV and 120 of MJPEG, each judged by `frames.py stream`. `linux.sh -b OUT` does the same over the bulk endpoint. OUT keeps the server's log, the guest's output and the guest machine's record.

## Results

`linux.sh` and `linux.sh -b` on the testing PC on 2026-12-08, in the Debian 13 guest with Linux 6.12.115 under KVM, 2 CPUs and 2 GiB, with QEMU 10.2.1: `uvcvideo` binds the camera as `Found UVC 1.10 device Rach2 uvcredir camera (1209:0001)`, with the card name `Rach2 uvcredir camera`, both formats at 30 fps and both controls, and brightness set to 12 reads back 12. In each mode the stream with the bad frame took 30 buffers, sequence 0 to 30 with 10 missing and counters 0 to 30 with 10 missing, since uvcvideo drops a frame with the error bit and still counts it; the 120 frames of YUYV and the 120 of MJPEG each decoded with counters and sequence numbers rising by one, and the server dropped no packet.

On the isochronous endpoint each stream off shows in the server's log as a stop of the isochronous stream, a second start of a few frames that the guest no longer takes, and then alternate setting 0; the frames sent in it raise the counter, so a stream's first counter is not the last one's next.

## Interfaces

The device is `1209:0001`, pid.codes' test product, named `Rach2 uvcredir camera`, high speed, class 0xEF with an interface association of one VideoControl interface (0) and one VideoStreaming interface (1). VideoControl has a camera terminal (1), a processing unit (2) with brightness, -64 to 64, default 0, and contrast, 0 to 100, default 50, and a streaming output terminal (3); it has no interrupt endpoint. VideoStreaming has the input header, format 1, uncompressed YUY2, with one frame of 640x480, and format 2, MJPEG, with one frame of 1280x720, each at the one interval of 333,333 in 100 ns units. Its isochronous endpoint 0x81 has alternate settings 1, 2 and 3 of 1024, 2x1024 and 3x1024 bytes a microframe at an interval of one microframe; probe and commit give YUYV a payload of 3072 bytes and MJPEG one of 1024, so a driver picks setting 3 and setting 1. With `-b`, endpoint 0x81 is bulk, 512 bytes a packet, in setting 0, with a payload of 16,384 bytes.

Each payload has a 2-byte header, `bHeaderLength` 2 and `bmHeaderInfo` with EOH, the frame's FID, EOF on its last payload and ERR on every payload of a bad frame. On the isochronous endpoint the server sends 8,000 packets a second by its clock from the stream's start, the frame's payloads first and then header-only packets, and starts a frame every 1/30 s; a YUYV frame takes 201 of the 266 or 267 packets of its slot. In bulk it answers each read with the next payload of the current frame and holds a read until the next frame is due.

The counter starts at 0 when the server starts and rises by one with every frame sent, across streams, the bad frame's included. A frame shows it in its top left corner in blocks of 16 by 16 pixels: in the first row of blocks, a white and a black block, then the counter's 32 bits from the most significant, white for 1; in the second row, the complement of the first. Black is luma 16 and white 235. The rest of the picture is a background of flat blocks of the same size, in diagonal bands of grey that go from black to white and back over 64 blocks and move one block to the right with each frame, so that a program which shows only part of the picture still shows it change: Zoom fills a 16:9 tile from the 640x480 mode and crops away its top 60 lines, the counter's among them. Chroma is neutral throughout. The MJPEG frame is a baseline 4:2:0 JPEG with a quantizer of 1 and a restart interval of one row of MCUs, so a flat block decodes to its level exactly, by libjpeg and FFmpeg as by `frames.py`, whose decoder reads the DC coefficients of any baseline JPEG and judges a block by its mean.

## Sources and license

The usbredir protocol is from usbredir's `usbredirproto.h` and its protocol description, the descriptors and requests from the USB Device Class Definition for Video Devices 1.1, the JPEG coding from ITU-T T.81, whose Annex K gives the DC table. The code is Rach2's.

## Design

The server is the usbredir host's side, which usbredirhost plays for a real device. After the hellos, whose headers are 12 bytes, both sides use 16-byte headers, since both have 64-bit ids; QEMU's xHCI refuses a device whose host lacks 64-bit ids, 32-bit bulk lengths or endpoint packet sizes. It sends the interface and endpoint information and the connection, answers control packets with the descriptors and the class requests, and sends the endpoint information again after each change of configuration or alternate setting, before its status, so that QEMU knows the isochronous endpoint before the guest uses it.

QEMU buffers isochronous IN packets per endpoint: it waits for 60 ms of them, 480 at a high-speed interval of 1, before handing the guest any, gives the guest an empty packet when it runs out, and when it holds more than 960 drops what arrives until it holds 480 again, telling the guest nothing. At debug level 4 its `usb-redir` device writes `bufpq overflow, dropping packets` to QEMU's standard error at each such drop. Its xHCI hands the guest at most one packet a microframe of QEMU's clock and does not make up a microframe in which the guest's ring was empty or its timer fired more than four microframes late. The server's pace is the host's clock, which QEMU's follows without `-icount`, so the buffer stays near its target while the guest keeps up; a server that ran ahead, or a guest and QEMU that fell 60 ms behind in all, lose packets and so frames.

## Limits

* One format resolution each and one frame interval.
* No status interrupt endpoint, still image capture or UVC 1.5 controls.
* The isochronous pace is the host's clock; a guest under TCG that takes packets slower than real time, as on a loaded host, loses frames, which the camera suite tells from its driver's by QEMU's report of each drop.

## Tests

`linux.sh` proves the camera under Linux, with the bad frame's gap, and `linux.sh -b` its bulk endpoint; each takes about two minutes on the testing PC, most of them the guest's boot and `apt-get`. The camera suite's cases use the camera against Rach2.
