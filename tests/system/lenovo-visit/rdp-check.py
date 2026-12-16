#!/usr/bin/env python3
"""Check the private Xfce desktop of the trial that is already booted.

Usage: rdp-check.py RDP-PROBE QEMU-STATE
       rdp-check.py RDP-PROBE here ENCODER

The first form connects to the rehearsal's guest in QEMU. The second runs on
the Lenovo itself, as root, and requires the pictures to be coded by ENCODER,
the name the server logs, with the GPU's video engine retiring requests while
the picture is still and while it moves.
"""

from pathlib import Path
import sys
import time


sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "rdp/clients"))
from check import USER, Guest, refused, xfce  # noqa: E402


class Trial(Guest):
    """Use the visit's running guest and leave its reboot to the rehearsal."""

    def driver(self, *args):
        """Use the existing boot, and run the driver's other commands as usual."""
        if args != ("start",):
            super().driver(*args)


class Here(Guest):
    """The machine this runs on, whose listener needs no forward."""

    def driver(self, *args):
        """Nothing to start; SSH is checked from another machine meanwhile."""

    def start(self):
        """Read the fixture's credentials where the listener put them."""
        self.state.mkdir(exist_ok=True)
        self.ssh = ["/bin/sh", "-c"]
        self.port = 3389
        self.command("systemctl is-active rdpd desktop-greeter")
        self.password = self.command("cat /run/rdp-fixture/password")
        self.fingerprint = self.command("cat /run/rdp-fixture/fingerprint").split("=", 1)[1]
        self.install_as()


def retired():
    """Return the requests that the GPU's video engine has retired."""
    for path in sorted(Path("/sys/kernel/debug/dri").glob("*/i915_engine_info")):
        engine = None
        for line in path.read_text().splitlines():
            if line and not line[0].isspace():
                engine = line.split()[0]
            elif engine == "vcs0" and "retired:" in line:
                return int(line.split()[-1])
    raise RuntimeError("the kernel lists no video engine")


def coded(guest, what, *commands):
    """Connect for `commands` and print what the video engine retired."""
    before = retired()
    guest.client(*commands, options=("/size:1366x768", "/kbd:unicode"))
    count = retired() - before
    print(f"rdp-installed: {what}: the video engine retired {count} requests", flush=True)
    if count <= 0:
        raise RuntimeError(f"{what}: the video engine did nothing")


def hardware(guest, encoder):
    """Show a still desktop, then a terminal that scrolls, then use it."""
    coded(guest, "still", "frame", "wait 2000", "save still.ppm")
    guest.log(f"frames coded by {encoder}")
    guest.command(f"setsid -f /run/as {USER} xfce4-terminal --maximize "
                  "-x sh -c 'while :; do date +%N; done' > /dev/null 2>&1 < /dev/null")
    time.sleep(3)
    coded(guest, "motion", "frame", "wait 10000", "save motion.ppm")
    guest.command(f"pkill -u {USER} -f '^[^ ]*xfce4-terminal'")
    xfce(guest, encoder)


def main():
    """Check a refusal, coded frames, input and reconnect on the same boot."""
    if len(sys.argv) == 4 and sys.argv[2] == "here":
        guest = Here(sys.argv[1], Path("/run/rdp-check"))
    elif len(sys.argv) == 3:
        guest = Trial(sys.argv[1], Path(sys.argv[2]))
    else:
        sys.exit(__doc__[__doc__.index("Usage"):].split("\n\n")[0])
    try:
        guest.start()
        refused(guest, "a wrong password", "wrong-" + guest.password)
        if isinstance(guest, Here):
            hardware(guest, sys.argv[3])
        else:
            xfce(guest)
    finally:
        if guest.master is not None:
            guest.master.terminate()
            guest.master.wait()


if __name__ == "__main__":
    main()
