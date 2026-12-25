"""disk.py: a disk that fails when it is told to, for the loads of broken.c. It
serves a volume's image to QEMU as an NBD export on a socket of the case's
directory, and answers a write or a flush with an error where `arm` asks it
to. What it did stands in `writes`, from which check.py judges what a driver
still wrote once it had been told of the failure.

The kinds of a request:

    log      a write of the journal's blocks, but for its superblock
    head     a write of the journal's superblock
    data     a write of a block that begins with a record of a load's file
    place    a write of any other block: metadata, in its place
    flush    a flush
    any      each of these
    gone     every request, reads too, from the one named on
"""

import os
import re
import shutil
import socket
import struct
import threading

import journal

# The words of the protocol, "fixed newstyle", as QEMU speaks it.
INIT, OPTION, ANSWER = 0x4E42444D41474943, 0x49484156454F5054, 0x3E889045565A9
REQUEST, REPLY = 0x25609513, 0x67446698
OPT_ABORT, OPT_GO = 2, 7
REP_ACK, REP_INFO, REP_UNKNOWN = 1, 3, 0x80000001
READ, WRITE, CLOSE, FLUSH = 0, 1, 2, 3
HAS_FLAGS, SENDS_FLUSH = 1, 4
EIO = 5
# The head of each record of a file: its process, a point and its number.
RECORD = re.compile(rb"[a-z]\.[0-9a-f]{6}")
KINDS = ("log", "head", "data", "place", "flush", "any", "gone", "none")


class Disk:
    """The image at `path`, a volume `vol`, served on `path`.sock until
    `close`. One connection is served, its requests in their order. A file
    `copy` gets the image as it is at the third `arm`, when a load of broken.c
    has unmounted the volume that failed."""

    def __init__(self, path, vol, copy=None):
        self.path, self.copy = path, copy
        self.fd = os.open(path, os.O_RDWR)
        self.size = os.fstat(self.fd).st_size
        self.vol = vol
        with open(path, "rb") as f:
            blocks = journal.journal_map(f.read(), vol)
        self.head, self.blocks = blocks[0], frozenset(blocks[1:])
        self.lock = threading.Lock()
        self.kind, self.left, self.fell = "none", 0, None
        self.bad = set()
        # Each request but a read: (kind, first block, blocks, failed); and
        # the lengths this list had at each `arm`.
        self.writes, self.arms = [], []
        self.socket = path + ".sock"
        self.server = socket.socket(socket.AF_UNIX)
        self.server.bind(self.socket)
        self.server.listen(1)
        self.thread = threading.Thread(target=self.serve, daemon=True)
        self.thread.start()

    def arm(self, kind, after):
        """Fail the request of `kind` that comes after `after` others of it:
        a write with every later one of its blocks, a flush once. Return the
        kind of the request that failed since the last call, or None."""
        if kind not in KINDS:
            raise ValueError("a disk cannot fail %s" % kind)
        with self.lock:
            fell, self.fell = self.fell, None
            self.kind, self.left = kind, after
            self.bad.clear()
            self.arms.append(len(self.writes))
            if self.copy and len(self.arms) == 3:
                shutil.copyfile(self.path, self.copy)
            return fell

    def between(self, first, last):
        """The requests that came between two calls of `arm`, by their
        numbers."""
        return self.writes[self.arms[first]:self.arms[last]]

    def close(self):
        """End the service, which the end of QEMU has ended already, and
        close the image."""
        self.server.close()
        self.thread.join(10)
        os.close(self.fd)
        os.unlink(self.socket)

    def kind_of(self, at, data):
        """The kind of a write of `data` at the byte `at`."""
        block = at // self.vol.bsize
        if block == self.head:
            return "head"
        if block in self.blocks:
            return "log"
        return "data" if RECORD.match(data) else "place"

    def fails(self, kind, blocks):
        """Whether the request of `kind` for `blocks` is one to fail; the
        lock is held."""
        if self.kind == "gone":
            self.left -= 1
            hit = self.left < 0
        elif self.bad.intersection(blocks):
            hit = True
        elif self.fell is None and self.kind in (kind, "any") and kind != "read":
            self.left -= 1
            hit = self.left < 0
        else:
            hit = False
        if hit:
            self.fell = self.fell or kind
            self.bad.update(blocks)
        return hit

    def request(self, what, at, length, data):
        """Do one request; return the bytes read, or None when it fails."""
        bs = self.vol.bsize
        blocks = range(at // bs, (at + length + bs - 1) // bs)
        kind = {READ: "read", FLUSH: "flush"}.get(what) or self.kind_of(at, data)
        with self.lock:
            # A read fails only on a disk that is gone.
            hit = self.fails(kind, () if what in (READ, FLUSH) else blocks)
            if what != READ:
                self.writes.append((kind, blocks.start, len(blocks), hit))
            if hit:
                return None
            if what == READ:
                return os.pread(self.fd, length, at)
            if what == WRITE:
                os.pwrite(self.fd, data, at)
            return b""

    def serve(self):
        """Take QEMU's connection and its requests until it goes."""
        try:
            peer, _ = self.server.accept()
        except OSError:
            return
        with peer, peer.makefile("rb") as come:
            try:
                if self.greet(peer, come):
                    self.requests(peer, come)
            except (OSError, struct.error):
                pass

    def greet(self, peer, come):
        """Agree on the export; return whether the requests follow."""
        peer.sendall(struct.pack(">QQH", INIT, OPTION, 3))
        come.read(4)
        while True:
            _, option, length = struct.unpack(">QII", come.read(16))
            come.read(length)

            def answer(kind, body=b"", option=option):
                peer.sendall(struct.pack(">QIII", ANSWER, option, kind, len(body)) + body)

            if option == OPT_GO:
                answer(REP_INFO, struct.pack(">HQH", 0, self.size, HAS_FLAGS | SENDS_FLUSH))
                answer(REP_ACK)
                return True
            if option == OPT_ABORT:
                answer(REP_ACK)
                return False
            answer(REP_UNKNOWN)

    def requests(self, peer, come):
        """Answer requests until the peer closes the connection."""
        while True:
            head = come.read(28)
            if len(head) < 28:
                return
            _, _, what, cookie, at, length = struct.unpack(">IHHQQI", head)
            if what == CLOSE:
                return
            got = self.request(what, at, length, come.read(length) if what == WRITE else b"")
            peer.sendall(struct.pack(">IIQ", REPLY, EIO if got is None else 0, cookie))
            if got:
                peer.sendall(got)
