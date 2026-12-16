#!/usr/bin/env python3
"""Check the private Xfce desktop of the trial that is already booted.

Usage: rdp-check.py RDP-PROBE QEMU-STATE
       rdp-check.py RDP-PROBE here ENCODER

The first form connects to the rehearsal's guest in QEMU. The second runs on
the Lenovo itself, as root, and requires the pictures to be coded by ENCODER,
the name the server logs for each connection, with the GPU's video engine
retiring requests while the picture is still and while a terminal scrolls
bars of white and black, a point of which must turn from one to the other and
back, and again 2 s later.
"""

from pathlib import Path
import shlex
import sys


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


ENGINES = "/sys/kernel/debug/dri/*/i915_engine_info"

# A terminal's script that scrolls bars of eight lines, white and black,
# without end, so that a point of the terminal turns from one to the other only
# as it scrolls. Grey keeps its colour through any codec's matrix, and the
# values sought, white and black at studio range, lie within the probe's slack
# of full range too.
BARS = (r'while :; do for c in "255;255;255" "0;0;0"; do i=0; while [ $i -lt 8 ]; do '
        r'printf "\033[48;2;%sm\033[K\n" "$c"; i=$((i + 1)); done; done; done')
WHITE, BLACK = "pixel 300 400 ebebeb", "pixel 300 400 101010"


def retired(text):
    """Return the requests that the GPU's video engine has retired, from the
    engines' states that ENGINES gives."""
    engine = None
    for line in text.splitlines():
        if line.startswith("/sys/"):
            engine = None
        elif line and not line[0].isspace():
            engine = line.split()[0]
        elif engine == "vcs0" and "retired:" in line:
            return int(line.split()[-1])
    raise RuntimeError("the kernel lists no video engine")


def engines():
    """Return the engines' states now, each file after its path."""
    return "".join(f"{path}\n{path.read_text()}"
                   for path in sorted(Path("/sys/kernel/debug/dri").glob("*/i915_engine_info")))


def snapshot(name):
    """Return a probe command that keeps the engines' states in the file
    `name` of the probe's directory, while it serves the connection."""
    return f"serve for f in {ENGINES}; do echo \"$f\"; cat \"$f\"; done > {name}"


def coded(guest, encoder, what, *commands, during=None):
    """Connect for `commands`, and require the video engine to retire requests,
    over the whole connection or between the two snapshots that `during`
    names, and the server to log that this connection's pictures are coded
    by `encoder`, which it logs once for each connection."""
    line = f"frames coded by {encoder}"
    lines = guest.log("").count(line)
    before = retired(engines())
    guest.client(*commands, options=("/size:1366x768", "/kbd:unicode"))
    if during:
        first, last = (retired((guest.state / name).read_text()) for name in during)
        count = last - first
    else:
        count = retired(engines()) - before
    print(f"rdp-installed: {what}: the video engine retired {count} requests", flush=True)
    if count <= 0:
        raise RuntimeError(f"{what}: the video engine did nothing")
    if guest.log(line).count(line) <= lines:
        raise RuntimeError(f"{what}: the server did not log that {encoder} coded the pictures")


def hardware(guest, encoder):
    """Show a still desktop, then a terminal that scrolls, then use it."""
    coded(guest, encoder, "still", "frame", "wait 2000", "save still.ppm")
    # A terminal of its own, not one more window of the account's terminal
    # server, so that its PID is the one to stop.
    pid = guest.command(f"/run/as {USER} xfce4-terminal --disable-server --maximize "
                        f"-x sh -c {shlex.quote(BARS)} > /dev/null 2>&1 < /dev/null & echo $!")
    try:
        # The engine's requests are counted from the first bar seen to the
        # last turn, which comes 2 s after the one before it.
        coded(guest, encoder, "motion", "frame", WHITE, snapshot("engines-1"), BLACK, WHITE,
              "wait 2000", BLACK, WHITE, snapshot("engines-2"), "save motion.ppm",
              during=("engines-1", "engines-2"))
    finally:
        guest.command(f"test \"$(cat /proc/{pid}/comm)\" != xfce4-terminal || kill {pid}")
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
