#!/usr/bin/env python3
"""disk.py: make the disk of the user test's QEMU half, an installed machine.

Usage: python3 -I tests/fixtures/user-test/disk.py [-s SYSTEM] [-m MIB] DIR [PATH...]

The disk is DIR/installed.disk, a raw image that boots by its own GRUB. It has
the menu of a machine whose GNU root offers Xfce, with the recovery system and
the small metal root that stands in for the GNU root as the fallback, and after
them a data partition of DATA_MIB, or of MIB, with the installed system
build/nix/system, or the one that the link SYSTEM leads to, put there by
nix/boot/stage.sh. The metal root, the data partition and the root image are
ext4 volumes, and the image has every block of its 4 GiB, as on a machine. The
script starts it once and does what nix/Readme.md tells a person to do under
"On a machine": from the metal root it gives the candidate the root image,
boots the new system, waits for its checks and commits it. What that start
writes is in DIR/console. The disk is made anew by each run, in some three
minutes. Each PATH, a path of this computer's store, is put into the machine's
with all it needs, so that prepare.sh has not to fetch or build it there: the
systems that `nix-build tests/fixtures/user-test/machine/systems.nix` builds
save it the programs and the builds of U3 and U4.

It needs `make ARCH=x86_64 nix-system nix-init rach2
build/x86_64/images/installer-test.disk build/x86_64/images/installer-root.ext4
build/x86_64/vendor/e2fsprogs/e2fsck`, and what
tests/system/generations/check.py needs. The status is 0 when the disk
is made, 1 when a step failed and 2 for a wrong usage.

    RACH2_DESKTOP_INSTALLED=DIR/installed.disk RACH2_DESKTOP=DIR \\
        sh tests/system/installed-desktop/run.sh start

then starts a machine that writes to an overlay of it.
"""

import os
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(REPO, "tests/system/generations"))
import check as generations  # noqa: E402  pylint: disable=wrong-import-position

IMAGES = os.path.join(generations.BUILD, "images")
SYSTEM = os.path.join(REPO, "build/nix/system")
# The data partition's size, with which less than 4.6 GiB above the space
# check's reserve is free once the programs of machine/qemu.nix are in, after a
# collection of garbage too, so that a request for that much is refused.
DATA_MIB = 43 * 512


def menu(work):
    """Make the disk that the data partition is added to: the installer's test
    disk, as tests/system/suites.mk makes it, with Xfce's entry in GRUB's menu.
    Returns its file."""
    disk = os.path.join(work, "base.disk")
    generations.run(
        "sh", os.path.join(REPO, "tools/image/mkdisk_grub.sh"),
        os.path.join(generations.BUILD, "rach2/kernel"), disk,
        env=dict(os.environ, ARCH="x86_64", RACH2_DISK_DESKTOPS="xfce",
                 RACH2_DISK_RECOVERY_MB="20", RACH2_DISK_EXT2_MB="64",
                 RACH2_DISK_EXT2_IMAGE=os.path.join(IMAGES, "installer-root.ext2"),
                 RACH2_DISK_RECOVERY_KERNEL=os.path.join(generations.BUILD,
                                                         "rach2-recovery/kernel"),
                 RACH2_DISK_RECOVERY_IMAGE=recovery()))
    return disk


def recovery():
    """Return the recovery system's RAM image, whose name says whether the
    tree has a recovery key."""
    for name in ("rach2-recovery-with-key.krffs", "rach2-recovery.krffs"):
        path = os.path.join(IMAGES, name)
        if os.path.exists(path):
            return path
    raise generations.Failed("%s has no recovery image" % IMAGES)


def fill(disk):
    """Give the root image on the data partition of `disk` every block of its
    4 GiB, as nix/boot/stage.sh leaves it: the mke2fs that made the partition
    from a directory left its zeros as holes."""
    start = re.search(r"(?m)^\S+disk5 : start= *(\d+)", generations.run("sfdisk", "-d", disk))
    generations.run("debugfs", "-w", "-R", "fallocate %s 0 %d" % (generations.IMAGE, 2 ** 20 - 1),
                    "%s?offset=%d" % (disk, int(start.group(1)) * 512))


def install(work, disk, system):
    """Start `disk`, make `system`'s root image the candidate's, boot it and
    commit it, and write the result to `disk`."""
    machine = generations.Machine(work, disk, {"system": system}, None)
    try:
        machine.start()
        machine.metal()
        machine.type("bootctl fallback && bootctl env saved_entry fallback && "
                     "bootctl image %s:%s && bootctl trial candidate && reboot"
                     % (generations.SPEC, generations.IMAGE))
        machine.up()
        machine.login()
        machine.checked()
        machine.do("rach2-bootctl commit")
        machine.do("rmdir /home/alice")
        machine.off()
    finally:
        machine.cut()
    generations.run("qemu-img", "commit", "-q", machine.disk)


def main(args):
    """Make the disk in the directory `args` names; returns the status."""
    given = {"-s": SYSTEM, "-m": str(DATA_MIB)}
    while len(args) > 1 and args[0] in given:
        given[args[0]] = args[1]
        args = args[2:]
    if not args or args[0].startswith("-") or not given["-m"].isdigit():
        print("usage: disk.py [-s SYSTEM] [-m MIB] DIR [PATH...]", file=sys.stderr)
        return 2
    top = os.path.abspath(args[0])
    os.makedirs(top, exist_ok=True)
    disk = os.path.join(top, "installed.disk")
    work = tempfile.mkdtemp(prefix="disk.", dir=top)
    try:
        system = os.path.realpath(given["-s"])
        more = [os.path.realpath(path) for path in args[1:]]
        made = generations.build_disk(work, {"system": system, **{path: path for path in more}},
                                      "system", more, menu(work), "4G", int(given["-m"]), "ext4")
        fill(made)
        install(work, made, system)
        os.replace(made, disk)
    except (generations.Failed, OSError) as e:
        print("user-test: the disk: %s" % e, file=sys.stderr)
        return 1
    finally:
        console = os.path.join(work, "console")
        if os.path.exists(console):
            os.replace(console, os.path.join(top, "console"))
        generations.run("chmod", "-R", "u+w", work)
        shutil.rmtree(work)
    print("user-test: %s: starts %s" % (disk, system))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
