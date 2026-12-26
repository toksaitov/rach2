"""cases.py: what the cases of the ext4 suite ask of a cut beyond the rules
every cut must hold (cuts.py), and whether a run forced what its case is there
to force, which the log of the disk's writes says.
"""

import bisect
import os
import re
import struct

import replay
import volume

RECOVER = volume.RECOVER


class Check:
    """What a case asks of a cut: nothing more, unless a class below says so.
    `cut` is the entry of the log before which the power went, and `want` the
    place in the run's history of the last transaction on the disk."""

    reads = volume.Reader

    def __init__(self, run):
        self.run = run
        self.linux = re.search(r"\bcut\.linux\b", run.words) is not None
        # Linux's ext4 chooses a new file's blocks when it writes them back,
        # and marks them unwritten until they are, unless both are turned off.
        self.late = (self.linux and "cut.fs=ext4" in run.words and
                     "nodelalloc,dioread_lock" not in run.words)
        # Rach2 reserves the blocks of a file with pointers by a writing of
        # zeros; on a disk of old bytes a block of zeros is a written one.
        # A page of a shared mapping goes out with the zeros of its hole when
        # the write-back comes between the fault of a store and the store.
        self.zeroed = not self.linux and "cut.fs=ext3" in run.words and "old=1" in run.words or \
            "cut.load=mapped" in run.words

    def reader(self, img):
        """A reader of the replayed volume `img`."""
        return self.reads(img, volume.Volume(img), self.run.group, linux=self.linux,
                          late=self.late, zeroed=self.zeroed)

    def void(self):
        """Why the log of the run does not hold what the case is there to
        force, or None."""
        return None

    def void_after(self, cuts):
        """The same of the run's cuts, each (number, (C, F, kept))."""
        return None

    def needed(self):
        """The cuts C that the case cannot do without."""
        return []

    def before(self, reader, cut, want, orphans):
        """The faults of a volume once it was replayed, which `reader` reads,
        with `orphans` on its lists."""
        return []

    def ended(self, path):
        """The faults of the volume in the file `path`, whose orphans were
        just ended, by a program that reads it whole."""
        return []

    def after(self, reader, found, cut, want):
        """The faults of the volume once its orphans were ended, whose files
        are `found`."""
        return []

    # What the log says, for the classes below.

    def told(self, *words):
        """The guest's lines `did WORDS ...`, each (entry, the words after)."""
        n = len(words) + 1
        return [(self.run.entry_at(note), note[n:-1]) for note in self.run.notes
                if note[:n] == ("did",) + words]

    def tail(self, cut):
        """The number of the oldest transaction that a replay at the entry
        `cut` begins with, or None for an empty journal."""
        tails = self.run.history.tails
        _, seq, start = tails[bisect.bisect_left([t[0] for t in tails], cut) - 1]
        return seq if start else None

    def inodes(self):
        """The inodes that the transactions write: (transaction, by its place,
        inode, its bytes), in the order of the transactions."""
        vol = self.run.vol
        per = vol.bsize // vol.isize
        tables = {}
        for g, (_, _, table) in enumerate(vol.groups):
            for b in range((vol.ipg + per - 1) // per):
                tables[table + b] = g * vol.ipg + b * per + 1
        for n, tx in enumerate(self.run.history.txs):
            for b, data in tx.blocks.items():
                first = tables.get(b)
                for k in range(per if first else 0):
                    yield n, first + k, data[k * vol.isize:(k + 1) * vol.isize]

    def orphans(self, linked):
        """The transactions, by their places, at whose end an inode that has a
        name (`linked`) or has none is on the volume's list of orphans or in
        its orphan file."""
        run, vol, history = self.run, self.run.vol, self.run.history
        links = {}
        for n, ino, data in self.inodes():
            links.setdefault(ino, []).append((n, struct.unpack_from("<H", data, 26)[0]))
        homes = {1024 // vol.bsize: None}
        if vol.orphan_file:
            reader = volume.Reader(run.base, vol)
            node = reader.inode(vol.orphan_file)
            homes.update((b, vol.bsize // 4 - 2) for b in reader.mapped(node[3], node[1]).values())
        now = {}
        out = set()
        for n, tx in enumerate(history.txs):
            for b, room in homes.items():
                data = tx.blocks.get(b)
                if data is not None and room is None:
                    now[b] = struct.unpack_from("<I", data, 1024 % vol.bsize + 232)
                elif data is not None:
                    now[b] = struct.unpack_from("<%dI" % room, data)
            for ino in {i for inos in now.values() for i in inos if i}:
                known = [had for at, had in links.get(ino, []) if at <= n]
                if known and (known[-1] > 0) == linked:
                    out.add(n)
        return out

    def cut_at(self, cuts, places):
        """How many of `cuts` leave the disk at a transaction of `places`."""
        last = self.run.history.last
        return sum(1 for _, (_, f, kept) in cuts if last(f, kept) in places)


class Revoke(Check):
    """A block that a transaction wrote as metadata, that a later one freed
    and that a file has now: the replay may not write the old bytes over the
    file's. Then the block is metadata again, and its new bytes do count."""

    def needed(self):
        return sorted({a for spans in self.windows().values() for a, _ in spans})

    def windows(self):
        """For each kind of block, the cuts, from and to, at which the old
        metadata is in the journal and the file's bytes are on the disk: they
        end when the block is metadata again, or when the journal's tail
        passes the transaction that wrote the old."""
        run, history = self.run, self.run.history
        marks = self.told("revoke")
        out = {}
        for (begin, (kind,)), (end, _) in zip(marks, marks[1:]):
            out[kind] = []
            for n, tx in enumerate(history.txs):
                if not begin <= tx.commit < end:
                    continue
                for b in tx.revokes:
                    old = [m for m, data in history.versions[b] if m < n and data is not None and
                           history.txs[m].commit >= begin]
                    again = [m for m, data in history.versions[b] if m > n and data is not None and
                             history.txs[m].commit < end]
                    given = [k for k in range(tx.commit, end) if run.writes_block(k, b)]
                    if not old or not again or not given:
                        continue
                    # With no flush after it the write opens no window.
                    first = next((k for k in range(given[0], end) if run.entries[k].flush), end) + 1
                    last = min([history.txs[again[0]].commit] +
                               [k for k, seq, start in history.tails
                                if k > tx.commit and
                                (start == 0 or seq > history.txs[old[-1]].seq)])
                    if first < last:
                        out[kind].append((first, last))
        return out

    def void(self):
        windows = self.windows()
        lack = [kind for _, (kind,) in self.told("revoke")[:-1] if not windows.get(kind)]
        return lack and "no block of these kinds went from the journal to a file and back while " \
            "its old bytes were in the journal: " + ", ".join(lack)

    def void_after(self, cuts):
        lack = [kind for kind, spans in self.windows().items()
                if not any(a <= c <= b for _, (c, _, _) in cuts for a, b in spans)]
        return lack and "no cut fell between the file's sync and the block's next use: " + \
            ", ".join(lack)


class Full(Check):
    """A journal that is full and goes round. Its room is taken back in this
    order: the blocks to their places, a flush, the new tail, a flush; and
    then a transaction writes over the oldest. Linux does so at once. Rach2
    takes the room back while half of the journal is free, so other flushes
    come between, and the loss of the tail's own cannot show."""

    def void(self):
        run, history = self.run, self.run.history
        rounds = sum(1 for tx in history.txs if tx.slots != sorted(tx.slots))
        if rounds < 2:
            return "the journal went round %d times" % rounds
        flushes = [k for k, e in enumerate(run.entries) if e.flush]
        behind = ahead = 0
        for (_, was, _), (k, seq, start) in zip(history.tails, history.tails[1:]):
            n = bisect.bisect_left(flushes, k)
            if start == 0 or seq <= was or n < 2 or n + 2 > len(flushes):
                continue
            behind += any(run.metadata_write(w) for w in range(flushes[n - 2] + 1, flushes[n - 1]))
            old = {slot for tx in history.txs if was <= tx.seq < seq for slot in tx.slots}
            ahead += any(run.slots_of(w) & old for w in range(flushes[n] + 1, flushes[n + 1]))
        if not behind:
            return "no block went to its place right before the journal's tail moved"
        if not ahead and self.linux:
            return "no transaction wrote over the oldest right after the journal's tail moved"
        return None


class Largest(Check):
    """A transaction of the most blocks the journal lets one have."""

    def void(self):
        history = self.run.history
        most = max(len(tx.slots) for tx in history.txs)
        if most < history.sup.length // 5:
            return "the largest transaction has %d blocks of %d" % (most, history.sup.length)
        return None


class Held(Check):
    """Removed things that a program holds open: a cut ends them."""

    def void_after(self, cuts):
        if not self.cut_at(cuts, self.orphans(False)):
            return "no cut fell while a removed file was held"
        return None

    def after(self, reader, found, cut, want):
        return ["%s, whose removal was synced, is there" % path[len("/v"):]
                for at, (path,) in self.told("gone") if at <= cut and path[len("/v"):] in found]


class Half(Check):
    """A truncation that takes several transactions, of a file whose extent
    tree has two levels of index blocks when the volume's blocks are small."""

    def ended(self, path):
        """An e2fsck without our patches takes a leaf that begins behind the
        file's size for damage in such a tree. Rach2 leaves none there."""
        return [] if self.linux else volume.refused(path)

    def needed(self):
        """Some cuts between the commit of each transaction that leaves a
        truncation half done and the next one's: the windows are short, and
        the file's own writes are most of the log."""
        ends = [tx.commit for tx in self.run.history.txs] + [len(self.run.entries)]
        out = set()
        for n in self.orphans(True):
            first, last = ends[n] + 1, ends[n + 1]
            out.update(range(first, last + 1, max(1, (last - first) // 8)))
        return sorted(out)

    def void_after(self, cuts):
        if not self.cut_at(cuts, self.orphans(True)):
            return "no cut fell inside a truncation"
        return None


class Beside(Check):
    """Small files synced while a long copy goes on."""

    def void(self):
        run = self.run
        copy = [k for k, e in enumerate(run.entries)
                if not e.flush and run.log[e.data:e.data + 8] == b"b.000001"]
        saves = [w for w in run.synced if copy and copy[0] < w[5] < copy[-1]]
        if len(saves) < 3:
            return "%d files were synced while the copy was written" % len(saves)
        return None


class Tail(Check):
    """A file cut inside a block and made longer again, beside a commit."""

    def void(self):
        sizes, straddled = {}, set()
        for _, ino, data in self.inodes():
            size = struct.unpack_from("<I", data, 4)[0]
            who = (ino, data[100:104])
            if sizes.setdefault(who, size) != size and size and sizes[who]:
                straddled.add(who)
            sizes[who] = size
        if len(straddled) < 5:
            return "a commit fell between the lengths of %d files" % len(straddled)
        return None


class Rest(Check):
    """A part of a reserved block written, and the rest of it never."""

    def void(self):
        if "cut.fs=ext4" not in self.run.words:
            return None
        reader = volume.Reader(self.run.base, self.run.vol)
        fresh, both = set(), set()
        for _, ino, data in self.inodes():
            ptrs = struct.unpack_from("<15I", data, 40)
            who = (ino, data[100:104])
            if ptrs[0] & 0xFFFF != volume.EXTENT_MAGIC or ptrs[1] & 0xFFFF0000:
                continue
            kinds = {unwritten for _, _, _, unwritten in reader.runs(ptrs)}
            if kinds == {True}:
                fresh.add(who)
            elif kinds == {True, False} and who in fresh:
                both.add(who)
        if len(both) < 5:
            return "%d files had a part of their reserved blocks written" % len(both)
        return None


class Marks(Check):
    """The marks that a mount, a remount and an unmount leave."""

    def void(self):
        run = self.run
        at = 1024 + 96
        marks = [struct.unpack_from("<I", run.log, e.data + at - e.disk)[0] & RECOVER != 0
                 for e in run.entries if not e.flush and e.disk <= at < e.disk + e.length]
        turns = sum(1 for a, b in zip(marks, marks[1:]) if a != b)
        if turns < 8:
            return "the mark of a journal to replay changed %d times" % turns
        return None


class Pipes(volume.Reader):
    """Reads a volume on which a pipe may have a name."""

    def walk(self, ino=2, path=""):
        found = super().walk(ino, path)
        self.faults = [x for x in self.faults if not re.search(r" is inode \d+ of mode 01\d{4}$", x)]
        return found


class Locks(Check):
    """A node's lock wanted inside a transaction, for each way a call enters
    the driver, while the journal commits."""

    reads = Pipes
    ways = 18

    def void(self):
        marks = self.told("locks")
        commits = [tx.commit for tx in self.run.history.txs]
        few = [way for (begin, (way,)), (end, _) in zip(marks, marks[1:])
               if sum(1 for k in commits if begin <= k < end) < 3]
        if len(marks) != self.ways + 1 or few:
            return "the journal made fewer than three commits beside these of %d calls: %s" \
                % (len(marks) - 1, ", ".join(few))
        return None


class Commits(Check):
    """Git's commits, of which it syncs nothing. That the branch leads to a
    commit that is whole, replay.py's `repository` asks; and a commit that a
    sync covered is there."""

    def void(self):
        if not self.told("committed"):
            return "no commit was synced"
        return None

    def after(self, reader, found, cut, want):
        need = max([int(n) for at, (n,) in self.told("committed") if at <= cut], default=0)
        there = getattr(reader, "commits", 0)
        if there < need:
            return ["the branch leads to %d commits, and a sync answered for %d" % (there, need)]
        return []


class Names(volume.Reader):
    """Reads what `calls` made below /c: each name's kind, mode, length and
    inode."""

    def walk(self, ino=2, path=""):
        found = {}
        for name, child in self.entries(ino):
            if ino == 2 and name != "c":
                continue
            p = path + "/" + name
            mode, size, links, _, _, _ = self.inode(child)
            kind = {0x4000: "d", 0x8000: "f", 0xA000: "l"}.get(mode & 0xF000, "?")
            found[p] = (kind, 0 if kind == "l" else mode & 0o7777, 0 if kind == "d" else size,
                        child, links)
            if kind == "d":
                if len(path) > 4096:
                    raise ValueError("the directories below /c do not end")
                found.update(self.walk(child, p))
        return found


def look(tree):
    """What tells one state of `calls` from another: each name with its kind,
    mode and length, and the first name of its inode. `tree` maps a name to
    (kind, mode, length, inode, ...)."""
    first = {}
    for p in sorted(tree):
        first.setdefault(tree[p][3], p)
    return tuple((p, tree[p][:3], first[tree[p][3]]) for p in sorted(tree))


class Calls(Check):
    """One process's calls, each whole: a cut leaves the names, lengths and
    modes as after some call, none before the last one a sync answered for."""

    reads = Names

    def __init__(self, run):
        super().__init__(run)
        self.kept = [(at, int(n)) for at, (n,) in self.told("kept")]
        self.states = {}
        tree = {"/c": ("d", 0o755, 0, 0)}
        self.states[look(tree)] = [0]
        for k, (_, (n, op, a, b, arg)) in enumerate(self.told("call"), 1):
            if int(n) != k:
                raise ValueError("the host missed call %d" % k)
            self.call(tree, k, op, "/c/" + a, "/c/" + b, int(arg))
            self.states.setdefault(look(tree), []).append(k)

    @staticmethod
    def call(tree, k, op, a, b, arg):
        """Do in `tree` what call `k` did."""
        if op in ("create", "mkdir", "symlink"):
            tree[a] = {"create": ("f", 0o644, 0, k), "mkdir": ("d", 0o755, 0, k),
                       "symlink": ("l", 0, arg, k)}[op]
        elif op in ("unlink", "rmdir"):
            del tree[a]
        elif op == "link":
            tree[b] = tree[a]
        elif op == "rename":
            if b in tree and tree[a][3] == tree[b][3]:
                return
            for p in [p for p in tree if p == a or p.startswith(a + "/")]:
                tree[b + p[len(a):]] = tree.pop(p)
        else:
            kind, mode, size, ino = tree[a]
            new = (kind, arg, size, ino) if op == "mode" else (kind, mode, arg, ino)
            for p in [p for p in tree if tree[p][3] == ino]:
                tree[p] = new

    def after(self, reader, found, cut, want):
        need = max([n for at, n in self.kept if at <= cut], default=-1)
        if not found and need < 0:
            return []
        there = self.states.get(look(found))
        if there is None:
            return ["the names are those after no call, and a sync answered for %d" % need]
        if there[-1] < need:
            return ["the names are those after call %d, and a sync answered for %d"
                    % (there[-1], need)]
        return []


class Files(Check):
    """Files whose size and digest the guest told."""

    def sums(self, *words):
        """What the guest said of each file with `did WORDS`: by its path the
        (entry, the words after the path)."""
        out = {}
        for at, (path, *more) in self.told(*words):
            out.setdefault(path, []).append((at, more))
        return out

    def whole(self, kind, found, cut, root):
        """The faults of the files told of by the word `kind`, below the mount
        at `root`: each is there with its bytes from its sync to its removal,
        and there whole or gone from then on."""
        gone = {path: at for path, ((at, _),) in self.sums("remove").items()}
        out = []
        for path, ((at, (size, crc)),) in self.sums(kind).items():
            there = found.get(path[len(root):])
            if there is None and at <= cut <= gone.get(path, cut):
                out.append("%s, synced, is not there" % path)
            if there is not None and at <= cut and there[1:3] != (int(size), int(crc, 16)):
                out.append("%s, synced with %s bytes, has %d that are not its own"
                           % (path, size, there[1]))
        return out


class Last(Files):
    """Files saved by renames, of which the last alone is synced: each has a
    whole generation, and after the sync the new one."""

    def void(self):
        commits = [tx.commit for tx in self.run.history.txs]
        ends = dict((n, at) for at, (n,) in self.told("last"))
        mixed = sum(1 for at, (n,) in self.told("begin")
                    if sum(1 for k in commits if at <= k < ends[n]) > 1)
        return None if mixed else "no commit fell between the renames of a round"

    def after(self, reader, found, cut, want):
        need = max([int(n) + 1 for at, (n,) in self.told("last") if at <= cut], default=0)
        out = self.whole("big", found, cut, "/v")
        for path, made in self.sums("made").items():
            there = found.get(path[len("/v"):])
            if there is None:
                out += ["%s is not there, and a sync answered for save %d" % (path, need)] * \
                    (need > 0)
                continue
            saves = [int(gen) for _, (gen, size, crc) in made
                     if there[1:3] == (int(size), int(crc, 16))]
            if not saves:
                out.append("%s holds no save whole, but %d bytes" % (path, there[1]))
            elif max(saves) < need:
                out.append("%s holds save %d, and a sync answered for save %d"
                           % (path, max(saves), need))
        return out


class Outer(volume.Reader):
    """Reads a volume that has another in its file /inner.img."""

    def walk(self, ino=2, path=""):
        found = super().walk(ino, path)
        self.faults = [x for x in self.faults if not x.startswith("/inner.img is a file")]
        return found


class Upon(Files):
    """A volume with a journal in a file of another: each is whole after its
    own replay, the outer one's first."""

    reads = Outer

    def void(self):
        if len(self.told("outer")) < 3:
            return "%d files were synced on the outer volume" % len(self.told("outer"))
        return None

    def after(self, reader, found, cut, want):
        out = self.whole("outer", found, cut, "/v")
        ready = self.told("image")
        if not ready or ready[0][0] > cut:
            return out
        node = reader.inode(dict(reader.entries(2))["inner.img"])
        path = os.path.join(self.run.work, "inner.%d" % os.getpid())
        try:
            with open(path, "wb") as f:
                f.truncate(node[1])
                for n, b in reader.mapped(node[3], node[1]).items():
                    f.seek(n * reader.vol.bsize)
                    f.write(reader.block(b))
            return out + self.inner(path, cut)
        finally:
            os.unlink(path)

    def inner(self, path, cut):
        """The faults of the inner volume, whose bytes are the file `path`.
        e2fsck's replay ends the orphans too, so that none is left."""
        status, said = volume.tool(volume.E2FSCK, "-y", "-E", "journal_only", path)
        faults = ["the replay: " + line for line in said.splitlines()
                  if not (volume.QUIET.fullmatch(line) or volume.ORPHAN.fullmatch(line))]
        if status not in (0, 1):
            faults.append("the replay exits %d" % status)
        faults += volume.mended(path, ())
        if faults:
            return ["the inner volume: " + x for x in faults]
        with open(path, "rb") as f:
            img = f.read()
        reader = volume.Reader(img, volume.Volume(img), self.run.group, zeroed=self.zeroed)
        found = reader.walk()
        return ["the inner volume: " + x
                for x in reader.faults + self.whole("inner", found, cut, "/in")]


class Tight(Upon):
    """The same with an outer volume that gets full and a cache of fewer
    buffers than a quarter of the journal has blocks. An eighth of them is the
    most a transaction may have, and the load has some near it."""

    def void(self):
        history = self.run.history
        most = max(len(tx.slots) for tx in history.txs)
        if not 100 < most < history.sup.length // 4 // 8:
            return "the largest transaction has %d blocks of %d" % (most, history.sup.length)
        if not self.told("full"):
            return "the outer volume was never full"
        return super().void()


class Fresh(Files):
    """Files that are written from their beginning on and that the volume
    learns of later than their writer, by fresh.c: whatever a cut leaves of
    one, each byte below its size is its own, and none a zero that nothing
    wrote; and the whole file is there from the first commit after its
    close."""

    def spared(self, path, want):
        """The bytes of the file `path` that may be zeros while transaction
        `want` is the last on the disk: none, unless a class below says so."""
        return range(0)

    def lacks(self, reader, found, path, want):
        """The first byte of the file `path` below its size that no record of
        its own covers and that is not spared, or None."""
        ino, size = found[path][:2]
        data = reader.data(reader.inode(ino)[3], size)
        spared = self.spared(path, want)
        return next((at for at in range(0, size, replay.RECORD) if at not in spared and
                     data.count(0, at, at + replay.RECORD) == replay.RECORD), None)

    def whole_below(self, reader, found, want):
        """The faults of files that are not whole below their size."""
        out = []
        for path in found:
            at = self.lacks(reader, found, path, want)
            if at is not None:
                out.append("%s of %d bytes has zeros at byte %d" % (path, found[path][1], at))
        return out

    def after(self, reader, found, cut, want):
        out = self.whole_below(reader, found, want)
        for at, (path, ino, size) in self.told("closed"):
            there = found.get(path[len("/v"):])
            if at <= cut and (there is None or there[:2] != (int(ino), int(size))):
                out.append("%s, closed with %s bytes before a commit, is %s" % (path, size, there))
        return out

    def states(self, ino):
        """Inode `ino` as each transaction that writes it leaves it:
        (transaction, size, its runs)."""
        out = []
        for n, which, data in self.inodes():
            if which != ino:
                continue
            now = self.run.history.metadata(n)
            ptrs = struct.unpack_from("<15I", data, 40)
            size = struct.unpack_from("<I", data, 4)[0]
            if ptrs[0] & 0xFFFF == volume.EXTENT_MAGIC:
                out.append((n, size, Then(self.run.base, self.run.vol, now).runs(ptrs)))
        return out


class Then(volume.Reader):
    """Reads the metadata `now` of one moment of a run over the volume it
    began with."""

    def __init__(self, img, vol, now):
        super().__init__(img, vol)
        self.now = now

    def block(self, b):
        return self.now.get(b) or super().block(b)


class Writing(Fresh):
    """Files still being written at the flusher's turns, then closed."""

    def void(self):
        told = behind = 0
        files = self.told("closed")
        for _, (_, ino, size) in files:
            states = self.states(int(ino))
            told += len({s for _, s, _ in states if 0 < s < int(size)}) >= 2
            behind += any(fresh and (first + count) * self.run.vol.bsize > s
                          for _, s, runs in states for first, _, count, fresh in runs)
        if told * 2 < len(files) or behind * 2 < len(files):
            return "of %d files %d were told in parts and %d had blocks behind their end" \
                % (len(files), told, behind)
        return None


class Growing(Fresh):
    """Files that get blocks ahead of their small writes: they are the file's
    while it grows, and none is left behind the end of a file that was closed,
    stood idle for some turns of the flusher or was open when the volume got
    full. One of them is cut in the middle: the block of the new end goes to the
    disk with zeros behind that end before the transaction with the new size
    commits, as Linux's ordered mode writes it (ext4_block_truncate_page), so
    until then the file may have its old size and those zeros."""

    def __init__(self, run):
        super().__init__(run)
        self.halves = {}
        for _, (path, ino, size) in self.told("halved"):
            size, bsize = int(size), run.vol.bsize
            cut = max((n for n, now, _ in self.states(int(ino)) if now == size), default=0)
            self.halves[path[len("/v"):]] = cut, range(size, -(-size // bsize) * bsize)

    def spared(self, path, want):
        cut, zeros = self.halves.get(path, (0, range(0)))
        return zeros if want < cut else range(0)

    @staticmethod
    def behind(runs, size, bsize):
        """How many blocks a file of `size` bytes with the runs `runs` has
        behind its end."""
        return max((first + count for first, _, count, _ in runs), default=0) - -(-size // bsize)

    def void(self):
        ahead = self.told("ahead")
        commits = [tx.commit for tx in self.run.history.txs]
        had = 0
        for at, (_, ino, size) in ahead:
            last = bisect.bisect_left(commits, at)
            runs = [runs for n, _, runs in self.states(int(ino)) if n <= last]
            had += bool(runs) and self.behind(runs[-1], int(size), self.run.vol.bsize) > 0
        if not ahead or had * 2 < len(ahead):
            return "of %d files %d had blocks ahead in a commit" % (len(ahead), had)
        return None

    def after(self, reader, found, cut, want):
        out = super().after(reader, found, cut, want)
        for at, (path, ino, size) in self.told("closed") + self.told("idle"):
            if at <= cut:
                left = self.behind(reader.runs(reader.inode(int(ino))[3]), int(size),
                                   self.run.vol.bsize)
                if left > 0:
                    out.append("%s has %d blocks behind its end" % (path, left))
        return out


class Naming(Fresh):
    """Files that get a name while they are written: whatever name leads to
    one has all that was written before it got the name, and after the next
    commit it does lead there."""

    def void(self):
        files = [(at, int(ino), int(size)) for at, (_, ino, size) in self.told("named")]
        commits = [tx.commit for tx in self.run.history.txs]
        fresh = 0
        for at, ino, size in files:
            before = [s for n, s, _ in self.states(ino) if commits[n] < at]
            fresh += bool(before) and before[-1] < size
        if len(files) < 14 or fresh < 7:
            return "of %d files that got a name %d were not told before it" % (len(files), fresh)
        return None

    def after(self, reader, found, cut, want):
        out = super().after(reader, found, cut, want)
        old = {path: (at, int(ino), int(size)) for at, (path, ino, size) in self.told("old")}
        for _, (path, ino, size) in self.told("named"):
            there = found.get(path[len("/v"):])
            if there and there[0] == int(ino) and there[1] < int(size):
                out.append("%s leads to a file with %d of the %s bytes it had before it got the name"
                           % (path, there[1], size))
        for path, (at, ino, size) in old.items():
            there = found.get(path[len("/v"):])
            if at <= cut and there is None:
                out.append("%s, synced, leads to neither the old file nor the new one" % path)
            if at <= cut and there and there[0] == ino and there[1] != size:
                out.append("%s leads to the old file with %d of its %d bytes"
                           % (path, there[1], size))
        for at, (path, ino) in self.told("covered"):
            there = found.get(path[len("/v"):])
            if at <= cut and (there is None or there[0] != int(ino)):
                out.append("%s does not lead to the file that got the name before a commit, but to "
                           "%s" % (path, there))
        return out


class Runs(Fresh):
    """Files of single blocks between holes, whose generation says when each
    was written: a hole that was filled later than the file's last block may
    read as zeros, and none that was filled before it."""

    AT, APART, RUNS = 2, 6, 31

    def order(self, form):
        """When each block of a file of the form `form` was written, by its
        number."""
        out = {}
        for i in range(self.RUNS):
            out.update({self.APART * i + self.AT + k: i for k in range(2)})
        late = [self.AT - 1] + [self.AT + 2] * (form == "middle") + \
            [self.APART * (self.RUNS + 1) + self.AT]
        out.update({b: self.RUNS + n for n, b in enumerate(late)})
        return out

    def whole_below(self, reader, found, want):
        out = []
        bs = self.run.vol.bsize
        for _, (form, path, _) in self.told("form"):
            path = path[len("/v"):]
            if path not in found or found[path][1] == 0:
                continue
            ino, size = found[path][:2]
            order = self.order(form)
            there = reader.mapped(reader.inode(ino)[3], size)
            last = order.get((size - 1) // bs)
            if last is None or size % bs:
                out.append("%s ends at %d bytes, where no block does" % (path, size))
                continue
            lack = [b for b in sorted(order) if b * bs < size and order[b] <= last
                    and b not in there]
            if lack:
                out.append("%s of %d bytes reads as zeros in its blocks %s, written before its last"
                           % (path, size, lack))
        return out

    def void(self):
        forms = self.told("form")
        ends = {path: at for at, (path,) in self.told("turned")}
        missed = [form for at, (form, path, ino) in forms
                  if not self.forced(int(ino), at, ends[path])]
        if missed or not forms:
            return "no block was written inside the turn in these forms: " + ", ".join(missed)
        return None

    def forced(self, ino, begin, end):
        """Whether the turn between the entries `begin` and `end` wrote the
        data of the file's first run before that of the block in front of it,
        which was then written while the turn went on."""
        run = self.run
        at = {}
        for n, _, runs in self.states(ino):
            if begin <= run.history.txs[n].commit < end:
                at.update({first + k: start + k for first, start, count, _ in runs
                           for k in range(count)})
        if self.AT not in at or self.AT - 1 not in at:
            return False
        ours, front = (min((k for k in range(begin, end) if run.writes_block(k, at[b])),
                           default=end) for b in (self.AT, self.AT - 1))
        return ours < front


class Stranger(Files):
    """Files with blocks written in part, that another user reads meanwhile and
    fails the load when they find bytes nobody wrote. After a cut each holds
    its own bytes and zeros alone, which every volume is asked."""

    def void(self):
        looked = self.told("looked")
        if not looked or int(looked[0][1][2]) < 3 * int(looked[0][1][0]):
            return "the other user did not read each file at each step"
        return None


# The cuts of a turn's mount that Pulled asks for.
MOUNT_CUTS = 30


class Pulled(Check):
    """A turn of two systems at one volume that ends with a pulled plug: the
    cuts of its last part, from which one is chosen that leaves the next system
    what the turn is there to leave (`left`)."""

    def __init__(self, run):
        super().__init__(run)
        # The zeros of Rach2's reserved blocks are there in Linux's turns too.
        self.zeroed = "cut.fs=ext3" in run.words
        # A file that the turn found may be synced with all its blocks
        # unwritten, and zeros in a file of records are no fault of any.
        self.late = False

    def needed(self):
        """Cuts all through the mount, which replays the journal that the other
        system left and ends its orphans."""
        ((seen, _),) = self.told("pulled", "seen")
        return list(range(1, seen + 1, max(1, seen // MOUNT_CUTS)))

    def left(self, state, rng):
        """The cuts (C, F, kept) of the turn's last part, in an order drawn by
        `rng`, that leave the volume in `state`:

        commit  a transaction whole in the journal but for its commit block;
        orphan  a removed file that was open, on the volume's list of orphans;
        half    a truncation not at its end, whose file is on that list;
        revoke  a block that a file has now, with its bytes on the disk, whose
                old ones as metadata are still in the journal;
        place   some of a checkpoint's blocks in their places and some not, and
                two at least of the writes since the last flush lost.

        Each leaves a journal that is not empty."""
        run, history = self.run, self.run.history
        ((begin, _),), ((end, _),) = self.told("pulled", "work"), self.told("pulled", "end")
        flushes = [k for k, e in enumerate(run.entries) if e.flush]
        txs = history.txs
        cuts = set()
        if state == "commit":
            cuts = {tx.commit for tx in txs}
        elif state in ("orphan", "half"):
            for n in self.orphans(state == "half"):
                last = txs[n + 1].commit if n + 1 < len(txs) else end
                cuts.update(range(txs[n].commit + 1, last + 1))
        elif state == "revoke":
            # The load's file has the block from its sync to its removal.
            live = [w[5:7] for w in run.synced if w[5] > begin and w[3] > replay.CHUNK]
            for first, last in (span for spans in Revoke(run).windows().values() for span in spans):
                for need, until in live:
                    cuts.update(range(max(first, need), min(last, until) + 1))
        else:
            cuts = {k + 1 for k in range(len(run.entries)) if run.metadata_write(k)}
        cuts = sorted(c for c in cuts if begin < c <= end and self.tail(c) is not None)
        rng.shuffle(cuts)
        for c in cuts:
            n = bisect.bisect_left(flushes, c)
            f = flushes[n - 1] if n else -1
            kept = list(range(f + 1, c))
            if state == "place":
                if len(kept) < 4:
                    continue
                kept = sorted(rng.sample(kept[:-1], rng.randint(1, len(kept) - 3)) + kept[-1:])
            yield c, f, kept


CASES = {"pulled": Pulled, "stranger": Stranger, "writing": Writing, "growing": Growing, "naming": Naming, "runs": Runs, "last": Last, "upon": Upon, "tight": Tight, "revoke": Revoke, "full": Full, "largest": Largest,
         "held": Held, "half": Half, "beside": Beside, "tail": Tail, "rest": Rest,
         "marks": Marks, "calls": Calls, "locks": Locks}


def find(run):
    """The check of the case that made `run`."""
    load = re.findall(r"\bcut\.load=(\w+)", run.words)
    if "cut.commits=" in run.words:
        return Commits(run)
    return CASES.get(load[-1] if load else None, Check)(run)
