#!/usr/bin/env python3
"""inside.py OUT SYMBOLS: the instructions of one call, by the function they are in.

OUT is the file of the plugin inside.c, and SYMBOLS the output of `nm -n` of the kernel.
"""
import bisect
import collections
import sys


def main():
    symbols = []
    for line in open(sys.argv[2]):
        at, kind, name = line.split()[:3]
        if kind in 'tTwW':
            symbols.append((int(at, 16), name))
    symbols.sort()
    starts = [at for at, _ in symbols]
    lines = open(sys.argv[1]).read().splitlines()
    calls = int(lines[0].split()[1])
    if not calls:
        sys.exit('inside.py: the function was not called')
    insns, entries = collections.Counter(), collections.Counter()
    for line in lines[1:]:
        at, size, runs = line.split()
        at, size, runs = int(at, 16), int(size), int(runs)
        start, name = symbols[bisect.bisect_right(starts, at) - 1]
        insns[name] += size * runs
        entries[name] += runs if at == start else 0
    print('%d calls, %.0f instructions each' % (calls, sum(insns.values()) / calls))
    for name, n in insns.most_common():
        print('%10.1f instructions %8.2f entries  %s' % (n / calls, entries[name] / calls, name))


main()
