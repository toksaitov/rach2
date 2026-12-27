#!/usr/bin/env python3
"""beside_check.py: put the new system by hand beside an older GNU root.

The machine is the installer's test disk of an older commit, its root on
partition 3, its kernel in both slots, its own menu and recovery system, with a
data partition after it. This tree's recovery system, root image, menu and
kernel are put on it by this tree's nixstage.sh, rach2-install and bootctl, in
the order an install by hand takes, up to the new system's commit, with the old
system left as the fallback. `bootctl kernel` comes last, since it arms the
trial: before `bootctl image`, the new kernel would start on the old root. After
each step the guest is stopped and its disk copied, as a power cut there would
leave it, and each copy is then started by itself: one of the two systems must
come up, and again after a restart. Partition 3 must keep its bytes while the
new system runs. Last, the committed machine is started with a new system that
has no init, which must give way to the old one at each start, and with the
error bit that a power cut leaves on the data partition, which recovery must
mend in one run.

Usage: python3 -I nix/boot/beside_check.py [--keep] [--long] DISK

DISK is build/x86_64/images/installer-test.disk in the older commit's tree,
which `make ARCH=x86_64` makes there in a minute; that tree's key in krffs/
signs in to it. --long gives the menu's lines the length of the Lenovo's, 524
bytes with the image, whose last word the new system must see. Output, exit
status and needs are release_check.py's; a run takes some ten minutes and
writes 6 GB of scratch under TMPDIR.
"""

import hashlib
import importlib.util
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("release_check", os.path.join(HERE, "release_check.py"))
rc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rc)
check, Failed, run, REPO = rc.check, rc.Failed, rc.run, rc.REPO

NEW = "/dev/shm/new"
PATH = "PATH=%s:$PATH; export PATH; " % NEW
# The words that bring the candidate's line with the image to 524 bytes, the
# last of them a netconsole word, as on the Lenovo.
LAST = "netconsole=6665@10.0.2.15/,6666@10.0.2.2/52:54:00:12:34:56"
LONG = "x.pad=" + "a" * (269 - len("x.pad= " + LAST)) + " " + LAST


class Machine(rc.Machine):
    """The release check's machine, with a monitor, whose disk may be there. Its
    volumes are ext2, the one type that every older system mounts."""

    def __init__(self, work, port):
        self.monitor = os.path.join(work, "monitor")
        super().__init__(work, port, ("ext2", "ext2"))

    def build(self):
        if not os.path.exists(self.disk):
            super().build()

    def wiring(self):
        return super().wiring() + ["-monitor", "unix:%s,server,nowait" % self.monitor]

    def hmp(self, *commands):
        """Give QEMU's monitor commands, each once the one before has ended."""
        with socket.socket(socket.AF_UNIX) as s:
            s.connect(self.monitor)
            f = s.makefile("rwb", buffering=0)
            for c in ("",) + commands:
                if c:
                    f.write(c.encode() + b"\n")
                got = b""
                while not got.endswith(b"(qemu) "):
                    b = f.read(1)
                    if not b:
                        return
                    got += b


class Beside(rc.Release):
    """The machine and what the install takes to it."""

    def __init__(self, work, disk=None, port=None):
        # pylint: disable=super-init-not-called
        self.work, self.patient, self.sha = work, False, "0" * 40
        self.port = port or rc.free_port()
        self.repo = work + "/repo"
        rc.write(work + "/bin/ssh", self.fill(self.ssh), 0o755)
        rc.write(work + "/machine-key", open(rc.KEY, encoding="ascii").read(), 0o600)
        if disk:
            shutil.copy(disk, work + "/disk")
        self.m = Machine(work, self.port)
        self.cuts = []

    def up(self):
        """Wait for an SSH answer; returns the system and its boot line."""
        self.wait_for("a system answered", lambda: self.ask("echo up") == "up")
        line = self.ask("cat /proc/cmdline")
        return ("new" if "rach2.rootimage=" in line else "old"), line

    def send(self, data, to):
        """Write bytes to the file `to` of the machine."""
        done = subprocess.run(
            [self.work + "/bin/ssh", "-i", self.work + "/machine-key", "-o", "BatchMode=yes",
             "-o", "LogLevel=ERROR", "-o", "UserKnownHostsFile=/dev/null", "-o",
             "StrictHostKeyChecking=no", "root@127.0.0.1", "cat > " + to], input=data, check=False)
        if done.returncode != 0:
            raise Failed("%s was not sent" % to)

    def must(self, command, want=""):
        """Run a command with the new bootctl first on the path; it must succeed
        and say `want`."""
        done = subprocess.run(
            [self.work + "/bin/ssh", "-i", self.work + "/machine-key", "-o", "BatchMode=yes",
             "-o", "LogLevel=ERROR", "-o", "UserKnownHostsFile=/dev/null", "-o",
             "StrictHostKeyChecking=no", "root@127.0.0.1", PATH + command], stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False, timeout=120)
        said = done.stdout.decode(errors="replace").strip()
        if done.returncode != 0 or want not in said:
            raise Failed("%s: status %d: %s" % (command, done.returncode, said))
        return said

    def stage(self, *args):
        """Run a verb of nixstage.sh."""
        self.send(open(REPO + "/tools/flow/nixstage.sh", "rb").read(), "/dev/shm/nixstage.sh")
        return self.must("sh -s %s < /dev/shm/nixstage.sh" % " ".join(args))

    def say(self, step, more=""):
        """Print a step's end with what bootctl and the boot line say."""
        line = self.ask("cat /proc/cmdline")
        b = NEW + "/bootctl" if "rach2.rootimage=" not in line else "rach2-bootctl"
        said = self.ask(b + " status") or ""
        keys = [l[9:] for l in said.split("\n")
                if re.match(r"bootctl: (saved_entry|next_entry|root image|recordfail|booted|rach2_\w+):", l)]
        print("step: %s%s\n    cmdline (%d): %s\n    %s" % (
            step, ": " + more if more else "", len(line), line, "; ".join(keys)), flush=True)

    def cut_here(self, name):
        """Copy the disk as a power cut now would leave it."""
        at = "%s/cut-%02d" % (self.work, len(self.cuts))
        os.makedirs(at)
        self.m.hmp("stop")
        run("cp", "--sparse=always", self.m.disk, at + "/disk")
        self.m.hmp("cont")
        self.cuts.append((name, at))

    def root_bytes(self, name):
        """Copy partition 3 out and return its digest."""
        at = re.search(r"(?m)^\S+disk3 : start= *(\d+), size= *(\d+)", run("sfdisk", "-d", self.m.disk))
        with open(self.m.disk, "rb") as f:
            f.seek(int(at.group(1)) * 512)
            data = f.read(int(at.group(2)) * 512)
        with open("%s/root.%s" % (self.work, name), "wb") as f:
            f.write(data)
        return hashlib.sha256(data).hexdigest()

    def power_off(self):
        """Switch the machine off from its system, all written."""
        self.ask("sync; (sleep 1; poweroff -f) > /dev/null 2>&1 &")
        self.m.qemu.wait()
        self.m.seen = len(self.m.text)


def started(name, at):
    """Start the disk of a power cut; returns what came up, now and after one
    ordinary restart."""
    r = Beside(at)
    try:
        r.m.start()
        first, line = r.up()
        slot = re.search(r"rach2\.slot=(\w+)", line).group(1)
        time.sleep(8)
        r.reboot()
        then, line2 = r.up()
        slot2 = re.search(r"rach2\.slot=(\w+)", line2).group(1)
        return name, "%s (%s), after a restart %s (%s)" % (first, slot, then, slot2)
    except Failed as e:
        return name, "FAIL: %s: %s" % (e, r.m.text[-300:])
    finally:
        r.m.cut()


def installer(*names):
    """The functions of rach2-install of those names."""
    with open(REPO + "/utils/rach2-install", encoding="utf-8") as f:
        text = f.read()
    out = ""
    for n in names:
        out += re.search(r"(?ms)^%s\(\) *\{?.*?^\}\n" % n, text).group(0)
    return out


def menu(r):
    """Give the machine's menu the layout that starts an image, by the function
    of rach2-install that an update calls; the fallback's line must stay."""
    show = "mkdir -p /mnt/p1; mount -t vfat -o ro /dev/disk0p1 /mnt/p1 && cat /mnt/p1/boot/grub/grub.cfg; umount /mnt/p1"
    before = r.must(show)
    r.send(("ME=menu BOOT_MNT=/mnt/p1 mounted_boot= \n" +
            installer("say", "die", "finish_file", "publish_file", "set_update_menu") +
            "set_update_menu /dev/disk0p1 ''\n").encode(), "/dev/shm/menu.sh")
    print("    " + r.must("sh /dev/shm/menu.sh"))
    after = r.must(show)
    lines = [[l.strip() for l in t.split("\n")
              if re.match(r"\s*multiboot2? /boot/fallback ", l)] for t in (before, after)]
    if not lines[0] or lines[0] != lines[1]:
        raise Failed("the fallback's line changed: %s" % lines)


def walk(r, opts):
    """The install by hand, step by step."""
    r.m.start()
    r.up()
    r.must("mkdir -p " + NEW)
    r.send(open(check.BOOTCTL, "rb").read(), NEW + "/bootctl")
    r.send(open(rc.KERNEL, "rb").read(), "/dev/shm/kernel")
    print("    old root: " + r.must("chmod 755 %s/bootctl; uname -a; grep -c ' /data ' /proc/mounts || "
                                    "mount -t ext4,ext3,ext2 /dev/disk0p5 /data; grep ' /data ' "
                                    "/proc/mounts" % NEW))
    if "--long" in opts:
        r.send(open(REPO + "/tools/flow/bootwords.sh", "rb").read(), "/dev/shm/bootwords.sh")
        print("    " + r.must("sh -s /dev/disk0p1 '%s' < /dev/shm/bootwords.sh" % LONG))
    r.say("0 the old system")
    r.cut_here("before anything")

    r.must("mkdir -p /mnt/p2 && mount -t vfat /dev/disk0p2 /mnt/p2")
    for f, to in (("rach2-recovery/kernel", "recovery"),
                  ("images/rach2-recovery-with-key.krffs", "recovery.krffs")):
        r.send(open(check.BUILD + "/" + f, "rb").read(), "/mnt/p2/boot/" + to)
    r.must("umount /mnt/p2")
    r.cut_here("0 the new recovery system")
    print("    spec: " + r.stage("spec"))
    print("    have: " + r.stage("have").replace("\n", "; "))
    r.make_store()
    r.make_products("good")
    out = r.work + "/products/build/x86_64/images/"
    tar = subprocess.run(["tar", "-C", r.work + "/store", "-c", os.path.basename(rc.TOOLS),
                          os.path.basename(rc.system("good"))], stdout=subprocess.PIPE, check=True).stdout
    r.send(tar, "/data/store.tar")
    r.must("tar -C /data/nix/store -xf /data/store.tar && rm /data/store.tar && chown -R 0:0 /data/nix/store")
    for f in ("nixos.closure", "nixos.registration", "nixos-root.ext2.gz"):
        r.send(open(out + f, "rb").read(), "/data/nixos/stage/" + re.sub(r"^nixos[.-]", "", f))
    r.cut_here("1 the store copied")
    said = r.stage("stage", rc.system("good"))
    r.say("1 nixstage stage", said)
    r.cut_here("1 staged")
    r.must("bootctl env saved_entry fallback")
    r.cut_here("1 saved_entry fallback")
    menu(r)
    r.say("1 the menu for both")
    r.cut_here("1 the menu")
    r.must("bootctl image %s" % rc.IMAGE, "the candidate boots it")
    r.say("1 bootctl image")
    r.cut_here("1 the image named")
    r.must("bootctl kernel /dev/shm/kernel", "installed:")
    r.say("1 bootctl kernel, which arms the trial")
    r.cut_here("1 the kernel")
    r.must("bootctl trial candidate")
    r.say("1 the trial armed")
    r.cut_here("1 the trial armed")

    r.power_off()
    old = r.root_bytes("trial")
    r.m.start()
    if r.up()[0] != "new":
        raise Failed("the trial did not start the image")
    if "--long" in opts and LAST not in r.ask("cat /proc/cmdline"):
        raise Failed("the new system's boot line lost its last word")
    r.say("2 the trial boot, at once")
    r.cut_here("2 the trial up")
    time.sleep(8)
    r.say("2 the trial boot, its checks passed")
    r.cut_here("2 the trial healthy")
    if r.root_bytes("now") != old:
        raise Failed("partition 3 changed under the new system")
    r.m.hmp("system_reset")
    time.sleep(3)
    if r.up()[0] != "old":
        raise Failed("a reset of the trial did not return to the old root")
    r.must("mkdir -p " + NEW)
    r.send(open(check.BOOTCTL, "rb").read(), NEW + "/bootctl")
    r.must("chmod 755 %s/bootctl" % NEW)
    r.say("2 a reset before the commit")
    r.cut_here("2 back on the old root")

    r.must("bootctl trial candidate")
    r.power_off()
    old = r.root_bytes("trial")
    r.m.start()
    if r.up()[0] != "new":
        raise Failed("the second trial did not start the image")
    time.sleep(8)
    r.stage("keep")
    r.cut_here("3 kept")
    r.must("rach2-bootctl booted")
    r.cut_here("3 booted")
    r.must("rach2-bootctl commit", "committed:")
    r.say("3 keep, booted, commit")
    r.cut_here("3 committed")
    r.reboot()
    if r.up()[0] != "new":
        raise Failed("the restart after the commit did not start the image")
    time.sleep(8)
    r.say("3 an ordinary restart")
    r.stage("accept")
    r.say("3 accept")
    r.cut_here("3 accepted")

    r.must("rach2-bootctl trial fallback")
    r.cut_here("4 the fallback armed by next_entry")
    r.power_off()
    if r.root_bytes("now") != old:
        raise Failed("partition 3 changed under the new system")
    print("    partition 3 has the same bytes after the trial, the commit and two boots of the new system")
    r.m.start()
    if r.up()[0] != "old":
        raise Failed("next_entry=fallback did not start the old root")
    r.say_old("4 the old root by next_entry")
    r.cut_here("4 on the old root, the new one committed")
    r.reboot()
    if r.up()[0] != "new":
        raise Failed("a restart of the old root did not return to the image")
    time.sleep(8)
    r.say("4 a restart returns to the image")
    r.m.seen = len(r.m.text)
    r.ask("sync; (sleep 1; reboot -f) > /dev/null 2>&1 &")
    r.m.expect("Advan")
    r.m.hmp("sendkey down")
    for _ in range(3):
        time.sleep(0.2)
        r.m.hmp("sendkey down")
    time.sleep(0.3)
    r.m.hmp("sendkey ret")
    time.sleep(1)
    r.m.hmp("sendkey ret")
    time.sleep(2)
    if r.up()[0] != "old":
        raise Failed("the keyboard did not start the old root")
    r.say_old("4 the old root by the keyboard")
    r.reboot()
    if r.up()[0] != "new":
        raise Failed("a restart of the old root did not return to the image")
    time.sleep(8)
    r.say("4 a restart returns to the image")


def fault(name, disk, work):
    """Start a committed machine four times, with a new system that has no init
    (`broken`) or with the error bit of a power cut on its data partition
    (`error`); returns what came up, with ` by recovery` when recovery ran first,
    and fails unless it is what the header says."""
    r = Beside(work, disk)
    at = re.search(r"(?m)^\S+disk5 : start= *(\d+)", run("sfdisk", "-d", r.m.disk)).group(1)
    run("debugfs", "-w", "-R", "rm %s/init" % rc.system("good") if name == "broken" else "ssv state 2",
        "%s?offset=%d" % (r.m.disk, int(at) * 512))
    out = []
    try:
        r.m.start()
        for n in range(4):
            seen = len(r.m.text)
            if n:
                r.reboot()
            out.append(r.up()[0])
            time.sleep(10)
            text = r.m.text[seen:]
            if "init: e2fsck: " in text:
                out[-1] += " by recovery"
            if (name == "broken") != ("nix-init: no generation: " in text):
                raise Failed("the new system was not tried as it should be, after: %s" % out)
    finally:
        r.m.cut()
    if out != (["old"] * 4 if name == "broken" else ["new", "new by recovery", "new", "new"]):
        raise Failed("started " + ", ".join(out))
    return ", ".join(out)


def say_old(self, step):
    """say(), once the new bootctl is in the old root's memory again."""
    self.must("mkdir -p " + NEW)
    self.send(open(check.BOOTCTL, "rb").read(), NEW + "/bootctl")
    self.must("chmod 755 %s/bootctl" % NEW)
    self.say(step)


Beside.say_old = say_old


def main(args):
    """Run the walk and start every cut; returns the exit status."""
    keep = "--keep" in args
    disk = [a for a in args if not a.startswith("--")][0]
    work = tempfile.mkdtemp(prefix="rach2-beside.", dir=os.environ.get("TMPDIR"))
    check.BASE_DISK = disk
    # The older root takes the key of the tree that made it, and the made-up
    # system is given the same one.
    rc.KEY = os.path.join(os.path.dirname(disk), "../../../krffs/rach2_demo_ed25519")
    status = 0
    r = Beside(work)
    try:
        r.root_bytes("start")
        walk(r, args)
        r.power_off()
        r.root_bytes("end")
        print("walk: pass", flush=True)
    except Failed as e:
        status = 1
        print("walk: fail: %s" % e, flush=True)
    finally:
        r.m.cut()
    # Before the cuts are started, which writes to the disk that the faults copy.
    done = [at for name, at in r.cuts if name == "3 accepted"]
    for name in ("broken", "error") if done else ():
        os.makedirs("%s/%s" % (work, name))
        try:
            print("fault: %s: pass: %s" % (name, fault(name, done[0] + "/disk", "%s/%s" % (
                work, name))), flush=True)
        except Failed as e:
            status = 1
            print("fault: %s: fail: %s" % (name, e), flush=True)
    with ThreadPoolExecutor(8) as pool:
        for name, what in pool.map(lambda c: started(*c), r.cuts):
            # Until the menu is the new one, the old kernel is in both slots.
            early = name.startswith(("before", "0", "1 the store", "1 staged"))
            bad = not re.match(r"(old \(fallback\)|new \(candidate\)%s), after a restart (old|new) "
                               % (r"|old \(candidate\)" if early else ""), what)
            status |= bad
            print("cut: %s: %s" % (name, what), flush=True)
    if keep or status:
        print("kept: " + work)
    else:
        shutil.rmtree(work)
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
