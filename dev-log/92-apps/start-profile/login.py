#!/usr/bin/env python3
"""login.py: what the reading ahead does to a login, to a program started while
it reads, and to one that runs when memory is short.

Usage: login.py [-r ROUNDS] [-w] click|beside PROGRAM
       login.py memory PROGRAM
       login.py trace PROGRAM READER...
       login.py [-r ROUNDS] pair PROGRAM READER

PROGRAM is firefox, chromium or steam. The system must have the service rach2-read-ahead. A login is a session of the
account startbench through PAM, with the account's own manager, the desktop of
the installed system and its autostart entries, on a headless output, so the
panel shows nothing. A login without the reading has the service's autostart
entry hidden, and each has the network applet's, whose dialog for a password
would lie over the window. Each login follows a logout and drop.py.

`click` logs in with the reading and without it, in turn, and starts the
program one second after the desktop's own mark that its panel has loaded. It
prints the seconds from the login to that mark and to the drawn desktop, the
first picture of which nine tenths are those of the last before the start, and
the reader's lines up to the program's end, on the clock of the start's own.
`beside` does the same with the start one second after the reader began, which
is some seconds after the desktop is there, and without the reading as long
after the login as the last time with it. The rounds begin with the reading,
or without it by -w, and each next one has the two ways the other way round.
`memory` has the program run and starts the service with 3 GiB of memory free,
with 1 GiB, and with all of it free but for a process that takes it down to
1 GiB one second later. It prints what the disk read, and before and after it
its resident and swapped memory and the kernel's counts of pages taken
back, read again and swapped.

`trace` holds the service back and runs each READER, a build of
nix/read-ahead/read-ahead.c, by hand as the service does, on its lists, with
RACH2_READ_AHEAD_TRACE=1: once alone and once with the program started one
second after it. Nothing looks at a reader before its end. Its lines go to
/dev/shm and from there to out/READER-alone.trace and READER-beside.trace.
`pair` does the second of these, and the same start with no reader, by turns.

The records of the starts are out/PROGRAM-login-read1.json and so on. Runs as
root on Rach2, and ends every session of the account when it ends or is
stopped by SIGTERM.
"""

import argparse
import glob
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time

import start
import zoom

UNIT = "rach2-read-ahead.service"
BIN = "/run/current-system/sw/bin/"  # a session finds the GNU root's programs first
RUNTIME = "/run/user/%d" % start.UID
STARTS = {"firefox": ["-n", "-t", "Firefox", "-k", "-x"],
          "chromium": ["-n", "-t", "chromium$", "-k", "-x"],
          "steam": ["-w", "600", "-s", "8", "-t", "Sign in", "-k", "-x"]}
HIDDEN = "[Desktop Entry]\nType=Application\nName=Held back\nHidden=true\n"


def sh(*words):
    """Run a command and give what it printed."""
    return subprocess.run(words, capture_output=True, text=True, check=False).stdout


def lists():
    """The lists that the service reads."""
    for top in ("/etc/systemd/user/", "/run/systemd/user/"):
        found = re.search(r"^ExecStart=(.*)$", start.text(top + UNIT), re.M)
        if found:
            return found.group(1).split()[1:]
    sys.exit("login: this system has no " + UNIT)


def reading():
    """Whether the reader runs, by its cgroup: a pgrep twice a second keeps a
    processor busy enough that the reader rests until its time is up."""
    return any(start.text(p).strip() for p in glob.glob(
        "/sys/fs/cgroup/user.slice/user-%d.slice/user@%d.service/app.slice/%s/cgroup.procs" % (start.UID, start.UID, UNIT)))


def logout():
    """End the account's sessions, its manager and every process of it."""
    for kill in glob.glob(start.GROUP + "*/cgroup.kill"):
        with open(kill, "w", encoding="ascii") as f:
            f.write("1")
    sh("systemctl", "stop", "start-login.service")
    sh("loginctl", "terminate-user", start.USER)
    end = time.monotonic() + 30
    while sh("pgrep", "-u", start.USER) or os.path.isdir(RUNTIME):
        if time.monotonic() > end:
            sys.exit("login: the account does not end: " + sh("ps", "-u", start.USER, "-o", "pid,args"))
        time.sleep(0.2)
    sh("sh", start.HERE + "/desk.sh", "down")


def alone():
    """End the run when a person has signed in."""
    for line in sh("loginctl", "list-sessions", "--no-legend").splitlines():
        w = line.split()
        if int(w[1]) >= 1000 and w[2] != start.USER:
            sys.exit("login: somebody signed in")


def login(read):
    """Log in anew, with the reading or without it; returns when the login
    began, one second after the panel has loaded, and prints what it took."""
    logout()
    alone()
    entries = start.HOME + "/.config/autostart/"
    sh("runuser", "-u", start.USER, "--", "mkdir", "-p", entries)
    for name, hide in (("xfce4-power-manager", True), ("nm-applet", True), ("rach2-read-ahead", not read)):
        if hide:
            with open(entries + name + ".desktop", "w", encoding="ascii") as f:
                f.write(HIDDEN)
        elif os.path.exists(entries + name + ".desktop"):
            os.remove(entries + name + ".desktop")
    print(sh(sys.executable, "-B", start.HERE + "/drop.py", *lists()).strip())
    time.sleep(2)
    line = re.search(r"^ExecStart=(.*)$", start.text("/etc/systemd/system/desktop-session@.service"), re.M).group(1)
    launcher = re.search(r"exec (\S+rach2-xfce)", line).group(1)
    env = {"XDG_SESSION_TYPE": "wayland", "XDG_SESSION_CLASS": "user", "XDG_SESSION_DESKTOP": "xfce", "XDG_CURRENT_DESKTOP": "XFCE",
           "WLR_BACKENDS": "headless", "WLR_HEADLESS_OUTPUTS": "1"}
    env.update({"WLR_RENDERER": "pixman"} if os.environ.get("START_SOFTWARE") else {"WLR_RENDER_DRM_DEVICE": "/dev/dri/renderD128"})
    t0 = time.monotonic()
    subprocess.run(["systemd-run", "-q", "--collect", "--unit=start-login", "-p", "User=" + start.USER, "-p", "PAMName=desktop-session",
                    "-p", "WorkingDirectory=~"] + ["--setenv=%s=%s" % e for e in env.items()] +
                   [BIN + "bash", "-lc", "exec " + launcher], check=True)
    desk, frames, mark = None, [], None
    zoom.Image.of_shm, whole = lambda _f, _w, _h, stride, data, _i: start.Grid(stride, data), zoom.Image.of_shm
    while mark is None or time.monotonic() < mark + 1:
        if time.monotonic() > t0 + 60:
            sys.exit("login: no desktop after 60 s: " + sh("journalctl", "-u", "start-login", "-n", "20", "-o", "cat"))
        try:
            desk = desk or zoom.Desktop({"XDG_RUNTIME_DIR": RUNTIME, "WAYLAND_DISPLAY": "wayland-0"})
            now = time.monotonic()
            frames.append((now - t0, desk.capture().cells))
        except Exception:  # pylint: disable=broad-exception-caught  # the compositor is not up yet
            desk = None
        if mark is None and glob.glob(RUNTIME + "/rach2-shown.*"):
            mark = time.monotonic()
        time.sleep(0.05)
    zoom.Image.of_shm = whole
    last = frames[-1][1]
    drawn = next(t for t, c in frames if len(c) == len(last) and sum(x == y for x, y in zip(c, last)) >= 0.9 * len(c))
    print("login: %s: panel after %.2f s, drawn after %.2f s, %s" %
          ("read" if read else "held", mark - t0, drawn, "it reads" if reading() else "no reader"))
    ready()
    return t0


def ready():
    """Make what start.py wants: the session's environment, the cgroups, the
    namespace without a network, and an open keyring."""
    os.makedirs(start.GROUP + "run", exist_ok=True)
    os.makedirs(start.GROUP + "desk", exist_ok=True)
    os.makedirs(start.RUN, exist_ok=True)
    pid = sh("pgrep", "-o", "-u", start.USER, "xfce4-panel").strip()
    with open("/proc/%s/environ" % pid, "rb") as f, open(start.RUN + "/env", "wb") as to:
        to.write(f.read())
    env = dict(x.split("=", 1) for x in start.text(start.RUN + "/env").split("\0") if "=" in x)
    subprocess.run(["runuser", "-u", start.USER, "--", "gnome-keyring-daemon", "--unlock", "--components=secrets"], input=b"start6858",
                   env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
    subprocess.Popen(["unshare", "-n", "sh", "-c", "echo 0 > %sdesk/cgroup.procs; ip link set lo up; echo $$ > %s/net; exec sleep infinity"
                      % (start.GROUP, start.RUN)], start_new_session=True)
    while not start.text(start.RUN + "/net").strip():
        time.sleep(0.02)


def lines(since):
    """The reader's lines in the journal from a time on, by the clock."""
    sh("journalctl", "--sync")
    for line in sh("journalctl", "-b", "-q", "-o", "short-monotonic", "-t", "rach2-read-ahead").splitlines():
        at = float(re.match(r"\[\s*([\d.]+)\]", line).group(1))
        if at >= since:
            print("  %.2f %s" % (at, line.split("]: ", 1)[-1]))


def click(program, rounds, beside, without):
    """Start the program one second after the desktop is there, or after the
    reader began."""
    after = 11.4  # as measured on the Lenovo
    for i in range(1, rounds + 1):
        for read in (False, True) if i % 2 == without else (True, False):
            began = login(read)
            if beside and read:
                while not reading() and time.monotonic() < began + 60:
                    time.sleep(0.05)
                after = time.monotonic() + 1 - began
            if beside:
                time.sleep(max(0, began + after - time.monotonic()))
            tag = "%s-%s-%s%d" % (program, "beside" if beside else "login", "read" if read else "held", i)
            print(sh(sys.executable, "-B", start.HERE + "/start.py", *STARTS[program], tag, BIN + program).strip())
            with open(start.OUT + tag + ".json", encoding="ascii") as f:
                print("login: began at %.2f, the start %.2f s later" % (began, json.load(f)["uptime"] - began))
            lines(began)
            sys.stdout.flush()


def state():
    """The program's memory in MiB and the kernel's counts of pages."""
    out = {"resident MiB": 0, "swapped MiB": 0}
    for pid in start.members("run"):
        for name, key in (("RssAnon", "resident MiB"), ("RssFile", "resident MiB"), ("RssShmem", "resident MiB"), ("VmSwap", "swapped MiB")):
            found = re.search(r"^%s:\s+(\d+)" % name, start.text("/proc/%d/status" % pid), re.M)
            out[key] += int(found.group(1)) / 1024 if found else 0
    for line in start.text("/proc/vmstat").splitlines():
        name, n = line.split()
        for sort in ("pgsteal", "workingset_refault", "pswpin", "pswpout", "oom_kill"):
            if name.startswith(sort):
                out[sort] = out.get(sort, 0) + int(n)
    out["free MiB"] = int(re.search(r"^MemFree:\s+(\d+)", start.text("/proc/meminfo"), re.M).group(1)) / 1024
    out["disk read MiB"] = sum(int(w[5]) for w in map(str.split, start.text("/proc/diskstats").splitlines())
                               if re.fullmatch(r"disk\d+", w[2])) / 2048
    return out


HOLD = """
import re, signal, sys
def free():
    return int(re.search(r"MemFree:\\s+(\\d+)", open("/proc/meminfo").read()).group(1)) // 1024
held = []
while free() > int(sys.argv[1]):
    held.append(bytearray(b"x") * (32 << 20))
print("held", flush=True)
signal.pause()
"""


def memory(program):
    """Start the service beside the program with little memory free."""
    for free, sudden in ((3072, False), (1024, False), (1024, True)):
        login(False)
        env = dict(x.split("=", 1) for x in start.text(start.RUN + "/env").split("\0") if "=" in x)
        start.launch(argparse.Namespace(n=program != "steam", tag=program + "-login-memory", command=BIN + program), env)
        time.sleep(10)
        holder = None
        try:
            if not sudden:
                holder = subprocess.Popen([sys.executable, "-c", HOLD, str(free)], stdout=subprocess.PIPE)
                holder.stdout.readline()
                time.sleep(2)
            before, since = state(), time.monotonic()
            sh("systemctl", "--user", "-M", start.USER + "@", "start", UNIT)
            if sudden:
                time.sleep(1)
                holder = subprocess.Popen([sys.executable, "-c", HOLD, str(free)], stdout=subprocess.PIPE)
            while reading() and time.monotonic() < since + 130:
                time.sleep(0.1)
            took = time.monotonic() - since
            if sudden:
                holder.stdout.readline()
            time.sleep(2)
            after = state()
        finally:
            if holder:
                holder.kill()
                holder.wait()
        print("memory: %s MiB free%s: the reader ended after %.1f s" % (free, ", taken while it reads" if sudden else "", took))
        for key, was in before.items():
            print("  %-20s %8.0f %8.0f" % (key, was, after.get(key, 0)))
        lines(since)
        sys.stdout.flush()


def by_hand(program, reader, tag, beside):
    """Log in without the service, run a reader by hand, or none, as the
    service does, and with `beside` the program one second later."""
    began, p = login(False), None
    try:
        with open("/dev/shm/reader-6858.log", "wb") as log:
            if reader:
                shutil.copy(reader, "/dev/shm/reader-6858")
                p = subprocess.Popen(["setpriv", "--reuid=" + start.USER, "--regid=users", "--init-groups", "chrt", "-i", "0",
                                      "ionice", "-c", "3", "/dev/shm/reader-6858"] + lists(), stdin=subprocess.DEVNULL, stdout=log,
                                     stderr=log, env=dict(os.environ, RACH2_READ_AHEAD_TRACE="1", RACH2_READ_AHEAD_LOCK="1"))
        print("login: %s: %s %.2f s after the login" % (tag, "the reader begins" if reader else "no reader", time.monotonic() - began))
        if beside:
            time.sleep(1)
            print(sh(sys.executable, "-B", start.HERE + "/start.py", *STARTS[program], "%s-%s" % (program, tag), BIN + program).strip())
        if p:
            p.wait()
    finally:
        if p:
            p.kill()
        shutil.copy("/dev/shm/reader-6858.log", start.OUT + tag + ".trace")
        for left in glob.glob("/dev/shm/reader-6858*"):
            os.remove(left)
    for line in start.text(start.OUT + tag + ".trace").splitlines():
        if "gave way" in line or "stopped" in line:
            print("  " + line)
    sys.stdout.flush()


def trace(program, readers):
    """Run each reader by hand, alone and beside the program's start."""
    for reader in readers:
        for beside in (False, True):
            by_hand(program, reader, "%s-%s" % (os.path.basename(reader), "beside" if beside else "alone"), beside)


def pair(program, reader, rounds):
    """Start the program beside the reader and without one, by turns, each
    next round the other way round."""
    for i in range(1, rounds + 1):
        for way in ("with", "without") if i % 2 else ("without", "with"):
            by_hand(program, reader if way == "with" else None, "%s%d" % (way, i), True)


def main():
    """Do what the arguments name, and leave no session behind."""
    ap = argparse.ArgumentParser()
    ap.add_argument("-r", type=int, default=3)
    ap.add_argument("-w", action="store_true")
    ap.add_argument("what", choices=("click", "beside", "memory", "trace", "pair"))
    ap.add_argument("program", choices=sorted(STARTS))
    ap.add_argument("reader", nargs="*")
    a = ap.parse_args()
    lists()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
    try:
        if a.what == "trace":
            trace(a.program, a.reader)
        elif a.what == "pair":
            pair(a.program, a.reader[0], a.r)
        elif a.what == "memory":
            memory(a.program)
        else:
            click(a.program, a.r, a.what == "beside", a.w)
    finally:
        logout()


if __name__ == "__main__":
    sys.dont_write_bytecode = True
    main()
