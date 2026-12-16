#!/usr/bin/env python3
"""check.py: run containers through Docker and containerd on Rach2 and judge them.

Boots an overlay of DISK, which `make ARCH=x86_64 build/nix/containers.disk`
makes of the console system with ../../../../../nix/containers, through the
Machine of ../../../systemd/check.py: in QEMU on the x86-64 kernel, it logs in
at the console as root and runs guest.sh after that check's lib.sh, whose
`ok:` and `bad:` lines are its checks. It judges what the daemons and the
containers answer, never the time they took.

Usage: python3 -I tests/system/containers/runtime/engine/check.py [--keep]
       [--patient] DISK

Prints `engine: pass` or `engine: fail: WHY (DIR)`, and the status is 0 on a
pass. A failed run's directory is kept, with its console in `console`;
`--keep` keeps a passed one's too. `--patient` is that check's.
"""

import importlib.util
import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", ".."))


def systemd_check():
    """The module of the systemd check, whose Machine boots the disk."""
    path = os.path.join(REPO, "tests", "system", "systemd", "check.py")
    spec = importlib.util.spec_from_file_location("systemd_check", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_script(m, lib):
    """Give the machine `m` lib.sh and guest.sh as its guest script."""
    with open(m.script, "wb") as out:
        for part in (lib, os.path.join(HERE, "guest.sh")):
            with open(part, "rb") as f:
                out.write(f.read())
        out.write(b"echo script: end\n")
        # A disk is whole sectors; the shell reads the rest as empty lines.
        out.write(b"\n" * (-out.tell() % 512))


def main(args):
    """Boot the disk `args` names and run the guest script; returns the exit
    status."""
    keep = "--keep" in args
    patient = "--patient" in args
    args = [a for a in args if a not in ("--keep", "--patient")]
    if len(args) != 1:
        print("usage: check.py [--keep] [--patient] DISK", file=sys.stderr)
        return 2
    sd = systemd_check()
    if patient:
        sd.Machine.silence = None
    for f in (args[0], sd.KERNEL, os.path.join(sd.REPO, "krffs", sd.PASSWORD["root"])):
        if not os.path.exists(f):
            print("engine: %s: not built" % f, file=sys.stderr)
            return 2
    work = tempfile.mkdtemp(prefix="rach2-engine.", dir=os.environ.get("TMPDIR"))
    why = None
    m = None
    try:
        m = sd.Machine(work, args[0])
        write_script(m, os.path.join(sd.HERE, "lib.sh"))
        m.start()
        m.login()
        m.do("systemctl is-system-running --wait")
        m.check()
    except sd.Failed as e:
        why = str(e)
    finally:
        if m:
            m.cut()
        if not why and not keep:
            shutil.rmtree(work)
    if why:
        print("engine: fail: %s (%s)" % (why, work), flush=True)
        return 1
    print("engine: pass", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
