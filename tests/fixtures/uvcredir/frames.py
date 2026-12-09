#!/usr/bin/env python3
"""The emulated camera's frames: YUYV and baseline JPEG pictures that carry a
frame counter in blocks of 16 by 16 pixels, and the decoder that reads it back.

    frames.py yuyv WIDTH HEIGHT COUNTER > FILE
    frames.py mjpeg WIDTH HEIGHT COUNTER > FILE
    frames.py decode yuyv WIDTH HEIGHT FILE
    frames.py decode mjpeg FILE
    frames.py stream [-b COUNTER] yuyv WIDTH HEIGHT FILE LOG
    frames.py stream [-b COUNTER] mjpeg FILE LOG

The counter is drawn in the picture's top left corner as two rows of 34
blocks: in the first, a white and a black block, then the counter's 32 bits
from the most significant, white for 1; in the second, the complement of the
first. The rest of the picture is a background of flat blocks of the same
size: diagonal bands of grey, from black to white and back over 64 blocks,
that move one block to the right with each frame, so that a program which
shows only part of the picture, as Zoom crops the 4:3 mode to a 16:9 tile
and so loses the counter's rows, still shows it change. A flat block of 16 by
16 pixels is four flat 8 by 8 blocks, whose JPEG coding keeps only the DC
coefficient, so the levels survive JPEG coding exactly.

`decode` prints one line for each frame of FILE, a concatenation of frames
as `v4l2-ctl --stream-to` writes them: its index and its counter, or
`invalid`. `stream` judges a capture: LOG is `v4l2-ctl --verbose`'s standard
error, whose `cap dqbuf:` lines give each buffer's sequence number and flags.
It passes when every frame's counter decodes and the counters and sequence
numbers rise by one from frame to frame; with -b, when instead the frame of
COUNTER is missing, leaving one gap in both, or is present and flagged as an
error.
"""
import re
import sys

BLOCK = 16
BITS = 32
CELLS = BITS + 2
BLACK, WHITE = 16, 235
RAMP = 64  # blocks from one black band of the background to the next

# Annex K's luminance DC table, used for every component, and an AC table
# whose one symbol is end-of-block, the only AC symbol these pictures need.
DC_BITS = (0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0)
DC_VALS = tuple(range(12))
AC_BITS = (1,) + (0,) * 15
AC_VALS = (0,)


def cells(counter):
    """Return the two rows of block bits, 1 for white, that carry COUNTER."""
    top = [1, 0] + [(counter >> (BITS - 1 - i)) & 1 for i in range(BITS)]
    return [top, [1 - b for b in top]]


def step(k):
    """Return the background's level at step K of its ramp, BLACK at 0 and
    WHITE at RAMP / 2."""
    k %= RAMP
    return BLACK + (WHITE - BLACK) * min(k, RAMP - k) // (RAMP // 2)


def background(columns, phase):
    """Return the levels of the COLUMNS blocks of a background row whose
    first block is at step PHASE of the ramp. Block row ROW of the frame of
    COUNTER has the phase ROW - COUNTER, so a frame's rows share at most RAMP
    phases and a row repeats every RAMP frames."""
    return [step(phase + c) for c in range(columns)]


def picture_row(columns, row, counter, bits):
    """Return the levels of block row ROW of the frame of COUNTER, whose
    first two rows begin with the counter's BITS."""
    levels = background(columns, row - counter)
    if row < 2:
        levels = [WHITE if b else BLACK for b in bits[row]] + levels[CELLS:]
    return levels[:columns]


_YUYV = {}


def yuyv_line(width, levels):
    """Return one line of WIDTH YUYV pixels, BLOCK of each of LEVELS in turn,
    with neutral chroma."""
    return b"".join(bytes((level, 128)) * BLOCK for level in levels)[:width * 2]


def yuyv(width, height, counter):
    """Return a YUYV picture of WIDTH by HEIGHT that carries COUNTER.

    The lines of a background row are made once for each phase and reused.
    """
    columns = -(-width // BLOCK)
    bits = cells(counter)
    lines = []
    for row in range(-(-height // BLOCK)):
        if row < 2:
            line = yuyv_line(width, picture_row(columns, row, counter, bits))
        else:
            key = (width, (row - counter) % RAMP)
            if key not in _YUYV:
                _YUYV[key] = yuyv_line(width, picture_row(columns, row, counter, bits))
            line = _YUYV[key]
        lines.append(line * min(BLOCK, height - row * BLOCK))
    return b"".join(lines)


def huffman(bits, vals):
    """Return the canonical code of each symbol as {symbol: (length, code)}."""
    table, code, k = {}, 0, 0
    for length in range(1, 17):
        for _ in range(bits[length - 1]):
            table[vals[k]] = (length, code)
            code += 1
            k += 1
        code <<= 1
    return table


DC = huffman(DC_BITS, DC_VALS)
EOB = huffman(AC_BITS, AC_VALS)[0]


class BitWriter:
    """Entropy-coded bytes, with each 0xFF followed by a stuffed zero."""

    def __init__(self):
        self.acc = 0
        self.count = 0
        self.out = bytearray()

    def put(self, length, value):
        """Append the LENGTH low bits of VALUE, the most significant first."""
        self.acc = (self.acc << length) | value
        self.count += length
        while self.count >= 8:
            self.count -= 8
            byte = (self.acc >> self.count) & 0xFF
            self.out.append(byte)
            if byte == 0xFF:
                self.out.append(0)
        self.acc &= (1 << self.count) - 1

    def flush(self):
        """Pad the last byte with 1 bits and return the bytes."""
        if self.count:
            self.put(8 - self.count, (1 << (8 - self.count)) - 1)
        return bytes(self.out)


def put_block(writer, diff):
    """Code one block whose DC difference is DIFF and whose AC is all zero."""
    size = abs(diff).bit_length()
    writer.put(*DC[size])
    if size:
        writer.put(size, diff if diff > 0 else diff + (1 << size) - 1)
    writer.put(*EOB)


def interval(levels):
    """Code one row of 4:2:0 MCUs, each flat at its luma level of LEVELS.

    The row is one restart interval, so every predictor starts at 0. The
    quantizer is 1, so a flat block of level L has the DC coefficient
    8 * (L - 128), which decodes to L exactly.
    """
    writer = BitWriter()
    pred = 0
    for level in levels:
        dc = 8 * (level - 128)
        put_block(writer, dc - pred)
        for _ in range(3):
            put_block(writer, 0)
        pred = dc
        put_block(writer, 0)
        put_block(writer, 0)
    return writer.flush()


def segment(marker, body):
    """Return a JPEG marker segment of MARKER with BODY."""
    return bytes((0xFF, marker)) + (len(body) + 2).to_bytes(2, "big") + body


_JPEG = {}
_ROWS = {}


def jpeg(width, height, counter):
    """Return a baseline 4:2:0 JPEG of WIDTH by HEIGHT that carries COUNTER.

    WIDTH and HEIGHT are multiples of 16. Each row of MCUs is a restart
    interval, so the background's rows are coded once for each phase and
    reused.
    """
    mcus = width // 16
    if (width, height) not in _JPEG:
        head = b"\xff\xd8"
        head += segment(0xE0, b"JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00")
        head += segment(0xDB, b"\x00" + b"\x01" * 64)
        head += segment(0xC0, b"\x08" + height.to_bytes(2, "big") + width.to_bytes(2, "big") +
                        b"\x03\x01\x22\x00\x02\x11\x00\x03\x11\x00")
        head += segment(0xC4, b"\x00" + bytes(DC_BITS) + bytes(DC_VALS) +
                        b"\x10" + bytes(AC_BITS) + bytes(AC_VALS))
        head += segment(0xDD, mcus.to_bytes(2, "big"))
        head += segment(0xDA, b"\x03\x01\x00\x02\x00\x03\x00\x00\x3f\x00")
        _JPEG[(width, height)] = head
    bits = cells(counter)
    out = bytearray(_JPEG[(width, height)])
    for row in range(height // 16):
        if row < 2:
            coded = interval(picture_row(mcus, row, counter, bits))
        else:
            key = (mcus, (row - counter) % RAMP)
            if key not in _ROWS:
                _ROWS[key] = interval(picture_row(mcus, row, counter, bits))
            coded = _ROWS[key]
        if row:
            out += bytes((0xFF, 0xD0 + (row - 1) % 8))
        out += coded
    out += b"\xff\xd9"
    return bytes(out)


def counter_of(level):
    """Return the counter that LEVEL(row, column) gives, or None."""
    top = [level(0, c) > 128 for c in range(CELLS)]
    bottom = [level(1, c) > 128 for c in range(CELLS)]
    if top[:2] != [True, False] or any(t == b for t, b in zip(top, bottom)):
        return None
    value = 0
    for bit in top[2:]:
        value = (value << 1) | bit
    return value


def decode_yuyv(frame, width, height):
    """Return the counter a YUYV FRAME of WIDTH by HEIGHT carries, or None."""
    if len(frame) != width * height * 2 or width < CELLS * BLOCK or height < 2 * BLOCK:
        return None

    def level(row, col):
        total = 0
        for y in range(row * BLOCK + 4, row * BLOCK + 12):
            line = frame[y * width * 2:(y + 1) * width * 2:2]
            total += sum(line[col * BLOCK + 4:col * BLOCK + 12])
        return total / 64

    return counter_of(level)


class JpegError(Exception):
    """A JPEG that this decoder cannot read."""


def jpeg_dc(data, rows):
    """Return the luma level of each 8 by 8 block of the first ROWS pixel rows
    of the baseline JPEG DATA, as {(block row, block column): level}.

    Only the DC coefficients are kept; the AC ones are decoded and dropped,
    so a block's level is its mean.
    """
    if data[:2] != b"\xff\xd8":
        raise JpegError("no SOI")
    quant, tables, comps, restart, pos = {}, {}, None, 0, 2
    while True:
        while pos < len(data) and data[pos] == 0xFF and data[pos + 1] == 0xFF:
            pos += 1
        if pos + 4 > len(data) or data[pos] != 0xFF:
            raise JpegError("no marker at %d" % pos)
        marker = data[pos + 1]
        length = int.from_bytes(data[pos + 2:pos + 4], "big")
        body = data[pos + 4:pos + 2 + length]
        pos += 2 + length
        if marker == 0xDB:
            i = 0
            while i < len(body):
                wide, tq = body[i] >> 4, body[i] & 15
                quant[tq] = int.from_bytes(body[i + 1:i + 3], "big") if wide else body[i + 1]
                i += 1 + (128 if wide else 64)
        elif marker == 0xC4:
            i = 0
            while i < len(body):
                bits = body[i + 1:i + 17]
                vals = body[i + 17:i + 17 + sum(bits)]
                tables[body[i]] = {(l, c): s for s, (l, c) in huffman(bits, vals).items()}
                i += 17 + sum(bits)
        elif marker in (0xC0, 0xC1):
            height = int.from_bytes(body[1:3], "big")
            width = int.from_bytes(body[3:5], "big")
            comps = {}
            for k in range(body[5]):
                cid, hv, tq = body[6 + 3 * k:9 + 3 * k]
                comps[cid] = (k, hv >> 4, hv & 15, tq)
        elif 0xC2 <= marker <= 0xCF and marker not in (0xC4, 0xC8, 0xCC):
            raise JpegError("not a baseline JPEG (SOF%d)" % (marker - 0xC0))
        elif marker == 0xDD:
            restart = int.from_bytes(body[0:2], "big")
        elif marker == 0xDA:
            break
    if comps is None:
        raise JpegError("no SOF")
    scan = []
    for k in range(body[0]):
        cid, td = body[1 + 2 * k], body[2 + 2 * k]
        index, h, v, tq = comps[cid]
        scan.append((index, h if body[0] > 1 else 1, v if body[0] > 1 else 1,
                     tables[td >> 4], tables[0x10 | (td & 15)], quant[tq]))
    hmax = max(c[1] for c in comps.values())
    vmax = max(c[2] for c in comps.values())
    luma = min(comps.values())
    if body[0] > 1:
        across = -(-width // (8 * hmax))
        need = -(-rows // (8 * vmax)) * across
    else:
        across = -(-width * luma[1] // (8 * hmax))
        need = -(-rows // 8) * across

    # Split the entropy-coded data into restart intervals, unstuffed.
    intervals, cur, i = [], bytearray(), pos
    while i < len(data):
        b = data[i]
        if b != 0xFF:
            cur.append(b)
            i += 1
            continue
        nxt = data[i + 1] if i + 1 < len(data) else 0xD9
        if nxt == 0:
            cur.append(0xFF)
        elif 0xD0 <= nxt <= 0xD7:
            intervals.append(cur)
            cur = bytearray()
        elif nxt != 0xFF:
            break
        i += 2 if nxt != 0xFF else 1
    intervals.append(cur)

    levels, mcu = {}, 0
    for chunk in intervals:
        bits = "".join(format(b, "08b") for b in chunk)
        p = 0
        preds = [0] * len(comps)

        def decode(table):
            nonlocal p
            code = 0
            for length in range(1, 17):
                code = (code << 1) | (bits[p] == "1")
                p += 1
                if (length, code) in table:
                    return table[(length, code)]
            raise JpegError("bad Huffman code")

        def receive(size):
            nonlocal p
            value = int(bits[p:p + size], 2)
            p += size
            return value - (1 << size) + 1 if value < (1 << (size - 1)) else value

        count = 0
        while mcu < need and (restart == 0 or count < restart):
            for index, h, v, dct, act, q in scan:
                for by in range(v):
                    for bx in range(h):
                        size = decode(dct)
                        preds[index] += receive(size) if size else 0
                        k = 1
                        while k < 64:
                            rs = decode(act)
                            if rs & 15 == 0:
                                if rs != 0xF0:
                                    break
                                k += 16
                                continue
                            k += (rs >> 4) + 1
                            p += rs & 15
                        if index == luma[0]:
                            row = (mcu // across) * v + by
                            col = (mcu % across) * h + bx
                            levels[(row, col)] = preds[index] * q / 8 + 128
            mcu += 1
            count += 1
        if mcu >= need:
            return levels
    raise JpegError("the scan ended after %d of %d MCUs" % (mcu, need))


def decode_jpeg(frame):
    """Return the counter a JPEG FRAME carries, or None."""
    try:
        levels = jpeg_dc(frame, 2 * BLOCK)
    except (JpegError, IndexError, KeyError, ValueError):
        return None

    def level(row, col):
        cells_ = [levels.get((2 * row + y, 2 * col + x)) for y in (0, 1) for x in (0, 1)]
        if None in cells_:
            return 128
        return sum(cells_) / 4

    return counter_of(level)


def split_jpeg(data):
    """Return the JPEG frames in the concatenation DATA, each SOI to EOI."""
    out, pos = [], 0
    while True:
        start = data.find(b"\xff\xd8", pos)
        if start < 0:
            return out
        end = data.find(b"\xff\xd9", start)
        if end < 0:
            out.append(data[start:])
            return out
        out.append(data[start:end + 2])
        pos = end + 2


def counters(kind, args):
    """Return the counters of the frames in a capture: ARGS is WIDTH HEIGHT
    FILE for yuyv and FILE for mjpeg; the rest of ARGS is returned too."""
    if kind == "yuyv":
        width, height = int(args[0]), int(args[1])
        with open(args[2], "rb") as f:
            data = f.read()
        size = width * height * 2
        values = [decode_yuyv(data[i:i + size], width, height) for i in range(0, len(data), size)]
        return values, args[3:]
    if kind == "mjpeg":
        with open(args[0], "rb") as f:
            data = f.read()
        return [decode_jpeg(frame) for frame in split_jpeg(data)], args[1:]
    raise SystemExit("frames: unknown format %s" % kind)


def buffers(log):
    """Return (sequence, error flag) of each `cap dqbuf:` line of LOG."""
    out = []
    with open(log, errors="replace") as f:
        for line in f:
            m = re.search(r"cap dqbuf:\s*\d+\s+seq:\s*(\d+)", line)
            if m:
                out.append((int(m.group(1)), " error" in line))
    return out


def stream(argv):
    """Judge a capture as the head comment says; return the exit status."""
    bad = None
    if argv[:1] == ["-b"]:
        bad, argv = int(argv[1]), argv[2:]
    kind = argv[0]
    values, rest = counters(kind, argv[1:])
    bufs = buffers(rest[0])
    status = 0
    print("stream: frames: %d, buffers: %d" % (len(values), len(bufs)))
    if len(values) != len(bufs):
        print("stream: failed: %d frames in the file and %d buffers in the log"
              % (len(values), len(bufs)))
        return 1
    seen_bad = False
    for i, value in enumerate(values):
        seq, error = bufs[i]
        if value is None:
            print("stream: failed: frame %d (sequence %d) carries no counter" % (i, seq))
            status = 1
            continue
        if error:
            if value == bad and not seen_bad:
                print("stream: bad frame: counter %d flagged as an error at sequence %d"
                      % (value, seq))
                seen_bad = True
            else:
                print("stream: failed: frame %d, counter %d, flagged as an error" % (i, value))
                status = 1
        if i == 0:
            continue
        prev, pseq = values[i - 1], bufs[i - 1][0]
        if prev is None:
            continue
        if value == prev + 1 and seq == pseq + 1:
            continue
        if (bad is not None and not seen_bad and prev + 1 == bad and value == bad + 1 and
                seq == pseq + 2):
            print("stream: bad frame: counter %d dropped, sequence %d missing" % (bad, pseq + 1))
            seen_bad = True
            continue
        print("stream: failed: gap after frame %d: counter %d to %d, sequence %d to %d"
              % (i - 1, prev, value, pseq, seq))
        status = 1
    if bad is not None and not seen_bad:
        print("stream: failed: the bad frame, counter %d, did not show" % bad)
        status = 1
    if values and values[0] is not None and values[-1] is not None:
        print("stream: counters %d to %d, sequence %d to %d"
              % (values[0], values[-1], bufs[0][0], bufs[-1][0]))
    print("stream: result: %s" % ("pass" if status == 0 else "fail"))
    return status


def main(argv):
    """Run the command ARGV names, as the head comment says."""
    if len(argv) == 4 and argv[0] in ("yuyv", "mjpeg"):
        make = yuyv if argv[0] == "yuyv" else jpeg
        sys.stdout.buffer.write(make(int(argv[1]), int(argv[2]), int(argv[3])))
        return 0
    if len(argv) >= 3 and argv[0] == "decode":
        values, _ = counters(argv[1], argv[2:])
        for i, value in enumerate(values):
            print(i, "invalid" if value is None else value)
        return 0 if values and None not in values else 1
    if len(argv) >= 4 and argv[0] == "stream":
        return stream(argv[1:])
    sys.stderr.write(__doc__.split("\n\n")[1] + "\n")
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
