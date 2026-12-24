"""A start of the small Linux that reads and makes the volumes, from its
kernel and RAM root to its answer."""

import contextlib
import hashlib
import io
import json
import os
import platform
import secrets
import selectors
import subprocess
import sys
import tempfile
import time

from . import newc
from .durable import Stopped
from .extfs import Refused

HERE = os.path.join(os.path.dirname(os.path.dirname(os.path.realpath(__file__))), "guest")
CARRIED = ("vollist.py", "voljob.py")  # what a start brings beside its RAM root
QUIET = 240.0  # seconds without a word before that is said
MEMORY = 4096  # MiB; rsync holds every name with several of them, some 200 B
MACHINES = {
    "x86_64": ("qemu-system-x86_64", "q35", "ttyS0"),
    "aarch64": ("qemu-system-aarch64", "virt", "ttyAMA0"),
}


def judge_guest(directory):
    """That the guest is the one mkguest made; returns its architecture."""
    try:
        with open(os.path.join(directory, "SHA256SUMS"), encoding="ascii") as f:
            sums = dict(reversed(line.split()) for line in f)
        for name in ("arch", "initrd", "kernel"):
            digest = hashlib.sha256()
            with open(os.path.join(directory, name), "rb") as f:
                while part := f.read(1 << 20):
                    digest.update(part)
            if digest.hexdigest() != sums.get(name):
                raise Refused(f"{directory}/{name} is not what mkguest made")
        with open(os.path.join(directory, "arch"), encoding="ascii") as f:
            return f.read().strip()
    except OSError as e:
        raise Refused(f"there is no guest in {directory}: {e.strerror}") from e


def accelerator(arch):
    """The way to run the guest here: this PC's own processor, or emulation."""
    here = {"arm64": "aarch64", "AMD64": "x86_64"}.get(platform.machine(), platform.machine())
    if here == arch and sys.platform == "darwin":
        return "hvf", "host"
    if here == arch and os.access("/dev/kvm", os.R_OK | os.W_OK):
        return "kvm", "host"
    return "tcg", "max"


def carried(job, programs):
    """The job and its programs as a second RAM root, laid over the first."""
    out = io.BytesIO()
    archive = newc.Archive(out)
    for path in (*(os.path.join(HERE, name) for name in CARRIED), *programs):
        with open(path, "rb") as f:
            archive.file("/job/" + os.path.basename(path), f.read())
    archive.file("/job/job.json", json.dumps(job).encode("ascii"))
    archive.end()
    return out.getvalue()


def words_of(arch, directory, initrd, share, disks, extra):
    """QEMU's command line. The guest has no network card."""
    program, machine, console = MACHINES[arch]
    how, cpu = accelerator(arch)
    words = [
        *(program, "-nodefaults", "-no-user-config", "-no-reboot", "-display", "none"),
        *("-machine", f"{machine},accel={how}", "-cpu", cpu, "-m", str(MEMORY)),
        *("-smp", str(min(os.cpu_count() or 1, 6)), "-nic", "none", "-serial", "stdio"),
        *("-kernel", os.path.join(directory, "kernel"), "-initrd", initrd),
        *("-append", f"console={console} quiet panic=-1 rdinit=/init"),
        *("-virtfs", f"local,path={share},mount_tag=notes,security_model=none,id=notes"),
    ]
    for serial, path, writable in disks:
        options = {"driver": "raw", "node-name": serial, "read-only": not writable}
        options["file"] = {"driver": "file", "filename": path}
        options.update(extra.get(serial, {}))
        words += ["-blockdev", json.dumps(options)]
        device = f"virtio-blk-pci,drive={serial},serial={serial}"
        words += ["-device", device + ",werror=report,rerror=report"]
    return words


def follow(process, log):
    """Pass on what the guest says until it ends; say when it is silent."""
    told = time.monotonic()
    with selectors.DefaultSelector() as wait:
        wait.register(process.stdout, selectors.EVENT_READ)
        while True:
            if wait.select(timeout=max(0.0, told + QUIET - time.monotonic())):
                part = os.read(process.stdout.fileno(), 65536)
                if not part:
                    return
                log.write(part)
                log.flush()
                sys.stdout.write(part.decode("utf-8", "replace").replace("\r", ""))
                sys.stdout.flush()
            else:
                print(f"volmake: no word from the guest for {QUIET:.0f} s", file=sys.stderr)
            told = time.monotonic()


def start(directory, share, job, disks, extra=None, programs=()):
    """Start the guest with one job; returns when it is off and the job was
    done. `disks` are (serial, path, writable). For the tests, `extra` changes
    a disk's description for QEMU, so that it fails or is a partition, and `programs` are
    carried too, for a job that is in one of them."""
    arch, token = judge_guest(directory), secrets.token_hex(16)
    answer = os.path.join(share, "answer")
    with contextlib.suppress(FileNotFoundError):
        os.unlink(answer)
    with (
        tempfile.NamedTemporaryFile(dir=share, prefix="initrd.") as initrd,
        open(os.path.join(share, job["job"] + ".log"), "wb") as log,
    ):
        with open(os.path.join(directory, "initrd"), "rb") as f:
            while part := f.read(1 << 20):
                initrd.write(part)
        initrd.write(bytes(-initrd.tell() % 4) + carried({**job, "token": token}, programs))
        initrd.flush()
        words = words_of(arch, directory, initrd.name, share, disks, extra or {})
        with subprocess.Popen(
            words, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT
        ) as process:
            try:
                follow(process, log)
            finally:
                process.kill()
    try:
        with open(answer, encoding="utf-8") as f:
            said = json.load(f)
        os.unlink(answer)
    except (OSError, ValueError) as e:
        raise Stopped(f"the guest ended without an answer; {share}/{job['job']}.log has its words") from e
    if said.get("token") != token:
        raise Stopped("the answer is an earlier start's")
    if said["answer"] != "done":
        raise Stopped(f"the guest: {said['answer']}")
