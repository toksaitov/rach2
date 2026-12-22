#!/usr/bin/env python3
"""prove.py: take the machine of disk.py to a new LENOVO system and back.

Usage: python3 -I dev-log/92-apps/release-system/prove.py DIR OLD NEW PROBE

DIR/installed.disk is disk.py's and PROBE lockcheck.py's. The machine runs in
QEMU on an overlay of the disk in DIR/desk, which is made anew, and starts
through the disk's GRUB. Its steps are the ones the LENOVO gets, step.sh and
lockcheck.py beside this file:

  give      imports the paths of NEW that OLD lacks, checks and publishes them;
  trial     restarts; NEW must pass its checks as the candidate and be kept;
  network   finds the wired card under NetworkManager, fetches a page from this
            host, and again after a disconnection and a connection;
  login     logs an account in at the machine's own login window;
  lock      runs lockcheck.py;
  back      goes back to OLD, which must be healthy.

The pictures and the console are in DIR/desk. Status 0 when all passed.
"""

import http.server
import os
from pathlib import Path
import shutil
import subprocess
import sys
import threading
import time

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[2]
DRIVER = ROOT / "tests/system/installed-desktop/run.sh"
NAME, PASSWORD = "seat", "Seat-window-1"
BEGIN = time.monotonic()


def say(what):
    """Print a line with the seconds since the start."""
    print("prove: %3d s: %s" % (time.monotonic() - BEGIN, what), flush=True)


class Machine:
    """The machine in QEMU, driven by run.sh and over SSH."""

    def __init__(self, top, probe):
        self.state = top / "desk"
        self.probe = probe
        self.env = dict(os.environ, RACH2_DESKTOP=str(self.state), RACH2_DESKTOP_MEMORY="8G",
                        RACH2_DESKTOP_INSTALLED=str(top / "installed.disk"))
        self.ssh = []

    def driver(self, *args):
        """Run a command of run.sh."""
        subprocess.run(["sh", DRIVER, *args], env=self.env, stdin=subprocess.DEVNULL, check=True)

    def start(self):
        """Switch the machine on and wait for its SSH."""
        self.driver("start")
        self.ssh = ["-i", str(self.state / "key"), "-p",
                    (self.state / "port").read_text().strip(), "root@127.0.0.1"]

    def run(self, command, data=None, check=True):
        """Run a command as root; returns what it printed."""
        done = subprocess.run(
            ["ssh", "-F", "none", "-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=no", "-o",
             "UserKnownHostsFile=/dev/null", "-o", "LogLevel=ERROR", "-o", "ConnectTimeout=5",
             *self.ssh, command], input=data, capture_output=True, check=False)
        if check and done.returncode:
            raise RuntimeError("'%s' ended with %d: %s" % (
                command[:80], done.returncode, (done.stdout + done.stderr).decode()[-1500:]))
        return done.stdout.decode().strip()

    def step(self, *args):
        """Run a verb of step.sh and print what it says."""
        said = self.run("sh -s " + " ".join(args), (HERE / "step.sh").read_bytes())
        print("\n".join("    " + line for line in said.split("\n")), flush=True)

    def restart(self):
        """Restart the system and wait for the next boot's SSH."""
        read = "cat /proc/sys/kernel/random/boot_id"
        boot = self.run(read)
        self.run("systemctl reboot", check=False)
        while self.run(read, check=False) in ("", boot):
            time.sleep(1)

    def lockcheck(self):
        """Run lockcheck.py on the machine."""
        subprocess.run([sys.executable, "-I", HERE / "lockcheck.py", self.state / "lock",
                        self.probe, *self.ssh], check=True)


def give(m, old, new):
    """Copy what NEW needs beside OLD, check it and publish it."""
    def closure(path):
        return subprocess.check_output(["nix-store", "-qR", path], text=True).split()

    have = set(closure(old))
    paths = [p for p in closure(new) if p not in have]
    kib = subprocess.check_output(["du", "-skc", *paths], text=True).split()[-2]
    inodes = subprocess.check_output(["find", *paths, "-printf", "x"], text=True).count("x")
    m.step("before", old, new, kib, str(inodes))
    out = subprocess.run(["nix-store", "--export", *paths], capture_output=True, check=True).stdout
    say("give: %d paths in %d bytes" % (len(paths), len(out)))
    m.run("nix-store --import > /dev/null", out)
    m.step("whole", new, *paths)
    m.step("publish", old, new)


def network(m):
    """The wired card under NetworkManager."""
    class Page(http.server.BaseHTTPRequestHandler):
        """Answers every request with one line."""

        def do_GET(self):  # pylint: disable=invalid-name
            """Send the page."""
            self.send_response(200)
            self.end_headers()
            self.wfile.write(b"from the host\n")

        def log_message(self, *_):  # pylint: disable=arguments-differ
            """Keep the requests off the output."""

    page = http.server.HTTPServer(("127.0.0.1", 0), Page)
    threading.Thread(target=page.serve_forever, daemon=True).start()
    fetch = f"curl -sS --max-time 20 http://10.0.2.2:{page.server_address[1]}/"

    def works():
        if "eth0:connected" not in m.run("nmcli -t -f DEVICE,STATE device").split("\n"):
            raise RuntimeError("NetworkManager has eth0 not connected")
        if m.run(fetch) != "from the host":
            raise RuntimeError("no page from the host")

    works()
    say("network: " + m.run("""nmcli -t -f DEVICE,TYPE,STATE,CONNECTION device
        nmcli -g IP4.ADDRESS,IP4.GATEWAY,IP4.DNS device show eth0
        systemctl is-active NetworkManager""").replace("\n", "; "))
    # The connection goes, and SSH with it, so the machine does both alone.
    m.run("""systemd-run --quiet --wait --collect sh -c '
        n=/run/current-system/sw/bin/nmcli
        $n device disconnect eth0; $n -t -f DEVICE,STATE device > /run/between
        $n device connect eth0'""", check=False)
    say("network: between: " + m.run("grep eth0 /run/between"))
    works()
    say("network: a page came before and after NetworkManager left the network and joined it")
    page.shutdown()


def login(m):
    """An account that useradd made logs in at the machine's window."""
    m.run(f"useradd -m {NAME} && echo {NAME}:{PASSWORD} | chpasswd")
    m.driver("login", NAME, PASSWORD)
    time.sleep(5)
    m.driver("shot", str(m.state / "login.png"))
    say("login: " + m.run("loginctl list-sessions --no-legend | "
                          f"awk '$3 == \"{NAME}\" {{ print $3, $4, $6 }}'").replace("\n", "; "))
    m.run(f"""loginctl terminate-user {NAME}
        while pgrep -u {NAME} > /dev/null; do sleep 0.5; done
        until systemctl is-active -q desktop-greeter; do sleep 0.5; done
        userdel -r {NAME} 2> /dev/null; ! id {NAME} 2> /dev/null""")


def main(args):
    """Run the steps on the disk that `args` name; returns the status."""
    if len(args) != 4:
        print("usage: prove.py DIR OLD NEW PROBE", file=sys.stderr)
        return 2
    top, old, new = Path(args[0]).resolve(), args[1], args[2]
    m = Machine(top, Path(args[3]).resolve())
    shutil.rmtree(m.state, ignore_errors=True)
    m.state.mkdir()
    status = 1
    try:
        m.start()
        say("the old system runs")
        give(m, old, new)
        m.restart()
        m.step("judge", new, old)
        say("trial: the new system passed and was kept; its line has "
            + m.run("tr ' ' '\\n' < /proc/cmdline | grep -E 'rach2.(slot|generation)' | "
                    "tr '\\n' ' '"))
        network(m)
        login(m)
        m.lockcheck()
        m.step("back", old, new)
        m.restart()
        m.step("judge", old, new)
        say("back: the old system runs again")
        say("pass")
        status = 0
    except (OSError, RuntimeError, subprocess.CalledProcessError) as why:
        print(f"prove: fail: {why}", file=sys.stderr)
        if m.ssh:
            (m.state / "journal").write_text(
                m.run("journalctl -b --no-pager -o short-monotonic", check=False))
    finally:
        m.driver("stop")
    return status


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
