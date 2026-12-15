#!/usr/bin/python3
"""Drive Valve's Steam in the Xfce session through rach2-steam: its refusal
with no data partition and with too little room on one; its first start
from the menu, with the bootstrap left in the home, which rach2-steam moves
to the data partition, cut short in its download and begun again, which
updates the client from Valve's servers to its sign-in window; its quit and
a second start; and a library moved elsewhere on the partition, which
rach2-steam moves back.

`steam.py start` runs the rows of the case machine.steam.start in their
order. For each it prints `steam: result: NAME: ...` when it held or
`steam: failed: NAME: ...` when it did not, and then `steam: done: NAME`;
it exits 0 when all held. What the case records and does not judge, the
client's build and its runtimes among it, is in lines `steam: record: ...`.

The probe runs as root and acts on the session from outside it through
zoom.py, which lies beside it: the session, the compositor's toplevels and
screen, and the keyboard's event device. Steam is therefore started by the
session's menu, which runs rach2-steam from the desktop entry that takes the
place of Valve's. The probe mounts the data partition itself, as the root's
/etc/fstab would: the case's machine has two empty ext2 disks, /dev/disk1
with room for the client and /dev/disk2 with less than rach2-steam's
reserve. The update needs nothing of the machine that runs the guest but a
network that reaches Valve's servers.
"""
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import time
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import zoom  # noqa: E402 pylint: disable=wrong-import-position
from zoom import (KEY_ENTER, KEY_LEFTMETA, KEYS, Desktop, Failed, as_user,  # noqa: E402
                  environment, keyboard, kernel_log, pause, press, processes, say,
                  session_start, current, window_of)

zoom.OUT = Path("/tmp/steam-probe")

UID = zoom.UID
USER = zoom.USER
HOME = zoom.HOME
DATA = Path("/data")
LIB = DATA / "steam" / USER
STEAM = LIB / "Steam"
LINK = HOME / ".local/share/Steam"
DOTSTEAM = HOME / ".steam"
ROOMY, SMALL = "/dev/disk1", "/dev/disk2"
ENTRY = Path("/usr/share/rach2-desktop/applications/steam.desktop")
BOOTSTRAP = "/usr/lib/steam/bootstraplinux_ubuntu12_32.tar.xz"
MOVED = LIB / "Moved"
DIALOG = "/usr/bin/python3.13"
SESSION = "xfce"

# Linux's input event code of Escape (linux/input-event-codes.h).
KEY_ESC = 1

# The bytes of the client's packages downloaded before the first start is
# cut short: past the bootstrap's own files, well short of the client.
CUT_BYTES = 16 << 20

# The titles of the window in which Steam asks for an account, as the client
# of December 2026 names it.
SIGNIN = ("Sign in to Steam",)

# The scans with no process of Steam's after which a start that had some is
# taken to have ended: some 20 s, longer than steam.sh takes between them.
GONE_SCANS = 100


def steam_processes():
    """Give the desktop user's processes of Steam's: those whose program or
    command line names Steam's files, its runtime's container or Valve's
    scripts, as {pid: command line}."""
    found = {}
    for pid, uid, exe, comm in processes():
        if uid != UID:
            continue
        try:
            argv = Path("/proc/%d/cmdline" % pid).read_bytes().replace(b"\0", b" ").decode(
                errors="replace").strip()
        except OSError:
            continue
        words = (exe + " " + argv + " " + comm).lower()
        if "steam" in words or "pressure-vessel" in words or "srt-bwrap" in words:
            if not argv.startswith(DIALOG):
                found[pid] = argv or comm
    return found


def dialogs():
    """Give the desktop user's message dialogs of rach2-steam's, as
    {pid: the message}."""
    found = {}
    for pid, uid, exe, _ in processes():
        if uid != UID or not exe.startswith("/usr/bin/python3"):
            continue
        try:
            argv = Path("/proc/%d/cmdline" % pid).read_bytes().split(b"\0")
        except OSError:
            continue
        if len(argv) >= 3 and argv[0].decode() == DIALOG and argv[1] == b"-":
            found[pid] = argv[2].decode(errors="replace")
    return found


def root(*argv):
    """Run `argv` as root and give its output; its failure fails the row."""
    done = subprocess.run(argv, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                          check=False)
    if done.returncode != 0:
        raise Failed("%s: status %d: %s%s" % (" ".join(argv), done.returncode,
                                              done.stdout.strip(), done.stderr.strip()))
    return done.stdout.strip()


def mounted(path):
    """Give the device mounted at `path`, or None."""
    for line in Path("/proc/mounts").read_text().splitlines():
        fields = line.split()
        if len(fields) > 2 and fields[1] == str(path):
            return fields[0]
    return None


def mount_data(disk):
    """Mount `disk` at /data, as the only volume there."""
    if mounted(DATA) is not None:
        root("umount", str(DATA))
    DATA.mkdir(exist_ok=True)
    root("mount", "-t", "ext2", disk, str(DATA))


def tree_bytes(path):
    """Give the bytes of the files under `path`, none when it is missing."""
    total = 0
    for top, _, files in os.walk(path):
        for name in files:
            try:
                total += os.lstat(os.path.join(top, name)).st_size
            except OSError:
                pass
    return total


def record(key, value):
    """Print a fact the case records and does not judge."""
    say("steam: record: %s %s" % (key, value))


def last_words():
    """Give the last lines of Steam's own log that say why it stopped: its
    asserts, fatal errors and exits, at most five."""
    try:
        lines = (STEAM / "logs/console-linux.txt").read_text(errors="replace").splitlines()
    except OSError as e:
        return "no log: %s" % e
    said = [line.strip() for line in lines
            if re.search(r"assert|fatal|exiting|error while loading", line, re.I)]
    return " | ".join(said[-5:]) or "nothing in its log"


class Case:
    """The rows of machine.steam.start, in their order, and what they
    share: the session, Steam's processes seen and the kernel's log."""

    ROWS = ("session", "nodata", "space", "update", "restart", "moved", "faults")

    def __init__(self):
        """Begin with no session and no Steam seen."""
        self.env = None
        self.desk = None
        self.seen = {}
        self.titles = set()
        self.log_mark = len(kernel_log())

    def run(self):
        """Run each row, and give how many did not hold. A row that fails
        leaves the later ones to run on what there is."""
        failures = 0
        for name in self.ROWS:
            try:
                say("steam: result: %s: %s" % (name, getattr(self, name)()))
            except Failed as e:
                failures += 1
                say("steam: failed: %s: %s" % (name, e))
            except Exception:  # pylint: disable=broad-except
                failures += 1
                say("steam: failed: %s: %s" % (name, traceback.format_exc().strip().splitlines()[-1]))
                traceback.print_exc()
            say("steam: done: %s" % name)
        return failures

    # The session and the menu.

    def session(self):
        """The Xfce session serves, as the desktop user."""
        generation = session_start()
        self.env = environment("xfce4-panel")
        self.desk = Desktop(self.env)
        state = current()
        pid = int(state.get("pid", "0") or 0)
        owner = os.stat("/proc/%d" % pid).st_uid
        if owner != UID:
            raise Failed("the compositor, pid %d, runs as uid %d" % (pid, owner))
        return "%s generation %s, compositor %d as uid %d" % (SESSION, generation, pid, owner)

    def settled(self):
        """Give the screen once two captures half a second apart are the
        same."""
        last = self.desk.capture()
        while True:
            pause(0.5)
            now = self.desk.capture()
            if now.rgb == last.rgb:
                return now
            last = now

    def drawn(self):
        """Give the screen once the desktop is drawn: settled, with
        xfdesktop's backdrop in the screen's bottom-right corner, as zoom.py
        waits for it."""
        while True:
            now = self.settled()
            if now.pixel(now.width - 1, now.height - 1) != (0, 0, 0):
                return now

    def launch(self, shot=None):
        """Open the session's menu with its key, type Steam's name and press
        Enter, as zoom.py starts Zoom; save the menu as `shot`, when given."""
        if self.desk is None:
            raise Failed("no session to start Steam in")
        device = keyboard()
        before = self.drawn()
        shown = None
        while shown is None:
            press(device, [KEY_LEFTMETA])
            for _ in range(10):
                now = self.settled()
                try:
                    window_of(before, now)
                except Failed:
                    continue
                shown = now
                break
        press(device, [KEYS[c] for c in "steam"])
        typed = self.settled()
        while typed.rgb == shown.rgb:
            typed = self.settled()
        if shot is not None:
            typed.save(shot)
        press(device, [KEY_ENTER])

    def scan(self):
        """Record Steam's processes and the toplevels, saying each new
        title, and give the processes that run now."""
        now = steam_processes()
        for pid, argv in now.items():
            if pid not in self.seen:
                self.seen[pid] = argv
        for title, app in self.desk.toplevels(0.2):
            if (title, app) not in self.titles:
                self.titles.add((title, app))
                say("steam: seen: toplevel %r of %r at %s" % (title, app, time.strftime("%H:%M:%S")))
        return now

    # The refusals.

    def refused(self, shot, wanted):
        """Start Steam from the menu and wait for rach2-steam's dialog, whose
        message must hold `wanted`; close it with Escape, and require that
        nothing of Steam's ran and no Steam directory was made."""
        if not ENTRY.exists():
            raise Failed("the root has no %s" % ENTRY)
        self.launch(shot + "-menu" if shot == "nodata" else None)
        found = {}
        while not found:
            self.scan()
            found = dialogs()
        pid, message = sorted(found.items())[0]
        while "Steam" not in [t for t, _ in self.desk.toplevels(0.5)]:
            if pid not in dialogs():
                raise Failed("rach2-steam's dialog, pid %d, ended before its window showed" % pid)
        self.settled().save(shot)
        device = keyboard()
        press(device, [KEY_ESC])
        for _ in range(100):
            if pid not in dialogs():
                break
            pause(0.2)
        else:
            os.kill(pid, signal.SIGTERM)
            raise Failed("Escape did not close rach2-steam's dialog, pid %d" % pid)
        ran = steam_processes()
        if ran or any("bin_steam" in argv for argv in self.seen.values()):
            raise Failed("Steam ran: %s" % sorted(set(self.seen.values()) | set(ran.values())))
        if wanted not in message:
            raise Failed("rach2-steam said %r, without %r" % (message, wanted))
        if os.path.lexists(LINK) or os.path.lexists(DOTSTEAM):
            raise Failed("%s or %s was made" % (LINK, DOTSTEAM))
        return message

    def nodata(self):
        """With no data partition at /data, Steam started from the menu
        shows rach2-steam's refusal and runs nothing of Valve's."""
        if mounted(DATA) is not None:
            root("umount", str(DATA))
        message = self.refused("nodata", "not mounted at /data")
        return "refused: %s" % message

    def space(self):
        """With a data partition of less room than rach2-steam's reserve,
        the user's directory made by --prepare, Steam started from the menu
        shows the refusal and runs nothing of Valve's."""
        mount_data(SMALL)
        try:
            made = root("rach2-steam", "--prepare", USER)
            mode = os.stat(LIB)
            if mode.st_uid != UID or mode.st_mode & 0o777 != 0o700:
                raise Failed("--prepare left %s as uid %d, mode %o" % (LIB, mode.st_uid,
                                                                      mode.st_mode & 0o777))
            message = self.refused("space", "MiB free at /data")
        finally:
            root("umount", str(DATA))
        return "%s; refused: %s" % (made, message)

    # The client.

    def signin(self, shot):
        """Wait for Steam's sign-in window, saying each new toplevel and
        process count on the way, and save the screen as `shot`. Steam's
        processes gone for GONE_SCANS scans fail the row with what its log
        says."""
        count = gone = 0
        while True:
            now = self.scan()
            gone = 0 if now else gone + 1
            if gone >= GONE_SCANS:
                self.desk.capture().save("%s-gone" % shot)
                raise Failed("Steam's processes ended before its sign-in window: %s" % last_words())
            if any(title in SIGNIN for title, _ in self.titles if title):
                titles = [t for t, _ in self.desk.toplevels(0.5)]
                if any(t in SIGNIN for t in titles):
                    break
            count += 1
            if count % 150 == 0:
                record("waiting", "%d processes of Steam's, %d bytes under %s, toplevels %s" %
                       (len(now), tree_bytes(STEAM), STEAM,
                        sorted(t for t, _ in self.desk.toplevels(0.2))))
        image = self.settled()
        image.save(shot)
        return image

    def quit(self):
        """Have the client quit with `steam -shutdown`, as the user, and
        wait for every process of Steam's to end."""
        subprocess.Popen(["/usr/bin/steam", "-shutdown"], env=self.env, user=UID, group=UID,
                         extra_groups=os.getgrouplist(USER, UID), cwd=str(HOME),
                         stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL, start_new_session=True)
        count = 0
        while self.scan():
            count += 1
            if count % 150 == 0:
                record("quitting", sorted(steam_processes().values()))
            pause(0.2)

    def facts(self):
        """Record the client's builds, its runtime, the container its client
        and web helper run in, and the sizes."""
        for manifest in sorted((STEAM / "package").glob("steam_client_*.manifest")):
            try:
                found = re.search(r'"version"\s+"(\d+)"', manifest.read_text())
                record("client", "%s %s" % (manifest.stem, found.group(1) if found else "unknown"))
            except OSError as e:
                record("client", "%s unread: %s" % (manifest.stem, e))
        for path in sorted(STEAM.glob("steamrt64/pv-runtime/*/VERSIONS.txt")):
            try:
                lines = path.read_text().splitlines()
                record("runtime", "%s: %s" % (path.parent.name,
                                              [line.split("\t")[0:2] for line in lines[1:4]]))
            except OSError:
                pass
        own = os.readlink("/proc/1/ns/user")
        for name in ("steamrt64/steam", "steamwebhelper"):
            pids = [pid for pid, argv in steam_processes().items() if name in argv.split(" ")[0]]
            inside = 0
            for pid in pids:
                try:
                    inside += os.readlink("/proc/%d/ns/user" % pid) != own
                except OSError:
                    pass
            record("container", "%s: %d processes, %d in a user namespace of their own" %
                   (name, len(pids), inside))
        record("steam-bytes", tree_bytes(STEAM))
        record("root-free", shutil.disk_usage("/").free)
        record("data-free", shutil.disk_usage(DATA).free)

    def update(self):
        """With room on the data partition and the bootstrap unpacked in the
        home, as a start of /usr/bin/steam from a terminal unpacks it first,
        Steam started from the menu has rach2-steam move the directory to
        the data partition and downloads its client there; a start cut short
        once it has downloaded part of the client, and begun again from the
        menu, updates the client and shows the sign-in window."""
        mount_data(ROOMY)
        root("rach2-steam", "--prepare", USER)
        as_user(["mkdir", "-p", str(LINK)], self.env)
        as_user(["tar", "-xJf", BOOTSTRAP, "-C", str(LINK)], self.env)
        home = tree_bytes(LINK)
        self.launch()
        package = STEAM / "package"
        while tree_bytes(package) < CUT_BYTES:
            self.scan()
            if dialogs():
                raise Failed("rach2-steam refused: %s" % sorted(dialogs().values()))
            pause(0.2)
        cut = tree_bytes(package)
        self.desk.capture().save("update-cut")
        for pid in steam_processes():
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass
        while steam_processes():
            pause(0.2)
        if not LINK.is_symlink() or os.readlink(LINK) != str(STEAM):
            raise Failed("%s is not a link to %s" % (LINK, STEAM))
        if not (STEAM / "steam.sh").is_file() or (LIB / ".Steam.moving").exists():
            raise Failed("the bootstrap did not move whole to %s" % STEAM)
        self.launch()
        self.signin("update")
        self.facts()
        return ("%d bytes of the bootstrap moved from the home; cut short at %d bytes of "
                "packages; the sign-in window after the second start" % (home, cut))

    def restart(self):
        """Steam quits with `steam -shutdown` and, started again from the
        menu, shows its sign-in window."""
        self.quit()
        self.launch()
        self.signin("restart")
        return "quit, and the sign-in window again"

    def moved(self):
        """A library moved elsewhere on the data partition, with the home's
        link pointing at it, is moved back to the user's Steam directory by
        the next start from the menu, which then shows the sign-in window."""
        self.quit()
        root("mv", "-T", str(STEAM), str(MOVED))
        os.unlink(LINK)
        os.symlink(str(MOVED), str(LINK))
        os.lchown(str(LINK), UID, UID)
        self.launch()
        self.signin("moved")
        if not LINK.is_symlink() or os.readlink(LINK) != str(STEAM):
            raise Failed("%s is not a link to %s" % (LINK, STEAM))
        if MOVED.exists():
            raise Failed("%s is still there" % MOVED)
        if (STEAM / "ubuntu12_32").stat().st_uid != UID:
            raise Failed("the moved client is not uid %d's" % UID)
        return "%d bytes moved from %s back to %s" % (tree_bytes(STEAM), MOVED, STEAM)

    def faults(self):
        """The kernel logged no fault of a process of Steam's."""
        self.scan()
        text = kernel_log()[self.log_mark:]
        killed = [int(pid) for pid in re.findall(r"vm: fault: killing pid (\d+)", text)]
        mine = sorted(set(pid for pid in killed if pid in self.seen))
        others = re.findall(r"isr: user exception: .*", text)
        if mine or others:
            raise Failed("the kernel logged faults of Steam's pids %s and %d exceptions it "
                         "names no process for: %s" % (mine, len(others), "; ".join(others[:3])))
        return "%d processes of Steam's seen, none in the kernel's fault records" % len(self.seen)


def main():
    """Run the case the arguments name."""
    if sys.argv[1:] != ["start"]:
        sys.exit("usage: steam.py start")
    failures = Case().run()
    say("steam: result: start: %s" % ("pass" if failures == 0 else "fail"))
    sys.exit(0 if failures == 0 else 1)


if __name__ == "__main__":
    main()
