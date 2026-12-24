"""order.py KERNEL [ARCH]: boot the load `locks` of the ext4 suite once for each
way a call enters the ext2 driver, on KERNEL, the lock checker's with
wrong.patch, which opens the call's handle before it takes the node's lock.
Print for each way where the handle was opened, how the guest ended and what
the checker said first. On the checker's own kernel nothing may be said. The
images are those that tests/system/ext4/check.py boots."""

import concurrent.futures
import os
import re
import select
import subprocess
import sys
import tempfile

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "../../.."))
sys.path[:0] = [os.path.join(REPO, "tests/system", part) for part in ("ext4", "ext2cut")]
sys.dont_write_bytecode = True
import check  # noqa: E402

# The load's ways in its order. The driver takes the lock of a node that a call
# makes, removes or stores itself, after the place `admit`; the others have
# theirs from the VFS, after the place `vfs`. A sync stores a node only when it
# meets a write of it half done, so it is called more often.
WAYS = ("setattr write truncate create tmpfile unlink unlink-absent mkdir rmdir rename link "
        "symlink mknod fallocate exchange attribute close sync").split()
OWN = ("create", "tmpfile", "mkdir", "rmdir", "symlink", "mknod", "close", "sync")
# A guest that says nothing for so many seconds hangs.
SILENCE = 10


def console(argv):
    """Run the guest `argv`; return what it said and whether it hung."""
    guest = subprocess.Popen(argv, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
    said = b""
    try:
        while select.select([guest.stdout], [], [], SILENCE)[0]:
            part = os.read(guest.stdout.fileno(), 65536)
            if not part:
                return said.decode("latin-1"), False
            said += part
        return said.decode("latin-1"), True
    finally:
        guest.kill()
        guest.wait()


def run(kernel, arch, way):
    """The line for `way` on `kernel`."""
    place = "admit" if way in OWN else "vfs"
    build, qemu = check.ext2cut.ARCHES[arch]
    words = "console=ttyS0 panic=-1 cut.load=locks cut.fs=ext3 cut.seed=6988 cut.only=%d" \
        " wrong=%s wrong.at=%s%s" % (WAYS.index(way), way, place,
                                     " cut.calls=1000" if way == "sync" else "")
    with tempfile.TemporaryDirectory(prefix="order.", dir=os.environ.get("TMPDIR")) as work:
        disk = os.path.join(work, "disk.img")
        check.make_volume(disk, "ext3", check.SHAPE)
        said, hung = console(
            [qemu, "-accel", "kvm", "-cpu", "max", "-m", str(check.SHAPE["memory"]), "-smp", "2",
             "-nodefaults", "-display", "none", "-no-reboot", "-serial", "stdio", "-monitor",
             "none", "-kernel", kernel, "-initrd",
             os.path.join(REPO, build, "images/ext2cut-test.krffs"), "-append", words,
             "-drive", "file=%s,format=raw,if=none,id=cut" % disk, "-device",
             "virtio-blk-pci,drive=cut"])
    if "did locks " + way not in said:
        return "%-14s %-6s the load did not run" % (way, place)
    end = "hung" if hung else "ended" if "did locks end" in said else "stopped"
    dead = re.search(r"possible deadlock: (.*?) at \S+ under (\S+)", said)
    return "%-14s %-6s %-8s %s" % (way, place, end,
                                   "%s under %s" % dead.groups() if dead else "no report")


def main(kernel, arch="x86_64"):
    with concurrent.futures.ThreadPoolExecutor(8) as pool:
        for line in pool.map(lambda way: run(kernel, arch, way), WAYS):
            print(line, flush=True)


if __name__ == "__main__":
    main(*sys.argv[1:])
