# holds.py FILE KERNEL.debug [ROWS]: the holds and their time in a bkl/tick of
# last-reads/sites.py, by program, system call and the function that took the lock.
import collections, re, subprocess, sys
rows = []
for line in open(sys.argv[1]):
    m = re.match(r'site (?:irq|-) (.*) (\d+) (\d+) (\d+) \d+ \d+((?: \S+){7})$', line.strip())
    if m:
        rows.append((m[1].split()[0], m[2], int(m[3]), int(m[4]), m[5].split()[1]))
pcs = sorted({r[4] for r in rows})
at = [hex((int(p, 16) | 0xffffffff00000000) - 1) for p in pcs]
out = subprocess.run(['addr2line', '-f', '-e', sys.argv[2]] + at, capture_output=True, text=True).stdout.split('\n')
name = dict(zip(pcs, out[0::2]))
holds, us = collections.Counter(), collections.Counter()
for comm, nr, n, held, pc in rows:
    holds[comm, nr, name[pc]] += n
    us[comm, nr, name[pc]] += held
print(f'{sum(holds.values())} holds, {sum(us.values())} us')
for key, n in holds.most_common(int(sys.argv[3]) if len(sys.argv) > 3 else 20):
    print(f'{n:7} {us[key]:9} us  {" ".join(key)}')
