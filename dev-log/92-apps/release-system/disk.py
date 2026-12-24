#!/usr/bin/env python3
"""disk.py: make a QEMU disk that runs one LENOVO system and can take another.

Usage: python3 -I dev-log/92-apps/release-system/disk.py DIR OLD NEW

OLD and NEW are store paths of two systems of nix/system/lenovo.nix and
owner.nix. The disk is DIR/installed.disk, an installed machine as
tests/fixtures/user-test/disk.py makes one, with OLD on it, started once,
healthy and committed, and nothing of NEW. The store of the data partition
leaves out the paths of LEFT_OUT, 28 GB of programs that only their own menu
entries start, so that the disk takes 12 GB and not 42, but for the files of
KEPT, which step.sh's `added` reads; Nix's database there names them all the
same, as `nix-store --verify` would tell. DIR/left-out lists them.

owner.nix lets in the machine's own key and the team's, so the root image has
the clone's key krffs/rach2_demo_ed25519 in /root/.ssh/authorized_keys, where
the system reads root's own keys. Nothing of either system is changed.

It needs what disk.py of the user test needs, made with the clone's own
passwords and keys in krffs/. Status 0 when the disk is made, 1 when a step
failed, 2 for a wrong usage.
"""

import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.path.insert(0, os.path.join(REPO, "tests/system/generations"))
import check as g  # noqa: E402  pylint: disable=wrong-import-position

KEY = os.path.join(REPO, "krffs/rach2_demo_ed25519")
LEFT_OUT = re.compile(
    r"-(rider|clion|idea|chatgpt|blender|vscode|libreoffice|claude-desktop)-[0-9][^/]*-upstream$"
    r"|-ge-proton-[0-9-]+$|-dotnet-sdk-[0-9.]+$")
# The files of VS Code and Rider that Unity's packages read.
KEPT = ("usr/share/code/resources/app/package.json", "product-info.json", "build.txt",
        "plugins/rider-unity/EditorPlugin")
SPARE_MIB = 3072
SWAP_MIB = 1024


def closure(path):
    """The store paths that `path` needs."""
    return set(g.run("nix-store", "-qR", path).split())


def store(data, old, top):
    """Put OLD's closure but for LEFT_OUT in the store under `data`, with the
    registration of all of it, the profile and the pin that stage.sh makes."""
    paths = sorted(closure(old))
    left = [p for p in paths if LEFT_OUT.search(p)]
    with open(os.path.join(top, "left-out"), "w", encoding="ascii") as f:
        f.write("".join(p + "\n" for p in left))
    os.makedirs(os.path.join(data, "nix/store"))
    os.makedirs(os.path.join(data, "home"))
    names = "\0".join(p for p in paths if p not in left).encode()
    subprocess.run(["xargs", "-0", "-P", "8", "-n", "40", "cp", "-a", "--no-preserve=ownership",
                    "-t", os.path.join(data, "nix/store")], input=names, check=True)
    for name in (p + "/" + kept for p in left if re.search("-(rider|vscode)-", p) for kept in KEPT):
        if os.path.exists(name):
            os.makedirs(data + os.path.dirname(name), exist_ok=True)
            subprocess.run(["cp", "-a", "--no-preserve=ownership", name, data + name], check=True)
    os.chmod(os.path.join(data, "nix/store"), 0o1775)
    dump = subprocess.run(["nix-store", "--dump-db", *paths], check=True, capture_output=True)
    subprocess.run(["nix-store", "--store", "local?root=" + data, "--load-db"],
                   input=dump.stdout, check=True)
    profiles = os.path.join(data, "nix/var/nix/profiles")
    pins = os.path.join(data, "nix/var/nix/gcroots/rach2")
    os.makedirs(profiles, exist_ok=True)
    os.makedirs(pins)
    os.symlink(old, os.path.join(profiles, "system-1-link"))
    os.symlink("system-1-link", os.path.join(profiles, "system"))
    os.symlink(old, os.path.join(pins, "running"))


def image(work, data, old):
    """Make OLD's root image, with the clone's key for root."""
    out = os.path.join(data, "nixos/root.ext2")
    os.makedirs(os.path.dirname(out))
    g.run("sh", os.path.join(REPO, "nix/boot/mkroot.sh"), g.NIX_INIT, old, out, "4G",
          env=dict(os.environ, TMPDIR=work, NIX_ROOT_ZONE=g.ZONE))
    ask = os.path.join(work, "debugfs")
    with open(ask, "w", encoding="ascii") as f:
        f.write("mkdir /root/.ssh\n"
                "write %s.pub /root/.ssh/authorized_keys\n"
                "sif /root/.ssh mode 040700\n"
                "sif /root/.ssh/authorized_keys mode 0100600\n" % KEY)
        for path in ("/root/.ssh", "/root/.ssh/authorized_keys"):
            f.write("sif %s uid 0\nsif %s gid 0\n" % (path, path))
    g.run("debugfs", "-w", "-f", ask, out)


def partition(work, data):
    """Return a copy of the installer's test disk with `data` as its fifth
    partition, as build_disk of the generations' check makes it."""
    disk = os.path.join(work, "made.disk")
    size = int(g.run("du", "-sm", data).split()[0])
    size += size // 8 + SPARE_MIB
    shutil.copy(g.BASE_DISK, disk)
    start = os.path.getsize(disk)
    os.truncate(disk, start + (size + SWAP_MIB + 1) * g.MIB)
    g.run("sfdisk", "-q", "--relocate", "gpt-bak-std", disk)
    g.run("sfdisk", "-q", "-N", "5", disk, input=b"start=%d, size=%d, type=linux\n"
          % (start // 512, size * 2048))
    # The LENOVO's swap partition, which nix/memory finds by its label.
    swap = os.path.join(work, "swap")
    with open(swap, "wb") as f:
        f.truncate(SWAP_MIB * g.MIB)
    g.run("mkswap", "-q", "-L", "swap", swap)
    g.run("sfdisk", "-q", "-N", "6", disk, input=b"start=%d, size=%d, type=swap\n"
          % (start // 512 + size * 2048, SWAP_MIB * 2048))
    g.run("dd", "if=" + swap, "of=" + disk, "bs=1M", "seek=%d" % (start // g.MIB + size),
          "conv=notrunc,sparse", "status=none")
    g.run("unshare", "-r", "mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-I", "256",
          "-L", "Rach2 data", "-O", g.PROFILE, "-E", "root_owner=0:0,offset=%d" % start,
          "-d", data, disk, "%dM" % size)
    root = re.search(r"(?m)^\S+disk3 : start= *(\d+)", g.run("sfdisk", "-d", disk))
    at = "%s?offset=%d" % (disk, int(root.group(1)) * 512)
    ask = os.path.join(work, "debugfs")
    with open(ask, "w", encoding="ascii") as f:
        for path, source, mode in (("/sbin/e2fsck", g.E2FSCK, "0100755"),
                                   ("/etc/e2fsck.conf", g.E2FSCK_CONF, "0100644")):
            f.write("write %s %s\nsif %s mode %s\nsif %s uid 0\nsif %s gid 0\n"
                    % (source, path, path, mode, path, path))
    g.run("debugfs", "-w", "-f", ask, at)
    return disk


class Machine(g.Machine):
    """The machine with its SSH on a port of this host's loopback."""

    port = 0

    def network(self):
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        return "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:%d-:22" % self.port

    def ssh(self, command):
        """Run a command as root over SSH; returns what it printed."""
        key = os.path.join(self.work, "key")
        if not os.path.exists(key):
            shutil.copy(KEY, key)
            os.chmod(key, 0o600)
        return g.run("ssh", "-F", "none", "-i", key, "-p", str(self.port), "-o", "BatchMode=yes",
                     "-o", "StrictHostKeyChecking=no", "-o", "UserKnownHostsFile=/dev/null",
                     "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=5", "root@127.0.0.1", command)


def install(work, disk, old):
    """Give the candidate the root image, boot OLD, wait for its checks and
    commit it, as nix/Readme.md says under "On a machine"."""
    machine = Machine(work, disk, {"old": old}, None)
    try:
        machine.start()
        machine.metal()
        machine.type("bootctl fallback && bootctl env saved_entry fallback && "
                     "bootctl image %s:%s && bootctl trial candidate && reboot" % (g.SPEC, g.IMAGE))
        machine.up()
        machine.expect("rach2 login: ")
        print(machine.ssh("systemctl start rach2-health && rach2-generation status && "
                          "rach2-bootctl commit"), flush=True)
        try:
            machine.ssh("systemctl poweroff")
        except g.Failed:
            pass
        end = time.monotonic() + 120
        while machine.qemu.poll() is None and time.monotonic() < end:
            time.sleep(0.2)
        if machine.qemu.poll() is None:
            raise g.Failed("the machine did not switch off")
    finally:
        machine.cut()
    g.run("qemu-img", "commit", "-q", machine.disk)


def main(args):
    """Make the disk in the directory `args` names; returns the status."""
    if len(args) != 3 or not all(a.startswith("/nix/store/") for a in args[1:]):
        print("usage: disk.py DIR OLD NEW", file=sys.stderr)
        return 2
    top, old, new = os.path.abspath(args[0]), args[1], args[2]
    os.makedirs(top, exist_ok=True)
    work = tempfile.mkdtemp(prefix="disk.", dir=top)
    data = os.path.join(work, "data")
    begin = time.monotonic()

    def say(what):
        print("release-disk: %4d s: %s" % (time.monotonic() - begin, what), flush=True)

    try:
        more = closure(new) - closure(old)
        say("the new system has %d paths that the old one lacks" % len(more))
        store(data, old, top)
        say("the store is copied")
        image(work, data, old)
        disk = partition(work, data)
        g.run("chmod", "-R", "u+w", data)
        shutil.rmtree(data)
        say("the disk is written")
        install(work, disk, old)
        os.replace(disk, os.path.join(top, "installed.disk"))
        say("the old system is healthy and committed")
    except (g.Failed, OSError, subprocess.CalledProcessError) as e:
        print("release-disk: fail: %s" % e, file=sys.stderr)
        return 1
    finally:
        console = os.path.join(work, "console")
        if os.path.exists(console):
            os.replace(console, os.path.join(top, "console"))
        subprocess.run(["chmod", "-R", "u+w", work], check=False)
        shutil.rmtree(work)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
