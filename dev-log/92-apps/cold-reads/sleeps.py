#!/usr/bin/env python3
"""sleeps.py: say how long a program waited for its disks, by one measure for both kernels.

Usage: sleeps.py [-s N] [-n NM] [-a] TRACE

TRACE is DIR/PROGRAM.trace, which guest.sh kept of a start with TRACE=1: on
Rach2 the rows of a kernel with sleeps.patch, whose symbols NM has
(`nm kernel.debug`), and on Linux the text of its tracer. DIR/PROGRAM.json
beside it says how long the start was watched. Only the threads of the
program's cgroup count: on Linux the process put into start.py's and all it
forked, on Rach2 the group with the most rows.

At each moment a thread has work, ready or running; or it waits for a disk,
itself or for a lock while the holder does; or it does neither. The report
gives the time in which at least one thread waited, and of it the time in
which no thread had work, when only a faster disk or fewer waits would have
helped. A thread has work again at its wake, not first when it runs.

The pressure files say the same of a cgroup in another way, so the report
gives next to them what Linux's rule makes of these very sleeps: it keeps the
states of each processor and takes their mean by the time each was busy, every
two seconds and at a reading (`collect_percpu_times`, kernel/sched/psi.c).

For each kind of wait: the sleeps, their sum from the switch away to the wake,
their mean, the time from the wake until the thread ran, and the kind's part
of the time in which no thread had work.

-s N  the N stacks with the most time of each kind, and the most frequent
      sleeps that were for no disk
-a    count to the end of the record, not only while start.py watched
"""

import argparse
import bisect
import json
import re
import struct
import sys

# The functions that tell what a sleep was for: the first in a stack, from the
# innermost out, decides, and one of ANY only where the stack has none of KINDS.
KINDS = (
    ("lock of a file", ("vfs_node_lock", "vfs_node_lock_read", "vfs_file_lock", "vfs_file_lock_read",
                        "ext2_node_lock")),
    ("map", ("ext4_get_branch", "ext4_ind_map_blocks", "ext2_get_branch", "ext2_get_blocks", "ext2_map",
             "ext2_map_range", "ext2_extent", "ext2_block_of", "map_walk", "map_run", "ext2_bmap", "ext2_block_at")),
    ("fault", ("filemap_fault", "filemap_map_pages", "filecache_fault", "filemap_share_disk", "around_read", "filemap_fill",
               "filemap_disk_page", "filemap_around_disk")),
    ("directory", ("__ext4_find_entry", "ext4_readdir", "ext4_htree_fill_tree", "ext4_dx_find_entry",
                   "htree_dirblock_to_tree", "ext2_lookup", "ext2_readdir", "ext2_dir_find", "dir_find", "dir_scan",
                   "dir_scan_in", "dir_search", "dir_next", "dir_lookup", "window_move")),
    ("inode", ("__ext4_get_inode_loc", "__ext4_iget", "ext2_get_inode", "ext2_iget", "ext2_node_for",
               "ext2_read_inode", "inode_load")),
    ("read", ("filemap_read", "filemap_get_pages", "filemap_splice_read", "fc_get", "filecache_file_read")),
)
ANY = ("other block", ("req_wait", "req_take", "wait_release", "io_schedule", "io_schedule_timeout"))
DISK = {f: kind for kind, functions in KINDS for f in functions}
LINE = re.compile(r"^\s*.{1,16}-(\d+)\s+(?:\(\s*[\d-]+\)\s+)?\[(\d+)\]\s+\S+\s+([\d.]+): (<stack trace>|\w+)(?:: )?(.*)$")
SWITCH = re.compile(r"prev_comm=(.*) prev_pid=(\d+) prev_prio=\d+ prev_state=(\S+) ==> next_comm=(.*) next_pid=(\d+) ")
PERIOD = 2.0  # psi's, in seconds


class Sleep:
    """A sleep of a thread: when, on which processor it began and went on."""

    __slots__ = ("name", "tid", "start", "wake", "end", "stack", "before", "after")

    def __init__(self, name, tid, start, before):
        self.name, self.tid, self.start, self.before = name, tid, start, before
        self.wake = self.end = self.after = None
        self.stack = []

    def kind(self):
        """What it was for, or None for what is no disk's."""
        names = [function.split(".")[0] for function in self.stack]
        for name in names:
            if name in DISK:
                return DISK[name]
        return ANY[0] if any(name in ANY[1] for name in names) else None


def linux(path):
    """The sleeps of the program's threads, and when each thread was first seen."""
    asleep, sleeps, born, members = {}, [], {}, set()
    with open(path, encoding="utf-8", errors="replace") as f:
        last = None
        for line in f:
            if line.startswith(" => "):
                if last is not None:
                    last.stack.append(line[4:].split("+")[0].split(" ")[0].strip())
                continue
            m = LINE.match(line)
            if not m:
                continue
            pid, cpu, when, event, text = int(m.group(1)), int(m.group(2)), float(m.group(3)), m.group(4), m.group(5)
            if event == "<stack trace>":
                last = asleep.get(pid)
            elif event == "cgroup_attach_task":
                if re.search(r"dst_path=\S*start6858/run ", text):
                    root = int(re.search(r" pid=(\d+)", text).group(1))
                    members.add(root)
                    born.setdefault(root, (when, cpu))
            elif event == "sched_process_fork":
                parent, child = (int(x) for x in re.search(r" pid=(\d+) child_comm=.* child_pid=(\d+)", text).groups())
                if parent in members:
                    members.add(child)
                    born.setdefault(child, (when, cpu))
            elif event == "sched_switch":
                s = SWITCH.search(text)
                if not s:
                    continue
                before, state, after = int(s.group(2)), s.group(3), int(s.group(5))
                if after in asleep:
                    sleep = asleep.pop(after)
                    sleep.end, sleep.after = when, cpu
                    sleep.wake = sleep.wake or when
                if state[0] != "R" and before in members:
                    asleep[before] = Sleep(s.group(1), before, when, cpu)
                    sleeps.append(asleep[before])
            elif event == "sched_waking":
                woken = asleep.get(int(re.search(r" pid=(\d+)", text).group(1)))
                if woken is not None and woken.wake is None:
                    woken.wake = when
    return sleeps, born


def rach2(path, nm):
    """The same of Rach2's record."""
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
        print("sleeps: %d rows lost" % lost, file=sys.stderr)
    rate = (a[3] - a[0]) / ((a[5] - a[2]) / 1e9)
    row = struct.Struct("<QQQIiIHBB16s12I")
    rows = [row.unpack_from(data, 64 + i * row.size) for i in range(count)]
    groups = {}
    for r in rows:
        groups[r[5]] = groups.get(r[5], 0) + 1
    group = max(groups, key=groups.get)
    asleep, sleeps, born = {}, [], {}
    for r in rows:
        when, tid, kind = (r[0] - a[0]) / rate, r[3], r[8]
        # A thread that ends has left its group by its last switch.
        if r[5] != group and tid not in born:
            continue
        if tid not in born:
            born[tid] = ((r[1] or r[0]) - a[0]) / rate, r[7]
        if kind == 7:
            s = Sleep(r[9].split(b"\0")[0].decode(errors="replace"), tid, (r[1] - a[0]) / rate, r[6])
            for pc in r[10:]:
                j = bisect.bisect_right(starts, pc - 1) - 1
                if pc and j >= 0:
                    s.stack.append(symbols[j][1])
            asleep[tid] = s
            sleeps.append(s)
        elif kind == 6 and tid in asleep:
            s = asleep.pop(tid)
            s.end, s.after = when, r[7]
            s.wake = (r[2] - a[0]) / rate if r[2] else when
    return sleeps, born


def changes(sleeps, born, end):
    """Every change of a thread's state: when, thread, its state and processor.

    A state is "work", a kind of wait or None."""
    out = [(when, tid, "work", cpu) for tid, (when, cpu) in born.items()]
    for s in sleeps:
        out.append((s.start, s.tid, s.kind(), s.before))
        if s.wake is not None:
            out.append((s.wake, s.tid, "work", s.after))
    return sorted((c for c in out if c[0] < end), key=lambda c: c[0])


def measure(steps, end):
    """The time with a waiter, that with a waiter and no work, and the latter by kind."""
    state, count = {}, {}
    some = full = 0.0
    kinds = {}
    last = None
    for when, tid, now, _ in steps + [(end, None, None, None)]:
        waits = sum(n for k, n in count.items() if k not in ("work", None))
        if waits and when > last:
            some += when - last
            if not count.get("work"):
                full += when - last
                for k, n in count.items():
                    if k not in ("work", None) and n:
                        kinds[k] = kinds.get(k, 0.0) + (when - last) * n / waits
        last = when
        if tid is not None:
            if tid in state:
                count[state[tid]] -= 1
            state[tid] = now
            count[now] = count.get(now, 0) + 1
    return some, full, kinds


def pressure(steps, begin, end, phase):
    """What Linux's rule makes of the same: io some and full, in seconds.

    `phase` is the first end of a period after `begin`."""
    where, io, work = {}, {}, {}
    times = {}  # processor: [some, full, not idle]
    total = [0.0, 0.0]
    last = begin

    def fold():
        busy = sum(t[2] for t in times.values())
        for i in (0, 1):
            total[i] += sum(t[i] * t[2] for t in times.values()) / busy if busy else 0.0
        times.clear()

    def run(until):
        for cpu in set(io) | set(work):
            t = times.setdefault(cpu, [0.0, 0.0, 0.0])
            waits, works = io.get(cpu, 0), work.get(cpu, 0)
            t[0] += until - last if waits else 0.0
            t[1] += until - last if waits and not works else 0.0
            t[2] += until - last if waits or works else 0.0

    edge = begin + phase
    for when, tid, now, cpu in steps + [(end, None, None, None)]:
        while edge < when:
            run(edge)
            last = edge
            fold()
            edge += PERIOD
        run(when)
        last = when
        if tid is None:
            break
        if tid in where:
            table, at = where.pop(tid)
            table[at] -= 1
        # io_schedule marks the wait for a disk, never the wait for a lock.
        if now == "work" or now not in (None, "lock of a file"):
            table = work if now == "work" else io
            table[cpu] = table.get(cpu, 0) + 1
            where[tid] = (table, cpu)
    fold()
    return total


def main():
    """Print the measure, the pressure and the kinds."""
    p = argparse.ArgumentParser(usage=__doc__.split("\n\n")[1][7:])
    p.add_argument("-s", type=int, default=0)
    p.add_argument("-n")
    p.add_argument("-a", action="store_true")
    p.add_argument("trace")
    a = p.parse_args()
    sleeps, born = rach2(a.trace, a.n) if a.n else linux(a.trace)
    with open(re.sub(r"\.trace$", "", a.trace) + ".json", encoding="utf-8") as f:
        record = json.load(f)
    begin = min(when for when, _ in born.values())
    end = max(s.start for s in sleeps) if a.a else begin + record["counts"]["t"]
    steps = changes(sleeps, born, end)
    sleeps = [s for s in sleeps if s.start < end]
    names = {}
    for s in sleeps:
        names[s.name] = names.get(s.name, 0) + 1
    print("%d threads in %.3f s, most often %s" % (
        len(born), end - begin, ", ".join(sorted(names, key=names.get, reverse=True)[:4])))
    some, full, parts = measure(steps, end)
    disk = [s for s in sleeps if s.kind()]
    print("  waited for a disk: %d times, %.3f s in all; at least one thread %.3f s, and none had work %.3f s" % (
        len(disk), sum((s.wake or end) - s.start for s in disk), some, full))
    ways = [pressure(steps, begin, end, i * PERIOD / 8) for i in range(1, 9)]
    psi = record["counts"]["psi"]
    print("  the pressure file said some %.3f, full %.3f; Linux's rule makes of this some %.3f to %.3f, full %.3f to %.3f" % (
        psi["io some"], psi["io full"], min(w[0] for w in ways), max(w[0] for w in ways),
        min(w[1] for w in ways), max(w[1] for w in ways)))
    for name in [k[0] for k in KINDS] + [ANY[0]]:
        got = [s for s in disk if s.kind() == name and s.end is not None]
        if not got:
            continue
        slept = sum(s.wake - s.start for s in got)
        print("  %-14s %6d, %7.3f s, %6.0f us each; ran %4.0f us after the wake; %.3f s while none had work" % (
            name, len(got), slept, 1e6 * slept / len(got), 1e6 * sum(s.end - s.wake for s in got) / len(got),
            parts.get(name, 0.0)))
        stacks = {}
        for s in got:
            n = stacks.setdefault(" < ".join(s.stack[:12]), [0, 0.0])
            n[0] += 1
            n[1] += s.wake - s.start
        for stack, (n, t) in sorted(stacks.items(), key=lambda i: -i[1][1])[:a.s]:
            print("    %6d %7.3f s %s" % (n, t, stack))
    if a.s:
        others = {}
        for s in sleeps:
            if not s.kind():
                others[" < ".join(s.stack[:9])] = others.get(" < ".join(s.stack[:9]), 0) + 1
        print("  sleeps for no disk:")
        for stack, n in sorted(others.items(), key=lambda i: -i[1])[:a.s]:
            print("    %6d %s" % (n, stack))
    return 0


sys.exit(main())
