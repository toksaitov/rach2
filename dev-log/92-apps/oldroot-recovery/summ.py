#!/usr/bin/env python3
"""summ.py: count what the cuts of a run of oldcut.py found.

Usage: python3 -I summ.py WORK
"""

import glob
import json
import sys


def fsck_only(faults):
    """The faults that are not e2fsck's own word on the volume."""
    return [x for x in faults if not x.startswith(("e2fsck -fn", "state "))]


def writable(start):
    """Whether a start found its root mounted writable, from the line of
    /proc/mounts it printed, which a kernel message may precede."""
    return any(" / ext2 rw," in x for x in start.get("root", []) + start.get("lines", []))


def main():
    rs = [json.load(open(f)) for f in sorted(glob.glob(sys.argv[1] + "/cut-*/result.json"))]
    nat = [r["natural"] for r in rs]
    new = [r["new"] for r in rs]
    old = [r["old"] for r in rs]
    starts = [s for n in new for s in n.get("starts", [])]
    lost = [int(i.split(": ")[1]) for n in new for i in n["info"] if i.startswith("lost+found")]
    held = [int(i.split()[0]) for n in new for i in n["info"] if i.endswith("synced files held")]
    print("cuts %d; writes kept after the last flush: %d to %d; cut volumes e2fsck -fn "
          "finds faults on: %d" % (len(rs), min(r["kept"] for r in rs),
                                   max(r["kept"] for r in rs),
                                   sum(1 for r in rs if r["cut-fsck"])))
    print("as it is: up writable %d; kept for e2fsck %d; recovery armed %d; failed %d; "
          "faults beyond e2fsck's %s" % (
              sum(1 for n in nat if writable(n)),
              sum(1 for n in nat if any("kept for e2fsck" in l for l in n["lines"])),
              sum(1 for n in nat if any("init: fsck" in l for l in n["lines"])),
              sum(1 for n in nat if n.get("failed")),
              [fsck_only(n["faults"]) for n in nat if fsck_only(n["faults"])]))
    print("new recovery: status %s; failed %d; faults %s; synced files held %d to %d; "
          "lost+found on %d cuts, %d to %d" % (
              sorted(set(n.get("status") for n in new)), sum(1 for n in new if n.get("failed")),
              [n["faults"] for n in new if n["faults"]], min(held), max(held), len(lost),
              min(lost or [0]), max(lost or [0])))
    print("starts after it: %d on %d cuts, %d with ten; failed %d; not writable %d; "
          "new faults after them %s" % (
              len(starts), sum(1 for n in new if n.get("starts")),
              sum(1 for n in new if len(n.get("starts", [])) == 10),
              sum(1 for s in starts if s.get("failed")),
              sum(1 for s in starts if not s.get("failed") and not writable(s)),
              [n["after-starts"] for n in new if n.get("after-starts")]))
    status = [o.get("status") for o in old]
    print("old recovery: status 1 on %d, 4 on %d, other %s; faults beyond e2fsck's %s" % (
        status.count(1), status.count(4), [s for s in status if s not in (1, 4)],
        [fsck_only(o["faults"]) for o in old if fsck_only(o["faults"])]))
    print("unsynced files with NUL bytes on %d cuts" % sum(
        1 for n in new if any("NUL" in i for i in n["info"])))


if __name__ == "__main__":
    main()
