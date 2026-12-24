"""journal.py: the journal of ext3 and ext4 as the disk's log shows it.

`History` reads the log of a run and finds each transaction in it: the blocks
its commit gave the journal, those it revoked, and which writes of the log
hold them. From that the metadata every cut must leave is known without any
replay: that of the last transaction whose commit is on the disk, and of all
before it, block by block.

`Replay` is a replay of its own, written from the format's description in
Linux's Documentation/filesystems/ext4/journal.rst. It gives the writes it
would make, with the flushes between them, so that they can be cut too; and
it can be told to make one of the faults of FAULTS, which the judge must
find. It takes a transaction with a commit block for whole: the checksums are
e2fsck's to judge.
"""

import bisect
import struct

from volume import METADATA_CSUM, RECOVER, Reader, crc32c

MAGIC = 0xC03B3998
DESCRIPTOR, COMMIT, SUPER_V1, SUPER_V2, REVOKE = 1, 2, 3, 4, 5
ESCAPED, SAME_UUID, LAST = 1, 2, 8
J_64BIT, J_CSUM_V2, J_CSUM_V3 = 0x2, 0x8, 0x10
# What a replay can do wrong: leave out the revokes; take the last
# transaction although it has no commit block; and end without the flush
# between the blocks and the journal's superblock, or without the one after.
FAULTS = ("revoke", "commit", "flush1", "flush2")


class Super:
    """The fields of the journal's superblock, the bytes of its block."""

    def __init__(self, block):
        magic, kind = struct.unpack_from(">II", block, 0)
        if magic != MAGIC or kind not in (SUPER_V1, SUPER_V2):
            raise ValueError("the journal has no superblock")
        (self.bsize, self.length, self.first, self.sequence,
         self.start) = struct.unpack_from(">IIIII", block, 12)
        self.features = struct.unpack_from(">I", block, 40)[0] if kind == SUPER_V2 else 0

    def tag_size(self):
        """The bytes of a descriptor's tag, but for the UUID behind one."""
        if self.features & J_CSUM_V3:
            return 16
        size = 12 + (2 if self.features & J_CSUM_V2 else 0)
        return size if self.features & J_64BIT else size - 4

    def tail(self):
        """The bytes a checksum takes at a descriptor's and a revoke's end."""
        return 4 if self.features & (J_CSUM_V2 | J_CSUM_V3) else 0

    def tags(self, block):
        """The tags of the descriptor `block`, as (block, flags)."""
        out = []
        at, size = 12, self.tag_size()
        while at + size <= len(block) - self.tail():
            if self.features & J_CSUM_V3:
                low, flags, high = struct.unpack_from(">III", block, at)
            else:
                low, _, flags = struct.unpack_from(">IHH", block, at)
                high = struct.unpack_from(">I", block, at + 8)[0] if self.features & J_64BIT else 0
            out.append(((high << 32 if self.features & J_64BIT else 0) | low, flags))
            at += size + (0 if flags & SAME_UUID else 16)
            if flags & LAST:
                break
        return out

    def revoked(self, block):
        """The blocks that the revoke block `block` names."""
        end = struct.unpack_from(">I", block, 12)[0]
        width = 8 if self.features & J_64BIT else 4
        if end > len(block) - self.tail():
            raise ValueError("a revoke block names more than it holds")
        return [n for (n,) in struct.iter_unpack(">Q" if width == 8 else ">I", block[16:end])]

    def after(self, slot):
        """The journal's block behind `slot`, its first behind its last."""
        return slot + 1 if slot + 1 < self.length else self.first


class Transaction:
    """A transaction: its number, the journal's blocks it takes, its copies by
    block of the volume and the blocks it revokes; and, by entry of the log,
    -1 for the volume before it, the writes that hold it and its commit."""

    def __init__(self, seq):
        self.seq = seq
        self.slots = []
        self.blocks = {}
        self.revokes = set()
        self.writes = set()
        self.commit = None


def read_transaction(sup, read, slot, seq):
    """The transaction `seq` that begins at block `slot` of the journal, whose
    blocks `read` gives, with `commit` None when the journal ends before its
    commit block; None when nothing of it begins there."""
    tx = Transaction(seq)
    for _ in range(sup.length):
        block = read(slot)
        magic, kind, number = struct.unpack_from(">III", block, 0)
        if magic != MAGIC or number != seq or kind not in (DESCRIPTOR, COMMIT, REVOKE):
            break
        tx.slots.append(slot)
        slot = sup.after(slot)
        if kind == COMMIT:
            tx.commit = tx.slots[-1]
            break
        if kind == REVOKE:
            tx.revokes.update(sup.revoked(block))
            continue
        for home, flags in sup.tags(block):
            data = read(slot)
            tx.slots.append(slot)
            slot = sup.after(slot)
            tx.blocks[home] = struct.pack(">I", MAGIC) + data[4:] if flags & ESCAPED else data
    return tx if tx.slots else None


def journal_map(img, vol):
    """The blocks of the volume that hold its journal, in the journal's
    order."""
    reader = Reader(img, vol)
    node = reader.inode(vol.journal)
    blocks = reader.mapped(node[3], node[1])
    if sorted(blocks) != list(range(node[1] // vol.bsize)):
        raise ValueError("the journal has a hole")
    return [blocks[n] for n in range(len(blocks))]


class History:
    """The transactions of a run: of the journal its volume had before the
    log, and of the log's writes."""

    def __init__(self, img, vol, entries, log):
        self.vol = vol
        self.map = journal_map(img, vol)
        self.slot_of = {b: n for n, b in enumerate(self.map)}
        bs = vol.bsize
        now = [img[b * bs:(b + 1) * bs] for b in self.map]
        by = [-1] * len(now)
        self.sup = Super(now[0])
        self.txs = []
        # The journal's superblock as each write of it left it: the entry, the
        # tail's number and its place, 0 for an empty journal.
        self.tails = [(-1, self.sup.sequence, self.sup.start)]
        at = None
        if vol.recover and self.sup.start != 0:
            slot, seq = self.sup.start, self.sup.sequence
            while True:
                tx = read_transaction(self.sup, now.__getitem__, slot, seq)
                if tx is None or tx.commit is None:
                    break
                tx.writes, tx.commit = {-1}, -1
                self.txs.append(tx)
                slot, seq = self.sup.after(tx.slots[-1]), seq + 1
        for k, e in enumerate(entries):
            if e.flush:
                continue
            hit = []
            for off in range(0, e.length, bs):
                slot = self.slot_of.get((e.disk + off) // bs)
                if slot is not None:
                    now[slot] = log[e.data + off:e.data + off + bs]
                    by[slot] = k
                    hit.append(slot)
            for slot in hit:
                if slot == 0:
                    self.sup = Super(now[0])
                    self.tails.append((k, self.sup.sequence, self.sup.start))
                    if self.sup.start == 0:
                        at = None
                    elif at is None:
                        at = (self.sup.start, self.sup.sequence)
                    continue
                if at is None or struct.unpack_from(">III", now[slot], 0) != (MAGIC, COMMIT, at[1]):
                    continue
                tx = read_transaction(self.sup, now.__getitem__, at[0], at[1])
                if tx is None or tx.commit != slot:
                    raise ValueError("entry %d commits transaction %d, which the log does not hold "
                                     "whole" % (k, at[1]))
                tx.writes, tx.commit = {by[s] for s in tx.slots}, k
                self.txs.append(tx)
                at = (self.sup.after(slot), at[1] + 1)
        self.versions = {}
        for n, tx in enumerate(self.txs):
            for b in tx.revokes - set(tx.blocks):
                self.versions.setdefault(b, []).append((n, None))
            for b, data in tx.blocks.items():
                self.versions.setdefault(b, []).append((n, data))
        self.known = (None, None)

    def last(self, flush, kept):
        """The transaction, by its place in `txs`, that a disk must be left at
        which has every write before entry `flush` and those of `kept`: the
        last whose commit block and other blocks are on it, with every one
        before it; -1 for none."""
        n = bisect.bisect_left([tx.commit for tx in self.txs], flush) - 1
        kept = set(kept)
        while n + 1 < len(self.txs) and all(k < flush or k in kept
                                            for k in self.txs[n + 1].writes):
            n += 1
        return n

    def metadata(self, n):
        """The blocks whose content transaction `n` and those before it settle,
        with that content. A block that was revoked and not written again is
        none of them, since it may hold a file's data."""
        if self.known[0] != n:
            out = {}
            for b, versions in self.versions.items():
                k = bisect.bisect_right([v[0] for v in versions], n) - 1
                if k >= 0 and versions[k][1] is not None:
                    out[b] = versions[k][1]
            self.known = (n, out)
        return self.known[1]


class Replay:
    """The replay of the volume `img`, a bytes-like image that stays as it is:
    `writes` lists what it writes, each (block, bytes), and None for a flush,
    and `sequence` is the number after the last transaction it took."""

    def __init__(self, img, vol, blocks, fault=None):
        bs = vol.bsize

        def read(slot):
            b = blocks[slot]
            return img[b * bs:(b + 1) * bs]

        self.writes = []
        head = bytes(read(0))
        sup = Super(head)
        self.sequence = sup.sequence
        if not vol.recover:
            return
        txs = []
        slot = sup.start
        while sup.start != 0:
            tx = read_transaction(sup, read, slot, self.sequence)
            if tx is None or tx.commit is None and fault != "commit":
                break
            txs.append(tx)
            slot, self.sequence = sup.after(tx.slots[-1]), self.sequence + 1
            if tx.commit is None:
                break
        revoked = {}
        for tx in txs:
            for b in tx.revokes:
                revoked[b] = tx.seq
        last = {}
        for tx in txs:
            for b, data in tx.blocks.items():
                if fault == "revoke" or revoked.get(b, tx.seq - 1) < tx.seq:
                    last[b] = data
        self.writes = sorted(last.items())
        if fault != "flush1":
            self.writes.append(None)
        head = bytearray(head)
        struct.pack_into(">II", head, 24, self.sequence, 0)
        if sup.features & (J_CSUM_V2 | J_CSUM_V3):
            struct.pack_into(">I", head, 252, 0)
            struct.pack_into(">I", head, 252, crc32c(0xFFFFFFFF, head[:1024]))
        self.writes.append((blocks[0], bytes(head)))
        if fault != "flush2":
            self.writes.append(None)
        home = 1024 // bs
        block = bytearray(last.get(home, img[home * bs:(home + 1) * bs]))
        at = 1024 % bs
        flags = struct.unpack_from("<I", block, at + 96)[0]
        struct.pack_into("<I", block, at + 96, flags & ~RECOVER)
        if vol.ro_compat & METADATA_CSUM:
            struct.pack_into("<I", block, at + 1020,
                             crc32c(0xFFFFFFFF, block[at:at + 1020]))
        self.writes += [(home, bytes(block)), None]
