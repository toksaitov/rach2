"""Which blocks of an ext2, ext3 or ext4 volume are used, by its own bitmaps.

Reads the superblock, the group descriptors and the block bitmaps, and nothing
else. Every number is judged before its first use, and whatever is out of
place refuses the volume: a map that misses one used block would move a volume
that is not whole.
"""

import re
import struct

BLOCK = 4096
MAGIC_AT = 1024  # the superblock, whose magic is in the disk's third sector
MAGIC = 0xEF53

VALID, ERRORS, ORPHANS = 1, 2, 4  # s_state

COMPAT = {
    0x1: "dir_prealloc",
    0x4: "has_journal",
    0x8: "ext_attr",
    0x10: "resize_inode",
    0x20: "dir_index",
    0x1000: "orphan_file",
}
INCOMPAT = {
    0x2: "filetype",
    0x40: "extent",
    0x80: "64bit",
    0x200: "flex_bg",
    0x2000: "metadata_csum_seed",
}
RO_COMPAT = {
    0x1: "sparse_super",
    0x2: "large_file",
    0x8: "huge_file",
    0x10: "uninit_bg",
    0x20: "dir_nlink",
    0x40: "extra_isize",
    0x400: "metadata_csum",
}
NEEDS_RECOVERY = 0x4  # incompatible
ORPHAN_PRESENT = 0x10000  # read-only compatible
BLOCK_UNINIT = 0x2  # bg_flags: the group's bitmap was never written


class Refused(Exception):
    """What was asked is not done, and nothing was written for it."""


def _table():
    table = []
    for n in range(256):
        for _ in range(8):
            n = (n >> 1) ^ (0x82F63B78 if n & 1 else 0)
        table.append(n)
    return table


_CRC = _table()


def crc32c(crc, data):
    """The CRC-32C of data, begun with crc and not inverted at its end."""
    table = _CRC
    for byte in data:
        crc = table[(crc ^ byte) & 0xFF] ^ (crc >> 8)
    return crc


class Super:
    """A superblock's fields, judged. raw is its 1,024 bytes."""

    def __init__(self, raw, size):
        def u32(at):
            return struct.unpack_from("<I", raw, at)[0]

        def u16(at):
            return struct.unpack_from("<H", raw, at)[0]

        if len(raw) != 1024 or u16(56) != MAGIC:
            raise Refused("no ext2, ext3 or ext4 volume: the magic is not there")
        self.compat, self.incompat, self.ro_compat = u32(92), u32(96), u32(100)
        self.csum = bool(self.ro_compat & 0x400)
        if self.csum and crc32c(0xFFFFFFFF, raw[:1020]) != u32(1020):
            raise Refused("the superblock's checksum is wrong")
        if self.incompat & NEEDS_RECOVERY:
            raise Refused("the volume has a journal to replay: unmount it cleanly first")
        if self.ro_compat & ORPHAN_PRESENT or u32(232) != 0:
            raise Refused("the volume has orphans to end: unmount it cleanly first")
        for have, known, kind in (
            (self.compat, COMPAT, "compatible"),
            (self.incompat, INCOMPAT, "incompatible"),
            (self.ro_compat, RO_COMPAT, "read-only compatible"),
        ):
            unknown = have & ~sum(known)
            if unknown:
                raise Refused(f"{kind} features {unknown:#x} are none that volmove knows")
        if u16(58) != VALID:
            raise Refused(f"the volume's state is {u16(58)} and not {VALID}, clean")
        if u32(24) != 2:
            raise Refused("the volume's blocks are not of 4 KiB")
        wide = bool(self.incompat & 0x80)
        self.blocks = u32(4) | (u32(336) << 32 if wide else 0)
        self.per_group = u32(32)
        self.inodes_per_group = u32(40)
        self.inode_size = u16(88) if u32(76) else 128
        self.desc_size = u16(254) if wide else 32
        self.reserved = u16(206) if self.compat & 0x10 else 0
        self.uuid = raw[104:120]
        self.label = raw[120:136].split(b"\0")[0]
        if u32(20) != 0 or not 0 < self.blocks <= size // BLOCK:
            raise Refused(f"the volume has {self.blocks} blocks, more than its {size} bytes hold")
        if self.per_group % 8 or not 256 <= self.per_group <= 8 * BLOCK:
            raise Refused(f"{self.per_group} blocks in a group are too few or too many")
        if self.inode_size not in (128, 256, 512, 1024, 2048, 4096):
            raise Refused(f"an inode of {self.inode_size} bytes is none")
        if not 0 < self.inodes_per_group <= 8 * BLOCK:
            raise Refused(f"{self.inodes_per_group} inodes in a group are too few or too many")
        if self.desc_size not in ((64, 128, 256, 512, 1024) if wide else (32,)):
            raise Refused(f"a group's descriptor of {self.desc_size} bytes is none")
        if self.reserved > BLOCK // 4:
            raise Refused(f"{self.reserved} blocks kept for descriptors are too many")
        self.groups = -(-self.blocks // self.per_group)
        if u32(0) != self.inodes_per_group * self.groups:
            raise Refused(f"the count of inodes, {u32(0)}, is not that of {self.groups} groups")
        self.desc_blocks = -(-self.groups * self.desc_size // BLOCK)
        self.table_blocks = -(-self.inodes_per_group * self.inode_size // BLOCK)
        self.seed = u32(624) if self.incompat & 0x2000 else crc32c(0xFFFFFFFF, self.uuid)

    def uuid_text(self):
        """The UUID as people write it."""
        h = self.uuid.hex()
        return "-".join((h[:8], h[8:12], h[12:16], h[16:20], h[20:]))

    def has_super(self, group):
        """Whether the group begins with a copy of the superblock."""
        if group < 2 or not self.ro_compat & 0x1:
            return True
        for base in (3, 5, 7):
            power = base
            while power < group:
                power *= base
            if power == group:
                return True
        return False


def _descriptors(sb, read):
    """Each group's descriptor: bitmap, inodes' bitmap, table, free, flags, sum."""
    raw = read(BLOCK, sb.groups * sb.desc_size)
    out = []
    for g in range(sb.groups):
        d = raw[g * sb.desc_size : (g + 1) * sb.desc_size]
        lo = struct.unpack_from("<IIIHHHH", d, 0)
        bitmap, inodes, table, free = lo[0], lo[1], lo[2], lo[3]
        flags = lo[6]
        check = struct.unpack_from("<H", d, 24)[0]
        if sb.desc_size >= 64:
            hi = struct.unpack_from("<IIIH", d, 32)
            bitmap, inodes, table = bitmap | hi[0] << 32, inodes | hi[1] << 32, table | hi[2] << 32
            free |= hi[3] << 16
            check |= struct.unpack_from("<H", d, 56)[0] << 16
        if sb.csum:
            crc = crc32c(sb.seed, struct.pack("<I", g))
            crc = crc32c(crc, d[:30] + b"\0\0" + d[32:]) & 0xFFFF
            if crc != struct.unpack_from("<H", d, 30)[0]:
                raise Refused(f"group {g}: the descriptor's checksum is wrong")
        for name, at, count in (
            ("block bitmap", bitmap, 1),
            ("inode bitmap", inodes, 1),
            ("inode table", table, sb.table_blocks),
        ):
            if at < 1 or at + count > sb.blocks:
                raise Refused(f"group {g}: the {name}, block {at}, is outside the volume")
        out.append((bitmap, inodes, table, free, flags, check))
    return out


def _own_blocks(sb, descriptors):
    """The blocks the volume keeps for itself, as one number for each group
    whose bit n stands for the group's block n."""
    own = [0] * sb.groups

    def mark(at, count):
        while count:
            g, bit = divmod(at, sb.per_group)
            take = min(count, sb.per_group - bit)
            own[g] |= ((1 << take) - 1) << bit
            at, count = at + take, count - take

    for g, (bitmap, inodes, table, _, _, _) in enumerate(descriptors):
        first = g * sb.per_group
        if sb.has_super(g):
            count = 1 + sb.desc_blocks + sb.reserved
            if first + count > sb.blocks or count > sb.per_group:
                raise Refused(f"group {g}: no room for the superblock and the descriptors")
            mark(first, count)
        mark(bitmap, 1)
        mark(inodes, 1)
        mark(table, sb.table_blocks)
    return own


def used_runs(read, size):
    """The superblock and the used blocks of the volume that read gives.

    read(at, count) returns count bytes; size is how many there are. Returns
    the Super and a list of runs, (first block, count), rising and apart. The
    first of them has block 0, whose third sector is the superblock's.
    """
    sb = Super(read(MAGIC_AT, 1024), size)
    descriptors = _descriptors(sb, read)
    own = _own_blocks(sb, descriptors)
    runs = []
    for g, (bitmap, _, _, free, flags, check) in enumerate(descriptors):
        first = g * sb.per_group
        count = min(sb.per_group, sb.blocks - first)
        if flags & BLOCK_UNINIT and sb.ro_compat & 0x410:
            bits = own[g]
        else:
            raw = read(bitmap * BLOCK, BLOCK)
            if sb.csum:
                crc = crc32c(sb.seed, raw[: sb.per_group // 8])
                if sb.desc_size < 64:
                    crc &= 0xFFFF
                if crc != check:
                    raise Refused(f"group {g}: the block bitmap's checksum is wrong")
            bits = int.from_bytes(raw, "little") & ((1 << count) - 1)
            if own[g] & ~bits:
                raise Refused(f"group {g}: the bitmap calls blocks free that the volume needs")
        text = bin(bits)[:1:-1]
        if count - text.count("1") != free:
            raise Refused(
                f"group {g}: the bitmap has {count - text.count('1')} free blocks, "
                f"the descriptor {free}"
            )
        for run in re.finditer("1+", text):
            at, length = first + run.start(), run.end() - run.start()
            if runs and sum(runs[-1]) == at:
                runs[-1] = (runs[-1][0], runs[-1][1] + length)
            else:
                runs.append((at, length))
    return sb, runs
