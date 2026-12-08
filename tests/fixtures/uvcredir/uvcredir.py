#!/usr/bin/env python3
"""uvcredir: a UVC 1.1 camera served over the usbredir protocol, for QEMU's
usb-redir device.

    uvcredir.py [-b] [-e COUNTER] [-v] SOCKET

It listens on the Unix socket SOCKET, takes one connection, plays the
usbredir host's side of it for one high-speed camera and exits when the
connection closes. QEMU connects with

    -chardev socket,id=cam,path=SOCKET -device usb-redir,chardev=cam

The camera offers YUYV 640x480 and MJPEG 1280x720 at 30 frames a second,
each frame carrying its counter as frames.py draws it, over an isochronous
endpoint with three alternate settings of 1024, 2048 and 3072 bytes a
microframe, or with -b over a bulk endpoint. Its processing unit has
brightness and contrast. The counter starts at 0 and rises by one with each
frame sent, across streams; with -e, the frame of COUNTER carries the error
bit.

Commands, one a line on standard input: `bad` gives the next frame the error
bit; `hold` leaves every later VideoControl request unanswered, until the
unplug; `unplug` disconnects the device, and `plug` connects it again;
`quit` ends. Events go to standard output as `uvcredir: EVENT: DETAIL`,
with each frame sent under -v.
"""
import argparse
import os
import selectors
import signal
import socket
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import frames  # noqa: E402

# usbredirproto.h: message types.
HELLO, DEVICE_CONNECT, DEVICE_DISCONNECT, RESET = 0, 1, 2, 3
INTERFACE_INFO, EP_INFO = 4, 5
SET_CONFIGURATION, GET_CONFIGURATION, CONFIGURATION_STATUS = 6, 7, 8
SET_ALT_SETTING, GET_ALT_SETTING, ALT_SETTING_STATUS = 9, 10, 11
START_ISO_STREAM, STOP_ISO_STREAM, ISO_STREAM_STATUS = 12, 13, 14
START_INTERRUPT_RECEIVING, STOP_INTERRUPT_RECEIVING = 15, 16
INTERRUPT_RECEIVING_STATUS = 17
ALLOC_BULK_STREAMS, FREE_BULK_STREAMS, BULK_STREAMS_STATUS = 18, 19, 20
CANCEL_DATA_PACKET, FILTER_REJECT, FILTER_FILTER = 21, 22, 23
DEVICE_DISCONNECT_ACK = 24
START_BULK_RECEIVING, STOP_BULK_RECEIVING, BULK_RECEIVING_STATUS = 25, 26, 27
CONTROL_PACKET, BULK_PACKET, ISO_PACKET, INTERRUPT_PACKET = 100, 101, 102, 103

# usbredirproto.h: statuses, endpoint types and speeds.
SUCCESS, CANCELLED, INVAL, IOERROR, STALL = 0, 1, 2, 3, 4
TYPE_CONTROL, TYPE_ISO, TYPE_BULK, TYPE_INTERRUPT, TYPE_INVALID = 0, 1, 2, 3, 255
SPEED_HIGH = 2

# usbredirproto.h: capabilities, bits of the hello's first word.
CAP_CONNECT_DEVICE_VERSION = 1 << 1
CAP_DEVICE_DISCONNECT_ACK = 1 << 3
CAP_EP_INFO_MAX_PACKET_SIZE = 1 << 4
CAP_64BITS_IDS = 1 << 5
CAP_32BITS_BULK_LENGTH = 1 << 6
CAPS = (CAP_CONNECT_DEVICE_VERSION | CAP_DEVICE_DISCONNECT_ACK |
        CAP_EP_INFO_MAX_PACKET_SIZE | CAP_64BITS_IDS | CAP_32BITS_BULK_LENGTH)

VENDOR, PRODUCT = 0x1209, 0x0001       # pid.codes' test product
FPS = 30
INTERVAL = 10000000 // FPS             # in 100 ns units, as UVC counts
EP_VIDEO = 0x81
ALTS = (0x0400, 0x0C00, 0x1400)        # wMaxPacketSize: 1, 2 and 3 x 1024
BULK_MPS = 512
BULK_PAYLOAD = 16384
PU_ID = 2

# The formats, by bFormatIndex: name, width, height, maximum frame size and
# dwMaxPayloadTransferSize on the isochronous endpoint.
FORMATS = {
    1: ("yuyv", 640, 480, 640 * 480 * 2, 3072),
    2: ("mjpeg", 1280, 720, 1280 * 720 * 2, 1024),
}

# UVC requests.
SET_CUR, GET_CUR, GET_MIN, GET_MAX, GET_RES, GET_LEN, GET_INFO, GET_DEF = (
    0x01, 0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87)

# The processing unit's controls by selector: name, minimum, maximum,
# default and whether signed.
CONTROLS = {
    0x02: ("brightness", -64, 64, 0, True),
    0x03: ("contrast", 0, 100, 50, False),
}


def le(fmt, *values):
    """Pack VALUES little-endian, as usbredir and USB both send integers."""
    return struct.pack("<" + fmt, *values)


def descriptor(kind, body):
    """Return a USB descriptor of type KIND with BODY."""
    return bytes((len(body) + 2, kind)) + body


def device_descriptor():
    """Return the device descriptor: a composite device with an IAD."""
    return descriptor(1, le("HBBBBHHHBBBB", 0x0200, 0xEF, 0x02, 0x01, 64,
                            VENDOR, PRODUCT, 0x0100, 1, 2, 3, 1))


def config_descriptor(bulk):
    """Return the configuration descriptor with the video function's
    interfaces, class descriptors and endpoints, isochronous unless BULK."""
    cs = 0x24
    terminal = descriptor(cs, le("BBHBBHHHB3s", 0x02, 1, 0x0201, 0, 0, 0, 0, 0, 3, b"\0\0\0"))
    unit = descriptor(cs, le("BBBHB2sBB", 0x05, PU_ID, 1, 0, 2, b"\x03\x00", 0, 0))
    output = descriptor(cs, le("BBHBBB", 0x03, 3, 0x0101, 0, PU_ID, 0))
    units = terminal + unit + output
    header = descriptor(cs, le("BHHIBB", 0x01, 0x0110, 13 + len(units), 48000000, 1, 1))
    control = descriptor(4, bytes((0, 0, 0, 0x0E, 0x01, 0, 0))) + header + units

    guid = b"YUY2\x00\x00\x10\x00\x80\x00\x00\xaa\x00\x38\x9b\x71"
    formats = b""
    for index, (name, width, height, size, _) in FORMATS.items():
        if name == "yuyv":
            formats += descriptor(cs, le("BBB16sBBBBBB", 0x04, index, 1, guid, 16, 1, 0, 0, 0, 0))
            subtype = 0x05
        else:
            formats += descriptor(cs, le("BBBBBBBBB", 0x06, index, 1, 1, 1, 0, 0, 0, 0))
            subtype = 0x07
        rate = width * height * 16 * FPS
        formats += descriptor(cs, le("BBBHHIIIIBI", subtype, 1, 0, width, height, rate, rate,
                                     size, INTERVAL, 1, INTERVAL))
    total = 15 + len(formats)
    inheader = descriptor(cs, le("BBHBBBBBBBBB", 0x01, len(FORMATS), total, EP_VIDEO, 0, 3,
                                 0, 0, 0, 1, 0, 0))
    streaming = inheader + formats
    if bulk:
        stream = (descriptor(4, bytes((1, 0, 1, 0x0E, 0x02, 0, 0))) + streaming +
                  descriptor(5, le("BBHB", EP_VIDEO, 0x02, BULK_MPS, 0)))
    else:
        stream = descriptor(4, bytes((1, 0, 0, 0x0E, 0x02, 0, 0))) + streaming
        for alt, size in enumerate(ALTS, 1):
            stream += (descriptor(4, bytes((1, alt, 1, 0x0E, 0x02, 0, 0))) +
                       descriptor(5, le("BBHB", EP_VIDEO, 0x05, size, 1)))
    iad = descriptor(0x0B, bytes((0, 2, 0x0E, 0x03, 0, 0)))
    body = iad + control + stream
    return descriptor(2, le("HBBBBB", 9 + len(body), 2, 1, 0, 0x80, 250)) + body


STRINGS = {1: "Rach2", 2: "Rach2 uvcredir camera", 3: "0001"}


def string_descriptor(index):
    """Return string descriptor INDEX, or None for one the camera lacks."""
    if index == 0:
        return descriptor(3, le("H", 0x0409))
    if index in STRINGS:
        return descriptor(3, STRINGS[index].encode("utf-16-le"))
    return None


def say(event, detail=""):
    """Print an event line and flush it, so a scenario can wait for it."""
    print("uvcredir: %s%s" % (event, ": " + detail if detail else ""), flush=True)


class Camera:
    """One connection's usbredir host side and the camera behind it."""

    def __init__(self, conn, args):
        self.conn = conn
        self.args = args
        self.inbuf = bytearray()
        self.outbuf = bytearray()
        self.peer_caps = None
        self.header = 12
        self.config = config_descriptor(args.bulk)
        self.counter = 0
        self.bad_next = False
        self.hold = False
        self.held = []
        self.connected = False
        self.configuration = 1
        self.alt = 0
        self.fid = 0
        self.errors = 0
        self.dropped = 0
        self.packet_id = 0
        self.probe = self.probe_default(1)
        self.committed = None
        self.values = {sel: c[3] for sel, c in CONTROLS.items()}
        self.stream = None       # the running stream, see start_stream
        self.bulk_reads = []     # pending bulk IN requests: (id, length)

    # Framing.

    def both(self, cap):
        """Whether both sides have capability CAP."""
        return self.peer_caps is not None and bool(self.peer_caps & cap & CAPS)

    def send(self, kind, body, msg_id=0):
        """Queue a message of KIND with BODY, its header and data."""
        if self.header == 16:
            head = le("IIQ", kind, len(body), msg_id)
        else:
            head = le("III", kind, len(body), msg_id & 0xFFFFFFFF)
        self.outbuf += head + body

    def receive(self, data):
        """Take bytes from the connection and handle each whole message."""
        self.inbuf += data
        while len(self.inbuf) >= self.header:
            if self.header == 16:
                kind, length, msg_id = struct.unpack_from("<IIQ", self.inbuf)
            else:
                kind, length, msg_id = struct.unpack_from("<III", self.inbuf)
            if len(self.inbuf) < self.header + length:
                return
            body = bytes(self.inbuf[self.header:self.header + length])
            del self.inbuf[:self.header + length]
            self.handle(kind, body, msg_id)

    # Messages from QEMU.

    def handle(self, kind, body, msg_id):
        """Handle one message of KIND with BODY and the id MSG_ID."""
        if kind == HELLO:
            self.peer_caps = struct.unpack_from("<I", body, 64)[0] if len(body) >= 68 else 0
            version = body[:64].split(b"\0")[0].decode(errors="replace")
            self.send(HELLO, b"uvcredir 1".ljust(64, b"\0") + le("I", CAPS))
            if self.both(CAP_64BITS_IDS):
                self.header = 16
            say("connected", "peer %s, capabilities %#x" % (version, self.peer_caps))
            self.plug()
        elif kind == RESET:
            self.stop_stream("reset")
            self.alt = 0
            self.send_info()
        elif kind == SET_CONFIGURATION:
            self.stop_stream("set configuration")
            self.configuration, self.alt = body[0], 0
            self.send_info()
            self.send(CONFIGURATION_STATUS, bytes((SUCCESS, self.configuration)), msg_id)
            say("configured", str(self.configuration))
        elif kind == GET_CONFIGURATION:
            self.send(CONFIGURATION_STATUS, bytes((SUCCESS, self.configuration)), msg_id)
        elif kind == SET_ALT_SETTING:
            self.set_alt(body[0], body[1], msg_id)
        elif kind == GET_ALT_SETTING:
            alt = self.alt if body[0] == 1 else 0
            self.send(ALT_SETTING_STATUS, bytes((SUCCESS, body[0], alt)), msg_id)
        elif kind == START_ISO_STREAM:
            ok = (not self.args.bulk and body[0] == EP_VIDEO and self.alt > 0 and
                  self.committed is not None)
            if ok:
                raw = ALTS[self.alt - 1]
                self.start_stream((raw & 0x7FF) * (1 + ((raw >> 11) & 3)))
            else:
                self.send(ISO_STREAM_STATUS, bytes((STALL, body[0])), msg_id)
        elif kind == STOP_ISO_STREAM:
            self.stop_stream("stop iso stream")
            self.send(ISO_STREAM_STATUS, bytes((SUCCESS, body[0])), msg_id)
        elif kind in (START_INTERRUPT_RECEIVING, STOP_INTERRUPT_RECEIVING):
            self.send(INTERRUPT_RECEIVING_STATUS, bytes((STALL, body[0])), msg_id)
        elif kind in (ALLOC_BULK_STREAMS, FREE_BULK_STREAMS):
            self.send(BULK_STREAMS_STATUS, body[:4] + le("IB", 0, STALL), msg_id)
        elif kind == CANCEL_DATA_PACKET:
            self.cancel(msg_id)
        elif kind == CONTROL_PACKET:
            self.control(body, msg_id)
        elif kind == BULK_PACKET:
            self.bulk(body, msg_id)
        elif kind == DEVICE_DISCONNECT_ACK:
            say("disconnect acknowledged")
        elif kind in (FILTER_REJECT, FILTER_FILTER):
            pass
        else:
            say("ignored", "message type %d" % kind)

    def plug(self):
        """Present the device: its interfaces, endpoints and connection."""
        self.connected = True
        self.alt = 0
        self.send_info()
        connect = bytes((SPEED_HIGH, 0xEF, 0x02, 0x01)) + le("HH", VENDOR, PRODUCT)
        if self.both(CAP_CONNECT_DEVICE_VERSION):
            connect += le("H", 0x0100)
        self.send(DEVICE_CONNECT, connect)
        say("plugged", "%04x:%04x, %s" % (VENDOR, PRODUCT, "bulk" if self.args.bulk else "iso"))

    def unplug(self):
        """Disconnect the device, dropping every request it holds."""
        if not self.connected:
            return
        self.stop_stream("unplug")
        self.held = []
        self.bulk_reads = []
        self.connected = False
        self.send(DEVICE_DISCONNECT, b"")
        say("unplugged")

    def send_info(self):
        """Send the interfaces and the endpoints of the current setting."""
        info = le("I", 2) + bytes((0, 1) + (0,) * 30) + bytes((0x0E, 0x0E) + (0,) * 30)
        info += bytes((1, 2) + (0,) * 30) + bytes(32)
        self.send(INTERFACE_INFO, info)
        types = [TYPE_INVALID] * 32
        intervals = [0] * 32
        interfaces = [0] * 32
        sizes = [0] * 32
        types[0] = types[16] = TYPE_CONTROL
        sizes[0] = sizes[16] = 64
        video = 16 + (EP_VIDEO & 15)
        if self.args.bulk:
            types[video], interfaces[video], sizes[video] = TYPE_BULK, 1, BULK_MPS
        elif self.alt:
            types[video], intervals[video], interfaces[video] = TYPE_ISO, 1, 1
            sizes[video] = ALTS[self.alt - 1]
        body = bytes(types) + bytes(intervals) + bytes(interfaces)
        if self.both(CAP_EP_INFO_MAX_PACKET_SIZE):
            body += struct.pack("<32H", *sizes)
        self.send(EP_INFO, body)

    def set_alt(self, interface, alt, msg_id):
        """Select ALT of INTERFACE and answer the request MSG_ID."""
        top = 0 if self.args.bulk else len(ALTS)
        if interface == 0 and alt == 0:
            status = SUCCESS
        elif interface == 1 and alt <= top:
            status = SUCCESS
            if alt != self.alt:
                self.stop_stream("alternate setting %d" % alt)
                self.alt = alt
                self.send_info()
            say("alternate setting", "%d" % alt)
        else:
            status = STALL
        self.send(ALT_SETTING_STATUS, bytes((status, interface, self.alt if interface else 0)),
                  msg_id)

    # Control transfers.

    def control(self, body, msg_id):
        """Answer the control transfer MSG_ID whose header and data are BODY."""
        ep, request, rtype, _, value, index, length = struct.unpack_from("<BBBBHHH", body)
        data = body[10:]
        if (rtype & 0x60) == 0x20 and (index & 0xFF) == 0 and self.hold:
            self.held.append(msg_id)
            say("held", "request %#x value %#x index %#x" % (request, value, index))
            return
        reply = self.standard(request, rtype, value, index, data)
        if reply is None and (rtype & 0x60) == 0x20:
            reply = self.klass(request, rtype, value, index, data)
        if reply is None:
            status, out = STALL, b""
        else:
            status, out = SUCCESS, reply[:length] if rtype & 0x80 else b""
        done = len(out) if rtype & 0x80 else (len(data) if status == SUCCESS else 0)
        self.send(CONTROL_PACKET,
                  le("BBBBHHH", ep, request, rtype, status, value, index, done) + out, msg_id)

    def standard(self, request, rtype, value, index, data):
        """Answer a standard request: its data, b"" for none, None to stall."""
        if rtype & 0x60:
            return None
        if rtype == 0x80 and request == 6:
            kind, number = value >> 8, value & 0xFF
            if kind == 1:
                return device_descriptor()
            if kind == 2 and number == 0:
                return self.config
            if kind == 3:
                return string_descriptor(number)
            return None
        if rtype & 0x80 and request == 0:
            return b"\0\0"
        if not rtype & 0x80 and request in (1, 3, 5):
            if request == 1 and rtype == 0x02 and index == EP_VIDEO and self.args.bulk:
                self.stop_stream("clear halt")
            return b""
        if rtype == 0x00 and request == 9:
            self.stop_stream("set configuration")
            self.configuration, self.alt = value & 0xFF, 0
            self.send_info()
            return b""
        if rtype == 0x01 and request == 11:
            return b"" if (index == 0 and value == 0) or (index == 1 and value <= len(ALTS)) else None
        if rtype == 0x80 and request == 8:
            return bytes((self.configuration,))
        if rtype == 0x81 and request == 10:
            return bytes((self.alt if index == 1 else 0,))
        return None

    def klass(self, request, rtype, value, index, data):
        """Answer a UVC class request to an interface or an entity."""
        selector, entity, interface = value >> 8, index >> 8, index & 0xFF
        if interface == 1 and selector in (1, 2):
            return self.probe_commit(request, selector, data)
        if interface != 0:
            return None
        if entity == 0 and selector == 0x02 and request in (GET_CUR, GET_INFO):
            # VC_REQUEST_ERROR_CODE_CONTROL
            return bytes((self.errors,)) if request == GET_CUR else b"\x01"
        if entity != PU_ID or selector not in CONTROLS:
            self.errors = 0x06
            return None
        name, low, high, default, signed = CONTROLS[selector]
        fmt = "<h" if signed else "<H"
        self.errors = 0
        if request == SET_CUR:
            if len(data) != 2:
                self.errors = 0x05
                return None
            value = struct.unpack(fmt, data)[0]
            if not low <= value <= high:
                self.errors = 0x04
                return None
            self.values[selector] = value
            say("control", "%s %d" % (name, value))
            return b""
        answers = {GET_CUR: self.values[selector], GET_MIN: low, GET_MAX: high, GET_RES: 1,
                   GET_DEF: default}
        if request in answers:
            return struct.pack(fmt, answers[request])
        if request == GET_INFO:
            return b"\x03"
        if request == GET_LEN:
            return le("H", 2)
        self.errors = 0x07
        return None

    def probe_default(self, index):
        """Return the probe state of format INDEX, frame 1, as a dict."""
        name, _, _, size, payload = FORMATS[index]
        return {"hint": 1, "format": index, "frame": 1, "interval": INTERVAL,
                "size": size, "payload": BULK_PAYLOAD if self.args.bulk else payload}

    def pack_probe(self, probe):
        """Return PROBE as UVC 1.1's 34-byte probe and commit control."""
        return le("HBBIHHHHHIIIBBBB", probe["hint"], probe["format"], probe["frame"],
                  probe["interval"], 0, 0, 0, 0, 0, probe["size"], probe["payload"],
                  48000000, 0x03, 0, 0, 0)

    def probe_commit(self, request, selector, data):
        """Answer a request for the probe (1) or the commit (2) control."""
        if request == SET_CUR:
            if len(data) < 26:
                return None
            index = data[2] if data[2] in FORMATS else 1
            probe = self.probe_default(index)
            if selector == 1:
                self.probe = probe
            else:
                self.committed = probe
                say("commit", "format %s %dx%d, payload %d"
                    % (FORMATS[index][:3] + (probe["payload"],)))
                if self.args.bulk:
                    self.start_stream(BULK_PAYLOAD)
            return b""
        if request in (GET_CUR, GET_MIN, GET_MAX, GET_DEF):
            probe = self.committed if selector == 2 and self.committed else self.probe
            if request != GET_CUR:
                probe = self.probe_default(probe["format"])
            return self.pack_probe(probe)
        if request == GET_LEN:
            return le("H", 34)
        if request == GET_INFO:
            return b"\x03"
        return None

    # Streaming.

    def start_stream(self, payload):
        """Start sending frames of the committed format, PAYLOAD bytes at most
        to a transfer, the header included."""
        name, width, height, _, _ = FORMATS[self.committed["format"]]
        self.stream = {"name": name, "width": width, "height": height, "payload": payload,
                       "t0": time.monotonic(), "packets": 0, "frames": 0, "frame": b"",
                       "offset": 0, "flags": 0, "first": self.counter}
        say("stream on", "%s %dx%d, alternate setting %d, payload %d"
            % (name, width, height, self.alt, payload))

    def stop_stream(self, why):
        """Stop the running stream, if any, and say why."""
        if self.stream is None:
            return
        s = self.stream
        say("stream off", "%s; counters %d to %d" % (why, s["first"], self.counter - 1))
        self.stream = None
        for msg_id, _ in self.bulk_reads:
            self.send(BULK_PACKET, self.bulk_header(CANCELLED, 0), msg_id)
        self.bulk_reads = []

    def next_frame(self):
        """Make the next frame of the stream current."""
        s = self.stream
        bad = self.bad_next or self.counter == self.args.error
        self.bad_next = False
        make = frames.yuyv if s["name"] == "yuyv" else frames.jpeg
        s["frame"] = make(s["width"], s["height"], self.counter)
        s["offset"] = 0
        self.fid ^= 1
        s["flags"] = 0x80 | self.fid | (0x40 if bad else 0)
        if bad:
            say("bad frame", str(self.counter))
        elif self.args.verbose:
            say("frame", str(self.counter))
        self.counter += 1
        s["frames"] += 1

    def payload(self, size):
        """Return the next payload of at most SIZE bytes, its header first."""
        s = self.stream
        if s["offset"] >= len(s["frame"]):
            return bytes((2, 0x80 | self.fid))
        chunk = s["frame"][s["offset"]:s["offset"] + size - 2]
        s["offset"] += len(chunk)
        flags = s["flags"] | (0x02 if s["offset"] >= len(s["frame"]) else 0)
        return bytes((2, flags)) + chunk

    def frame_due(self, slot):
        """Whether the frame of time slot SLOT may start now."""
        s = self.stream
        return s["offset"] >= len(s["frame"]) and s["frames"] <= slot

    def pump(self):
        """Send the isochronous packets due by now, 8000 a second, or answer
        the bulk reads whose frame data is due."""
        s = self.stream
        if s is None or not self.connected:
            return
        now = time.monotonic()
        if self.args.bulk:
            slot = int((now - s["t0"]) * FPS)
            while self.bulk_reads:
                if self.frame_due(slot):
                    self.next_frame()
                elif s["offset"] >= len(s["frame"]):
                    return
                msg_id, length = self.bulk_reads.pop(0)
                data = self.payload(min(length, BULK_PAYLOAD))
                self.send(BULK_PACKET, self.bulk_header(SUCCESS, len(data)) + data, msg_id)
            return
        due = int((now - s["t0"]) * 8000)
        if due - s["packets"] > 4000:
            # Far behind, as after a stop of this process: start afresh.
            s["t0"] = now - s["packets"] / 8000.0
            return
        while s["packets"] < due:
            if len(self.outbuf) > (8 << 20):
                self.dropped += due - s["packets"]
                s["packets"] = due
                break
            if self.frame_due(s["packets"] * FPS // 8000):
                self.next_frame()
            data = self.payload(s["payload"])
            self.send(ISO_PACKET, le("BBH", EP_VIDEO, SUCCESS, len(data)) + data,
                      self.packet_id)
            self.packet_id += 1
            s["packets"] += 1

    def bulk_header(self, status, length):
        """Return a bulk packet header for EP_VIDEO of STATUS and LENGTH."""
        head = le("BBHI", EP_VIDEO, status, length & 0xFFFF, 0)
        if self.both(CAP_32BITS_BULK_LENGTH):
            head += le("H", length >> 16)
        return head

    def bulk(self, body, msg_id):
        """Queue a bulk read of the video endpoint; refuse anything else."""
        ep, _, length, _ = struct.unpack_from("<BBHI", body)
        if self.both(CAP_32BITS_BULK_LENGTH):
            length |= struct.unpack_from("<H", body, 8)[0] << 16
        if ep != EP_VIDEO or not self.args.bulk:
            self.send(BULK_PACKET, self.bulk_header(STALL, 0), msg_id)
        elif self.stream is None:
            self.send(BULK_PACKET, self.bulk_header(IOERROR, 0), msg_id)
        else:
            self.bulk_reads.append((msg_id, length))

    def cancel(self, msg_id):
        """Answer a cancelled bulk read, or drop a held control request."""
        for i, (pending, _) in enumerate(self.bulk_reads):
            if pending == msg_id:
                del self.bulk_reads[i]
                self.send(BULK_PACKET, self.bulk_header(CANCELLED, 0), msg_id)
                return
        if msg_id in self.held:
            self.held.remove(msg_id)
            self.send(CONTROL_PACKET, le("BBBBHHH", 0, 0, 0, CANCELLED, 0, 0, 0), msg_id)

    def command(self, line):
        """Carry out one command from standard input; False to end."""
        word = line.strip()
        if word == "bad":
            self.bad_next = True
        elif word == "hold":
            self.hold = True
            say("holding", "VideoControl requests")
        elif word == "unplug":
            self.unplug()
        elif word == "plug":
            self.hold = False
            if not self.connected:
                self.plug()
        elif word == "quit":
            return False
        elif word:
            say("unknown command", word)
        return True


def serve(args):
    """Listen on args.socket, serve one connection, and return its status."""
    try:
        os.unlink(args.socket)
    except FileNotFoundError:
        pass
    listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    listener.bind(args.socket)
    listener.listen(1)
    say("listening", args.socket)
    try:
        conn, _ = listener.accept()
    finally:
        listener.close()
        os.unlink(args.socket)
    conn.setblocking(False)
    conn.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
    cam = Camera(conn, args)
    sel = selectors.DefaultSelector()
    sel.register(conn, selectors.EVENT_READ)
    stdin = sys.stdin.buffer.raw if hasattr(sys.stdin.buffer, "raw") else sys.stdin.buffer
    pending = b""
    try:
        sel.register(stdin, selectors.EVENT_READ, "stdin")
    except (ValueError, PermissionError, OSError):
        stdin = None
    running = True
    while running:
        events = selectors.EVENT_READ | (selectors.EVENT_WRITE if cam.outbuf else 0)
        sel.modify(conn, events)
        timeout = 0.002 if cam.stream is not None else None
        for key, mask in sel.select(timeout):
            if key.data == "stdin":
                chunk = os.read(stdin.fileno(), 4096)
                if not chunk:
                    sel.unregister(stdin)
                    continue
                pending += chunk
                while b"\n" in pending:
                    line, pending = pending.split(b"\n", 1)
                    running = cam.command(line.decode(errors="replace")) and running
                continue
            if mask & selectors.EVENT_READ:
                try:
                    data = conn.recv(1 << 16)
                except (BlockingIOError, InterruptedError):
                    data = None
                except ConnectionResetError:
                    data = b""
                if data == b"":
                    running = False
                    break
                if data:
                    cam.receive(data)
        cam.pump()
        if cam.outbuf:
            try:
                sent = conn.send(cam.outbuf)
                del cam.outbuf[:sent]
            except (BlockingIOError, InterruptedError):
                pass
            except (BrokenPipeError, ConnectionResetError):
                running = False
    conn.close()
    say("result", "closed: %d frames, %d packets dropped" % (cam.counter, cam.dropped))
    return 0


def main():
    """Parse the arguments and serve, as the head comment says."""
    parser = argparse.ArgumentParser(description="A UVC camera over usbredir.")
    parser.add_argument("-b", dest="bulk", action="store_true", help="stream over bulk")
    parser.add_argument("-e", dest="error", type=int, default=-1,
                        help="give the frame of this counter the error bit")
    parser.add_argument("-v", dest="verbose", action="store_true", help="report each frame")
    parser.add_argument("socket", help="the Unix socket to listen on")
    args = parser.parse_args()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    signal.signal(signal.SIGPIPE, signal.SIG_IGN)
    return serve(args)


if __name__ == "__main__":
    sys.exit(main())
