"""first.py LINUX OTHER [MOST]: of two consoles of turns.c with whole tables, show for each seed the
first turn whose answer or tables differ, the tables before it and the lines that are in one alone."""
import re
import sys


def turns(path):
    """For each seed its turns, each the line of the turn and the lines of the tables after it."""
    found, now = {}, None
    with open(path, errors="replace") as console:
        for line in console:
            line = line.rstrip("\r\n")
            head = re.match(r"seed (\d+) turn (\d+): ", line)
            if head:
                now = [line, []]
                found.setdefault(int(head.group(1)), []).append(now)
            elif now and re.match(r" space \d|  /t", line):
                now[1].append(line)
    return found


linux, other = turns(sys.argv[1]), turns(sys.argv[2])
left = int(sys.argv[3]) if len(sys.argv) > 3 else 5
for seed, made in sorted(linux.items()):
    theirs = other.get(seed, [])
    at = next((i for i, t in enumerate(made) if i >= len(theirs) or theirs[i] != t), None)
    if at is None or left == 0:
        continue
    left -= 1
    print(f"--- {made[at][0]}")
    if at >= len(theirs):
        print("the other has no such turn")
        continue
    if theirs[at][0] != made[at][0]:
        print(f"other: {theirs[at][0]}")
    print("before:", *(made[at - 1][1] if at else []), sep="\n")
    for name, mine, yours in (("on Linux alone", made[at][1], theirs[at][1]), ("on the other alone", theirs[at][1], made[at][1])):
        space = ""
        lines = []
        kept = list(yours)
        for line in mine:
            space = line if line.startswith(" space") else space
            tagged = space + line
            where = [k for k, y in enumerate(kept) if y == line and [s for s in kept[: k + 1] if s.startswith(" space")][-1:] == [space]]
            if not line.startswith(" space") and not where:
                lines.append(tagged)
        print(f"{name}:", *lines, sep="\n")
