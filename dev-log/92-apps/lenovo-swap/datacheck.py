#!/usr/bin/env python3
"""datacheck.py: rehearse the Lenovo's fresh install with install.py, with the
read-only check of the data partition from recovery that the step on the
machine now runs before the release's first write.

install.py, task 6632's, which is on that task's branch at e92aadc47 until
the task merges, runs as it is. Once its round 0 has taken installcheck's
list, and before round 1's release, this script does on the machine what the
step does on the Lenovo: it reads that the system runs with no trial and no
recovery check armed, boots recovery once with `rach2-bootctl trial
recovery`, finds the disk by its serial, reads that entry 6 is at the
Lenovo's sectors and that nothing holds that disk, runs `e2fsck -fn` on entry
6, which must exit 0, and boots back to the system, which must run the same
generation with no trial armed. The release that
follows then starts from the state the Lenovo's step leaves.

Usage: python3 -I dev-log/92-apps/lenovo-swap/datacheck.py [--keep] [--patient]

It needs what install.py needs, and prints its lines and, for this part,
`rehearse: data: ...` lines with the check's summary and how long it took.
"""

import importlib.util
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("install", os.path.join(HERE, "install.py"))
ins = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ins)
Failed, rc, TABLE = ins.Failed, ins.rc, ins.TABLE


def armed(r):
    """Fail unless the system runs with no trial and no recovery check armed,
    as the release's preflight and the step's second read ask."""
    said = ins.ask(r, "cat /proc/cmdline; rach2-bootctl status")
    lines = said.splitlines()
    if not [l for l in lines if l in ("bootctl: next_entry: empty",
                                      "bootctl: next_entry: absent",
                                      "bootctl: next_entry: empty (a trial was consumed)")]:
        raise Failed("a trial is armed: " + said)
    if [l for l in lines if l.startswith("bootctl: recovery's check: ")]:
        raise Failed("recovery's check is armed: " + said)
    if "rach2.slot=recovery" in said:
        raise Failed("the machine runs recovery: " + said)
    return said


def data_check(r):
    """The step's check of entry 6 from recovery, and the boot back."""
    armed(r)
    begun = time.monotonic()
    r.to_recovery()
    said = ins.ask(r, "cat /proc/disk; echo mounts; cat /proc/mounts")
    disk = [l.split() for l in said.splitlines()
            if l.startswith("identity ") and l.split()[-1] == rc.SERIAL]
    if len(disk) != 1:
        raise Failed("recovery has no one disk with serial %s: %s" % (rc.SERIAL, said))
    n = disk[0][1]
    # The identity line says `mounted` while anything claims a range of the disk.
    if disk[0][4] != "free":
        raise Failed("recovery holds disk %s: %s" % (n, " ".join(disk[0])))
    start, count = TABLE[6][:2]
    if not [l for l in said.splitlines() if l.split()[:5] == ["part", n, "6", str(start), str(count)]]:
        raise Failed("disk %s has no entry 6 at %d, %d sectors: %s" % (n, start, count, said))
    mounts = said.split("\nmounts\n", 1)[1]
    if "/dev/disk%s" % n in mounts:
        raise Failed("recovery has disk %s mounted: %s" % (n, mounts))
    ins.say("data: recovery, disk %s by its serial, entry 6 at %d, %d sectors, nothing of it mounted"
            % (n, start, count))
    checked = time.monotonic()
    out = ins.ask(r, "e2fsck -fn /dev/disk%sp6 2>&1; echo status $?" % n, 3600)
    for line in out.splitlines():
        ins.say("data: " + line)
    if out.splitlines()[-1] != "status 0":
        raise Failed("e2fsck -fn of entry 6 ended " + out.splitlines()[-1])
    ins.say("data: e2fsck -fn took %d s" % (time.monotonic() - checked))
    r.reboot()
    r.wait_for("the system's checks passed", lambda: "recordfail: absent" in (
        r.ask("rach2-bootctl status") or ""))
    r.on_new("before")
    armed(r)
    ins.say("data: back on the system with no trial armed, %d s from the first reboot"
            % (time.monotonic() - begun))


def installcheck(r, verb, top, first=ins.installcheck):
    """install.py's installcheck, with the check of entry 6 after `before`."""
    first(r, verb, top)
    if verb == "before":
        data_check(r)


ins.installcheck = installcheck

if __name__ == "__main__":
    sys.exit(ins.main(sys.argv[1:]))
