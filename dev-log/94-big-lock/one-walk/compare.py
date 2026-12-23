"""compare.py ROOT ROUNDS PROGRAM BEFORE,... AFTER,...: the times of
walk-times on two versions of the kernel, each built at several placements,
with ROOT ram or ext2. Each round starts every kernel once, the two versions in
turn, so that a busy host meets both. A row has the least of the rounds for
each placement, and the mean of the placements.

A placement: make ARCH=x86_64 COMPONENT=NAME KEXTRA=-falign-functions=32 -C
rach2, and 64, beside the kernel as it is. The guests' scripts want TMPDIR on a
disk in memory, and KRFFS as eighth/stopped.py says."""
import os
import re
import subprocess
import sys

here = os.path.dirname(os.path.abspath(__file__))
root, rounds, program = sys.argv[1], int(sys.argv[2]), sys.argv[3]
before, after = sys.argv[4].split(","), sys.argv[5].split(",")
out = os.path.join(os.environ.get("TMPDIR", "/tmp"), "compare.%d" % os.getpid())
times = {}


def guest(kernel):
    """One guest: its times into `times`, by row and kernel."""
    if root == "ram":
        line = [sys.executable, here + "/../eighth/stopped.py", kernel, program, out, "60"]
    else:
        line = ["sh", here + "/../unix-sockets/guest.sh", kernel, program, out]
    subprocess.run(line, check=True, stdout=subprocess.DEVNULL)
    for text in open(out, errors="replace"):
        row = re.match(r"TM (\S+)\s+([\d.]+)", text)
        if row:
            times.setdefault(row[1], {}).setdefault(kernel, []).append(float(row[2]))
    os.remove(out)


for _ in range(rounds):
    for pair in zip(before, after):
        for kernel in pair:
            guest(kernel)
print("%-9s %-20s %-20s %6s %6s %6s" % ("ns", "before", "after", "mean", "mean", "%"))
for row, took in times.items():
    a, b = ([min(took[k]) for k in kernels] for kernels in (before, after))
    x, y = sum(a) / len(a), sum(b) / len(b)
    a, b = (" ".join("%.0f" % v for v in vs) for vs in (a, b))
    print("%-9s %-20s %-20s %6.0f %6.0f %+6.1f" % (row, a, b, x, y, 100 * (y - x) / x))
