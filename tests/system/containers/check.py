#!/usr/bin/env python3
"""check.py: run containers through Docker and containerd on Rach2 and judge them.

Each case boots an overlay of DISK, which `make ARCH=x86_64
build/nix/containers.disk` makes of the console system with
../../../nix/containers, through the Machine of ../systemd/check.py: in QEMU
on the x86-64 kernel, it logs in at the console as root and runs the case's
guest.sh after that check's lib.sh, whose `ok:` and `bad:` lines are its
checks; its `measure:` lines, what it measured, are printed. The machine is
then powered off from its shell, and e2fsck reads the data file system it
left. A case judges what the daemons, the containers and the kernel count,
never the time they took.

Usage: python3 -I tests/system/containers/check.py [--keep] [--patient] DISK [CASE ...]

The cases are the keys of CASES below, all by default. Each prints
`containers: CASE: pass` or `containers: CASE: fail: WHY (DIR)`, and the
status is 0 when all passed. A failed case's directory is kept, with its
console in `console`; `--keep` keeps the others too. `--patient` is the
systemd check's. Needs qemu-system-x86_64, qemu-img and e2fsck, which it
finds where ../../../tools/setup/e2fsprogs_path.py looks, /usr/sbin among them.
"""

import importlib.util
import os
import re
import shutil
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(REPO, "tools/setup"))
import e2fsprogs_path  # noqa: E402  pylint: disable=wrong-import-position

e2fsprogs_path.add()
# Each case and the directory of its guest.sh.
CASES = {"engine": "runtime/engine", "docker": "docker", "network": "network",
         "overlay": "overlay"}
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
        run = subprocess.run(["e2fsck", "-fn", "%s?offset=%d" % (raw, OFFSET)], check=False,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    finally:
        os.unlink(raw)
    with open(os.path.join(work, "fsck"), "w", encoding="utf-8") as log:
        log.write(run.stdout)
    if run.returncode != 0:
        raise sd.Failed("e2fsck found faults in the data file system: %s" %
                        run.stdout.strip().splitlines()[-1])


def run_case(sd, m, name, work):
    """Boot the machine `m`, run the script of the case `name` and power off."""
    write_script(m, os.path.join(sd.HERE, "lib.sh"), os.path.join(HERE, CASES[name], "guest.sh"))
    m.start()
    m.login()
    m.do("systemctl is-system-running --wait")
    begin = m.seen
    try:
        m.check()
    finally:
        for line in re.findall(r"(?m)^measure: .*", m.text[begin:]):
            print(line, flush=True)
    m.type("systemctl poweroff")
    m.ended()
    fsck(sd, m, work)


def main(args):
    """Run the cases `args` names; returns the exit status."""
    keep = "--keep" in args
    patient = "--patient" in args
    args = [a for a in args if a not in ("--keep", "--patient")]
    if not args or [a for a in args[1:] if a not in CASES]:
        print("usage: check.py [--keep] [--patient] DISK [CASE ...]", file=sys.stderr)
        return 2
    sd = systemd_check()
    if patient:
        sd.Machine.silence = None
    for f in (args[0], sd.KERNEL, os.path.join(sd.REPO, "krffs", sd.PASSWORD["root"])):
        if not os.path.exists(f):
            print("containers: %s: not built" % f, file=sys.stderr)
            return 2
    status = 0
    for name in args[1:] or CASES:
        work = tempfile.mkdtemp(prefix="rach2-containers.", dir=os.environ.get("TMPDIR"))
        why = None
        m = None
        try:
            m = sd.Machine(work, args[0])
            run_case(sd, m, name, work)
        except sd.Failed as e:
            why = str(e)
        except Exception:
            why = "an error of this program"
            print("containers: %s: %s (%s)" % (name, why, work), flush=True)
            raise
        finally:
            if m:
                m.cut()
            if not why and not keep:
                shutil.rmtree(work)
        if why:
            status = 1
            print("containers: %s: fail: %s (%s)" % (name, why, work), flush=True)
        else:
            print("containers: %s: pass" % name, flush=True)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
