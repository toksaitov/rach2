"""merge.py LOG...: the orders of several guests in one graph, and its cycles."""
import re, sys
E = {}; C = set(); irq = {}; on = {}
for f in sys.argv[1:]:
    t = open(f, errors="replace").read(); t = t[t.rindex("init: graph:"):t.rindex("init: classes and orders:")]
    cur = None; n = 0
    for l in t.splitlines():
        m = re.match(r"\s*(?:0x)?[0-9a-f]+ FD:\s*\d+ BD:\s*\d+ (\S+): (.*)", l)
        if m: cur = m[2].strip(); C.add(cur); irq.setdefault(cur, set()).add(m[1]); continue
        m = re.match(r"\s*->\s*(.*)", l)
        if m and cur: E.setdefault((cur, m[1].strip()), set()).add(f); n += 1
    print(f, "orders read:", n)
print("classes", len(C), "orders", len(E))
nx = {}
for a, b in E: nx.setdefault(a, set()).add(b)
bad = 0
for a, b in sorted(E):
    seen = {b: None}; q = [b]
    for x in q:
        for y in nx.get(x, ()):
            if y not in seen: seen[y] = x; q.append(y)
    if a in seen and a != b:
        p = [a]
        while p[-1] != b: p.append(seen[p[-1]])
        print("CYCLE:", a, "->", " -> ".join(reversed(p)), E[(a, b)]); bad += 1
    if a == b: print("SELF:", a)
print("cycles:", bad)
