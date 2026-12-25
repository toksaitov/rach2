"""A start of the small Linux that reads and makes the volumes, from its
kernel and RAM root to its answer."""

import contextlib
import hashlib
import io
import json
import os
import platform
import re
import secrets
import selectors
import socket
import subprocess
import sys
import tempfile
import time

from . import disk, newc
from .durable import Stopped
from .extfs import Refused

HERE = os.path.join(os.path.dirname(os.path.dirname(os.path.realpath(__file__))), "guest")
sys.path.append(os.path.join(HERE, "../../../../tests/system"))
from guest_limit import refuse_uring  # noqa: E402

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
        for name in ("arch", *sums):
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


def follow(process, log, see=lambda text: None):
    """Pass on what the guest says until it ends; say when it is silent. `see`
    is given all of it so far, with each part that comes."""
    told, text = time.monotonic(), ""
    with selectors.DefaultSelector() as wait:
        wait.register(process.stdout, selectors.EVENT_READ)
        while True:
            if wait.select(timeout=max(0.0, told + QUIET - time.monotonic())):
                part = os.read(process.stdout.fileno(), 65536)
                if not part:
                    return
                log.write(part)
                log.flush()
                part = part.decode("utf-8", "replace").replace("\r", "")
                sys.stdout.write(part)
                sys.stdout.flush()
                text += part
                see(text)
            else:
                print(f"volmake: no word from the guest for {QUIET:.0f} s", file=sys.stderr)
            told = time.monotonic()


def watched(words, log_path, see=lambda text: None, **more):
    """Run QEMU with its words passed on, until it ends. It gets no io_uring,
    on which it may sleep over the guest's power off."""
    refuse_uring()
    with (
        open(log_path, "wb") as log,
        subprocess.Popen(
            words, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **more
        ) as process,
    ):
        try:
            follow(process, log, see)
        finally:
            process.kill()


def start(directory, share, job, disks, extra=None, programs=()):
    """Start the guest with one job; returns when it is off and the job was
    done. `disks` are (serial, path, writable). For the tests, `extra` changes
    a disk's description for QEMU, so that it fails or is a partition, and `programs` are
    carried too, for a job that is in one of them."""
    arch, token = judge_guest(directory), secrets.token_hex(16)
    answer = os.path.join(share, "answer")
    with contextlib.suppress(FileNotFoundError):
        os.unlink(answer)
    with tempfile.NamedTemporaryFile(dir=share, prefix="initrd.") as initrd:
        with open(os.path.join(directory, "initrd"), "rb") as f:
            while part := f.read(1 << 20):
                initrd.write(part)
        initrd.write(bytes(-initrd.tell() % 4) + carried({**job, "token": token}, programs))
        initrd.flush()
        words = words_of(arch, directory, initrd.name, share, disks, extra or {})
        watched(words, os.path.join(share, job["job"] + ".log"))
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


GUID = "6e697873-7973-4d31-8000-0000000069%02x"  # of the disk made up for a start


def padded(path, source):
    """A copy of a text that ends with a sector, by newlines."""
    with open(source, "rb") as f, open(path, "wb") as to:
        while part := f.read(1 << 20):
            to.write(part)
        to.write(b"\n" * (-to.tell() % disk.SECTOR))


def ours(words, kernel, line, whole):
    """QEMU's command line for our kernel and a composed disk. What the guest
    writes goes to a file that QEMU removes."""
    how, cpu = accelerator("x86_64")
    return [
        *("qemu-system-x86_64", "-nodefaults", "-no-user-config", "-no-reboot"),
        *("-display", "none", "-machine", f"q35,accel={how}", "-cpu", cpu, "-m", str(MEMORY)),
        *("-smp", str(min(os.cpu_count() or 1, 4)), "-nic", "none", "-serial", "stdio"),
        *("-kernel", kernel, "-append", line + " panic=1", *words),
        *("-drive", f"file={whole},format=vmdk,if=virtio,snapshot=on,cache=unsafe"),
    ]


def our_kernel(directory):
    """The kernel in the directory that `mkguest rach2` made."""
    if judge_guest(directory) != "rach2":
        raise Refused(f"{directory} has no kernel of ours; `mkguest rach2` makes one")
    return os.path.join(directory, "kernel")


def list_with_ours(directory, share, image, listed, kind, sums):
    """Start our own kernel with the volume of an image beside its root, have
    it list the volume and compare that with Linux's list. Nothing of the
    image is written. `kind` is the type to mount it by."""
    kernel, token = our_kernel(directory), secrets.token_hex(16)
    log = os.path.join(share, "ours.log")
    with tempfile.TemporaryDirectory(dir=share, prefix="ours.") as work:
        files = [os.path.join(directory, "root"), work + "/vollist.py", work + "/list", image]
        padded(files[1], os.path.join(HERE, "vollist.py"))
        padded(files[2], listed)
        parts, at = [], disk.FIRST
        for number, path in enumerate(files, 1):
            parts.append((number, at, path, GUID % number))
            at += (os.path.getsize(path) + (1 << 20)) // (1 << 20) * 2048
        whole = disk.compose(work, "disk", GUID % 0, parts)
        line = f"rach2.root=GPTID={GUID % 0},1 rach2.rootfstype=ext2 rach2.nonet "
        line += f"ours.part={len(parts)} ours.type={kind} ours.token={token}"
        line += "" if sums else " ours.list=-n"
        watched(ours([], kernel, line, whole), log, env={**os.environ, "TMPDIR": work})
    with open(log, encoding="utf-8", errors="replace") as f:
        said = re.findall(rf"^ours: {token} (\d+)\r?$", f.read(), re.MULTILINE)
    if said != ["0"]:
        raise Stopped(f"our kernel's list is not Linux's; {log} says why")


class Monitor:
    """QEMU's control socket, for the few commands that a start needs."""

    def __init__(self, path):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(60)
        self.socket.connect(path)
        self.lines = self.socket.makefile("rb")
        self.lines.readline()
        self.ask("qmp_capabilities")

    def ask(self, command, **arguments):
        """Give one command and wait for its answer."""
        text = json.dumps({"execute": command, "arguments": arguments})
        self.socket.sendall(text.encode("ascii") + b"\n")
        while True:
            said = json.loads(self.lines.readline())
            if "error" in said:
                raise Stopped(f"QEMU: {command}: {said['error']['desc']}")
            if "return" in said:
                return


PASSED = re.compile(r"Finished \S*Checks of this boot")
FAILED = re.compile(r"Failed to start \S*Checks of this boot|panic: stopped.*")
WRONG = re.compile(r"^<[0-4]>\[[ 0-9.]+\] (?:ext[234]|jbd2|bcache|loop): .*", re.MULTILINE)


def start_system(directory, share, image, part, root):
    """Start the system of a volume from its root image, with our kernel and
    with no network, on a layer that is thrown away, until its own checks have
    passed, the login window's among them. Its screen is then in
    `share`/start.png, and it is switched off by the power button."""
    kernel, log = our_kernel(directory), os.path.join(share, "start.log")
    picture = os.path.join(os.path.abspath(share), "start.png")
    found = {}

    def see(text):
        if "end" not in found and (PASSED.search(text) or FAILED.search(text)):
            found["end"] = True
            monitor = Monitor(short + "/qmp")
            monitor.ask("screendump", filename=picture, format="png")
            monitor.ask("system_powerdown" if PASSED.search(text) else "quit")

    with (
        tempfile.TemporaryDirectory(dir=share, prefix="start.") as work,
        tempfile.TemporaryDirectory(prefix="volmake.") as short,  # a socket's name is short
    ):
        whole = disk.compose(work, "disk", GUID % 0, [(part, disk.FIRST, image, GUID % part)])
        words = ["-device", "virtio-vga", "-device", "virtio-rng-pci"]
        words += ["-qmp", f"unix:{short}/qmp,server=on,wait=off"]
        line = f"rach2.rootimage=GPTID={GUID % 0},{part}:{root} rach2.loglevel=6"
        line += " systemd.log_target=kmsg"  # a console with a login window shows no more of it
        env = {**os.environ, "TMPDIR": work}
        watched(ours(words, kernel, line, whole), log, see, env=env)
    with open(log, encoding="utf-8", errors="replace") as f:
        text = f.read().replace("\r", "")
    if wrong := FAILED.search(text) or WRONG.search(text):
        raise Stopped(f"the start: {wrong[0]}; {log} has all of it")
    if not PASSED.search(text):
        raise Stopped(f"the system ended before its checks did; {log} says why")
