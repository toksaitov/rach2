#!/usr/bin/env python3
"""clock-rate.py: say at what rate the processors run, on Rach2 or Linux.

It reads, as root, the registers of an Intel processor that set and limit
its rate from /dev/cpu/N/msr (on Linux after modprobe msr), then has one,
two and all processors compute for a second and a half each, and last all
of them for 3 ms of every 10, and prints each processor's actual cycles
(IA32_APERF) over its nominal ones (IA32_MPERF), both counted only while it
does not halt. It writes no register and no file, and takes eight seconds.
"""
import os
import struct
import sys
import time

ROOT = sys.argv[1] if len(sys.argv) > 1 else "/dev/cpu"
REGISTERS = ((0x0CE, "PLATFORM_INFO"), (0x198, "PERF_STATUS"), (0x199, "PERF_CTL"), (0x19A, "CLOCK_MODULATION"),
             (0x19C, "THERM_STATUS"), (0x1A0, "MISC_ENABLE"), (0x1B0, "ENERGY_PERF_BIAS"), (0x1B1, "PACKAGE_THERM"),
             (0x1FC, "POWER_CTL"), (0x606, "RAPL_UNIT"), (0x610, "PKG_POWER_LIMIT"), (0x64F, "LIMIT_REASONS"),
             (0x690, "LIMIT_REASONS_CLIENT"), (0x0E2, "CST_CONFIG"))
MPERF, APERF, ENERGY = 0x0E7, 0x0E8, 0x611


def read(cpu, register):
    """The register's 64 bits on processor cpu, or None."""
    try:
        return struct.unpack("<Q", os.pread(files[cpu], 8, register))[0]
    except (OSError, struct.error):
        return None


def busy(cpu, end, part):
    """A child that computes on cpu until end, part of every 10 ms."""
    sys.stdout.flush()
    pid = os.fork()
    if pid == 0:
        try:
            os.sched_setaffinity(0, {cpu})
            while time.monotonic() < end:
                stop = time.monotonic() + part * 0.01
                while time.monotonic() < stop:
                    pass
                if part < 1:
                    time.sleep((1 - part) * 0.01)
        except OSError as e:
            print("clock-rate: cpu %d: %s" % (cpu, e), file=sys.stderr)
        finally:
            os._exit(0)
    return pid


def load(name, which, part=1):
    """Load the processors which and print every processor's rate."""
    pids = [busy(cpu, time.monotonic() + 1.5, part) for cpu in which]
    time.sleep(0.2)
    before, start = [(read(c, APERF), read(c, MPERF), read(c, ENERGY)) for c in cpus], time.monotonic()
    time.sleep(1.1)
    after, took = [(read(c, APERF), read(c, MPERF), read(c, ENERGY)) for c in cpus], time.monotonic() - start
    ratios = [read(c, 0x198) for c in cpus]
    for pid in pids:
        os.waitpid(pid, 0)
    for i, c in enumerate(cpus):
        if None in before[i][:2] + after[i][:2]:
            print("%-8s cpu %d: no counts" % (name, c))
            continue
        actual, nominal = after[i][0] - before[i][0], after[i][1] - before[i][1]
        print("%-8s cpu %d %-4s actual/nominal %.3f  nominal MHz awake %5.0f  ratio now %s" % (
            name, c, "busy" if c in which else "idle", actual / max(nominal, 1), nominal / took / 1e6,
            ratios[i] >> 8 & 0xFF if ratios[i] is not None else "-"))
    if before[0][2] is not None and units is not None:
        print("%-8s package %.1f W" % (name, ((after[0][2] - before[0][2]) & 0xFFFFFFFF) / 2 ** (units >> 8 & 31) / took))


cpus = sorted(int(n) for n in os.listdir(ROOT) if n.isdigit())
files = {c: os.open("%s/%d/msr" % (ROOT, c), os.O_RDONLY) for c in cpus}
units = read(cpus[0], 0x606)
print(os.uname().sysname, os.uname().release)
for register, title in REGISTERS:
    print("%03x %-21s %s" % (register, title, " ".join("%016x" % v if v is not None else "refused" for v in (read(c, register) for c in cpus))))
load("one", cpus[:1])
load("two", cpus[:2])
load("all", cpus)
load("bursts", cpus, 0.3)
