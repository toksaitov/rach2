#!/usr/bin/env python3
"""install.py: rehearse in QEMU the release's install of the Lenovo with the
swap partition that swappart.sh carves from entry 3, keeping /data whole.

The machine is a sparse disk of the Lenovo's 488397168 sectors with the table
as swappart.sh leaves it: entries 1, 2 and 4 of the installed disk, entry 3
the GNU root grown to 48 GiB, entry 7 a swap area labelled swap over the 16
GiB after it, entry 6 the data partition, `Rach2 data`, with the inode count
the Lenovo's has and a made-up home of some 3000 files, and entry 5 an ext4
volume in Debian's place. OVMF boots it under KVM on AHCI, as the Lenovo's
firmware does, with the Lenovo's 16 GiB of memory.

tools/flow/release.sh then runs on it, as nix/boot/release_check.py --real
runs it, with what a release builds: `make machine` with every agent and app,
and the NixOS system of the modules that tools/flow/machines names, without
those of nix/apps, whose 30 GiB of programs the install only copies. QEMU
makes holes of the blocks of zeros the machine writes.

* Round 0 installs the system before the memory list, those modules with
  neither swap nor zswap, as the Lenovo has a system without swap now. On it
  tailscaled joins the test tailnet of tests/system/tailscale/userspace, which
  runs on this computer as tools/lenovo/installcheck/guest.sh runs it, the
  owner's account takes number 1000 and the home, a made-up file goes into
  each of /var/lib/tailscale and /var/lib/rdp of the root image, beside what
  tailscaled and the first certificate put there, and `installcheck before`
  takes its list.
* Round 1 is the install: release.sh from the new system, with every step from
  recovery to the close, the GNU root's acceptance and native cases left out,
  as on no other machine but the Lenovo they can pass: recovery, the transfer,
  `rach2-install --slots`, `bootctl kernel`, `rach2-install --console term
  --i915 --zone --root-key --update`, the trial of the GNU root, its commit
  and record, then the system of the modules, its trial, native cases,
  workloads but `apps`, commit and reboot, and the collection.
* Round 2 is the same install again, over the system round 1 installed.

After each round `installcheck after` must pass every check: the list read
back the same, tailscaled Running with its node key, the remote desktop,
/data, swap by its label at priority 10 and encrypted, zswap with LZ4 and 20%,
and the settings of nix/memory. Entries 1 to 7 must have the starts, sizes,
types, names and GUIDs above in both tables, and entry 5 its bytes; the swap
area must be all of entry 7, oomd and earlyoom off, logind and the bus at
-500, and no unit failed. Once a program has held as many GiB of random
bytes as the machine has memory, which pushes pages to
swap, a reboot must keep all of it and the swap area's label. Last, with the
machine off, entries 3 and 6 and the root image must pass `e2fsck -fn`, read
here.

QEMU's network puts the machine behind 10.0.2.2, the only address its ARP
table can hold, so `lenovo peer` is 10.0.2.2 while release.sh writes the
netconsole words of the GNU root's lines, and this computer's address once the
step `system` comes, whose native cases need a peer this computer has.

Usage: python3 -I dev-log/92-apps/lenovo-swap/install.py [--keep] [--patient]

Needs what release_check.py --real needs, KVM, OVMF in /usr/share/OVMF, and
the tailnet that tests/system/tailscale/userspace/build_tailnet.sh builds.
It writes some 28 GiB under TMPDIR, the 16 GiB of the GNU root among them,
and links the 6.4 GiB of its archive to the build's: it starts only with that
much free above the testing host's critical mark and MARGIN, and cuts the
machine's power once the free space falls to the mark and MARGIN. It prints a
line `rehearse: ...` for each step and `rehearse: result: pass` or `rehearse:
result: fail: WHY` last, with the least free space the disk had. Its
directory goes on a pass; on a failure it keeps only the files under 16 MiB,
its logs and records. With --keep it keeps all of it.
"""

import hashlib
import importlib.util
import os
import random
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
spec = importlib.util.spec_from_file_location(
    "release_check", os.path.join(REPO, "nix/boot/release_check.py"))
rc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rc)
check = rc.check
Failed, run, BUILD, MIB = check.Failed, check.run, check.BUILD, check.MIB

OVMF_CODE = "/usr/share/OVMF/OVMF_CODE_4M.fd"
OVMF_VARS = "/usr/share/OVMF/OVMF_VARS_4M.fd"
GNU_ROOT = os.path.join(BUILD, "images/os-real-gnu.ext2")
RECOVERY = (os.path.join(BUILD, "rach2-recovery/kernel"),
            os.path.join(BUILD, "images/rach2-recovery-with-key.krffs"))

# The Lenovo's disk and table once swappart.sh has run (lenovo-swap.md): entry
# number, first sector, sectors, and for 5, 6 and 7 the type, GUID and name.
SECTORS = 488397168
DISK_GUID = "1ACEF00D-0F1E-4D2C-8B3A-C0FFEE000001"
# The root image of the new system, on the data partition, entry 6, where
# release_check.py's own disk has it on entry 5.
rc.IMAGE = "GPTID=%s,6:%s" % (DISK_GUID.lower(), check.IMAGE)
LINUX = "0FC63DAF-8483-4772-8E79-3D69D8477DE4"
SWAP = "0657FD6D-A4AB-43C4-84E5-0933C84B4F4F"
TABLE = {
    4: (34, 2014),
    1: (2048, 131072),
    2: (133120, 131072),
    3: (266240, 100663296),
    7: (100929536, 33554432, SWAP, "6632A7A7-0000-4000-8000-000000000007", "swap"),
    6: (134483968, 286803968, LINUX, "6632A6A6-0000-4000-8000-000000000006", "Rach2 data"),
    5: (421287936, 67108864, LINUX, "F640712E-B236-4C5A-B7D8-1B149D598EC0", "Rach2 trial root"),
}
# The GNU root's blocks of 4096 once swappart.sh has shrunk it to 48 GiB, and
# the data partition's inodes, as mke2fs made them on the Lenovo.
ROOT_BLOCKS = 12582912
DATA_INODES = 2242560
# Debian's root, whose UUID the Lenovo's p5 has.
DEBIAN_UUID = "96e538c4-e118-47a5-ad63-ddbd0e67f846"

INSTALLCHECK = os.path.join(REPO, "tools/lenovo/installcheck/installcheck.sh")
TAILNET = os.path.join(REPO, "build/tests/system/tailscale/tailnet")

OWNER, OWNER_ID = "owner", 1000
# What the step reads back, as the Lenovo's step 2 copies it.
KEPT = "home/%s var/lib/tailscale var/lib/rdp" % OWNER
SUMS = "cd / && find %s -type f -print0 | xargs -0 sha256sum | LC_ALL=C sort -k 2" % KEPT

# The programs of nix/apps, which the rehearsal's system leaves out with their
# modules and the check `apps` that runs them: 30 of the closure's 37 GiB, and
# no part of the install.
APP_PROGRAMS = set("blender chatgpt claude-desktop clion code idea libreoffice prismlauncher "
                   "rach2-game rider slack steam telegram-desktop unityhub vlc with-java25 "
                   "with-java8".split())

# The system of the release, the copy of lenovo.nix in TOP, whose tailscaled
# trusts the test tailnet's certificate authority, as installcheck's guest.nix
# has it.
LENOVO = """# The Lenovo's system without nix/apps, in the test tailnet.
{
  imports = [ %s/system.nix ];
  systemd.services.tailscaled.environment.SSL_CERT_FILE = "/var/lib/tailscale/test-ca.pem";
}
"""

# The system before the memory list: the same modules without swap, and so
# without zswap, which NixOS refuses with no swap area.
BEFORE = """# The Lenovo's system before the memory list: no swap area and no zswap.
{ lib, ... }:
{
  imports = [ %s/lenovo.nix ];
  swapDevices = lib.mkForce [ ];
  boot.zswap.enable = lib.mkForce false;
}
"""

# The testing host's disk is critical under 10% free or 40 GiB, as
# tools/flow/status.sh says; the rehearsal stops 8 GiB above that, and starts
# only with room for the 28 GiB it writes on top.
MARGIN = 8 << 30
NEED = 28 << 30


def say(text):
    """Print a line of the rehearsal's progress."""
    print("rehearse: " + text, flush=True)


def text(path):
    """Return a file's text."""
    with open(path, encoding="utf-8") as f:
        return f.read()


def lenovo_module():
    """Return nix/system/lenovo.nix without the modules of nix/apps, its other
    imports by their paths in this tree, since the build copies the module
    alone to the store."""
    with open(os.path.join(REPO, "nix/system/lenovo.nix"), encoding="ascii") as f:
        lines = [l for l in f.read().splitlines() if "../apps/" not in l]
    text = "\n".join(lines).replace("../", os.path.join(REPO, "nix") + "/")
    return "# nix/system/lenovo.nix without nix/apps, for install.py.\n" + text + "\n"


def small_select(select):
    """Return the lines of tools/flow/machines that select the new system,
    `select`, for the system without nix/apps: its modules owner.nix, and
    lenovo.nix's copy as the module of each kind, its programs and checks
    without the apps'."""
    out = []
    for line in select.splitlines():
        words = line.split()
        if words[1] == "system-modules":
            words = [w for w in words if w != "nix/system/lenovo.nix"]
        elif words[1] == "system-programs":
            words = [w for w in words if w not in APP_PROGRAMS]
        elif words[1] == "system-checks":
            words = [w for w in words if w != "apps"]
        out.append(" ".join(words))
    return "\n".join(out)


def free(path):
    """Return the bytes free on the file system of `path` and the floor of the
    testing host's critical mark plus MARGIN."""
    st = os.statvfs(path)
    return st.f_bavail * st.f_frsize, max(st.f_blocks * st.f_frsize // 10, 40 << 30) + MARGIN


class Guard(threading.Thread):
    """Cut the machine's power once the disk of `top` falls to the floor, so
    that the release fails at once; `tripped` then says why, and `least` is
    the fewest bytes free it read."""

    def __init__(self, top, release):
        super().__init__(daemon=True)
        self.top, self.release, self.tripped = top, release, None
        self.least = free(top)[0]
        self.done = threading.Event()

    def run(self):
        while not self.done.wait(30):
            have, floor = free(self.top)
            self.least = min(self.least, have)
            if have < floor:
                self.tripped = "the disk fell to %d GiB free, under %d" % (have >> 30, floor >> 30)
                self.release.m.cut()
                return


def shed(top):
    """Remove from TOP every file of 16 MiB or more, the disk and the builds,
    and keep the logs and records."""
    for d, _, files in os.walk(top):
        for f in files:
            p = os.path.join(d, f)
            if not os.path.islink(p) and os.path.getsize(p) >= 16 * MIB:
                os.remove(p)


def made_home(top):
    """Make the owner's home under TOP/data and return its files' SHA-256 by
    their path below /: some 3000 files of random bytes and sizes in nested
    directories, and one of 64 MiB."""
    rnd = random.Random(6632)
    base = os.path.join(top, "data/home", OWNER)
    places = [".config/app%02d" % i for i in range(24)] + \
        ["Documents/year%d/month%02d" % (2020 + i // 12, i % 12 + 1) for i in range(60)] + \
        ["Projects/p%d/src/m%d" % (i, j) for i in range(12) for j in range(8)] + \
        [".local/share/state%d" % i for i in range(16)]
    sums = {}

    def put(rel, data):
        path = os.path.join(base, rel)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "wb") as f:
            f.write(data)
        sums["home/%s/%s" % (OWNER, rel)] = hashlib.sha256(data).hexdigest()

    for n in range(3000):
        size = rnd.choice((0, 1, 511, 4096, 4097, 65536, rnd.randrange(1, 262144)))
        put("%s/f%04d" % (rnd.choice(places), n), rnd.randbytes(size))
    put("vm/disk.img", rnd.randbytes(64 * MIB))
    return sums


def installed_entries(small):
    """Entries 1 to 4 of the installed disk `small`, each (start, sectors,
    type, GUID, name); fail unless they begin where the Lenovo's do, and but
    for 3 have their sizes."""
    dump = run("sfdisk", "-d", small)
    found = {}
    for line in dump.splitlines():
        if " : " not in line:
            continue
        name, fields = line.split(" : ", 1)
        n = int(name.rstrip().rsplit("disk", 1)[1])
        f = dict(p.strip().split("=", 1) for p in fields.split(","))
        found[n] = (int(f["start"]), int(f["size"]), f["type"], f["uuid"], f["name"].strip('"'))
    # Entry 3 has the installed disk's size; swappart.sh's comes below.
    for n in (1, 2, 3, 4):
        if n not in found or found[n][0] != TABLE[n][0] or n != 3 and found[n][1] != TABLE[n][1]:
            raise Failed("the installed disk's entry %d is %s, not the Lenovo's" % (n, found.get(n)))
    return found


def write_table(disk, found):
    """Give `disk` the Lenovo's length and table, entries 1 to 4 with the types,
    GUIDs and names that `found` gives them."""
    os.truncate(disk, SECTORS * 512)
    lines = ["label: gpt", "label-id: " + DISK_GUID, "first-lba: 34",
             "last-lba: %d" % (SECTORS - 34), ""]
    for n in sorted(TABLE):
        start, size = TABLE[n][:2]
        kind, guid, name = TABLE[n][2:] if len(TABLE[n]) > 2 else found[n][2:]
        lines.append('%s%d : start=%d, size=%d, type=%s, uuid=%s, name="%s"'
                     % (disk, n, start, size, kind, guid, name))
    run("sfdisk", "-q", "--wipe", "never", "--no-reread", disk,
        input=("\n".join(lines) + "\n").encode())


def copy_range(src, dst, at, count):
    """Copy `count` bytes at byte `at` of `src` to the same place in `dst`,
    leaving a hole where the source has only zeros."""
    chunk = 4 * MIB
    with open(src, "rb") as i, open(dst, "r+b") as o:
        i.seek(at)
        done = 0
        while done < count:
            data = i.read(min(chunk, count - done))
            if not data:
                raise Failed("%s ends before byte %d" % (src, at + done))
            if data.count(0) != len(data):
                o.seek(at + done)
                o.write(data)
            done += len(data)


def lenovo_disk(top):
    """Make TOP/lenovo.disk, the Lenovo's disk after swappart.sh, and return
    the owner's files' SHA-256 and entry 5's."""
    small = top + "/small.disk"
    env = dict(os.environ, RACH2_ARCH="x86_64", RACH2_DISK_BOOT_MB="64",
               RACH2_DISK_RECOVERY_MB="64", RACH2_DISK_EXT2_MB="16384",
               RACH2_DISK_EXT2_IMAGE=GNU_ROOT, RACH2_DISK_DESKTOPS="xfce",
               RACH2_DISK_RECOVERY_KERNEL=RECOVERY[0], RACH2_DISK_RECOVERY_IMAGE=RECOVERY[1])
    run("sh", REPO + "/tools/image/mkdisk_grub.sh", rc.KERNEL, small, env=env, cwd=REPO)
    found = installed_entries(small)
    disk = top + "/lenovo.disk"
    with open(disk, "wb"):
        pass
    os.truncate(disk, SECTORS * 512)
    # GRUB's boot code for BIOS, before the table's protective entry.
    with open(small, "rb") as i:
        code = i.read(440)
    for n in (4, 1, 2):
        copy_range(small, disk, TABLE[n][0] * 512, TABLE[n][1] * 512)
    copy_range(small, disk, TABLE[3][0] * 512, os.path.getsize(GNU_ROOT))
    os.remove(small)
    root = "%s?offset=%d" % (disk, TABLE[3][0] * 512)
    run("e2fsck", "-fp", root)
    run("resize2fs", root, str(ROOT_BLOCKS))
    say("entry 3: the GNU root, grown to %d blocks of 4096" % ROOT_BLOCKS)

    deb = top + "/debian"
    os.makedirs(deb + "/etc")
    with open(deb + "/etc/os-release", "w", encoding="ascii") as f:
        f.write('PRETTY_NAME="Debian GNU/Linux 13 (trixie)"\n')
    with open(deb + "/payload", "wb") as f:
        f.write(random.Random(5).randbytes(32 * MIB))
    run("mke2fs", "-q", "-F", "-t", "ext4", "-L", "debian", "-U", DEBIAN_UUID,
        "-E", "root_owner=0:0,offset=%d" % (TABLE[5][0] * 512), "-d", deb, disk,
        "%dK" % (TABLE[5][1] // 2))
    shutil.rmtree(deb)

    sums = made_home(top)
    run("mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-I", "256", "-N", str(DATA_INODES),
        "-L", "Rach2 data", "-O", check.PROFILE,
        "-E", "root_owner=0:0,offset=%d" % (TABLE[6][0] * 512), "-d", top + "/data", disk,
        "%dK" % (TABLE[6][1] // 2))
    script = top + "/owner.debugfs"
    with open(script, "w", encoding="ascii") as f:
        for d, dirs, files in os.walk(top + "/data/home/" + OWNER):
            at = d[len(top + "/data"):]
            for name in [""] + dirs + files:
                path = os.path.join(at, name) if name else at
                f.write("sif %s uid %d\nsif %s gid %d\n" % (path, OWNER_ID, path, OWNER_ID))
    run("debugfs", "-w", "-f", script, "%s?offset=%d" % (disk, TABLE[6][0] * 512))
    shutil.rmtree(top + "/data")
    os.remove(script)
    say("entry 6: Rach2 data, %d inodes, the owner's home of %d files" % (DATA_INODES, len(sums)))

    area = top + "/swap.area"
    with open(area, "wb"):
        pass
    os.truncate(area, TABLE[7][1] * 512)
    run("mkswap", "-L", "swap", area)
    with open(area, "rb") as i, open(disk, "r+b") as o:
        o.seek(TABLE[7][0] * 512)
        o.write(i.read(4096))
    os.remove(area)
    if swap_label(disk) != "swap":
        raise Failed("entry 7 has no swap area labelled swap")
    say("entry 7: a swap area labelled swap")
    # mke2fs ends a file at the end of the volume it makes at an offset, so the
    # disk takes its length and its table last.
    write_table(disk, found)
    with open(disk, "r+b") as o:
        o.write(code)
    if os.path.getsize(disk) != SECTORS * 512:
        raise Failed("the disk has %d bytes" % os.path.getsize(disk))
    return sums, part_digest(disk, 5)


def swap_label(disk):
    """The label of the swap area on entry 7, or None when its first page is
    not one."""
    with open(disk, "rb") as f:
        f.seek(TABLE[7][0] * 512)
        page = f.read(4096)
    if page[4086:4096] != b"SWAPSPACE2":
        return None
    return page[1052:1068].rstrip(b"\0").decode(errors="replace")


def part_digest(disk, n):
    """The SHA-256 of entry `n` of `disk`, read here."""
    h = hashlib.sha256()
    left = TABLE[n][1] * 512
    with open(disk, "rb") as f:
        f.seek(TABLE[n][0] * 512)
        while left:
            data = f.read(min(16 * MIB, left))
            if not data:
                raise Failed("entry %d does not read whole" % n)
            h.update(data)
            left -= len(data)
    return h.hexdigest()


def read_table(disk):
    """The used entries of `disk`'s primary and backup GUID tables, each a
    map of entry number to (start, sectors, type, GUID, name)."""
    def entries(f, header_lba):
        f.seek(header_lba * 512)
        head = f.read(92)
        if head[:8] != b"EFI PART":
            raise Failed("no GUID table header at sector %d" % header_lba)
        first, count, size = struct.unpack_from("<QII", head, 72)
        f.seek(first * 512)
        raw = f.read(count * size)
        got = {}
        for n in range(count):
            e = raw[n * size:(n + 1) * size]
            if e[:16] == bytes(16):
                continue
            start, last = struct.unpack_from("<QQ", e, 32)
            name = e[56:128].decode("utf-16-le").rstrip("\0")
            got[n + 1] = (start, last - start + 1, str(uuid.UUID(bytes_le=e[:16])).upper(),
                          str(uuid.UUID(bytes_le=e[16:32])).upper(), name)
        return got

    with open(disk, "rb") as f:
        return entries(f, 1), entries(f, SECTORS - 1)


def same_table(disk, want):
    """Fail unless both tables of `disk` are `want`, entry for entry."""
    primary, backup = read_table(disk)
    for which, got in (("primary", primary), ("backup", backup)):
        if got != want:
            raise Failed("the %s table is %s, not %s" % (which, got, want))


class LenovoMachine(rc.RealMachine):
    """The Lenovo's disk itself, booted by OVMF, on AHCI as its disk is."""

    def build(self):
        self.disk = self.base
        shutil.copy(OVMF_VARS, self.work + "/vars.fd")

    def wiring(self):
        return ["-machine", "q35", "-m", "16G", "-smp", "4",
                "-drive", "if=pflash,format=raw,readonly=on,file=" + OVMF_CODE,
                "-drive", "if=pflash,format=raw,file=%s/vars.fd" % self.work,
                "-device", "virtio-vga,xres=1366,yres=768", "-device", "qemu-xhci",
                "-device", "usb-kbd", "-device", "usb-tablet",
                "-audiodev", "none,id=silent", "-device", "intel-hda",
                "-device", "hda-duplex,audiodev=silent",
                # Blocks of zeros the machine writes become holes in the file.
                "-drive", "file=%s,format=raw,if=none,id=disk,discard=unmap,detect-zeroes=unmap"
                % self.disk,
                "-device", "ide-hd,drive=disk,serial=" + rc.SERIAL,
                "-netdev", "user,id=net,hostfwd=tcp:127.0.0.1:%d-:22%s" % (self.port, self.guestfwd),
                # To read a machine that QEMU has stopped, as after a KVM error.
                "-monitor", "unix:%s/monitor,server=on,wait=off" % self.work,
                "-device", "virtio-net-pci,netdev=net,mac=" + rc.station()]


class Lenovo(rc.RealRelease):
    """release_check.py's real release on the Lenovo's disk, with the module
    of each kind of system in TOP and the peer that each step needs."""

    def __init__(self, work, patient, select, top, guestfwd):
        self.peer, self.guestfwd = None, guestfwd
        super().__init__(work, patient, select, top)

    def commit(self, text):
        # Round 2 builds the kind that round 1 did, which must still commit.
        self.commits = getattr(self, "commits", 0) + 1
        return super().commit("%s, commit %d of the rehearsal" % (text, self.commits))

    def machine(self):
        m = LenovoMachine(self.work, self.port, self.top + "/lenovo.disk")
        m.guestfwd = self.guestfwd
        return m

    def make_store(self):
        super().make_store()
        # The GNU root's archive, 6.4 GiB, is linked, not copied, and the
        # build's own copy made one with the first, so that one is kept.
        text = rc.BUILD_SH.replace(
            "module=$PWD/nix/boot/release/$kind.nix", "module=%s/$kind.nix" % self.top).replace(
            '        cp "$out/$f" "$kept/$out/$f"\n',
            '        if [ "$f" = images/os-real-gnu.ext2.gz ]; then ln -f "$out/$f" "$kept/$out/$f"; '
            'else cp "$out/$f" "$kept/$out/$f"; fi\n').replace(
            '        ln -f @TOP@/gnu.gz "$kept/$out/images/os-real-gnu.ext2.gz"\n',
            '        ln -f @TOP@/gnu.gz "$kept/$out/images/os-real-gnu.ext2.gz"\n'
            '        ln -f @TOP@/gnu.gz "$out/images/os-real-gnu.ext2.gz"\n')
        if text.count("ln -f") != 3:
            raise Failed("release_check.py's BUILD_SH changed; install.py must follow it")
        rc.write(self.top + "/build.sh", self.fill(text))

    def make_repo(self, select):
        super().make_repo(select)
        # What the steps of the GNU root run from the release's worktree.
        for f in ("tools/dev/machine_identity.sh", "tests/graphics/bootscreen.sh"):
            os.makedirs(os.path.dirname(os.path.join(self.repo, f)), exist_ok=True)
            shutil.copy(os.path.join(REPO, f), os.path.join(self.repo, f))
        with open(self.repo + "/tools/flow/machines", encoding="ascii") as f:
            self.peer = [l for l in f.read().splitlines() if l.startswith("lenovo peer ")][0]
        self.set_peer("lenovo peer 10.0.2.2")

    def set_peer(self, line):
        """Make the machines file's `lenovo peer` line `line`."""
        path = self.repo + "/tools/flow/machines"
        with open(path, encoding="ascii") as f:
            lines = [line if l.startswith("lenovo peer ") else l for l in f.read().splitlines()]
        rc.write(path, "\n".join(lines) + "\n")

    def watch(self):
        if " release: record: done: " in self.read(os.path.join(self.work, "release")):
            self.set_peer(self.peer)

    def release(self, *options, stop=None):
        # A record whose GNU root is done already starts at the step system.
        done = "\nrecord done " in "\n" + self.read(self.state + "/record")
        self.set_peer(self.peer if done else "lenovo peer 10.0.2.2")
        return super().release(*options, stop=stop)

    def wait_for(self, what, test):
        """Wait for `test`, ten minutes unless the run is patient: a desktop's
        boot under OVMF takes more than the three of a console's."""
        end = time.monotonic() + 600
        while not test():
            if not self.patient and time.monotonic() > end:
                raise Failed("ten minutes passed before " + what)
            time.sleep(1)

    def whole(self):
        """Write the record of a release that has run nothing on the machine
        yet, with the GNU root's acceptance and native cases left out."""
        rc.write(self.state + "/record", "".join(
            ["milestone %d\nsha %s\nbranch milestone/99-made-up\nchosen 2026-12-20T00:00:00Z\n"
             % (self.milestone, self.sha), "only wsl lenovo\n"]
            + ["%s done 2026-12-20T00:00:00Z left out: the Lenovo's alone\n" % s
               for s in ("full", "accept", "lenovo")]))


def ask(r, command, seconds=120):
    """Run `command` on the machine; fail when it does not answer."""
    said = r.ask(command, seconds)
    if said is None:
        raise Failed("the machine did not answer: " + command[:60])
    return said


class Tailnet:
    """The test tailnet of tests/system/tailscale/userspace, its control server
    and relay on this computer, which the machine reaches at 10.0.2.100 through
    QEMU's network, as installcheck's guest.sh runs it."""

    def __init__(self, top):
        self.dir = top + "/tailnet"
        os.makedirs(self.dir)
        with open(top + "/tailnet.out", "w") as out, open(top + "/tailnet.log", "w") as err:
            self.p = subprocess.Popen([TAILNET, "serve", self.dir, "0", "0", "0", "0", "0"],
                                      stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                                      start_new_session=True)
        end = time.monotonic() + 60
        while "tailnet: ready" not in text(top + "/tailnet.out"):
            if self.p.poll() is not None or time.monotonic() > end:
                self.stop()
                raise Failed("the test tailnet did not start; see %s/tailnet.log" % top)
            time.sleep(0.5)
        control, relay = text(self.dir + "/ports").split()[:2]
        self.guestfwd = "".join(",guestfwd=tcp:10.0.2.100:%s-cmd:%s pipe %s" % (p, TAILNET, port)
                                for p, port in (("443", control), ("8443", relay)))

    def stop(self):
        """End the control server and relay."""
        if self.p.poll() is None:
            self.p.terminate()
            try:
                self.p.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()


def enrol(r, tailnet):
    """Join the machine to the test tailnet, as the Lenovo is to the owner's."""
    ca, key = text(tailnet.dir + "/ca.pem"), text(tailnet.dir + "/authkey").strip()
    said = ask(r, "umask 077 && printf '%%s' '%s' > /var/lib/tailscale/test-ca.pem && "
                  "printf '%%s' '%s' > /run/authkey && systemctl restart tailscaled && "
                  "tailscale up --login-server=https://10.0.2.100 --auth-key=file:/run/authkey "
                  "--hostname=lenovo --timeout=60s; s=$?; rm -f /run/authkey; echo enrol: $s; "
                  "tailscale status --self --peers=false" % (ca, key), 180)
    if "enrol: 0" not in said.splitlines():
        raise Failed("the machine did not join the test tailnet: " + said)
    say("machine: " + said.splitlines()[-1])


def installcheck(r, verb, top):
    """Run tools/lenovo/installcheck `verb`, before or after, against the
    machine with its list in TOP/installcheck; fail unless it passes."""
    done = subprocess.run(["sh", INSTALLCHECK, verb, "-p", str(r.port), "-k",
                           r.work + "/machine-key", top + "/installcheck", "127.0.0.1"],
                          cwd=REPO, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, check=False, timeout=1800)
    said = done.stdout.decode(errors="replace").strip()
    for line in said.splitlines():
        say("machine: " + line)
    if done.returncode != 0:
        raise Failed("installcheck %s ended %d" % (verb, done.returncode))


def sums(r):
    """The SHA-256 list of the owner's home and the two state directories, as
    the machine reads them, by path."""
    got = {}
    for line in ask(r, SUMS, 600).splitlines():
        digest, path = line.split(None, 1)
        got[path] = digest
    return got


def memory(r):
    """Fail unless what installcheck leaves out of the memory list holds on
    the system the machine runs: the swap area is all of entry 7, oomd and
    earlyoom are off, logind and the bus at -500, and no unit failed."""
    said = ask(r, "cat /proc/swaps; echo oomd $(systemctl is-active systemd-oomd earlyoom); "
               "for u in systemd-logind dbus-broker; do "
               "echo adj $u $(cat /proc/$(systemctl show -P MainPID $u)/oom_score_adj); done; "
               "echo failed $(systemctl --failed --plain --no-legend | wc -l); "
               "systemctl --failed --plain --no-legend")
    lines = said.splitlines()
    area = [l.split() for l in lines if l.startswith("/dev/disk0p7 ")]
    want = {"oomd inactive inactive", "failed 0", "adj systemd-logind -500",
            "adj dbus-broker -500"}
    missing = sorted(w for w in want if w not in lines)
    if not area or area[0][1:3] != ["partition", "16777212"]:
        missing.insert(0, "/dev/disk0p7, a partition of 16777212 KiB, in /proc/swaps")
    if missing:
        raise Failed("the memory list lacks %s in:\n%s" % (missing, said))
    say("result: swap on all of entry 7; no oomd or earlyoom; logind and the bus at -500; "
        "no unit failed")


def table(r, disk):
    """Fail unless the machine's /proc/disk and the disk's two tables are the
    Lenovo's, and entry 5 has its bytes; read while the machine runs."""
    said = ask(r, "cat /proc/disk")
    for n, e in TABLE.items():
        if not [l for l in said.splitlines()
                if l.split()[:5] == ["part", "0", str(n), str(e[0]), str(e[1])]]:
            raise Failed("/proc/disk has no entry %d at %d, %d sectors: %s" % (n, e[0], e[1], said))
    same_table(disk, r.table)
    say("result: /proc/disk and both tables have entries 1 to 7 as the Lenovo's")


def round_checks(r, kind, fallback, top, digest5):
    """What a round leaves: the system `kind` running and committed with the
    system `fallback` as its fallback, installcheck's checks, the table and the
    rest of the memory list, also after a reboot that follows a load which
    sends pages to swap."""
    r.on_new(kind, fallback)
    said = ask(r, "rach2-generation status; rach2-bootctl status; cat /etc/rach2/release")
    for line in said.splitlines():
        say("machine: " + line)
    installcheck(r, "after", top)
    table(r, r.m.disk)
    memory(r)
    # tail holds all it reads until the end: MemTotal's whole GiB, 15 of 16.
    out = ask(r, "n=$(awk '/^MemTotal:/ { print int($2 / 1048576) }' /proc/meminfo); echo gib $n; "
                 "grep pswpout /proc/vmstat; head -c ${n}G /dev/urandom | tail -c ${n}G | wc -c; "
                 "grep pswpout /proc/vmstat; cat /proc/swaps", 1800)
    words = out.split()
    gib = int(words[words.index("gib") + 1]) if "gib" in words else 0
    outs = [int(l.split()[1]) for l in out.splitlines() if l.startswith("pswpout ")]
    if not gib or len(outs) != 2 or outs[1] <= outs[0] or str(gib << 30) not in words:
        raise Failed("random bytes as many as the memory sent nothing to swap, or did not pass: "
                     + out)
    say("result: %d GiB of random bytes passed through memory, %d pages out to swap"
        % (gib, outs[1] - outs[0]))
    r.reboot()
    r.wait_for("the checks passed", lambda: "recordfail: absent" in (
        r.ask("rach2-bootctl status") or ""))
    r.on_new(kind, fallback)
    installcheck(r, "after", top)
    memory(r)
    if swap_label(r.m.disk) != "swap":
        raise Failed("entry 7's swap area lost its label")
    if part_digest(r.m.disk, 5) != digest5:
        raise Failed("entry 5's bytes changed")
    say("result: after a reboot the same, entry 7 still labelled swap, entry 5 unchanged")


def signins(r):
    """On the system before the list: give the owner's account number 1000, put
    a made-up file beside the services' own in each of the two directories, and
    return the list of what is kept."""
    ask(r, "useradd -u %d -M -d /home/%s -s /run/current-system/sw/bin/bash %s && "
           "mkdir -p /var/lib/tailscale /var/lib/rdp && "
           "head -c 4096 /dev/urandom > /var/lib/tailscale/owner-login.state && "
           "head -c 3243 /dev/urandom > /var/lib/rdp/owner-client.pem && "
           "chmod 600 /var/lib/tailscale/owner-login.state /var/lib/rdp/owner-client.pem && sync"
           % (OWNER_ID, OWNER, OWNER))
    said = ask(r, "id %s; ls -ln /home; find /var/lib/tailscale /var/lib/rdp -type f" % OWNER)
    for line in said.splitlines():
        say("machine: " + line)
    return sums(r)


def poweroff(r):
    """Switch the machine off from the system it runs, or cut its power when it
    has not gone in five minutes; returns how it went."""
    r.ask("sync; (sleep 1; systemctl poweroff) > /dev/null 2>&1 &")
    try:
        r.m.qemu.wait(timeout=300)
        return "powered off"
    except subprocess.TimeoutExpired:
        r.ask("sync")
        r.m.cut()
        return "cut after sync, since it did not power off in five minutes"


def fsck(top, disk):
    """Entries 3 and 6 and the root image in 6 pass e2fsck -fn, read here."""
    for n in (3, 6):
        run("e2fsck", "-fn", "%s?offset=%d" % (disk, TABLE[n][0] * 512))
    image = top + "/root.ext2"
    run("debugfs", "-R", "dump /nixos/root.ext2 " + image, "%s?offset=%d" % (disk, TABLE[6][0] * 512))
    run("e2fsck", "-fn", image)
    os.remove(image)
    say("result: entries 3 and 6 and /data/nixos/root.ext2 check clean")


def rehearse(top, patient):
    """Make the disk and run the three rounds; fail with why."""
    begun = time.monotonic()
    sums_home, digest5 = lenovo_disk(top)
    say("the disk: %d s" % (time.monotonic() - begun))
    rc.write(top + "/system.nix", lenovo_module())
    rc.write(top + "/lenovo.nix", LENOVO % top)
    rc.write(top + "/before.nix", BEFORE % top)
    work = top + "/release"
    os.makedirs(work)
    tailnet = Tailnet(top)
    try:
        r = Lenovo(work, patient, small_select(rc.real_select()), top, tailnet.guestfwd)
    except BaseException:
        tailnet.stop()
        raise
    guard = Guard(top, r)
    guard.start()
    try:
        r.table = dict((n, (e[0], e[1]) + read_table(r.m.disk)[0][n][2:]) for n, e in TABLE.items())
        same_table(r.m.disk, r.table)
        say("round 0: the system before the memory list")
        r.build("before")
        r.proved()
        r.passes()
        r.on_new("before")
        enrol(r, tailnet)
        sums0 = signins(r)
        home = {p: d for p, d in sums0.items() if p.startswith("home/")}
        if home != sums_home:
            raise Failed("the home does not read on the machine as it was written")
        say("result: the home reads on the machine as written; %d files kept" % len(sums0))
        installcheck(r, "before", top)
        for n in (1, 2):
            say("round %d: the release's install" % n)
            r.build("lenovo")
            r.whole()
            r.passes()
            round_checks(r, "lenovo", "before", top, digest5)
        say("off: " + poweroff(r))
        same_table(r.m.disk, r.table)
        if part_digest(r.m.disk, 5) != digest5:
            raise Failed("entry 5's bytes changed")
        fsck(top, r.m.disk)
        say("the disk's free space at its least: %d GiB" % (guard.least >> 30))
    except Failed:
        if guard.tripped:
            raise Failed(guard.tripped)
        raise
    finally:
        guard.done.set()
        r.m.cut()
        tailnet.stop()


def main(args):
    """Rehearse; returns the exit status."""
    keep = "--keep" in args
    patient = "--patient" in args
    if [a for a in args if a not in ("--keep", "--patient")]:
        print("usage: install.py [--keep] [--patient]", file=sys.stderr)
        return 2
    # The rounds take hours under KVM; QEMU refuses to start without it.
    os.environ["RACH2_QEMU_ACCEL"] = "kvm"
    # A stop runs the cleanup: the machine's power cut, the tailnet ended.
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    for f in (OVMF_CODE, OVMF_VARS, GNU_ROOT, rc.KERNEL, rc.KEY, TAILNET, *RECOVERY):
        if not os.path.exists(f):
            print("rehearse: %s: missing" % f, file=sys.stderr)
            return 2
    have, floor = free(os.environ.get("TMPDIR", "/tmp"))
    if have < floor + NEED:
        print("rehearse: %d GiB free, and the rehearsal needs %d" % (have >> 30, (floor + NEED) >> 30),
              file=sys.stderr)
        return 2
    top = tempfile.mkdtemp(prefix="rach2-swaprehearse.", dir=os.environ.get("TMPDIR"))
    say("in " + top)
    begun = time.monotonic()
    try:
        rehearse(top, patient)
    except Failed as e:
        if not keep:
            shed(top)
        say("result: fail: %s (%s)" % (e, top))
        return 1
    say("result: pass, %d s" % (time.monotonic() - begun))
    if not keep:
        shutil.rmtree(top)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
