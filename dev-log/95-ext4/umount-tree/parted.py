"""parted.py LINUX OTHER: compare two consoles of turns.c seed by seed."""
import re
import sys


def seeds(path):
    """The sums of each seed's turns, in order, and the lines that tell of a fault."""
    found, told = {}, []
    with open(path, errors="replace") as console:
        for line in console:
            for seed, turn, value in re.findall(r"(\d+):(\d+):([0-9a-f]{8})", line):
                found.setdefault(int(seed), []).append(value)
            if re.search(r"panic|BUG|WARN|TURNS (?!end)", line):
                told.append(line.strip())
    return found, told


linux, told = seeds(sys.argv[1])
other, more = seeds(sys.argv[2])
same = 0
parted = []
for seed, sums in sorted(linux.items()):
    theirs = other.get(seed, [])
    at = next((i for i, s in enumerate(sums) if i >= len(theirs) or theirs[i] != s), None)
    if at is None:
        same += 1
    else:
        parted.append(f"{seed}:{at}")
print(f"{same} of {len(linux)} seeds as on Linux; parted at seed:turn {' '.join(parted[:40]) or 'none'}")
for line in (told + more)[:10]:
    print("told:", line)
