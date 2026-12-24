"""record.py TABLE TAG [SECONDS]: a table of one recorded start of a program, made
by record.sh. SECONDS stand for the time to the drawn window of a start without one.

The tables, each to the drawn window, with it open, at the `sync` and in the
minute after it:

    blocks  the volume's blocks written, each once, for names.sh
    spans   writes, MiB and blocks up to each point
    kinds   the writes by kind of block, and how often each block goes out
    rules   ours: by the rule of ext2 or bcache that sent them
    again   ours: blocks whose next write of the same task is that block again
    freed   Linux: the inodes made in the start and freed in it

A record is TAG.rows, TAG.marks and TAG.json; TAG.icheck and TAG.names are
those of names.sh, and `layout` is the volume's by `debugfs -R stats`. Ours
has `iolog.py`'s rows, with the kernel's symbols in TAG.debug, and Linux
the text of its trace. The volume begins at sector START of the disk.
"""
import collections
import json
import re
import subprocess
import sys

START = 2048
PHASES = ('to the window', 'with it open', 'the sync', 'a minute after')
Request = collections.namedtuple('Request', 'kind at sector sectors us who task frames')


class Record:
    """The requests of one start, their times in seconds of the guest's uptime."""

    def __init__(self, tag, drawn=None):
        self.tag = tag
        self.marks = {}
        for line in open(tag + '.marks'):
            m = re.match(r'([0-3]) ([\d.]+) ', line)
            if m:
                self.marks[int(m[1])] = float(m[2])
        found = json.load(open(tag + '.json'))
        self.window = found['uptime'] + (found['drawn'] or float(drawn))
        self.pressure = found['counts'].get('psi')
        self.requests, self.syncs, self.inodes = [], [], []
        first = open(tag + '.rows', errors='replace').readline()
        self.ours = first.startswith('M ')
        (self.read_ours if self.ours else self.read_linux)()
        self.requests.sort(key=lambda r: r.at)

    def read_ours(self):
        rows = [l.split() for l in open(self.tag + '.rows')]
        rows = [w for w in rows if len(w) in (17, 24) and w[6] == '0']  # 1 is a loop device's
        begin = next(int(w[2], 16) for w in rows if w[0] == 'M' and int(w[4], 16) == ord('0'))
        up = sorted({a for w in rows for a in w[8:]} - {'0'})
        named = subprocess.run(['addr2line', '-f', '-s', '-e', self.tag + '.debug'] + [hex(int(a, 16) - 1) for a in up],
                               capture_output=True, text=True).stdout.split('\n')
        symbol = {a: named[2 * i].split('.')[0] for i, a in enumerate(up)}
        for w in rows:
            if w[0] in 'WRF':
                self.requests.append(Request(w[0], (int(w[2], 16) - begin) / 1e6 + self.marks[0], int(w[4], 16) - START, int(w[5], 16),
                                             int(w[3], 16), w[1], w[7], [symbol[a] for a in w[8:] if a != '0']))

    def read_linux(self):
        begun, inside = {}, {}
        for line in open(self.tag + '.rows', errors='replace'):
            m = re.match(r'\s*(.+)-(\d+)\s+\[\d+\] \S+\s+([\d.]+): (\w+): (.*)', line)
            if not m:
                continue
            who, task, at, event, rest = m[1], m[2], float(m[3]), m[4], m[5]
            if event.startswith('block_rq_'):
                q = re.match(r'25[34],0 (\S+) (?:\d+ )?\(.*?\) (\d+) \+ (\d+)', rest)
                if not q:
                    continue
                key = int(q[2]), int(q[3])
                if event == 'block_rq_issue':
                    begun[key] = at, who, task, q[1]
                elif key in begun:
                    b, who, task, how = begun.pop(key)
                    kind = 'F' if key[1] == 0 else 'W' if 'W' in how else 'R'
                    self.requests.append(Request(kind, b, key[0] - START, key[1], (at - b) * 1e6, who, task, []))
            elif event == 'ext4_sync_file_enter':
                inside[task] = at
            elif event == 'ext4_sync_file_exit' and task in inside:
                self.syncs.append((inside.pop(task), at, who))
            elif event.startswith('ext4_'):
                self.inodes.append((at, who, event, dict(re.findall(r'(\w+) (\S+)', rest))))

    def phase(self, at):
        """The number in PHASES of the time `at`, or None before the start."""
        ends = self.window, self.marks[1], self.marks[2], float('inf')
        return None if at < self.marks[0] else next(i for i, e in enumerate(ends) if at < e)

    def writes(self):
        return [r for r in self.requests if r.kind == 'W' and r.at >= self.marks[0]]


def blocks(r):
    """The volume's blocks of 4 KiB that request `r` writes."""
    return range(r.sector // 8, (r.sector + r.sectors + 7) // 8)


def kind_of(tag):
    """A function that names the kind of a block."""
    table, owner, kind = {}, {}, {}
    for m in re.finditer(r'Group\s+(\d+): block bitmap at (\d+), inode bitmap at (\d+), inode table at (\d+)', open('layout').read()):
        group, b, i, t = map(int, m.groups())
        table.update((x, 'superblock and groups') for x in range(group * 32768, b))
        table.update((x, 'inode table') for x in range(t, t + 512))
        table[b], table[i] = 'block bitmap', 'inode bitmap'
    for line in open(tag + '.icheck'):
        w = line.split()
        if len(w) == 2 and w[0].isdigit() and w[1].isdigit():
            owner[int(w[0])] = int(w[1])
    for m in re.finditer(r'^Inode: (\d+)\s+Type: (.*?)\s+Mode', open(tag + '.names', errors='replace').read(), re.M):
        kind[int(m[1])] = {'regular': 'file'}.get(m[2], m[2])

    def what(b):
        if b in table or b not in owner:
            return table.get(b, 'gone at the end')
        return 'journal' if owner[b] == 8 else kind.get(owner[b], 'other')
    return what


CALLS = (('ext2_unlink', 'unlink'), ('ext2_rmdir', 'rmdir'), ('ext2_symlink', 'symlink'), ('admit_mkdir', 'mkdir'), ('admit_rename', 'rename'),
         ('ext2_link', 'link'), ('ext2_fsync', 'fsync'), ('ext2_fdatasync', 'fsync'), ('vfs_fsync', 'fsync'), ('vfs_fdatasync', 'fsync'),
         ('vfs_sync', 'sync'), ('bcache_writeback', 'write-back'), ('vfs_writeback', 'write-back'), ('ext2_create', 'create'),
         ('admit_create', 'create'), ('ext2_writeback_close', 'close'), ('ext2_writeback', 'drain'), ('sys_', 'other'))
CAUSES = (('closed_commit', 'the files closed before'), ('names_commit', 'the names given before'), ('bcache_sync_only', 'the names given before'),
          ('links_commit', 'the names given before'), ('older_commit', 'every older change'), ('ext2_inode_alloc', 'a bitmap before a number is used again'),
          ('bit_lock', 'a bitmap before a number is used again'),
          ('block_alloc', 'a bitmap before a number is used again'), ('removal_settle', 'the names removed from a directory before it goes'),
          ('dir_commit', 'the directory\'s block at once'))


def rules_of(record):
    """The writes and flushes with the rule that sent each, in the order of time.
    A chain of callers cut short takes the rule of its task's next whole one."""
    out, after = [], {}
    for r in reversed(record.requests):
        if r.kind == 'R' or r.at < record.marks[0]:
            continue
        call = next((c for f, c in CALLS if any(x.startswith(f) for x in r.frames)), None)
        if call is None:
            rule = after.get(r.task, ' < '.join(r.frames[2:]))
        else:
            cause = next((c for f, c in CAUSES if f in r.frames), 'its own file' if call == 'fsync' else 'other')
            whole = 'sync_device' in r.frames
            rule = call + ': ' + ('the whole device' if whole and cause in ('its own file', 'other') else cause + (', whole device' if whole else ''))
            after[r.task] = rule
        out.append((r, rule))
    return out[::-1]


def print_rows(rows, width=62):
    """Print `rows` of a name and four phases of writes, MiB, ms and flushes, the largest first."""
    print('%-*s%s' % (width, 'writes, MiB, ms, flushes', ''.join('%30s' % p for p in PHASES)))
    for name, cells in sorted(rows.items(), key=lambda x: -sum(c[1] for c in x[1])):
        print('%-*s%s' % (width, name[:width - 2], ''.join('%9d %7.2f %6.0f %5d' % (c[0], c[1] / 2048, c[2] / 1e3, c[3]) for c in cells)))


def spans(record):
    own = [end for _, end, who in record.syncs if not who.startswith(('kworker', 'systemd', 'sync'))]
    if record.ours:
        own = [r.at + r.us / 1e6 for r, rule in rules_of(record) if rule.startswith('fsync') and r.who != 'writeback']
    last = max(e for e in own if e < record.marks[1])
    begin = record.marks[0]
    print('%s: window %.2f s, last sync of its own %.2f s, sync %.2f s; pressure %s' % (record.tag, record.window - begin, last - begin, record.marks[1] - begin, record.pressure))
    for name, a, b in (('to the window', begin, record.window), ('then to its last own sync', record.window, last), ('then to the sync', last, record.marks[1]),
                       ('the sync', record.marks[1], record.marks[2]), ('a minute after', record.marks[2], float('inf')), ('all', begin, float('inf'))):
        x = [r for r in record.writes() if a <= r.at < b]
        print('  %-28s%7d writes %8.2f MiB %7d blocks %7.0f ms' % (name, len(x), sum(r.sectors for r in x) / 2048, len({b for r in x for b in blocks(r)}), sum(r.us for r in x) / 1e3))


def kinds(record):
    what, rows, sent = kind_of(record.tag), collections.defaultdict(lambda: [[0, 0, 0, 0] for _ in PHASES]), collections.Counter()
    for r in record.writes():
        for b in blocks(r):
            cell = rows[what(b)][record.phase(r.at)]
            cell[0] += 1
            cell[1] += 8
            sent[b] += 1
    print_rows(rows, 28)
    for k in rows:
        x = [n for b, n in sent.items() if what(b) == k]
        print('  %-26s%6d blocks, each %.1f times, at most %d' % (k, len(x), sum(x) / len(x), max(x)))


def rules(record):
    rows = collections.defaultdict(lambda: [[0, 0, 0, 0] for _ in PHASES])
    for r, rule in rules_of(record):
        cell = rows[rule][record.phase(r.at)]
        cell[3 if r.kind == 'F' else 0] += 1
        cell[1] += r.sectors
        cell[2] += r.us
    print_rows(rows)


def again(record):
    rows, last = collections.defaultdict(lambda: [[0, 0, 0, 0] for _ in PHASES]), {}
    for r, rule in rules_of(record):
        before = last.get(r.task)
        if before and r.kind == 'W' and (before.sector, before.sectors, r.sectors) == (r.sector, 8, 8):
            cell = rows[rule][record.phase(r.at)]
            cell[0] += 1
            cell[1] += 8
            cell[2] += before.us
        last[r.task] = r if r.kind == 'W' else None
    print_rows(rows)


def freed(record):
    made, size, rows = {}, {}, collections.defaultdict(lambda: [0, 0, 0.0])
    old, names = collections.Counter(), {4: 'directory', 8: 'file', 10: 'symlink'}
    for at, who, event, f in record.inodes:
        phase = record.phase(at)
        if phase is None:
            continue
        if event == 'ext4_allocate_inode':
            made[f['ino']] = at, who
        elif event == 'ext4_unlink_enter':
            size[f['ino']] = int(f['size'])
        elif event == 'ext4_free_inode':
            kind = names.get(int(f['mode'], 8) >> 12, 'other')
            if f['ino'] not in made:
                old[PHASES[phase], kind] += 1
                continue
            begin, who = made.pop(f['ino'])
            row = rows[PHASES[phase], kind, who]
            row[0] += 1
            row[1] += size.get(f['ino'], 0)
            row[2] = max(row[2], at - begin)
    print('there before the start and freed:', dict(old), '\nmade and still there: %d' % len(made))
    for key, (n, b, lived) in sorted(rows.items(), key=lambda x: -x[1][1]):
        print('%6d %8.2f MiB, lived %.2f s at most: %s' % (n, b / 2**20, lived, ', '.join(key)))


if __name__ == '__main__':
    record = Record(*sys.argv[2:4])
    if sys.argv[1] == 'blocks':
        print(' '.join(str(b) for b in sorted({b for r in record.writes() for b in blocks(r)})))
    else:
        {'spans': spans, 'kinds': kinds, 'rules': rules, 'again': again, 'freed': freed}[sys.argv[1]](record)
