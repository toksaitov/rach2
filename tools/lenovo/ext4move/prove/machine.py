"""An installed machine in QEMU for the rehearsal: a disk with Rach2's own
loader, its recovery and a data partition, and the ssh that reaches it."""

import json
import os
import re
import shutil
import signal
import socket
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.realpath(__file__))
REPO = os.path.realpath(os.path.join(HERE, "../../../.."))
sys.path.append(os.path.join(REPO, "tests/system"))
from guest_limit import refuse_uring  # noqa: E402

MODEL, SERIAL = "MADE UP SSD 1TB", "MADEUP6989"


def run(*words, **more):
    """Run a program; returns what it printed."""
    done = subprocess.run(words, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False, **more)
    if done.returncode:
        raise RuntimeError(f"{' '.join(words[:3])}: {done.stderr.decode('utf-8', 'replace')[-800:]}")
    return done.stdout.decode("utf-8", "replace")


def holes(path):
    """A disk for QEMU in the file path, whose zeros are holes."""
    how = {"discard": "unmap", "detect-zeroes": "unmap"}
    return {**how, "file": {"driver": "file", "filename": path, "discard": "unmap"}}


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

    def words(self, memory):
        """QEMU's command line, its console on the standard streams."""
        kvm = os.access("/dev/kvm", os.R_OK | os.W_OK)
        drive = {"driver": "raw", "node-name": "disk", **holes(self.disk)}
        return [
            *("qemu-system-x86_64", "-nodefaults", "-display", "none"),
            *("-machine", "q35", "-accel", "kvm" if kvm else "tcg"),
            *("-cpu", "host" if kvm else "max", "-smp", "2", "-m", memory),
            *("-blockdev", json.dumps(drive)),
            *("-device", f"ide-hd,drive=disk,bus=ide.0,model={MODEL},serial={SERIAL}"),
            *("-nic", f"user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:{self.port}-:22"),
            *("-device", "virtio-rng-pci", "-serial", "stdio"),
        ]

    def start(self, memory="2G"):
        """Switch it on, without io_uring, on which QEMU may miss a wake-up."""
        refuse_uring()
        with open(self.log, "ab") as log:
            self.qemu = subprocess.Popen(
                self.words(memory), stdin=subprocess.DEVNULL, stdout=log, stderr=log
            )

    def run(self, command):
        """Run a command there, which must end with 0; returns what it said."""
        return run(*self.ssh().split(), command)

    def answers(self, seconds=90, asks="bootctl status"):
        """Wait until the machine runs the command `asks` over ssh and ends it
        with 0; the one given does so in recovery."""
        until = time.monotonic() + seconds
        while time.monotonic() < until and self.qemu.poll() is None:
            done = subprocess.run(
                [*self.ssh().split(), asks],
                stdout=subprocess.DEVNULL,
                timeout=30,
                check=False,
            )
            if done.returncode == 0:
                return
            time.sleep(0.5)
        raise RuntimeError(f"the machine does not answer; {self.log} has its console")

    def cut(self):
        """Take its power away."""
        if self.qemu and self.qemu.poll() is None:
            self.qemu.send_signal(signal.SIGKILL)
            self.qemu.wait()


def saved_entry(disk):
    """The saved default in the disk's boot block."""
    at = f"{disk}@@{partitions(disk)[1][0] * 512}"
    return re.search("^saved_entry=(.*)$", run("mtype", "-i", at, "::/boot/grub/grubenv"), re.M)[1]
