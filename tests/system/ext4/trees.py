"""trees.py: the cases of check.py in which one system writes volumes of every
shape and both read them, with no power cut.

A guest has several volumes, each on a partition of its first disk, and writes
what it finds on them, a line for each name, to a file on its second (trees.c).
The writer fills each volume and looks at it; then the other system looks; then
the same after the writer cut what it had made, and after it removed
everything. KINDS has what is written, and how often each looks. All looks at a
volume must be the same text, but for what a look at a mounted volume cannot
know yet, and e2fsck -fn must find the volume clean each time.
"""

import concurrent.futures
import os
import re
import struct
import time
import zlib

from volume import E2FSCK

# The lines of a guest have PAPER MiB.
PAPER = 64
# A volume of so many MiB is a sparse file, of which so many are written.
LARGE = 1024
WRITTEN = 900
SECTOR = 512
OLD = (b"the bytes of a file that was removed long ago\n" * 90)[:4096]

BASE = "none,has_journal,ext_attr,resize_inode,filetype,sparse_super,large_file"
EXT3 = BASE + ",dir_index"
# What mke2fs -t ext4 gives, named so that no mke2fs.conf changes it.
EXT4 = (EXT3 + ",orphan_file,extent,64bit,flex_bg,metadata_csum_seed,huge_file,dir_nlink,"
        "extra_isize,metadata_csum")

# The volumes of each type: a name, the features, the block and the inode in
# bytes, more arguments of mke2fs, and whether Rach2 writes such a volume or
# only reads it.
SHAPES = {
    "ext2": [
        ("plain", "none,ext_attr,filetype,sparse_super,large_file", 4096, 256, "", True),
    ],
    "ext3": [
        ("defaults", EXT3, 4096, 256, "", True),
        ("inodes-128", EXT3, 4096, 128, "", True),
        ("blocks-1k", EXT3, 1024, 256, "", True),
        ("blocks-2k", EXT3, 2048, 256, "", True),
        ("no-index", BASE, 4096, 256, "", True),
        ("small-groups", EXT3, 4096, 256, "-g 1024", True),
    ],
    "ext4": [
        ("defaults", EXT4, 4096, 256, "", True),
        ("no-checksums", EXT4.replace(",metadata_csum_seed", "").replace(",metadata_csum", ""),
         4096, 256, "", True),
        ("lazy", EXT4, 4096, 256, "-g 1024 -G 4 -E lazy_itable_init=1", True),
        ("blocks-1k", EXT4, 1024, 256, "", True),
        ("blocks-2k", EXT4, 2048, 256, "", True),
        ("inodes-128", EXT4, 4096, 128, "", True),
        ("descriptors-128", EXT4, 4096, 256, "-E desc-size=128", True),
        ("extent", BASE + ",extent", 4096, 256, "", True),
        ("64bit", BASE + ",extent,64bit", 4096, 256, "", True),
        ("flex_bg", BASE + ",flex_bg", 4096, 256, "-g 1024 -G 4", True),
        ("huge_file", BASE + ",huge_file", 4096, 256, "", True),
        ("dir_nlink", BASE + ",dir_nlink", 4096, 256, "", True),
        ("extra_isize", BASE + ",extra_isize", 4096, 256, "", True),
        ("metadata_csum", BASE + ",metadata_csum", 4096, 256, "", True),
        ("csum_seed", BASE + ",metadata_csum,metadata_csum_seed", 4096, 256, "", True),
        ("orphan_file", BASE + ",orphan_file", 4096, 256, "", True),
        ("dir_index", EXT3, 4096, 256, "", True),
        ("sparse_super2", BASE.replace("resize_inode,", "").replace("super", "super2") + ",extent",
         4096, 256, "-g 1024", True),
        ("uninit_bg", EXT3 + ",extent,uninit_bg", 4096, 256, "-g 1024", False),
        ("no-journal", EXT4.replace("has_journal,", "").replace("orphan_file,", ""), 4096, 256,
         "", False),
    ],
}
# The volumes for a directory of more directories than it can count.
CROWDS = {
    "ext4": [
        ("many", EXT4, 1024, 256, "", True),
        ("no-dir_nlink", EXT4.replace(",dir_nlink", ""), 1024, 256, "", True),
    ],
}
# A volume of 20 TiB, whose last blocks have numbers past 2^32. With the
# inodes that mke2fs would give it, the tables alone would have 300 GiB.
WIDES = {"ext4": [("20-TiB", EXT4.replace(",resize_inode", ""), 4096, 256,
                   "-E lazy_itable_init=1", True)]}
# What the cases of each kind do: their volumes, the MiB and the inodes of
# each, the volumes a guest has at most, the steps that write, the writer's
# looks behind each, and the other system's.
KINDS = {
    "trees": (SHAPES, 64, 6000, 4, ("fill", "cut", "empty"), ".live.look", "look.read"),
    "wide": (WIDES, 20 << 20, 200000, 1, ("wide", "swap", "cut", "empty"), ".look", "look.read"),
    "crowd": (CROWDS, 128, 70000, 1, ("crowd", "thin", "empty"), ".look", "read"),
}
# How the names of these cases end.
CASES = tuple("-" + kind for kind in KINDS)
# The fields of a line, in trees.c's order.
FIELDS = ("mode", "names", "owner", "group", "size", "blocks", "inode", "generation", "flags",
          "numbers", "read", "changed", "touched", "bytes", "somebody may", "path")


def partitions(path, count, mib):
    """Write to the disk at `path` a GPT of `count` partitions of `mib` MiB
    each, one behind the other from the second MiB."""
    size = os.path.getsize(path) // SECTOR
    entries = b"".join(
        struct.pack("<16s16sQQQ72s", bytes.fromhex("af3dc60f838472478e793d69d8477de4"),
                    b"rach2 ext4 trees"[:15] + bytes([k + 1]), (1 + k * mib) * 2048,
                    (1 + (k + 1) * mib) * 2048 - 1, 0, b"")
        for k in range(count)).ljust(128 * 128, b"\0")

    def header(at, other, table):
        fields = [b"EFI PART", 0x10000, 92, 0, 0, at, other, 34, size - 34, b"rach2 ext4 disk ",
                  table, 128, 128, zlib.crc32(entries)]
        fields[3] = zlib.crc32(struct.pack("<8sIIIIQQQQ16sQIII", *fields))
        return struct.pack("<8sIIIIQQQQ16sQIII", *fields).ljust(SECTOR, b"\0")

    whole = struct.pack("<BBBBBBBBII", 0, 0, 2, 0, 0xEE, 255, 255, 255, 1,
                        min(size - 1, 0xFFFFFFFF))
    with open(path, "r+b") as f:
        f.write(whole.rjust(446 + 16, b"\0").ljust(510, b"\0") + b"\x55\xaa")
        f.write(header(1, size - 1, 2) + entries)
        f.seek((size - 33) * SECTOR)
        f.write(entries + header(size - 1, 1, size - 33))


def make_volumes(run, path, shapes, uuid, mib, inodes):
    """Make at `path` the disk with a volume of `mib` MiB for each of `shapes`,
    whose free blocks and tables nobody has written hold OLD, or zeros when
    the volume is larger than any memory."""
    with open(path, "wb") as f:
        f.truncate((2 + len(shapes) * mib) << 20)
        f.seek(1 << 20)
        for _ in shapes if mib < LARGE else ():
            f.write(OLD * (mib * 256))
    partitions(path, len(shapes), mib)
    for k, (_, features, block, inode, more, _) in enumerate(shapes):
        own = re.search(r"-E (\S+)", more)
        extended = "offset=%d,nodiscard,root_owner=0:0,hash_seed=%s" % ((1 + k * mib) << 20, uuid)
        extended += "," + own.group(1) if own else ",lazy_itable_init=0"
        journal = ["-J", "size=4"] if "has_journal" in features else []
        run(["mke2fs", "-q", "-F", "-t", "ext4", "-O", features, "-b", str(block), "-I",
             str(inode), "-N", str(inodes), "-m", "0", "-U", uuid, "-E", extended] + journal +
            re.sub(r"-E \S+", "", more).split() + [path, "%dM" % mib])


def read_looks(text, count):
    """The looks of the lines `text`, for each of `count` volumes a list of
    (step, line of the volume, {path: line})."""
    if not text.endswith("\nend\n"):
        raise ValueError("the guest did not end its look")
    out = [[] for _ in range(count)]
    for line in text[text.index("volume "):-len("\nend\n")].split("\n"):
        word = line.split(" ")
        if word[0] == "volume":
            out[int(word[1])].append([word[2], None, {}])
            last = out[int(word[1])][-1]
        elif word[0] == "blocks":
            last[1] = line
        else:
            last[2][word[15]] = line
    return out


def without_writing(names):
    """The lines `names` with no word on whether somebody may write there,
    which a read-only mount denies before it looks at any right."""
    out = {}
    for path, line in names.items():
        word = line.split(" ")
        if word[14].isdigit():
            word[14] = str(int(word[14]) & 5)
        out[path] = " ".join(word)
    return out


def difference(one, other):
    """How the look `other` differs from `one`, in words, or None."""
    if one[1] != other[1]:
        return "%r and not %r" % (other[1], one[1])
    a, b = one[2], other[2]
    if "look" in (one[0], other[0]):
        a, b = without_writing(a), without_writing(b)
    bad = sorted(p for p in a.keys() | b.keys() if a.get(p) != b.get(p))
    if not bad:
        return None
    p = bad[0]
    if p not in a or p not in b:
        return "%d names, the first %s: %s" % (len(bad), p, "only here" if p in b else "missing")
    x, y = a[p].split(" "), b[p].split(" ")
    what = ["%s %s and not %s" % (FIELDS[k] if k < len(FIELDS) else "attributes", v, u)
            for k, (u, v) in enumerate(zip(x, y)) if u != v]
    if len(x) != len(y):
        what.append("%d attributes and not %d" % (len(y) - 16, len(x) - 16))
    return "%d names, the first %s: %s" % (len(bad), p, "; ".join(what[:6]))


class Trees:
    """One guest's volumes and all that was seen on them."""

    def __init__(self, work, kind, shapes, how, boot, run, failed):
        _, self.mib, self.inodes, _, self.stages, self.own, self.others = KINDS[kind]
        self.work, self.shapes, self.how = work, shapes, how
        self.boot, self.run, self.failed = boot, run, failed
        self.disk = os.path.join(work, "disk.img")
        self.faults = []
        self.high = []

    def step(self, fs, system, steps):
        """Boot `system` for `steps`; return its looks."""
        paper = os.path.join(self.work, "paper")
        with open(paper, "wb") as f:
            f.truncate(PAPER << 20)
        self.run(["mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-O", "none", "-N", "16",
                  paper])
        words = "cut.load=trees cut.volumes=%d cut.steps=%s cut.fs=%s cut.seed=%d%s%s" \
            % (len(self.shapes), steps, fs, self.how["seed"],
               " quiet cut.linux" if system == "linux" else "", self.how["words"])
        if self.high:
            words += " cut.dir=" + self.high[0][1:]
        self.boot(self.work, self.how, system, words, (self.disk, paper))
        return read_looks(self.run(["debugfs", "-R", "cat look", paper]), len(self.shapes))

    def judge(self, stage, looks):
        """Hold every look of `looks`, (system, looks) in order, against the
        first, and have e2fsck read each volume. Return the count of
        volumes that differ."""
        wrong = set()
        for k, shape in enumerate(self.shapes):
            all_looks = [("%s, %s" % (system, look[0]), look) for system, found in looks
                         for look in found[k]]
            first, want = all_looks[0]
            for title, look in all_looks[1:]:
                why = difference(want, look)
                if why:
                    wrong.add(shape[0])
                    self.faults.append("%s, %s: %s sees other than %s: %s"
                                       % (shape[0], stage, title, first, why))
            at = "%s?offset=%d" % (self.disk, (1 + k * self.mib) << 20)
            try:
                self.run([E2FSCK, "-fn", at])
            except self.failed as why:
                wrong.add(shape[0])
                self.faults.append("%s, %s: %s" % (shape[0], stage, why))
            print("  ext4: %s, %s: %d names, %d looks%s"
                  % (shape[0], stage, len(want[2]), len(all_looks),
                     ", which differ" if shape[0] in wrong else ""), flush=True)
        return len(wrong)

    def count(self, looks):
        """Hold the links of the crowded directory against what they must be:
        1 for one that cannot count them, or the most with nothing beyond."""
        for shape, look in zip(self.shapes, looks):
            names = sum(path.startswith("/many/") for path in look[0][2])
            links = int(look[0][2]["/many"].split(" ")[1])
            if (links, names) != ((1, 65301) if "dir_nlink" in shape[1] else (65000, 64998)):
                self.faults.append("%s: %d links and %d directories" % (shape[0], links, names))

    def far(self, look):
        """Count what the names of `look` have past block 2^32, by debugfs, and
        keep the directories there for the swap file; each kind must be
        there."""
        at = "%s?offset=%d" % (self.disk, 1 << 20)
        asked = os.path.join(self.work, "asked")
        with open(asked, "w", encoding="ascii") as f:
            f.writelines("stat %s\n" % path for path in look)
        said = self.run(["debugfs", "-f", asked, at]).split("debugfs: stat ")[1:]
        found = dict.fromkeys(("files", "attributes", "links", "directories", "nodes"), 0)
        self.high = []
        for part in said:
            path = part.split("\n", 1)[0]
            kind = re.search(r"Type: (\S+)", part)[1]
            blocks = part.split("EXTENTS:")[-1] if "EXTENTS:" in part else ""
            node = re.search(r"\(ETB\d+\):(\d+)", blocks)
            data = re.search(r"\(\d+(?:-\d+)?\):(\d+)", blocks)
            found["attributes"] += int(re.search(r"File ACL: (\d+)", part)[1]) >> 32 != 0
            found["nodes"] += node is not None and int(node[1]) >> 32 != 0
            if data and int(data[1]) >> 32:
                found[{"regular": "files", "symlink": "links"}.get(kind, "directories")] += 1
                if kind == "directory" and re.fullmatch(r"/w\.\d+", path):
                    self.high.append(path)
        print("  ext4: past block 2^32: %s" % ", ".join("%d %s" % (n, what)
                                                       for what, n in found.items()), flush=True)
        if not all(found.values()):
            self.faults.append("nothing of some kind is past block 2^32: %s" % found)

    def swapped(self):
        """Hold that both swap files lie past block 2^32 and that their pages
        were written there."""
        at = "%s?offset=%d" % (self.disk, 1 << 20)
        for name in ("swap.written", "swap.claimed"):
            path = "%s/%s" % (self.high[0], name)
            said = self.run(["debugfs", "-R", "stat " + path, at]).split("EXTENTS:")[1]
            runs = [(int(a), int(b or a)) for a, b in
                    re.findall(r"\(\d+(?:-\d+)?(?:\[u\])?\):(\d+)(?:-(\d+))?", said)]
            full = 0
            with open(self.disk, "rb") as f:
                for first, last in runs:
                    f.seek((1 << 20) + first * 4096)
                    data = f.read((last + 1 - first) * 4096)
                    full += sum(any(data[k:k + 4096]) for k in range(0, len(data), 4096))
            print("  ext4: %s: %d runs from block %d, %d pages written"
                  % (path, len(runs), min(runs)[0], full), flush=True)
            if min(runs)[0] >> 32 == 0 or full < 1000:
                self.faults.append("%s is not past block 2^32, or has no pages" % path)

    def go(self, fs, writer, uuid):
        """Take the volumes through their stages as `writer`, with the other
        system behind it each time, and return the faults. A volume that
        differs is not written again."""
        make_volumes(self.run, self.disk, self.shapes, uuid, self.mib, self.inodes)
        for stage in self.stages:
            # The swap is Rach2's, whoever writes the rest.
            who = "rach2" if stage == "swap" else writer
            reader = "rach2" if who == "linux" else "linux"
            began = time.monotonic()
            wrote = self.step(fs, who, stage + self.own)
            half = time.monotonic()
            read = self.step(fs, reader, self.others)
            print("  ext4: %s: %s %.1f s, %s %.1f s"
                  % (stage, who, half - began, reader, time.monotonic() - half), flush=True)
            if self.judge(stage, [(who, wrote), (reader, read)]):
                break
            if stage == "crowd":
                self.count(wrote)
            if stage == "wide":
                self.far(wrote[0][0][2])
            if stage == "swap":
                self.swapped()
        return self.faults


def shapes_of(name, only=""):
    """The shapes of the case `name`, or those of them that `only` names."""
    return [s for s in KINDS[name.split("-")[-1]][0][name.split("-")[-2]]
            if (s[5] or not name.startswith("rach2-")) and (not only or s[0] in only.split(","))]


def room(name):
    """The most MiB the directory of the case `name` takes."""
    mib = KINDS[name.split("-")[-1]][1]
    return ((mib if mib < LARGE else WRITTEN) + PAPER) * len(shapes_of(name))


def run_trees(name, work, how, boot, run, failed, uuid):
    """Run the case `name`, FS-KIND or rach2-FS-KIND, in the directory
    `work`: `boot` starts a guest, `run` a program, and `failed` is what is
    raised for a fault."""
    writer = "rach2" if name.startswith("rach2-") else "linux"
    fs = name.split("-")[-2]
    shapes = shapes_of(name, how["only"])
    if not shapes:
        raise failed("%s has no volume named %s" % (name, how["only"]))
    kind = name.split("-")[-1]
    count = -(-len(shapes) // KINDS[kind][3])
    parts = [shapes[k::count] for k in range(count)]
    guests = []
    for k, part in enumerate(parts):
        own = os.path.join(work, "guest%d" % k)
        os.mkdir(own)
        guests.append(Trees(own, kind, part, how, boot, run, failed))
    with concurrent.futures.ThreadPoolExecutor(max(1, how["jobs"])) as pool:
        ends = [pool.submit(g.go, fs, writer, uuid) for g in guests]
        faults = []
        for guest, end in zip(guests, ends):
            try:
                end.result()
            except (failed, ValueError) as why:
                guest.faults.append("%s: %s" % (", ".join(s[0] for s in guest.shapes), why))
            faults += guest.faults
    for fault in faults:
        print("  ext4: fault: " + fault, flush=True)
    if faults:
        raise failed("%d faults, the first: %s" % (len(faults), faults[0]))
