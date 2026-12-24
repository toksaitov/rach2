"""A volume in a file: its pieces, what of them is used, and the seal that
says what every piece must be."""

import concurrent.futures
import hashlib
import json
import os

from . import extfs
from .durable import Lines, Stopped, disk_of, forget, open_uncached, read_at, replace
from .extfs import BLOCK, Refused

PIECE = 16 << 20  # one request, one line of a record
SECTOR = 512
THIRD = (extfs.MAGIC_AT, SECTOR)  # the superblock's first half, with the magic
THREADS = min(8, os.cpu_count() or 1)


def digest(data):
    """The SHA-256 of data, in hexadecimal."""
    return hashlib.sha256(data).hexdigest()


def digest_all(digests):
    """One sum for a list of them, in order."""
    return digest("\n".join(digests).encode())


def pieces_of(size):
    """How many pieces size bytes make."""
    return -(-size // PIECE)


def span(n, size):
    """Piece n's first byte and its length, in a partition of size bytes."""
    at = n * PIECE
    return at, min(PIECE, size - at)


def cut_runs(runs):
    """The used runs of blocks, as each piece's list of (offset in the piece,
    bytes). The third sector is in none: it is written last, by itself."""
    out = {}
    for first, count in runs:
        at, left = first * BLOCK, count * BLOCK
        while left:
            n, inside = divmod(at, PIECE)
            take = min(left, PIECE - inside)
            out.setdefault(n, []).append((inside, take))
            at, left = at + take, left - take
    inside, take = out[0][0]
    start, length = THIRD
    out[0][:1] = [(inside, start), (start + length, take - start - length)]
    return out


def free_of(runs, length):
    """What the runs leave of a piece of length bytes."""
    out, at = [], 0
    for start, count in runs:
        if start > at:
            out.append((at, start - at))
        at = start + count
    if at < length:
        out.append((at, length - at))
    return out


def gather(piece, runs):
    """The bytes of the runs, one after the other."""
    view = memoryview(piece)
    return b"".join(view[at : at + count] for at, count in runs)


def _runs_text(runs):
    return ",".join(f"{at // SECTOR}+{count // SECTOR}" for at, count in runs)


def _text_runs(text):
    out = []
    for run in text.split(","):
        at, count = run.split("+")
        out.append((int(at) * SECTOR, int(count) * SECTOR))
    return out


class Seal:
    """What a finished volume is, piece by piece.

    whole[n] is the sum of piece n; used[n] that of its used runs, for the
    pieces that have any; runs[n] the runs. head has the volume's UUID, label
    and size, and the third sector. text is all of it, as the notes keep it.
    """

    def __init__(self, head, whole, used, runs):
        self.head, self.whole, self.used, self.runs = head, whole, used, runs
        self.size = head["bytes"]
        self.third = bytes.fromhex(head["third"])
        lines = Lines()
        text = [lines.seal(json.dumps(head, sort_keys=True))]
        for n, digest_of_it in enumerate(whole):
            part = f" {used[n]} {_runs_text(runs[n])}" if n in used else ""
            text.append(lines.seal(f"{n} {digest_of_it}{part}"))
        text.append(lines.seal("end"))
        self.text = "".join(text).encode()
        self.sum = digest(self.text)

    def save(self, path):
        replace(path, self.text)

    @classmethod
    def parse(cls, raw, path):
        """The seal whose text is raw; path is where it came from."""
        lines, head, whole, used, runs = Lines(), None, [], {}, {}
        text = [lines.open(line) for line in raw.decode("ascii", "replace").split("\n")[:-1]]
        if len(text) < 3 or None in text or text[-1] != "end":
            raise Refused(f"{path}: the seal is damaged")
        head = json.loads(text[0])
        for n, line in enumerate(text[1:-1]):
            words = line.split()
            whole.append(words[1])
            if len(words) == 4:
                used[n], runs[n] = words[2], _text_runs(words[3])
        return cls(head, whole, used, runs)

    @classmethod
    def load(cls, path, image):
        """The seal in path, which must be that of image as it is now, by its
        superblock and its bitmaps."""
        try:
            with open(path, "rb") as f:
                seal = cls.parse(f.read(), path)
        except FileNotFoundError:
            raise Refused(f"{path} is not there: seal the image first") from None
        head, runs = look(image)
        if head != seal.head or runs != seal.runs:
            raise Refused(f"{image} is not the volume that {path} was made of")
        return seal


def look(image):
    """The head of image's seal and its runs by piece, from its superblock,
    descriptors and bitmaps alone."""
    with disk_of(image, "the volume"):
        fd = open_uncached(image, os.O_RDONLY)
        try:
            size = os.fstat(fd).st_size
            forget(fd, 0, 0)
            sb, runs = extfs.used_runs(lambda at, count: read_at(fd, at, count), size)
            third = read_at(fd, *THIRD)
        finally:
            os.close(fd)
    head = {
        "uuid": sb.uuid_text(),
        "label": sb.label.decode("latin-1"),
        "bytes": size,
        "blocks": sb.blocks,
        "used": sum(count for _, count in runs),
        "third": third.hex(),
    }
    return head, cut_runs(runs)


def in_order(work, numbers):
    """Yield work(n) for each of numbers, in order, on a few threads that are
    never more than a few pieces ahead."""
    with concurrent.futures.ThreadPoolExecutor(THREADS) as pool:
        ahead, numbers = [], iter(numbers)
        try:
            while True:
                while len(ahead) < THREADS + 2:
                    n = next(numbers, None)
                    if n is None:
                        break
                    ahead.append((n, pool.submit(work, n)))
                if not ahead:
                    return
                n, future = ahead.pop(0)
                yield n, future.result()
        finally:
            for _, future in ahead:
                future.cancel()


def make_seal(image, step):
    """Read image from its disk, whole, and return its Seal. step is called
    after each piece."""
    head, runs = look(image)
    size = head["bytes"]
    fd = open_uncached(image, os.O_RDONLY)

    def sums(n):
        at, length = span(n, size)
        with disk_of(image, f"piece {n}"):
            piece = read_at(fd, at, length)
            forget(fd, at, length)
        used = digest(gather(piece, runs[n])) if n in runs else None
        return digest(piece), used

    whole, used = [], {}
    try:
        for n, (all_of_it, part) in in_order(sums, range(pieces_of(size))):
            whole.append(all_of_it)
            if part is not None:
                used[n] = part
            step(n)
    finally:
        os.close(fd)
    if look(image)[0] != head:
        raise Stopped(f"{image} changed while it was read")
    return Seal(head, whole, used, runs)
