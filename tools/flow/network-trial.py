#!/usr/bin/env python3
"""Publish and judge the installed system's first NetworkManager generation.

Usage: network-trial.py LENOVO MAC-LAN TAILNET-PEER

Use the manager's LAN SSH address (or SSH config alias) and the machine key
named by RACH2_MACHINE_KEY. RACH2_TRIAL_SYSTEM is the store path of the head's
Lenovo system, copied to the machine's store from the testing host. The
machine's configuration.nix and local modules are evaluated against that
system's sources in a private mount namespace; the old system's links stay
in place until activation. With no RACH2_TRIAL_SYSTEM, /etc/nixos must already
name the head's sources. The result is tried through rach2-profile, with the
old generation kept by rach2-generation until the health check passes.

Run after the manager's combined desktop trial has returned to the installed
root. The lock stays held if the owner signs in or the machine cannot be
reached after publication. The peer file stays for the release trial.
"""

import configparser
import ipaddress
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import time


HERE = Path(__file__).resolve().parent
IMPORTER = HERE.parents[1] / "nix/network/nm-import.py"
CARD = "#6752"
# Watch long commands within the SSH session so its loss or an owner login
# stops the whole command, including its descendants in the mount namespace.
GUARD = r'''
import os, signal, subprocess, sys, time
job = subprocess.Popen(sys.argv[1:], start_new_session=True)
def stop(signum, frame):
    os.killpg(job.pid, signal.SIGTERM)
    try:
        job.wait(timeout=5)
    except subprocess.TimeoutExpired:
        os.killpg(job.pid, signal.SIGKILL)
        job.wait()
    sys.exit(125)
for sig in (signal.SIGHUP, signal.SIGINT, signal.SIGTERM):
    signal.signal(sig, stop)
while job.poll() is None:
    sessions = subprocess.run(["loginctl", "list-sessions", "--no-legend", "--no-pager"],
                              capture_output=True, text=True)
    if sessions.returncode or any(len(f) > 1 and f[1].isdigit() and int(f[1]) >= 1000
                                  for f in map(str.split, sessions.stdout.splitlines())):
        stop(None, None)
    time.sleep(2)
sys.exit(job.returncode)
'''

STORE = re.compile(r"/nix/store/[0-9a-z]{32}-[A-Za-z0-9+._?=-]+")

# This runs on the guest, with the importer's source supplied on stdin.
# Its scratch is root-only and never leaves this machine.
PREVIEW = r'''
import configparser, json, os, pathlib, shutil, subprocess, sys, tempfile
with tempfile.TemporaryDirectory(prefix="network-trial-", dir="/run") as work:
    root = pathlib.Path(work)
    importer = root / "import.py"
    importer.write_text(sys.stdin.read())
    state = root / "state"
    connections = root / "connections"
    state.mkdir()
    connections.mkdir()
    record = pathlib.Path("/var/lib/rach2-wifi/networkmanager")
    if record.exists():
        shutil.copyfile(record, state / "networkmanager")
    args = ["python3", "-I", str(importer), str(state), str(root / "certs"),
            str(connections), "/", "/var/lib/rach2-wifi/wlan0.conf"]
    # The old Wi-Fi unit has a read-only mount of the GNU partition, or
    # rach2-gnu has one. If neither does, mount the partition read-only.
    mount = next((line.split()[1] for line in open("/proc/mounts")
                  if line.split()[0] == "/dev/disk0p3"), None)
    own_mount = False
    if mount is None and os.path.exists("/dev/disk0p3"):
        mount = str(root / "gnu")
        os.mkdir(mount)
        subprocess.run(["mount", "-t", "ext4,ext3,ext2", "-o", "ro,nosuid,nodev",
                        "/dev/disk0p3", mount], check=True)
        own_mount = True
    try:
        if mount:
            args.extend([mount, "/etc/wpa_supplicant/wlan0.conf"])
        subprocess.run(args, check=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL)
        profiles = {}
        for file in connections.iterdir():
            profile = configparser.ConfigParser(interpolation=None)
            profile.read(file, encoding="utf-8")
            profiles[profile["connection"]["uuid"]] = profile["connection"]["id"]
        print(json.dumps(profiles))
    finally:
        if own_mount:
            subprocess.run(["umount", mount], check=True)
'''

# Use the head's own NixOS definition for both calls. Only the local copy
# of /etc/nixos in this namespace is changed; the administrator's file and
# the running generation's links are never replaced on disk.
BUILD = r'''
set -eu
umask 077
work=$(mktemp -d /run/network-trial.XXXXXX)
trap 'rm -rf "$work"' EXIT
mkdir "$work/config"
cp -a /etc/nixos/. "$work/config/"
if [ -n "$1" ]; then
    for name in system.nix release.nix rach2; do
        test -e "$1/etc/nixos/$name"
        rm -f "$work/config/$name"
        ln -s "$(readlink -f "$1/etc/nixos/$name")" "$work/config/$name"
    done
fi
mount --bind "$work/config" /etc/nixos
trap 'umount /etc/nixos; rm -rf "$work"' EXIT
cd "$work"
rach2-profile system "$2" >&2
if [ "$2" = build ]; then
    result=$(readlink -f result)
    test -d "$result/etc/systemd/system"
    test -e "$result/etc/systemd/system/NetworkManager.service"
    test -e "$result/etc/systemd/system/rach2-wifi-import.service"
    printf '%s\n' "$result"
else
    cat /etc/rach2/generation.candidate
fi
'''


class TrialError(Exception):
    """A failure whose text is safe for the task's public record."""


def observed(command, data=None, **kwargs):
    """Read a command's result privately, including its diagnostics."""
    return subprocess.run(command, input=data, text=True, capture_output=True,
                          **kwargs)


class Trial:
    """The manager's one generation trial over LAN SSH."""

    def __init__(self, address, lan, peer):
        self.address = address
        self.lan = str(ipaddress.IPv4Address(lan))
        self.peer = peer
        if not re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9.-]*", peer):
            raise TrialError("invalid tailnet peer name")
        self.template = os.environ.get("RACH2_TRIAL_SYSTEM", "")
        if self.template and not STORE.fullmatch(self.template):
            raise TrialError("invalid head generation path")
        self.serial = os.environ.get("RACH2_MACHINE_SERIAL", "S6P2NX0T381638Z")
        if not re.fullmatch(r"[A-Za-z0-9._-]+", self.serial):
            raise TrialError("invalid machine disk serial")
        key = os.environ.get("RACH2_MACHINE_KEY", str(Path.home() / ".ssh/id_ed25519_rach2_lenovo"))
        self.ssh = ["ssh", "-i", key, "-o", "BatchMode=yes", "-o", "ConnectTimeout=5",
                    "-o", "ServerAliveInterval=5", "-o", "ServerAliveCountMax=2",
                    "-o", "IdentitiesOnly=yes", "-o", "LogLevel=ERROR",
                    "-o", "UserKnownHostsFile=/dev/null", "-o", "StrictHostKeyChecking=no",
                    "root@" + address]
        self.env = dict(os.environ, RACH2_MACHINE_ADDRESS=address, RACH2_MACHINE_KEY=key)
        self.env.pop("RACH2_LENOVO_LOCK", None)
        self.locked = self.keep = False

    def raw(self, command, data=None):
        """Return private SSH output, with no diagnostic sent to stdout."""
        return observed([*self.ssh, command], data, timeout=25)

    def ask(self, command, data=None):
        """Run a short command, reporting only its fixed description on failure."""
        result = self.raw(command, data)
        if result.returncode:
            raise TrialError("remote check failed")
        return result.stdout.strip()

    def idle(self):
        """Refuse a new owner session or a machine with another disk."""
        check = self.raw("awk -v serial=" + shlex.quote(self.serial) +
                         " '$1 == \"identity\" && $NF == serial { found=1 } END { exit !found }' /proc/disk && "
                         "loginctl list-sessions --no-legend --no-pager")
        if check.returncode:
            raise TrialError("machine identity or login check failed")
        for line in check.stdout.splitlines():
            fields = line.split()
            if len(fields) > 1 and fields[1].isdigit() and int(fields[1]) >= 1000:
                self.keep = True
                raise TrialError("owner is signed in; lock retained if held")

    def lock(self, action):
        """Use the shared machine lock and suppress its private holder details."""
        result = observed(["sh", str(HERE / "lenovo_lock.sh"), action, CARD],
                          env=self.env, timeout=40)
        if result.returncode:
            raise TrialError("machine lock could not be " + ("taken" if action == "take" else "freed"))
        self.locked = action == "take"

    def guarded_build(self, action):
        """Read the session list repeatedly while the build or publication runs."""
        self.idle()
        # The remote wrapper kills the build's process group on loss of SSH
        # or on a signal. The watchdog here checks for a newly signed-in user.
        command = shlex.join(["python3", "-c", GUARD, "unshare", "-m", "sh", "-c", BUILD,
                              "sh", self.template, action])
        with subprocess.Popen([*self.ssh, command], stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True) as job:
            try:
                while True:
                    try:
                        out, _ = job.communicate(timeout=3)
                        break
                    except subprocess.TimeoutExpired:
                        self.idle()
            except BaseException:
                job.terminate()
                job.wait()
                raise
        if job.returncode or not STORE.fullmatch(out.strip()):
            self.idle()
            if job.returncode == 125:
                self.keep = True
            raise TrialError("rach2-profile system " + action + " failed")
        return out.strip()

    def public_name(self, name):
        """Keep names on one line and omit address-like text and peer values."""
        for value in (self.address, self.lan, self.peer):
            name = name.replace(value, "[redacted]")
        name = re.sub(r"\b(?:\d{1,3}\.){3}\d{1,3}\b|(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}",
                      "[redacted]", name)
        name = re.sub(r"(?<![\w:])(?:[0-9a-fA-F]{0,4}:){2,}[0-9a-fA-F:]*(?![\w:])",
                      "[redacted]", name)
        return json.dumps(name, ensure_ascii=True)

    def run(self):
        self.idle()
        self.lock("take")
        self.idle()
        old = self.ask("cat /etc/rach2/generation")
        if not STORE.fullmatch(old) or self.ask("test ! -e /etc/rach2/generation.candidate && echo clear") != "clear":
            raise TrialError("the installed system already has a candidate")
        boot = self.ask("cat /proc/sys/kernel/random/boot_id")
        route = self.ask("ip -4 route get " + shlex.quote(self.lan))
        match = re.search(r"\bdev (eth0|wlan0)\b", route)
        if not match or " via " in route:
            raise TrialError("LAN peer is not on a physical local network")
        device = match[1]
        name, kind = "Wired", "ethernet"
        if device == "wlan0":
            name = self.ask("wpa_cli -p /run/wpa_supplicant -i wlan0 status | sed -n 's/^ssid=//p'")
            kind = "wifi"
            if not name:
                raise TrialError("old Wi-Fi connection has no name")
        print("before: NAME DEVICE TYPE", flush=True)
        print(self.public_name(name), device, kind, flush=True)
        self.idle()
        profiles = json.loads(self.ask("python3 -c " + shlex.quote(PREVIEW), IMPORTER.read_text()))
        print(f"before: {len(profiles)} saved networks to import", flush=True)
        for name in sorted(profiles.values()):
            print(self.public_name(name), flush=True)
        print("building generation", flush=True)
        candidate = self.guarded_build("build")
        if candidate == old:
            raise TrialError("the build returned the running generation")
        self.idle()
        self.ask("set -eu; umask 077; install -d -m 0700 /var/lib/rach2-network-trial; "
                 "cd /var/lib/rach2-network-trial; chmod 0700 .; "
                 "tmp=$(mktemp .peers.XXXXXX); trap 'rm -f \"$tmp\"' EXIT; "
                 "cat > \"$tmp\"; chmod 0600 \"$tmp\"; mv -fT \"$tmp\" peers; sync peers .",
                 self.lan + " " + self.peer + "\n")
        self.keep = True
        if self.guarded_build("boot") != candidate:
            raise TrialError("publication selected a different generation")
        self.idle()
        try:
            self.raw("systemctl reboot")
        except subprocess.TimeoutExpired:
            pass
        print("waiting for generation verdict", flush=True)
        deadline = time.monotonic() + 600
        dimmed = None
        while time.monotonic() < deadline:
            time.sleep(3)
            try:
                result = self.raw("cat /proc/sys/kernel/random/boot_id")
            except subprocess.TimeoutExpired:
                continue
            if result.returncode or result.stdout.strip() == boot:
                continue
            self.idle()
            if dimmed != result.stdout.strip():
                warning = self.ask("if test -w /sys/class/backlight/intel_backlight/brightness; then "
                                   "(mixer vol 1 || /data/nixos/mixer vol 1) >/dev/null 2>&1 || "
                                   "echo 'volume could not be set'; "
                                   "echo 1 > /sys/class/backlight/intel_backlight/brightness || "
                                   "echo 'backlight could not be set'; fi")
                if warning:
                    print(warning, flush=True)
                dimmed = result.stdout.strip()
            status = self.ask("rach2-generation status")
            running = self.ask("readlink -f /run/current-system")
            if running == candidate and f"running: {candidate}" in status and "candidate: none" in status:
                break
            if running == old and f"failed {candidate} " in status and "candidate: none" in status:
                print(status, flush=True)
                print("extra_network: candidate did not pass its checks", flush=True)
                self.keep = False
                raise TrialError("trial generation failed and returned to the old generation")
        else:
            raise TrialError("no adoption verdict after reboot")
        print(status, flush=True)
        verdict = self.ask("journalctl -b -u rach2-health -o cat --no-pager | "
                           "grep -Fx 'rach2-health: extra_network: ok'")
        print(verdict, flush=True)
        self.idle()
        active = self.ask("LC_ALL=C nmcli -t -e no -f NAME,DEVICE,STATE connection show --active")
        print("after: NAME DEVICE STATE", flush=True)
        same = False
        for line in active.splitlines():
            parts = line.rsplit(":", 2)
            if len(parts) == 3 and parts[1] in ("eth0", "wlan0"):
                print(self.public_name(parts[0]), parts[1], parts[2], flush=True)
                same |= parts[1] == device and parts[2] == "activated"
        print("same device: " + ("yes" if same else "no"), flush=True)
        print("after: imported profiles", flush=True)
        missing = False
        for uuid in sorted(profiles):
            if not re.fullmatch(r"[0-9a-f-]{36}", uuid):
                raise TrialError("invalid profile identifier")
            result = self.raw("nmcli -e no -g connection.id connection show uuid " + uuid)
            if result.returncode:
                missing = True
            else:
                print(self.public_name(result.stdout.strip()), flush=True)
        self.keep = False
        if not same or missing:
            raise TrialError("connection device changed or an imported profile is missing")

    def close(self):
        """Free the lock only when the machine is reachable and settled."""
        if self.locked and not self.keep:
            self.idle()
            self.lock("free")


def main():
    """Print a single publishable verdict on every normal exit path."""
    if len(sys.argv) != 4:
        print("usage: network-trial.py LENOVO MAC-LAN TAILNET-PEER", file=sys.stderr)
        return 2
    trial = None
    error = None
    try:
        trial = Trial(*sys.argv[1:])
        trial.run()
    except TrialError as exc:
        error = str(exc)
    except (ValueError, OSError, subprocess.SubprocessError, KeyboardInterrupt):
        error = "trial interrupted or a private command failed"
    finally:
        if trial:
            try:
                trial.close()
            except (TrialError, OSError, subprocess.SubprocessError):
                error = "machine lock retained; manager must check the machine"
    print("network-trial: " + ("PASS" if error is None else "FAIL: " + error), flush=True)
    return int(error is not None)


if __name__ == "__main__":
    sys.exit(main())
