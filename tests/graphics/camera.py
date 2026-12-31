#!/usr/bin/python3
"""Exercise V4L2 capture, camera discovery and unplug in the GNU guest."""

import contextlib
import errno
import fcntl
import glob
import json
import mmap
import os
from pathlib import Path
import re
import select
import struct
import subprocess
import sys
import tempfile
import time


CAPTURE = MMAP = 1
YUYV = (640, 480, b"YUYV")
MJPEG = (1280, 720, b"MJPG")
PRIORITY = 0x009A0903  # V4L2_CID_EXPOSURE_AUTO_PRIORITY, exposure_dynamic_framerate
BRIGHTNESS = 0x00980900  # V4L2_CID_BRIGHTNESS
# The EasyCamera's controls in a room of any light (see). At its default
# brightness of 50 the noise of an unlit picture is cut off at black.
SEEING = ((PRIORITY, 0), (BRIGHTNESS, 65))
BUFFER = struct.Struct("<5I4x2q6IQ3I4x")


def require(held, message):
    """Fail the row with the first condition that did not hold."""
    if not held:
        raise ValueError(message)


def ioctl(fd, number, layout, *values, direction=3):
    """Call a Linux x86-64 V4L2 ioctl and unpack the returned structure."""
    size = struct.calcsize(layout)
    data = bytearray(size)
    if values:
        struct.pack_into(layout, data, 0, *values)
    fcntl.ioctl(fd, direction << 30 | size << 16 | ord("V") << 8 | number, data)
    return struct.unpack(layout, data)


def find_camera(kind):
    """Find a capture node by QUERYCAP and its parent in sysfs."""
    while True:
        for name in sorted(glob.glob("/dev/video[0-9]*")):
            try:
                with open(name, "rb", buffering=0) as dev:
                    driver, card, _, _, caps, device_caps = ioctl(
                        dev, 0, "<16s32s32sIII12x", direction=2)
                node = Path("/sys/class/video4linux", Path(name).name).resolve(strict=True)
                parent = node.parent.parent
                driver, card = (s.rstrip(b"\0").decode() for s in (driver, card))
                if not (device_caps if caps & 0x80000000 else caps) & CAPTURE:
                    continue
                if kind == "vtest":
                    if (driver == "vtest" and card == (node / "name").read_text().strip()
                            and card and parent.is_relative_to("/sys/devices/platform")):
                        return name, parent
                    continue
                vid, pid = ("0bda", "579a") if kind == "lenovo" else ("1209", "0001")
                if driver == "uvcvideo" and card == "UVC Camera (%s:%s)" % (vid, pid) and (
                        parent / "bInterfaceClass").read_text().strip() == "0e":
                    if ((parent.parent / "idVendor").read_text().strip(),
                            (parent.parent / "idProduct").read_text().strip()) == (vid, pid):
                        return name, parent
            except OSError as error:
                if error.errno not in (errno.ENOENT, errno.EACCES, errno.ENODEV, errno.ENOTTY):
                    raise
        if kind == "lenovo":
            raise ValueError("the Lenovo EasyCamera capture node was not found")
        time.sleep(0.1)


def udev(name):
    """Wait for udev to classify the USB capture node and make its by-id link."""
    while True:
        info = subprocess.run(["udevadm", "info", "-q", "property", "-n", name],
                              text=True, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        if "ID_V4L_CAPABILITIES=:capture:" in info.stdout.splitlines():
            for link in sorted(Path("/dev/v4l/by-id").glob("*")):
                if link.is_symlink() and os.path.realpath(link) == name:
                    print("camera: udev: %s resolves to %s" % (link, name), flush=True)
                    return
        time.sleep(0.1)


def discards(parent):
    """Read the UVC driver's discarded-frame counter."""
    return int((parent / "uvc_discarded").read_text())


def sizes(log):
    """Return the bytes used of each `cap dqbuf:` line of v4l2-ctl's LOG."""
    with open(log, errors="replace") as f:
        text = f.read()
    return [int(m.group(1)) for m in re.finditer(r"cap dqbuf:.*?bytesused:\s*(\d+)", text)]


def exact(seq, values, bad):
    """Return why a capture is not exact, or None when it is.

    A capture is exact when every frame's counter decodes and rises with its
    V4L2 sequence, step for step, by one, or by two over the gap of the
    marked frame BAD and no other.
    """
    if None in values:
        return "frame %d carries no counter" % values.index(None)
    gaps = []
    for i in range(1, len(seq)):
        delta = (seq[i] - seq[i - 1]) & 0xffffffff
        step = (values[i] - values[i - 1]) & 0xffffffff
        if delta != step or delta not in (1, 2):
            return "counter or sequence jumps at frame %d: %d, %d" % (i, step, delta)
        if delta == 2:
            gaps.append((values[i - 1] + 1) & 0xffffffff)
    if gaps != ([] if bad is None else [bad]):
        return "unexpected missing frames: %s" % gaps
    return None


def lossy(seq, values, bad):
    """Require that a capture is what the driver makes of packets lost before it.

    QEMU's usb-redir drops isochronous packets without telling the guest
    when its queue of them passes 120 ms. A frame cut short by the loss is
    discarded, or, compressed, delivered short as Linux delivers it, and the
    sequence advances at each change of the payloads' FID bit that arrives,
    as Linux's does, so that frames lost whole may leave a smaller gap than
    their counters do. Since the camera's FID changes with each frame, the
    gap between two frames whose counters decode is still at least one, at
    most the counters' step, and of the step's parity. The marked frame BAD
    carries the error bit and is never delivered. A frame may lack its
    counter when the loss cut into its first rows.
    """
    require(all(b > a for a, b in zip(seq, seq[1:])), "V4L2 sequences do not rise")
    known = [(s, v) for s, v in zip(seq, values) if v is not None]
    require(len(known) >= 2, "fewer than two frames carry a counter")
    for (s0, v0), (s1, v1) in zip(known, known[1:]):
        delta, step = s1 - s0, v1 - v0
        require(1 <= delta <= step and (step - delta) % 2 == 0,
                "counter %d to %d, sequence %d to %d: not a loss before the driver"
                % (v0, v1, s0, s1))
    require(bad is None or bad not in values, "the marked frame %s was delivered" % bad)
    return known


def capture(name, mode, count, kind, bad=None, parent=None):
    """Capture through v4l2-ctl and judge each dequeued buffer and frame.

    With PARENT, the USB interface, the capture also judges the driver's
    discard count, which the marked frame BAD raises by one and nothing
    else may raise. Returns None for an exact capture, and the reason it is
    not exact for one that lossy() passes; a vtest capture must be exact.
    """
    import frames

    before = None if parent is None else discards(parent)
    want = 0 if bad is None else 1

    width, height, fourcc = mode
    fmt = "width=%d,height=%d,pixelformat=%s" % (width, height, fourcc.decode())
    with tempfile.TemporaryDirectory(prefix="rach2-camera.") as tmp:
        raw, log = Path(tmp, "frames"), Path(tmp, "v4l2.log")
        print("camera: capture: %d frames of %s" % (count, fmt), flush=True)
        with log.open("wb") as output:
            result = subprocess.run(
                ["v4l2-ctl", "-d", name, "--set-fmt-video=" + fmt, "--stream-mmap",
                 "--stream-count=%d" % count, "--stream-to=" + str(raw), "--verbose"],
                stdout=output, stderr=subprocess.STDOUT)
        print(log.read_text(errors="replace"), end="", flush=True)
        require(result.returncode == 0, "v4l2-ctl exited %d" % result.returncode)
        buffers = frames.buffers(log)
        require(len(buffers) == count and not any(error for _, error in buffers),
                "expected %d dequeues without error flags" % count)
        if kind == "vtest":
            picture = raw.read_bytes()
            size = width * height * 2
            require(len(picture) == size * count, "wrong size for vtest capture")
            # vtest(4): the first 32 pixels' luma, the low bit first.
            values = [sum(1 << bit for bit in range(32) if picture[i + 2 * bit] > 128)
                      for i in range(0, len(picture), size)]
        elif fourcc == b"YUYV":
            values, _ = frames.counters("yuyv", [width, height, raw])
        else:
            # Each buffer's own size, since a short frame has no JPEG end.
            data, lengths = raw.read_bytes(), sizes(log)
            require(len(lengths) == count and sum(lengths) == len(data),
                    "the MJPEG frames' sizes do not add up to the file")
            offsets = [sum(lengths[:i]) for i in range(count)]
            values = [frames.decode_jpeg(data[o:o + n]) for o, n in zip(offsets, lengths)]
        require(len(values) == count, "expected %d frames in the file" % count)
    seq = [number for number, _ in buffers]
    if kind == "vtest":
        require(values == seq, "vtest picture counters differ from their V4L2 sequences")
    why = exact(seq, values, bad)
    after = None if parent is None else discards(parent)
    if why is None and after is not None and after != before + want:
        why = "USB discard count went from %d to %d" % (before, after)
    if why is None:
        print("camera: capture: counters %d-%d, sequence %d-%d, gaps %s"
              % (values[0], values[-1], seq[0], seq[-1], [] if bad is None else [bad]),
              flush=True)
        return None
    require(kind == "usb", why)
    known = lossy(seq, values, bad)
    require(after is None or after >= before + want,
            "USB discard count went from %s to %s" % (before, after))
    print("camera: capture: lossy: %s; counters %d-%d, sequence %d-%d, %d frames without"
          " a counter" % (why, known[0][1], known[-1][1], seq[0], seq[-1],
                          values.count(None)), flush=True)
    return why


def pipewire(name):
    """Find the camera's source node in the desktop user's PipeWire graph."""
    os.environ["XDG_RUNTIME_DIR"] = "/run/user/1001"
    while True:
        result = subprocess.run(["pw-dump"], text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        if result.returncode == 0:
            for obj in json.loads(result.stdout):
                props = obj.get("info", {}).get("props", {})
                if (obj["type"] == "PipeWire:Interface:Node"
                        and props.get("media.class") == "Video/Source"
                        and props.get("api.v4l2.path") == name):
                    print("camera: pipewire: %s %s" % (name, props.get("node.name")), flush=True)
                    return
        time.sleep(0.1)


def configure(fd, mode, fps=None):
    """Set a capture format and allocate eight MMAP buffers."""
    width, height, fourcc = mode
    fmt = "<I4xII4s188x"
    requested = (CAPTURE, width, height, fourcc)
    require(ioctl(fd, 5, fmt, *requested) == requested, "capture format changed")
    if fps is not None:
        _, _, _, numerator, denominator = ioctl(fd, 22, "<5I184x", CAPTURE, 0, 0, 1, fps)
        require(numerator and abs(denominator / numerator - fps) < 0.01,
                "could not set the nominal %d fps camera mode" % fps)
    count, *_ = ioctl(fd, 8, "<4IB3x", 8, CAPTURE, MMAP, 0, 0)
    require(count >= 3, "too few capture buffers")
    return count


def buffer(fd, number, index=0):
    """Query, queue or dequeue one single-plane MMAP buffer."""
    return ioctl(fd, number, BUFFER.format, index, CAPTURE, 0, 0, 0,
                 0, 0, 0, 0, 0, 0, 0, MMAP, 0, 0, 0, 0)


def stream_on(fd, count):
    """Queue every buffer and start capture."""
    for index in range(count):
        buffer(fd, 15, index)
    ioctl(fd, 18, "<i", CAPTURE, direction=1)


def expect_gone(call):
    """Require ENODEV from a call that reaches the unplugged camera."""
    try:
        call()
    except OSError as error:
        if error.errno == errno.ENODEV:
            return
        raise
    raise ValueError("ioctl succeeded after unplug")


def unplug(name):
    """Keep two populated buffers and a control ioctl live across unplug."""
    from frames import decode_yuyv

    with contextlib.ExitStack() as stack:
        dev = stack.enter_context(open(name, "r+b", buffering=0))
        fd = dev.fileno()
        count = configure(fd, YUYV)
        first, second = (buffer(fd, 9, index) for index in (0, 1))
        _, _, _, _, dma = ioctl(fd, 16, "<4Ii44x", CAPTURE, 1, 0, os.O_CLOEXEC, -1)
        stack.callback(os.close, dma)
        mapped = stack.enter_context(mmap.mmap(fd, first[14], mmap.MAP_SHARED,
                                              mmap.PROT_READ | mmap.PROT_WRITE,
                                              offset=first[13]))
        stream_on(fd, count)
        pending = {0, 1}
        while pending:
            index, _, used, flags, *_ = buffer(fd, 17)
            require(used == 640 * 480 * 2 and not flags & 0x40, "bad buffer before unplug")
            if index in pending:
                pending.remove(index)
            else:
                buffer(fd, 15, index)
        width, height, _ = YUYV
        size = width * height * 2
        with mmap.mmap(dma, second[14], mmap.MAP_SHARED, mmap.PROT_READ) as exported:
            pictures = [mapped[:size], exported[:size]]
        require(all(decode_yuyv(picture, 640, 480) is not None for picture in pictures),
                "test buffers do not contain captured frames")
        print("camera: unplug: buffers ready", flush=True)
        expect_gone(lambda: ioctl(fd, 28, "<Ii", 0x00980900, 12))
        expect_gone(lambda: buffer(fd, 17))
        poller = select.poll()
        poller.register(fd, select.POLLIN)
        events = poller.poll(0)
        require(events and events[0][1] & (select.POLLERR | select.POLLHUP),
                "poll did not report the disconnected stream")
        dev.close()
        require(mapped[:size] == pictures[0], "the retained mapping changed")
        with mmap.mmap(dma, second[14], mmap.MAP_SHARED, mmap.PROT_READ) as exported:
            require(exported[:size] == pictures[1], "the retained DMA-BUF changed")
        print("camera: unplug: both ioctls returned ENODEV and both buffers survived", flush=True)


def see(name, kept):
    """Have the Lenovo's camera NAME send a picture that changes with each
    frame however dark its room is, and keep its controls as found in the
    file KEPT, for put_back.

    With Auto-Exposure Priority the camera sends plain black once there is
    almost no light; without it the sensor's noise, which SEEING's
    brightness lifts off black, is in every frame.
    """
    with open(name, "r+b", buffering=0) as dev:
        found = [ioctl(dev.fileno(), 27, "<Ii", control, 0) for control, _ in SEEING]
        Path(kept).write_text(json.dumps([name, found]))
        for control, value in SEEING:
            ioctl(dev.fileno(), 28, "<Ii", control, value)
    print("camera: controls: %s as found, %s for the run" %
          ([value for _, value in found], [value for _, value in SEEING]), flush=True)


def put_back(kept):
    """Give the camera the controls that see kept in the file KEPT."""
    name, found = json.loads(Path(kept).read_text())
    with open(name, "r+b", buffering=0) as dev:
        for control, value in found:
            ioctl(dev.fileno(), 28, "<Ii", control, value)


def lenovo(name, parent):
    """Measure 300 EasyCamera frames from their V4L2 timestamps.

    Auto-Exposure Priority is held at 0 for the stream and put back after,
    since with it the camera lengthens its exposure in dim light and lowers
    its rate, which would measure the room and not the driver.
    """
    before = discards(parent)
    with open(name, "r+b", buffering=0) as dev:
        fd = dev.fileno()
        _, dynamic = ioctl(fd, 27, "<Ii", PRIORITY, 0)
        ioctl(fd, 28, "<Ii", PRIORITY, 0)
        seq, stamps = [], []
        try:
            stream_on(fd, configure(fd, MJPEG, fps=30))
            try:
                for _ in range(300):
                    index, _, used, flags, _, sec, usec, *rest = buffer(fd, 17)
                    require(used > 0 and not flags & 0x40, "empty or errored EasyCamera buffer")
                    seq.append(rest[4])
                    stamps.append(sec * 1000000 + usec)
                    buffer(fd, 15, index)
            finally:
                ioctl(fd, 19, "<i", CAPTURE, direction=1)
        finally:
            ioctl(fd, 28, "<Ii", PRIORITY, dynamic)
    after = discards(parent)
    require(all(b == a + 1 for a, b in zip(seq, seq[1:])), "EasyCamera sequence gap")
    require(all(b > a for a, b in zip(stamps, stamps[1:])), "nonmonotonic camera timestamps")
    elapsed = (stamps[-1] - stamps[0]) / 1000000
    rate = 299 / elapsed
    print("camera: lenovo: 1280x720 MJPG, 300 frames, sequence %d-%d, %.6f s, %.3f fps,"
          " discards %d-%d, dynamic framerate %d held at 0"
          % (seq[0], seq[-1], elapsed, rate, before, after, dynamic), flush=True)
    require(before == after, "EasyCamera discarded frames")
    require(abs(rate - 29.999) <= 0.05 * 29.999, "rate outside 5%% of Debian: %.3f" % rate)


def main(row):
    """Run one row and print its success marker.

    The suite's rows run as the GNU guest's desktop user, uid 1001, whose
    PipeWire `pipewire` reads; `lenovo` runs as any account but root, which
    native/camera.sh makes for its run.
    """
    if row == "lenovo":
        require(os.getuid() != 0, "expected an account other than root")
    else:
        require(os.getuid() == 1001, "expected the desktop user (uid 1001)")
    kind = row if row in ("vtest", "lenovo") else "usb"
    name, parent = find_camera(kind)
    print("camera: device: %s under %s" % (name, parent), flush=True)
    if row == "usb-bad":
        udev(name)
        require(discards(parent) == 0, "initial USB discard count is nonzero")
        capture(name, YUYV, 30, kind, bad=10, parent=parent)
    elif row in ("usb-yuyv", "usb-mjpeg"):
        require(discards(parent) >= 1, "USB discard count was reset")
        capture(name, YUYV if row == "usb-yuyv" else MJPEG, 120, kind, parent=parent)
    elif row == "pipewire":
        pipewire(name)
    elif row == "vtest":
        capture(name, YUYV, 120, kind)
    elif row == "unplug":
        udev(name)
        unplug(name)
    elif row == "lenovo":
        lenovo(name, parent)
    else:
        raise ValueError("unknown row " + row)
    print("camera: result: " + row, flush=True)


if __name__ == "__main__":
    try:
        main(sys.argv[1])
    except (OSError, ValueError) as error:
        sys.exit("camera: %s" % error)
