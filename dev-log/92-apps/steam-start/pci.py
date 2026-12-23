#!/usr/bin/env python3
"""Measure read-opens of PCI attributes in the disposable Rach2 guest.

Run as root after the program stops. Time 500 open/close pairs each of the
VGA function's vendor and boot_vga and another function's vendor. Keep the
calling thread's whole-kernel profiles in /data/bench/out/pci-*.profile.
"""
import os
from pathlib import Path
import resource
import time


def main():
    """Find a VGA and a non-VGA function and time their attribute opens."""
    vga = other = None
    for entry in sorted(Path("/sys/bus/pci/devices").iterdir()):
        cls = (entry / "class").read_text().strip()
        if cls.startswith("0x0300"):
            vga = entry
        elif other is None:
            other = entry
    if vga is None or other is None:
        raise RuntimeError("need a VGA and another PCI function")
    profile = Path("/sys/kernel/debug/bkl/profile")
    try:
        for name, path in (("vga-vendor", vga / "vendor"), ("other-vendor", other / "vendor"),
                           ("vga-boot", vga / "boot_vga")):
            profile.write_text("kernel %d" % os.getpid())
            begin = time.monotonic()
            a = resource.getrusage(resource.RUSAGE_SELF)
            for _ in range(500):
                os.close(os.open(path, os.O_RDONLY))
            end = time.monotonic()
            b = resource.getrusage(resource.RUSAGE_SELF)
            print(name, 500, end - begin, b.ru_stime - a.ru_stime, flush=True)
            (Path("/data/bench/out") / ("pci-" + name + ".profile")).write_text(profile.read_text())
    finally:
        profile.write_text("kernel")


if __name__ == "__main__":
    main()
