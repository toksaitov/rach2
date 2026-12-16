#!/usr/bin/env python3
"""Check the private Xfce desktop of the already booted QEMU trial."""

from pathlib import Path
import sys


sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "rdp/clients"))
from check import Guest, refused, xfce  # noqa: E402


class Trial(Guest):
    """Use the visit's running guest and leave its reboot to the rehearsal."""

    def driver(self, *args):
        """Use the existing boot, and run the driver's other commands as usual."""
        if args != ("start",):
            super().driver(*args)


def main():
    """Check a refusal, software frames, input and reconnect on the same boot."""
    if len(sys.argv) != 3:
        sys.exit("usage: rdp-check.py RDP-PROBE QEMU-STATE")
    guest = Trial(sys.argv[1], Path(sys.argv[2]))
    try:
        guest.start()
        refused(guest, "a wrong password", "wrong-" + guest.password)
        xfce(guest)
    finally:
        if guest.master is not None:
            guest.master.terminate()
            guest.master.wait()


if __name__ == "__main__":
    main()
