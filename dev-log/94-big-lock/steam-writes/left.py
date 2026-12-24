"""left.py TAG [SECONDS]: what a recorded start would write up to its window if some
of the rules let their writes wait, estimated from the record that record.py reads.

A write of a rule that waits is taken out, and its blocks go with the next write
of the whole device. A directory's block taken out by rule 5 never goes, since the
directory is gone before that. With the narrower sync a write of the whole device
is replaced by what the files with bytes in it need: these, their inodes' blocks,
the bitmaps, the directories on their paths and the inodes named there; the rest
waits for the write-back, past the window. The images that such blocks keep are
not counted, so the figure is the least.
"""
import collections
import os
import re
import sys

import record as R

WAITS = ((3, 'unlink: the files closed before'), (4, 'a bitmap before a number'), (5, 'names removed from a directory'))


class Volume:
    """What each block of the record is, and the paths of the inodes."""

    def __init__(self, tag):
        self.kind = R.kind_of(tag)
        words = (line.split() for line in open(tag + '.icheck'))
        self.owner = {int(w[0]): int(w[1]) for w in words if len(w) == 2 and w[0].isdigit() and w[1].isdigit()}
        found = re.finditer(r'^(\d+)\t(/.*)$', open(tag + '.names', errors='replace').read(), re.M)
        self.path = {int(m[1]): m[2] for m in found}
        self.inode = {p: i for i, p in self.path.items()}
        self.table = {int(m[1]): int(m[2]) for m in re.finditer(r'Group\s+(\d+): .*?inode table at (\d+)', open('layout').read())}

    def slot(self, inode):
        """The inode table's block with `inode`, of 256 bytes."""
        return self.table[(inode - 1) // 8192] + (inode - 1) % 8192 // 16

    def needed(self, written):
        """How many of the blocks `written` the files with bytes among them need."""
        files = [b for b in written if self.kind(b) == 'file']
        held = collections.defaultdict(set)
        for b in written:
            if self.kind(b) == 'directory':
                held[self.owner[b]].add(b)
        above, tables = set(), set()
        for inode in {self.owner[b] for b in files}:
            tables.add(self.slot(inode))
            path = self.path.get(inode, '/')
            while path != '/':
                if path in self.inode:
                    tables.add(self.slot(self.inode[path]))
                path = os.path.dirname(path)
                if self.inode.get(path) in held:
                    above.add(self.inode[path])
        tables |= {self.slot(i) for i, p in self.path.items() if self.inode.get(os.path.dirname(p)) in above}
        bitmaps = sum('bitmap' in self.kind(b) for b in written)
        return len(files) + bitmaps + sum(len(held[d]) for d in above) + len(tables & set(written))


def calls(record):
    """The writes up to the window, those of one rule and task with no gap of 30 ms together."""
    out, last = [], None
    for r, rule in R.rules_of(record):
        if r.kind != 'W' or r.at >= record.window:
            continue
        if last is None or (rule, r.task) != last[0] or r.at - last[1] > 0.03:
            out.append((rule, []))
        out[-1][1].append(r)
        last = (rule, r.task), r.at
    return out


def left(record, volume, waiting, narrow):
    """MiB written up to the window with the rules `waiting`."""
    kept, sent = set(), 0
    for rule, requests in calls(record):
        written = [b for r in requests for b in R.blocks(r)]
        number = next((n for n, text in WAITS if text in rule), 0)
        whole = 'whole device' in rule and not rule.startswith(('sync', 'write-back'))
        if narrow and whole:
            sent += volume.needed(set(written))
        elif number in waiting:
            kept.update(written if number != 5 else ())
        else:
            if whole:
                sent += len(kept - set(written))
                kept.clear()
            sent += len(written)
            kept.difference_update(written)
    return sent / 256


if __name__ == '__main__':
    start = R.Record(*sys.argv[1:3])
    names = Volume(sys.argv[1])
    print('%-14s%18s%18s' % ('rules waiting', 'whole device', 'narrower sync'))
    for rules in ((), (3,), (4,), (5,), (3, 4), (3, 4, 5)):
        print('%-14s%14.1f MiB%14.1f MiB' % (' '.join(map(str, rules)) or 'none', left(start, names, rules, False), left(start, names, rules, True)))
