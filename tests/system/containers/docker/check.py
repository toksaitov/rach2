#!/usr/bin/env python3
"""check.py: run container storage, limits or network checks on Rach2.

Boots an overlay of DISK, which run.sh builds from a generation of the console
system with ../../../../nix/containers, through the Machine of
../../systemd/check.py: in QEMU on the x86-64 kernel, it logs in at the
console as root and runs NAME/guest.sh, beside this directory, after that
check's lib.sh, whose `ok:` and `bad:` lines are its checks; its `measure:`
lines, what it measured, are printed. The machine is then powered off from
its shell, and e2fsck reads the data file system it left. It judges what
the daemons, the containers and the kernel count, never the time they took.

Usage: python3 -I tests/system/containers/docker/check.py [--keep] NAME DISK

NAME is `docker`, `network` or `overlay`. Prints `NAME: pass` or `NAME: fail: WHY
(DIR)`, and the status is 0 on a pass. A failed run's directory is kept, with
its console in `console`; `--keep` keeps a passed one's too.
"""

import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", ".."))
NAMES = ("docker", "network", "overlay")
# The data partition's start in DISK, as tests/system/systemd/mkdisk.sh puts it.
OFFSET = 1048576


def systemd_check():
    """The module of the systemd check, whose Machine boots the disk."""
    path = os.path.join(REPO, "tests", "system", "systemd", "check.py")
    spec = importlib.util.spec_from_file_location("systemd_check", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_script(m, lib, guest):
    """Give the machine `m` lib.sh and the guest script as its script."""
    with open(m.script, "wb") as out:
        for part in (lib, guest):
            with open(part, "rb") as f:
                out.write(f.read())
        out.write(b"echo script: end\n")
        # A disk is whole sectors; the shell reads the rest as empty lines.
        out.write(b"\n" * (-out.tell() % 512))


def fsck(sd, m, work):
    """Read the data file system of the machine `m`, which has powered off,
    with e2fsck; raises sd.Failed with its last line when it finds a fault."""
    raw = os.path.join(work, "data.raw")
    subprocess.run(["qemu-img", "convert", "-O", "raw", m.disk, raw], check=True)
    try:
        run = subprocess.run(["e2fsck", "-fn", "%s?offset=%d" % (raw, OFFSET)],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    finally:
        os.unlink(raw)
    with open(os.path.join(work, "fsck"), "w", encoding="utf-8") as log:
        log.write(run.stdout)
    if run.returncode != 0:
        raise sd.Failed("e2fsck found faults in the data file system: %s" %
                        run.stdout.strip().splitlines()[-1])


def main(args):
    """Boot the disk `args` names and run the guest script; returns the exit
    status."""
    keep = "--keep" in args
    args = [a for a in args if a != "--keep"]
    if len(args) != 2 or args[0] not in NAMES:
        print("usage: check.py [--keep] docker|network|overlay DISK", file=sys.stderr)
        return 2
    name, disk = args
    sd = systemd_check()
    for f in (disk, sd.KERNEL, os.path.join(sd.REPO, "krffs", sd.PASSWORD["root"])):
        if not os.path.exists(f):
            print("%s: %s: not built" % (name, f), file=sys.stderr)
            return 2
    work = tempfile.mkdtemp(prefix="rach2-%s." % name, dir=os.environ.get("TMPDIR"))
    why = None
    m = None
    try:
        m = sd.Machine(work, disk)
        write_script(m, os.path.join(sd.HERE, "lib.sh"),
                     os.path.join(HERE, "..", name, "guest.sh"))
        m.start()
        m.login()
        m.do("systemctl is-system-running --wait")
        said, status = m.do("cat /dev/disk1 > /run/script && bash /run/script < /dev/null")
        for line in re.findall(r"(?m)^measure: .*", said):
            print(line, flush=True)
        bad = re.findall(r"(?m)^bad: .*", said)
        if bad or status or "\nscript: end" not in said:
            raise sd.Failed("; ".join(bad) or "the script stopped, status %d" % status)
        m.type("systemctl poweroff")
        m.ended()
        fsck(sd, m, work)
    except sd.Failed as e:
        why = str(e)
    finally:
        if m:
            m.cut()
        if not why and not keep:
            shutil.rmtree(work)
    if why:
        print("%s: fail: %s (%s)" % (name, why, work), flush=True)
        return 1
    print("%s: pass" % name, flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
