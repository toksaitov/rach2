"""An installed machine in QEMU for the rehearsal: a disk with Rach2's own
loader, its recovery and a data partition, and the ssh that reaches it."""

import json
import os
import re
import shutil
import signal
import socket
import subprocess
import time

HERE = os.path.dirname(os.path.realpath(__file__))
REPO = os.path.realpath(os.path.join(HERE, "../../../.."))
BUILD = os.path.join(REPO, "build/x86_64")
MODEL, SERIAL = "MADE UP SSD 1TB", "MADEUP6989"
MIB = 1 << 20


def run(*words, **more):
    """Run a program; returns what it printed."""
    done = subprocess.run(words, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False, **more)
    if done.returncode:
        raise RuntimeError(f"{' '.join(words[:3])}: {done.stderr.decode('utf-8', 'replace')[-800:]}")
    return done.stdout.decode("utf-8", "replace")


def base_disk(path, root):
    """The disk of an installed machine without its data partition; `root` is
    the ext2 image of the fallback's root."""
    images = os.path.join(BUILD, "images")
    keyed = os.path.join(images, "rach2-recovery-with-key.krffs")
    env = dict(os.environ, ARCH="x86_64", RACH2_DISK_ZONE="", RACH2_DISK_RECOVERY_MB="20")
    env.update(RACH2_DISK_EXT2_MB=str(-(-os.path.getsize(root) // MIB)), RACH2_DISK_EXT2_IMAGE=root)
    env.update(RACH2_DISK_RECOVERY_KERNEL=BUILD + "/rach2-recovery/kernel")
    env.update(RACH2_DISK_RECOVERY_IMAGE=keyed)
    run("sh", REPO + "/tools/image/mkdisk_grub.sh", BUILD + "/rach2/kernel", path, env=env)


def add_partition(disk, mib):
    """Give the disk one more partition of mib MiB at its end, of zeros."""
    start = os.path.getsize(disk)
    os.truncate(disk, start + (mib + 1) * MIB)
    run("sfdisk", "-q", "--relocate", "gpt-bak-std", disk)
    line = b"start=%d, size=%d, type=linux\n" % (start // 512, mib * 2048)
    run("sfdisk", "-q", "-N", "5", disk, input=line)


def partitions(disk):
    """Each partition's number with its first sector, length and GUID."""
    out = {}
    for line in run("sfdisk", "-d", disk).splitlines():
        found = re.search(r"(\d+) : start= *(\d+), size= *(\d+),.* uuid=([0-9A-F-]+)", line)
        if found:
            number, start, sectors, guid = found.groups()
            out[int(number)] = (int(start), int(sectors), guid.lower())
    return out


class Machine:
    """The QEMU that starts the disk, which it writes."""

    def __init__(self, disk, where):
        self.disk, self.where, self.qemu = disk, where, None
        self.log = os.path.join(where, "console")
        self.key = os.path.join(where, "key")
        shutil.copy(os.path.join(REPO, "krffs/rach2_demo_ed25519"), self.key)
        os.chmod(self.key, 0o600)
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]

    def ssh(self):
        """The words by which volmove reaches the machine."""
        return (
            f"ssh -q -i {self.key} -p {self.port} -o BatchMode=yes -o StrictHostKeyChecking=no "
            f"-o UserKnownHostsFile=/dev/null -o IdentitiesOnly=yes -o ConnectTimeout=5 "
            f"-o ServerAliveInterval=5 -o ServerAliveCountMax=3 root@127.0.0.1"
        )

    def start(self, memory="2G"):
        """Switch it on."""
        kvm = os.access("/dev/kvm", os.R_OK | os.W_OK)
        drive = {"driver": "raw", "node-name": "disk", "file": {"driver": "file", "filename": self.disk}}
        with open(self.log, "ab") as log:
            self.qemu = subprocess.Popen(
                [
                    *("qemu-system-x86_64", "-nodefaults", "-display", "none", "-no-reboot"),
                    *("-machine", "q35", "-accel", "kvm" if kvm else "tcg"),
                    *("-cpu", "host" if kvm else "max", "-smp", "2", "-m", memory),
                    *("-blockdev", json.dumps(drive)),
                    *("-device", f"ide-hd,drive=disk,bus=ide.0,model={MODEL},serial={SERIAL}"),
                    *("-nic", f"user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:{self.port}-:22"),
                    *("-device", "virtio-rng-pci", "-serial", "stdio"),
                ],
                stdin=subprocess.DEVNULL,
                stdout=log,
                stderr=log,
            )

    def answers(self, seconds=90):
        """Wait until ssh runs a command there."""
        until = time.monotonic() + seconds
        while time.monotonic() < until and self.qemu.poll() is None:
            done = subprocess.run([*self.ssh().split(), "true"], check=False, timeout=30)
            if done.returncode == 0:
                return
            time.sleep(0.5)
        raise RuntimeError(f"the machine does not answer; {self.log} has its console")

    def cut(self):
        """Take its power away."""
        if self.qemu and self.qemu.poll() is None:
            self.qemu.send_signal(signal.SIGKILL)
            self.qemu.wait()


def always_recovery(disk):
    """Make recovery the saved default in the disk's boot block, as `bootctl
    env saved_entry recovery` does on a machine that runs."""
    at = f"{disk}@@{partitions(disk)[1][0] * 512}"
    block = run("mtype", "-i", at, "::/boot/grub/grubenv")
    lines = [line for line in block.splitlines() if "=" in line and not line.startswith("saved_entry=")]
    text = "\n".join(["# GRUB Environment Block", "saved_entry=recovery", *lines]) + "\n"
    with open(disk + ".env", "w", encoding="ascii") as f:
        f.write(text.ljust(1024, "#"))
    run("mcopy", "-o", "-i", at, disk + ".env", "::/boot/grub/grubenv")
    os.unlink(disk + ".env")
