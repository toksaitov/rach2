#!/usr/bin/env python3
"""boot.py: start a release's kernel and system in QEMU as the LENOVO will.

Usage: python3 -I dev-log/92-apps/release-boot/boot.py data DIR OLD
       python3 -I dev-log/92-apps/release-boot/boot.py disk DIR FILES
       python3 -I dev-log/92-apps/release-boot/boot.py kept|new DIR FILES OLD

FILES is a copy of the release's build/x86_64 with what release.sh fetches of
it, and OLD the store path of the system that the LENOVO runs.

data   makes DIR/data.ext2, the data partition: the store with OLD and OLD's
       root image, as release-system/disk.py makes them, without the 28 GB of
       vendors' programs that its LEFT_OUT names; `disk` moves it into the disk.
disk   checks FILES by its release.sha256 and makes DIR/base.disk: GRUB with the
       menu of a root that has Xfce, the release's kernel in both slots, its GNU
       root on partition 3, the data partition and a swap partition.
kept   walks the LENOVO's own way on an overlay of the disk: OLD runs and is
       committed, the release's step `system` stages the new system from the GNU
       root with tools/flow/nixstage.sh, and the new system is tried, kept,
       committed and restarted. Then the login window, an account's desktop and
       a program in it, a restart, a start that is reset before its checks, which
       must bring the fallback, the way back, and OLD as the fallback record.
new    walks a machine that has no root image, so that the release's own,
       nixos-root.ext2.gz, starts: the same step, the checks and a restart.

A walk keeps its console, its pictures and its overlay in DIR/kept or DIR/new
and prints what each start showed. The machine has the disk on AHCI, a virtio
network card and display, a USB keyboard and tablet, and a silent sound card.
Status 0 when all passed, 1 when a step failed, 2 for a wrong usage.
"""

import hashlib
import http.server
import json
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(os.path.dirname(os.path.dirname(HERE)))
sys.dont_write_bytecode = True
sys.path.insert(0, os.path.join(REPO, "dev-log/92-apps/release-system"))
import disk as d  # noqa: E402  pylint: disable=wrong-import-position

g = d.g
Failed, run = g.Failed, g.run
STAGE = os.path.join(REPO, "tools/flow/nixstage.sh")
CHECK = os.path.join(REPO, "tools/flow/nixcheck.sh")
DRIVER = os.path.join(REPO, "tests/system/installed-desktop/run.sh")
ROOT_MIB, SWAP_MIB = 16384, 1024
NAME, PASSWORD = "seat", "Seat-window-1"
# Seconds that a start and its checks may take, the release's own bound.
PATIENCE = 600
BEGIN = time.monotonic()


def say(what):
    """Print a line with the seconds since the start."""
    print("boot: %4d s: %s" % (time.monotonic() - BEGIN, what), flush=True)


def digest(path, size=None):
    """The SHA-256 of a file, or of its first `size` bytes."""
    h = hashlib.sha256()
    with open(path, "rb") as f:
        left = size if size is not None else os.path.getsize(path)
        while left:
            got = f.read(min(left, 1 << 20))
            if not got:
                break
            h.update(got)
            left -= len(got)
    return h.hexdigest()


def text(path):
    """What a small file holds, without its last newline."""
    with open(path, encoding="utf-8") as f:
        return f.read().strip()


def make_data(top, old):
    """Make TOP/data.ext2."""
    work = tempfile.mkdtemp(prefix="data.", dir=top)
    data = os.path.join(work, "data")
    try:
        d.store(data, old, top)
        say("the store is copied")
        d.image(work, data, old)
        size = int(run("du", "-sm", data).split()[0])
        size += size // 8 + d.SPARE_MIB
        part = os.path.join(work, "data.ext2")
        run("unshare", "-r", "mke2fs", "-q", "-F", "-t", "ext2", "-b", "4096", "-I", "256",
            "-L", "Rach2 data", "-O", g.PROFILE, "-E", "root_owner=0:0", "-d", data, part,
            "%dM" % size)
        os.replace(part, os.path.join(top, "data.ext2"))
        say("data.ext2 is made, %d MiB" % size)
    finally:
        run("chmod", "-R", "u+w", work)
        shutil.rmtree(work)


def check_files(files):
    """Compare each file of FILES with the release's list; returns the
    digests. The GNU root, listed as it was before gzip, is `unpack`'s."""
    listed = dict(reversed(line.split())
                  for line in text(files + "/images/release.sha256").split("\n"))
    good, absent = [], []
    for name, want in sorted(listed.items()):
        path = os.path.join(files, name)
        if not os.path.exists(path):
            absent.append(name)
            continue
        have = digest(path)
        if have != want:
            raise Failed("%s is %s and the release lists %s" % (name, have, want))
        good.append(name)
    say("release.sha256 holds for: " + ", ".join(good))
    if absent:
        say("listed and not copied here: " + ", ".join(absent))
    return listed


def unpack(packed, out, want):
    """Unpack the GNU root to the sparse file `out`, which must have the
    SHA-256 `want`."""
    h, zeros = hashlib.sha256(), bytes(1 << 20)
    with subprocess.Popen(["gzip", "-dc", packed], stdout=subprocess.PIPE) as p, \
            open(out, "wb") as f:
        while got := p.stdout.read(1 << 20):
            h.update(got)
            if got == zeros[:len(got)]:
                f.seek(len(got), os.SEEK_CUR)
            else:
                f.write(got)
        f.truncate()
    if p.returncode or h.hexdigest() != want:
        raise Failed("the GNU root is %s and the release lists %s"
                     % (h.hexdigest(), want))


def make_disk(top, files):
    """Make TOP/base.disk."""
    listed = check_files(files)
    root = os.path.join(top, "gnu.ext2")
    unpack(files + "/images/os-real-gnu.ext2.gz", root, listed["images/os-real-gnu.ext2"])
    say("release.sha256 holds for the GNU root")
    for line in ("rm /root/.ssh/authorized_keys",
                 "write %s.pub /root/.ssh/authorized_keys" % d.KEY,
                 "sif /root/.ssh/authorized_keys mode 0100600"):
        run("debugfs", "-w", "-R", line, root)
    say("the GNU root is unpacked and takes this clone's key")
    out = os.path.join(top, "base.disk")
    kernel = files + "/rach2/kernel"
    env = dict(os.environ, RACH2_ARCH="x86_64", RACH2_DISK_BOOT_MB="64",
               RACH2_DISK_RECOVERY_MB="64", RACH2_DISK_EXT2_MB=str(ROOT_MIB),
               RACH2_DISK_EXT2_IMAGE=root, RACH2_DISK_DESKTOPS="xfce",
               RACH2_DISK_RECOVERY_KERNEL=g.BUILD + "/rach2-recovery/kernel",
               RACH2_DISK_RECOVERY_IMAGE=g.BUILD + "/images/rach2-recovery-with-key.krffs")
    run("sh", REPO + "/tools/image/mkdisk_grub.sh", kernel, out, env=env, cwd=REPO)
    os.remove(root)
    part = os.path.join(top, "data.ext2")
    start, size = os.path.getsize(out), os.path.getsize(part)
    os.truncate(out, start + size + (SWAP_MIB + 1) * g.MIB)
    run("sfdisk", "-q", "--relocate", "gpt-bak-std", out)
    run("sfdisk", "-q", "-N", "5", out,
        input=b"start=%d, size=%d, type=linux\n" % (start // 512, size // 512))
    run("sfdisk", "-q", "-N", "6", out, input=b"start=%d, size=%d, type=swap\n"
        % ((start + size) // 512, SWAP_MIB * 2048))
    swap = os.path.join(top, "swap")
    with open(swap, "wb") as f:
        f.truncate(SWAP_MIB * g.MIB)
    run("mkswap", "-q", "-L", "swap", swap)
    for source, at in ((part, start), (swap, start + size)):
        run("dd", "if=" + source, "of=" + out, "bs=1M", "seek=%d" % (at // g.MIB),
            "conv=notrunc,sparse", "status=none")
    os.remove(swap)
    os.remove(part)
    for slot in ("kernel", "fallback"):
        copy = os.path.join(top, "slot")
        run("mcopy", "-n", "-o", "-i", out + "@@1M", "::/boot/" + slot, copy)
        if digest(copy, os.path.getsize(kernel)) != digest(kernel):
            raise Failed("the slot /boot/%s does not hold the kernel" % slot)
        os.remove(copy)
    say("base.disk is made; both slots hold %s" % digest(kernel)[:12])


class Machine:
    """One QEMU on an overlay of the disk, driven over SSH and by run.sh."""

    def __init__(self, top, walk):
        self.state = os.path.join(top, walk)
        shutil.rmtree(self.state, ignore_errors=True)
        os.makedirs(self.state)
        self.env = dict(os.environ, RACH2_DESKTOP=self.state)
        shutil.copy(d.KEY, self.at("key"))
        os.chmod(self.at("key"), 0o600)
        run("qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw", "-b",
            os.path.join(top, "base.disk"), self.at("disk.qcow2"))
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = s.getsockname()[1]
        with open(self.at("port"), "w", encoding="ascii") as f:
            f.write("%d\n" % self.port)
        self.qemu, self.boot = None, ""

    def at(self, name):
        """A file of the machine's directory."""
        return os.path.join(self.state, name)

    def start(self, *more):
        """Switch the machine on, with `more` arguments for QEMU."""
        self.qemu = subprocess.Popen(
            ["qemu-system-x86_64", "-nodefaults", "-display", "none", "-machine", "q35",
             "-accel", "kvm", "-cpu", "host", "-m", "8G", "-smp", "4",
             "-drive", "file=disk.qcow2,format=qcow2,if=none,id=disk",
             "-device", "ide-hd,drive=disk,bootindex=0",
             "-device", "virtio-vga,xres=1366,yres=768", "-device", "qemu-xhci,id=xhci",
             "-device", "usb-kbd,bus=xhci.0", "-device", "usb-tablet,bus=xhci.0",
             "-audiodev", "none,id=sound", "-device", "intel-hda",
             "-device", "hda-duplex,audiodev=sound",
             "-device", "virtio-rng-pci",
             "-nic", "user,model=virtio-net-pci,hostfwd=tcp:127.0.0.1:%d-:22" % self.port,
             "-qmp", "unix:qmp,server=on,wait=off",
             "-chardev",
             "socket,id=line,path=serial,server=on,wait=off,logfile=serial.log,logappend=on",
             "-serial", "chardev:line", *more],
            cwd=self.state, stdin=subprocess.DEVNULL)
        with open(self.at("pid"), "w", encoding="ascii") as f:
            f.write("%d\n" % self.qemu.pid)

    def stop(self):
        """Take the power away."""
        if self.qemu and self.qemu.poll() is None:
            self.qemu.kill()
            self.qemu.wait()

    def reset(self):
        """Press the reset button."""
        self.monitor("system_reset")

    def monitor(self, command, **arguments):
        """Give QEMU's monitor a command."""
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(self.at("qmp"))
            f = s.makefile("rw")
            f.readline()
            for name, words in (("qmp_capabilities", {}), (command, arguments)):
                f.write(json.dumps({"execute": name, "arguments": words}) + "\n")
                f.flush()
                while "return" not in (said := json.loads(f.readline())):
                    if "error" in said:
                        raise Failed("%s: %s" % (name, said["error"]))

    def console(self):
        """What the console has said since the machine was made."""
        try:
            with open(self.at("serial.log"), encoding="utf-8", errors="replace") as f:
                return f.read().replace("\r", "")
        except FileNotFoundError:
            return ""

    def ask(self, command, data=None, patience=10):
        """Run a command as root; returns its status and what it printed."""
        done = subprocess.run(
            ["ssh", "-F", "none", "-i", self.at("key"), "-p", str(self.port),
             "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no",
             "-o", "UserKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR",
             "-o", "ConnectTimeout=%d" % patience, "root@127.0.0.1", command],
            input=data if data is not None else b"", capture_output=True, check=False)
        return done.returncode, (done.stdout + done.stderr).decode(errors="replace").strip()

    def do(self, command, data=None):
        """Run a command as root that must succeed; returns what it printed."""
        status, said = self.ask(command, data)
        if status:
            raise Failed("'%s' ended with %d: %s" % (command[:100], status, said[-1500:]))
        return said

    def script(self, path, words, env=""):
        """Run a script of this tree on the machine, as release.sh does."""
        with open(path, "rb") as f:
            return self.do("%s sh -s %s" % (env, words), f.read())

    def up(self):
        """Wait for another boot than the last one seen to answer; returns its
        boot line."""
        end = time.monotonic() + PATIENCE
        while time.monotonic() < end:
            if self.qemu.poll() is not None:
                raise Failed("QEMU ended")
            status, said = self.ask("cat /proc/sys/kernel/random/boot_id /proc/cmdline", patience=2)
            if status == 0 and said.split("\n")[0] != self.boot:
                self.boot, line = said.split("\n", 1)
                return line
            time.sleep(0.5)
        raise Failed("no start answered in %d s; the console ends with: %s"
                     % (PATIENCE, self.console()[-1500:]))

    def reboot(self):
        """Have the system that runs restart the machine."""
        self.ask("setsid sh -c 'sleep 1; reboot' > /dev/null 2>&1 < /dev/null &")

    def restart(self):
        """Restart the system that runs and wait for the next."""
        self.reboot()
        return self.up()

    def driver(self, *args):
        """Run a command of run.sh, which works the seat."""
        run("sh", DRIVER, *args, env=self.env, stdin=subprocess.DEVNULL)


def words(line):
    """The words of a boot line that name what starts."""
    return " ".join(w for w in line.split()
                    if re.match(r"rach2\.(root|rootimage|generation|slot|desktop)=", w))


def on_root(m, line, slot):
    """Fail unless partition 3's root runs from `slot`."""
    say("start: partition 3: " + words(line))
    if "rach2.rootimage=" in line or "rach2.slot=" + slot not in line:
        raise Failed("the start is not partition 3's from the slot %s: %s" % (slot, line))
    m.do("grep -q '^/dev/disk[0-9]*p3 / ' /proc/mounts")


def on_system(m, line, system, record="own", judged=True):
    """Fail unless `system` runs from the root image by its record, and, when
    `judged`, has passed its checks with every unit started."""
    say("start: the root image: " + words(line))
    has = re.search(r"rach2\.generation=(\S+)", line)
    if "rach2.rootimage=" not in line or (has.group(1) if has else "own") != record:
        raise Failed("the start is not the %s record's: %s" % (record, line))
    runs = m.do("readlink -f /run/current-system")
    if runs != system:
        raise Failed("%s runs and not %s" % (runs, system))
    if not judged:
        return
    m.do("systemctl start rach2-health")
    state = m.ask("systemctl is-system-running --wait")[1]
    failed = m.do("systemctl --failed --no-legend --plain")
    health = m.do("journalctl -b -u rach2-health -o cat --no-pager | grep '^rach2-'")
    records = m.do("rach2-generation status")
    for line in (health + "\n" + records).split("\n"):
        print("    " + line, flush=True)
    say("units: %s; failed: %s; %s" % (state, failed or "none", m.do("uname -srv")))
    if failed or state != "running":
        raise Failed("a unit failed")
    if "running: " + system not in records.split("\n") or "\nhealthy %s " % system not in records:
        raise Failed("the checks did not record the system")


def network(m):
    """The wired card under NetworkManager."""
    said = m.do("nmcli -t -f DEVICE,TYPE,STATE,CONNECTION device; "
                "nmcli -g IP4.ADDRESS,IP4.GATEWAY device show eth0; "
                "systemctl is-active NetworkManager")
    say("network: " + said.replace("\n", "; "))
    if "eth0:ethernet:connected:" not in said:
        raise Failed("NetworkManager has eth0 not connected")


def install(m, files, want):
    """The release's step `system` from partition 3's root, up to the armed
    trial (install_system in tools/flow/release.sh)."""
    new = text(files + "/images/nixos.system")
    m.do("bootctl env saved_entry fallback && bootctl image none && bootctl cancel")
    spec = m.script(STAGE, "spec")
    env = "data_spec='%s'" % spec
    m.script(STAGE, "restore", env)
    have = m.script(STAGE, "have", env).split("\n")
    if "image " + want not in have:
        raise Failed("the stage has no line 'image %s'" % want)
    held = {"/nix/store/" + w[5:] for w in have if w.startswith("path ")}
    with open(files + "/images/nixos.closure", encoding="ascii") as f:
        lines = [w for w in f.read().split("\n") if w and not d.LEFT_OUT.search(w)]
    need = [w.split()[2] for w in lines if w.split()[2] not in held]
    say("install: %d of the closure's %d store paths go to the machine" % (len(need), len(lines)))
    names = "\n".join(os.path.basename(p) for p in need) + "\n"
    out = subprocess.run(["tar", "-C", "/nix/store", "--owner=0", "--group=0", "--numeric-owner",
                          "-cf", "-", "-T", "-"],
                         input=names.encode(), capture_output=True, check=True).stdout
    # GNU tar's -P, as release.sh has it: each link is made at once.
    m.do("set -e; all=$(tar --version < /dev/null 2>&1 | sed -n 's/.*(GNU tar).*/-P/p'); "
         "rm -rf /data/nix/incoming; mkdir /data/nix/incoming; cd /data/nix/incoming; "
         "tar $all -xf -; for p in * .[!.]*; do "
         "[ ! -e \"$p\" ] && [ ! -L \"$p\" ] || mv \"$p\" ../store/; done; "
         "cd /; rmdir /data/nix/incoming; sync", out)
    m.do("cat > /data/nixos/stage/closure", ("\n".join(lines) + "\n").encode())
    for name, to in (("nixos.registration", "registration"),
                     ("nixos-root.ext2.gz", "root.ext2.gz")):
        with open(files + "/images/" + name, "rb") as f:
            m.do("cat > /data/nixos/stage/" + to, f.read())
        have = m.do("sha256sum < /data/nixos/stage/" + to).split()[0]
        if have != digest(files + "/images/" + name):
            raise Failed(name + " did not arrive whole")
    said = m.script(STAGE, "stage " + new, env)
    # What Nix warns of on stderr comes after it.
    stage = [w for w in said.split("\n") if w.startswith("nixstage: ")]
    say("install: " + "; ".join(stage))
    if stage != [{"kept": "nixstage: candidate", "new": "nixstage: new"}[want]]:
        raise Failed("the stage said: " + said)
    if want == "new":
        # The team's keys and the owner's are the system's; this adds the clone's.
        with open(d.KEY + ".pub", "rb") as f:
            m.do("set -e; loopctl attach /data/nixos/root.ext2; "
                 "n=$(awk '$NF == \"/data/nixos/root.ext2\" { sub(/^loop/, \"\", $1); print $1 }'"
                 " /proc/loop); mkdir -p /tmp/image; mount -t ext4,ext3,ext2 /dev/loop$n /tmp/image; "
                 "s=/tmp/image/root/.ssh; mkdir -p $s; cat > $s/authorized_keys; chmod 700 $s; "
                 "chmod 600 $s/authorized_keys; umount /tmp/image; loopctl detach $n", f.read())
    m.do("bootctl image %s:/nixos/root.ext2%s && bootctl trial candidate"
         % (spec, " && bootctl generation candidate" if want == "kept" else ""))
    return new


def commit(m, new):
    """What the release does on the trial boot and after it."""
    say("nixcheck: " + m.script(CHECK, "running " + new))
    m.script(STAGE, "keep")
    said = m.do("rach2-bootctl booted; rach2-bootctl commit")
    if "bootctl: committed:" not in said:
        raise Failed("the commit said: " + said)
    on_system(m, m.restart(), new)
    m.script(STAGE, "accept")
    say("the new system is committed and came up again")


def seat(m):
    """The login window, an account of the test's own and a program."""
    m.do("until systemctl is-active -q desktop-greeter; do sleep 1; done; sleep 3")
    m.driver("shot", m.at("window.png"))
    m.do("useradd -m %s && echo %s:%s | chpasswd" % (NAME, NAME, PASSWORD))
    m.driver("login", NAME, PASSWORD)
    said = m.do("loginctl list-sessions --no-legend | awk '$3 == \"%s\" { print $3, $4, $6 }'" % NAME)
    say("login: " + said.replace("\n", "; "))
    came = threading.Event()

    class Page(http.server.BaseHTTPRequestHandler):
        """Answers the browser with one heading."""

        def do_GET(self):  # pylint: disable=invalid-name
            """Send the page."""
            self.send_response(200)
            self.send_header("Content-Type", "text/html")
            self.end_headers()
            self.wfile.write(b"<title>release boot</title><h1>A page of the host's</h1>\n")
            came.set()

        def log_message(self, *_):  # pylint: disable=arguments-differ
            """Keep the requests off the output."""

    page = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Page)
    threading.Thread(target=page.serve_forever, daemon=True).start()
    m.driver("app", "firefox", "http://10.0.2.2:%d/" % page.server_address[1])
    if not came.wait(180):
        raise Failed("Firefox asked for no page")
    time.sleep(6)
    m.driver("shot", m.at("program.png"))
    say("program: Firefox drew a page of the host's: "
        + m.do("ps -o user=,comm= -p $(pgrep -o -u %s firefox)" % NAME))
    page.shutdown()


def failed_start(m, new):
    """Reset the machine once NEW's process 1 starts, before its checks."""
    before = m.console().count("nix-init: starting ")
    m.reboot()
    end = time.monotonic() + PATIENCE
    while m.console().count("nix-init: starting ") == before:
        if time.monotonic() > end:
            raise Failed("the system did not start again")
        time.sleep(0.05)
    time.sleep(1)
    m.reset()
    say("failed start: reset 1 s after: "
        + re.findall(r"nix-init: starting \S+", m.console())[-1])
    on_root(m, m.up(), "fallback")
    said = m.do("bootctl status")
    say("failed start: the fallback runs; " + "; ".join(
        re.findall(r"(?m)^bootctl: (?:booted|recordfail|saved_entry): .*", said)))
    m.do("bootctl trial candidate")
    on_system(m, m.restart(), new)
    on_system(m, m.restart(), new)
    say("failed start: the new system is back, and is the default again")


def walk_kept(m, files, old):
    """The LENOVO's way."""
    m.start()
    on_root(m, m.up(), "candidate")
    m.do("bootctl env saved_entry fallback && bootctl image %s:%s && bootctl trial candidate"
         % (g.SPEC, g.IMAGE))
    on_system(m, m.restart(), old)
    m.do("rach2-bootctl commit")
    say("the old system runs, healthy and committed")
    m.do("rach2-bootctl env saved_entry fallback; rach2-bootctl generation none; "
         "rach2-bootctl cancel; sync")
    on_root(m, m.restart(), "fallback")
    new = install(m, files, "kept")
    on_system(m, m.restart(), new, "candidate")
    commit(m, new)
    network(m)
    seat(m)
    on_system(m, m.restart(), new)
    network(m)
    m.do("until systemctl is-active -q desktop-greeter; do sleep 1; done; sleep 3")
    m.driver("shot", m.at("window-again.png"))
    failed_start(m, new)
    m.do("rach2-generation rollback")
    on_system(m, m.restart(), old, "fallback")
    m.do("rach2-generation rollback")
    on_system(m, m.restart(), new, "fallback")
    say("the fallback record's system came up on this kernel, and the new one after it")


def walk_new(m, files, _):
    """A machine without a root image."""
    m.start()
    on_root(m, m.up(), "candidate")
    m.do("rm /data/nixos/root.ext2")
    new = install(m, files, "new")
    on_system(m, m.restart(), new)
    commit(m, new)
    network(m)


def main(args):
    """Returns the exit status."""
    verb, more = (args[0] if args else ""), args[1:]
    if len(more) != {"data": 2, "disk": 2, "kept": 3, "new": 3}.get(verb):
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    top = os.path.abspath(more[0])
    os.makedirs(top, exist_ok=True)
    m = None
    try:
        if verb == "data":
            make_data(top, more[1])
        elif verb == "disk":
            make_disk(top, os.path.abspath(more[1]))
        else:
            m = Machine(top, verb)
            (walk_kept if verb == "kept" else walk_new)(m, os.path.abspath(more[1]), more[2])
        say(verb + ": pass")
        return 0
    except (Failed, OSError, subprocess.CalledProcessError) as why:
        print("boot: %s: fail: %s" % (verb, why), file=sys.stderr, flush=True)
        if m and m.qemu:
            with open(m.at("journal"), "w", encoding="utf-8") as f:
                f.write(m.ask("journalctl -b --no-pager -o short-monotonic", patience=5)[1])
        return 1
    finally:
        if m:
            m.stop()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
