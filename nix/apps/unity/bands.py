"""bands.py: measure how far each colour channel of a picture alternates in
bands of rows, as the Scene view's red did on the Lenovo's HD 4400.

    python3 -I bands.py PICTURE.png [X Y W H]

Reads an 8-bit RGB or RGBA PNG that is not interlaced, such as
xfce4-screenshooter's, with the standard library alone, and takes the
rectangle of W by H pixels whose top left is (X, Y), the whole picture unless
given. For each channel it averages every row of the rectangle and prints

    bands: R: rows y%4 A B C D; |row(y) - row(y+2)| M, |row(y) - row(y+1)| N

A, B, C and D being the mean of the rows whose y modulo 4 is 0, 1, 2 and 3,
M the mean difference between rows two apart, and N between neighbours. A
channel in bands two rows high shows two of A to D far from the other two and
an M near their distance, while a channel of a smooth picture shows an M near
its N and both small. The status is 0, or 2 for a picture it cannot read or a
rectangle outside it.
"""

import struct
import sys
import zlib


def fail(message):
    """Print `bands: MESSAGE` on stderr and exit with status 2."""
    print(f"bands: {message}", file=sys.stderr)
    sys.exit(2)


def read_png(path):
    """Return the width, height, channels and rows of bytes of PNG `path`."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        fail(f"{path}: not a PNG")
    pos, idat, header = 8, [], None
    while pos + 8 <= len(data):
        length, kind = struct.unpack(">I4s", data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + length]
        if kind == b"IHDR":
            header = struct.unpack(">IIBBBBB", body)
        elif kind == b"IDAT":
            idat.append(body)
        elif kind == b"IEND":
            break
        pos += 12 + length
    if header is None:
        fail(f"{path}: no IHDR")
    width, height, depth, colour, _, _, interlace = header
    channels = {2: 3, 6: 4}.get(colour)
    if depth != 8 or channels is None or interlace != 0:
        fail(f"{path}: not an 8-bit RGB or RGBA PNG without interlacing")
    raw = zlib.decompress(b"".join(idat))
    stride = width * channels
    rows, prev = [], bytearray(stride)
    for y in range(height):
        start = y * (stride + 1)
        kind = raw[start]
        line = bytearray(raw[start + 1:start + 1 + stride])
        for i in range(stride):
            a = line[i - channels] if i >= channels else 0
            b = prev[i]
            c = prev[i - channels] if i >= channels else 0
            if kind == 1:
                line[i] = (line[i] + a) & 255
            elif kind == 2:
                line[i] = (line[i] + b) & 255
            elif kind == 3:
                line[i] = (line[i] + (a + b) // 2) & 255
            elif kind == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                pred = a if pa <= pb and pa <= pc else b if pb <= pc else c
                line[i] = (line[i] + pred) & 255
            elif kind != 0:
                fail(f"{path}: unknown filter {kind}")
        rows.append(line)
        prev = line
    return width, height, channels, rows


def main():
    """Measure the picture named on the command line, as the docstring says."""
    if len(sys.argv) not in (2, 6):
        print("usage: bands.py PICTURE.png [X Y W H]", file=sys.stderr)
        sys.exit(2)
    width, height, channels, rows = read_png(sys.argv[1])
    x, y, w, h = 0, 0, width, height
    if len(sys.argv) == 6:
        x, y, w, h = (int(a) for a in sys.argv[2:6])
    if x < 0 or y < 0 or w < 1 or h < 4 or x + w > width or y + h > height:
        fail(f"the rectangle is not inside the picture of {width}x{height}")
    for c, name in enumerate("RGB"):
        means = []
        for row in rows[y:y + h]:
            means.append(sum(row[(x + i) * channels + c] for i in range(w)) / w)
        by4 = [means[(k - y) % 4::4] for k in range(4)]
        by4 = [sum(m) / len(m) for m in by4]
        two = sum(abs(means[i] - means[i + 2]) for i in range(h - 2)) / (h - 2)
        one = sum(abs(means[i] - means[i + 1]) for i in range(h - 1)) / (h - 1)
        print(f"bands: {name}: rows y%4 {by4[0]:.0f} {by4[1]:.0f} {by4[2]:.0f} {by4[3]:.0f}; "
              f"|row(y) - row(y+2)| {two:.1f}, |row(y) - row(y+1)| {one:.1f}")


if __name__ == "__main__":
    main()
