"""sites.py LOG DEBUGKERNEL: the probe's table by caller, longest first by its time outside the
controller's registers, with each caller's name."""
import re, subprocess, sys
t = open(sys.argv[1], errors="replace").read().replace("\r", "")
t = t[t.rindex("off_max_us"):]
print(" ".join(re.findall(r"(?:off|tick)_\w+ \d+", t)))
rows = re.findall(r"site_us (\d+)\nsite_longest_us (\d+)\nsite_count_us (\d+)\nsite_1000_us (\d+)\nsite_own_us (\d+)", t)
for who, longest, count, past, own in sorted(rows, key=lambda r: -int(r[4]))[:int(sys.argv[3]) if len(sys.argv) > 3 else 14]:
    a = 0xffffffff00000000 | int(who)
    n = subprocess.run(["/usr/bin/addr2line", "-f", "-i", "-e", sys.argv[2], hex(a - 1)], capture_output=True, text=True).stdout.split("\n") if int(who) > 1 else ["the whole pass"]
    print(f"{own:>7} us own {longest:>7} us {count:>9} times {past:>5} past 1 ms  {' < '.join(n[0:6:2])} {n[1].split('/')[-1] if len(n) > 1 else ''}")
