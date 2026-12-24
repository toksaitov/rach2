#!/usr/bin/env python3
"""rates.py: the rate each processor of a Haswell runs at and what asks for it or limits it.

As root, on Rach2 and on Linux alike, where /dev/cpu/N/msr is present. It only
reads registers. It keeps each processor busy for a second in turn, so that
its rate is that of a processor with work. The names are those of Intel's
manual, volume 4, for the processors 06_45H.
"""
import os
import time

REGISTERS = (
    ("PLATFORM_INFO", 0xCE, "15:8 the ratio without turbo, 47:40 the lowest"),
    ("FLEX_RATIO", 0x194, "16 on, 15:8 the ratio"),
    ("PERF_STATUS", 0x198, "15:8 the ratio of the moment"),
    ("PERF_CTL", 0x199, "15:8 the ratio asked for"),
    ("CLOCK_MODULATION", 0x19A, "4 on"),
    ("THERM_STATUS", 0x19C, "0 hot now, 2 told to slow from outside, 10 at the power limit"),
    ("MISC_ENABLE", 0x1A0, "16 the rate may be set, 38 no turbo"),
    ("TURBO_RATIO_LIMIT", 0x1AD, "7:0 the ratio of one busy core"),
    ("ENERGY_PERF_BIAS", 0x1B0, "3:0, 0 for speed, 6 between, 15 for power"),
    ("POWER_CTL", 0x1FC, "0 slowed from outside, 1 C1E"),
    ("CONFIG_TDP_NOMINAL", 0x648, "7:0 the ratio"),
    ("CONFIG_TDP_CONTROL", 0x64B, "1:0 the level"),
    ("TURBO_ACTIVATION_RATIO", 0x64C, "7:0 the ratio"),
    ("CORE_PERF_LIMIT_REASONS", 0x690, "15:0 now, 31:16 since it was cleared"),
)
NOMINAL, REAL = 0xE7, 0xE8


def main():
    print(open("/proc/version").read().strip())
    for cpu in sorted(os.sched_getaffinity(0)):
        os.sched_setaffinity(0, {cpu})
        fd = os.open("/dev/cpu/%d/msr" % cpu, os.O_RDONLY)

        def get(register):
            return int.from_bytes(os.pread(fd, 8, register), "little")

        nominal, real, end = get(NOMINAL), get(REAL), time.monotonic() + 1
        while time.monotonic() < end:
            pass
        nominal, real = get(NOMINAL) - nominal, get(REAL) - real
        print("cpu %d: busy for %.0f million cycles at the nominal rate, %.0f at the real one: %.5f of it"
              % (cpu, nominal / 1e6, real / 1e6, real / nominal))
        for name, register, bits in REGISTERS:
            try:
                print("  %-24s %#6x %#018x  %s" % (name, register, get(register), bits))
            except OSError as e:
                print("  %-24s %#6x %s" % (name, register, e.strerror))
        os.close(fd)
    for name in ("scaling_driver", "scaling_governor", "scaling_cur_freq", "scaling_max_freq"):
        try:
            print(name, open("/sys/devices/system/cpu/cpu0/cpufreq/" + name).read().strip())
        except OSError:
            pass


main()
