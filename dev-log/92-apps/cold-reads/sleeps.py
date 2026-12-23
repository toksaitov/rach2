#!/usr/bin/env python3
"""sleeps.py: say what a program's threads slept on in the kernel for a disk.

Usage: sleeps.py [-s N] [-n NM] TRACE [COMM...]

TRACE is what guest.sh kept of a start with TRACE=1: on Rach2 the records of a
kernel with sleeps.patch, whose symbols NM has (`nm kernel.debug`), and on
Linux the text of its tracer. A sleep is counted by the first of the functions
in KINDS that its kernel stack has. For each kind it prints the sleeps, their
sum from the switch away to the wake, their mean, and the mean time from the
wake until the thread ran. `some` is the time in which at least one thread of
the program so slept.

-s N     the N stacks with the most time of each kind
COMM...  only threads whose name begins with one of these
"""

import argparse
import bisect
import re
import struct
import sys

# The functions that tell what a sleep was for, the innermost first.
KINDS = (
    ("lock of a file", ("vfs_node_lock", "vfs_node_lock_read", "sleeplock_acquire", "sleeplock_read",
                        "rwsem_down_read_slowpath", "rwsem_down_write_slowpath", "__mutex_lock")),
    ("map", ("ext4_ind_map_blocks", "ext4_get_branch", "bmap", "ext2_bmap", "em_bmap", "block_map")),
    ("fault", ("filemap_fault", "filemap_share_disk", "around_read", "filemap_fill")),
    ("directory", ("ext4_find_entry", "__ext4_find_entry", "ext4_bread_batch", "ext4_readdir", "ext4_htree_fill_tree",
                   "ext2_lookup", "dir_find", "ext2_readdir", "ext2_iterate")),
    ("inode", ("__ext4_iget", "__ext4_get_inode_loc", "ext2_iget", "read_inode", "inode_read")),
    ("read", ("filemap_read", "filemap_get_pages", "fc_get", "filecache_pread", "ext2_read", "file_vfs_read")),
)
LINE = re.compile(r"^\s*(.{1,16})-(\d+)\s+(?:\(\s*([\d-]+)\)\s+)?\[(\d+)\]\s+\S+\s+([\d.]+): (\w+): (.*)$")
SWITCH = re.compile(r"prev_comm=(.*) prev_pid=(\d+) prev_prio=\d+ prev_state=(\S+) ==> next_comm=(.*) next_pid=(\d+) ")


def linux(path):
    """Each sleep in state D: name, thread, start, wake and end in seconds, stack."""
    asleep, out, last = {}, [], None
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            if line.startswith(" => "):
                if last is not None:
                    last[4].append(line[4:].split("+")[0].strip())
                continue
            m = LINE.match(line)
            if not m:
                continue
            when, event, text = float(m.group(5)), m.group(6), m.group(7)
            if event == "sched_switch":
                s = SWITCH.search(text)
                if not s:
                    continue
                pid = int(s.group(5))
                if pid in asleep:
                    name, start, wake, _, stack = asleep.pop(pid)
                    out.append((name, pid, start, wake if wake else when, when, stack))
                if s.group(3)[0] == "D":
                    asleep[int(s.group(2))] = [s.group(1), when, None, None, []]
                    last = asleep[int(s.group(2))]
                else:
                    last = None
            elif event in ("sched_waking", "sched_wakeup"):
                pid = int(re.search(r" pid=(\d+)", text).group(1))
                if pid in asleep and asleep[pid][2] is None:
                    asleep[pid][2] = when
    return out


def rach2(path, nm):
    """The same of every sleep in Rach2's record."""
    symbols = []
    with open(nm, encoding="utf-8") as f:
        for line in f:
            at, _, name = line.split()
            symbols.append((int(at, 16) & 0xffffffff, name))
    symbols.sort()
    starts = [s[0] for s in symbols]
    with open(path, "rb") as f:
        data = f.read()
    _, count, lost, _ = struct.unpack_from("<4I", data, 0)
    a = struct.unpack_from("<6Q", data, 16)
    if lost:
        print("sleeps: %d lost" % lost, file=sys.stderr)
    rate = (a[3] - a[0]) / ((a[5] - a[2]) / 1e9)
    row = struct.Struct("<QQQIiIHBB16s12I")
    out = []
    for i in range(count):
        r = row.unpack_from(data, 64 + i * row.size)
        name = r[9].split(b"\0")[0].decode(errors="replace")
        stack = []
        for pc in r[10:]:
            j = bisect.bisect_right(starts, pc - 1) - 1
            if pc and j >= 0:
                stack.append(symbols[j][1])
        start, wake, end = ((t - a[0]) / rate if t else None for t in (r[1], r[2], r[0]))
        out.append((name, r[3], start, wake if wake else end, end, stack))
    return out


def kind(stack):
    """What a stack slept for, or None for what is no disk's."""
    for function in stack:
        for name, functions in KINDS:
            if function.split(".")[0] in functions:
                return name
    return None


def union(spans):
    """The time that at least one of `spans` covers."""
    total, end = 0.0, 0.0
    for a, b in sorted(spans):
        total += max(0.0, b - max(a, end))
        end = max(end, b)
    return total


def main():
    """Print the sleeps by kind."""
    p = argparse.ArgumentParser(usage=__doc__.split("\n\n")[1][7:])
    p.add_argument("-s", type=int, default=0)
    p.add_argument("-n")
    p.add_argument("trace")
    p.add_argument("comm", nargs="*")
    a = p.parse_args()
    rows = rach2(a.trace, a.n) if a.n else linux(a.trace)
    rows = [r for r in rows if not a.comm or any(r[0].startswith(c) for c in a.comm)]
    kinds = {}
    for r in rows:
        kinds.setdefault(kind(r[5]), []).append(r)
    disk = [r for k, v in kinds.items() if k for r in v]
    print("%d sleeps for a disk or behind one, %.3f s in all, some %.3f s to the wake, %.3f s until they ran" % (
        len(disk), sum(r[3] - r[2] for r in disk), union([(r[2], r[3]) for r in disk]), union([(r[2], r[4]) for r in disk])))
    for name in [k[0] for k in KINDS]:
        got = kinds.get(name, [])
        if not got:
            continue
        print("  %-14s %6d, %7.3f s, %6.0f us each, some %.3f s; ran %.0f us after the wake" % (
            name, len(got), sum(r[3] - r[2] for r in got), 1e6 * sum(r[3] - r[2] for r in got) / len(got),
            union([(r[2], r[3]) for r in got]), 1e6 * sum(r[4] - r[3] for r in got) / len(got)))
        stacks = {}
        for r in got:
            s = stacks.setdefault(" < ".join(r[5][:12]), [0, 0.0])
            s[0] += 1
            s[1] += r[3] - r[2]
        for stack, (n, t) in sorted(stacks.items(), key=lambda i: -i[1][1])[:a.s]:
            print("    %6d %7.3f s %s" % (n, t, stack))
    if a.s:
        others = {}
        for r in kinds.get(None, []):
            s = others.setdefault(" < ".join(r[5][:9]), [0, 0.0])
            s[0] += 1
            s[1] += r[3] - r[2]
        print("  others:")
        for stack, (n, t) in sorted(others.items(), key=lambda i: -i[1][0])[:a.s]:
            print("    %6d %7.3f s %s" % (n, t, stack))
    return 0


sys.exit(main())
