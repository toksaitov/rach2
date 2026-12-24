#!/usr/bin/env python3
"""install.py: time one installation of Steam's update from the packages that
the client keeps, on desk.sh's desktop, with no network and no account.

Usage: install.py TAG

Steam's updater installs whatever its package/*.installed does not list. This
takes that list away, serves package/ over HTTP on the loopback of desk.sh's
network namespace, which has nothing else, and starts Steam there with
-overridepackageurl. The counts run from the updater's log line `Extracting
package` to `Update complete`, and out/TAG.json is a record as start.py's,
whose window is the end of the extraction and whose drawn window the end of
the installation. Then Steam is ended. The list is written again by the
updater, and put back when the installation did not end.

Runs as root on Rach2, whose profile it reads, after a first start of Steam.
"""

import json
import os
import re
import shutil
import subprocess
import sys
import time

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import start as s  # noqa: E402  pylint: disable=wrong-import-position

STEAM = s.HOME + "/.local/share/Steam/"
PACKAGE = STEAM + "package/"
LOG = STEAM + "logs/bootstrap_log.txt"
PORT = 8099
PATIENCE = 1200


def await_line(want, start, end):
    """The time and the counts when a line of the log after its byte `start`
    first holds `want`; None when that has not come by `end`."""
    while time.monotonic() < end:
        with open(LOG, "rb") as f:
            f.seek(start)
            if want in f.read():
                return time.monotonic(), s.counters(True)
        time.sleep(0.05)
    return None


def main(tag):
    """Install the update once and write its record."""
    lists = [n[:-len(".installed")] for n in os.listdir(PACKAGE) if re.fullmatch(r"steam_client_steamrt64\.installed", n)]
    if not lists:
        print("install: no installed client in " + PACKAGE, file=sys.stderr)
        return 1
    web = s.HOME + "/start6858-web"
    shutil.rmtree(web, ignore_errors=True)
    os.mkdir(web)
    for name in os.listdir(PACKAGE):
        os.link(PACKAGE + name, web + "/" + name)
    shutil.copy(PACKAGE + lists[0] + ".manifest", web + "/" + lists[0])
    kept = web + "/" + lists[0] + ".installed"
    os.remove(PACKAGE + lists[0] + ".installed")
    server = subprocess.Popen(["nsenter", "--net=/proc/%s/ns/net" % s.text(s.RUN + "/net").strip(), sys.executable, "-I",
                               "-m", "http.server", "--bind", "127.0.0.1", "--directory", web, str(PORT)],
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    sampler = None
    try:
        time.sleep(1)
        with open(s.OUT + tag + ".waits", "w", encoding="ascii") as f:
            sampler = subprocess.Popen([s.HERE + "/waits", s.GROUP + "run"], stdin=subprocess.PIPE, stdout=f)
        for name, word in (("profile", "kernel"), ("long", "0")):
            if os.path.exists(s.BKL + name):
                with open(s.BKL + name, "w", encoding="ascii") as f:
                    f.write(word)
        a = type("Arguments", (), {"n": True, "tag": tag,
                                   "command": "steam -overridepackageurl http://127.0.0.1:%d" % PORT})
        env = dict(x.split("=", 1) for x in s.text(s.RUN + "/env").split("\0") if "=" in x)
        begin, end = os.path.getsize(LOG), time.monotonic() + PATIENCE
        p = s.launch(a, env)
        marks = [await_line(want, begin, end) for want in (b"Extracting package", b"Installing update", b"Update complete")]
        processes = s.program()
        with open(s.GROUP + "run/cgroup.kill", "w", encoding="ascii") as f:
            f.write("1")
        p.wait()
    finally:
        server.kill()
        if sampler:
            sampler.stdin.close()
            sampler.wait()
        if not os.path.exists(PACKAGE + lists[0] + ".installed"):
            shutil.copy2(kept, PACKAGE)
            shutil.chown(PACKAGE + lists[0] + ".installed", s.UID, s.GID)
        shutil.rmtree(web)
    if None in marks:
        print("install: %s: the updater did not finish; its log is %s" % (tag, LOG), file=sys.stderr)
        return 1
    (t0, c0), (t1, _), (t2, c2) = marks
    old, new = s.causes(c0.pop("profile")), c2.pop("profile")
    c0.pop("long")
    r = {"tag": tag, "command": a.command, "kernel": s.text("/proc/version").strip(), "uptime": t0, "shut": True,
         "window": round(t1 - t0, 3), "drawn": round(t2 - t0, 3), "pictures": [], "tops": [],
         "long": s.longest(c2.pop("long")), "counts": s.less(c0, c2), "profile": s.less(old, s.causes(new)),
         "lost": int((re.findall(r"^lost (\d+)", new, re.M) or [0])[0]), "processes": processes}
    path = s.OUT + tag + ".waits"
    before, after = s.waits(path, t0), s.waits(path, t2)
    r["waits"] = {"all": s.less(before["all"], after["all"]), "disk": after["disk"] - before["disk"], "mains": {}}
    os.remove(path)
    with open(s.OUT + tag + ".json", "w", encoding="ascii") as f:
        json.dump(r, f)
    print("install: %s: unpacked in %.1f s, installed at %.1f s" % (tag, r["window"], r["drawn"]))
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    sys.exit(main(sys.argv[1]))
