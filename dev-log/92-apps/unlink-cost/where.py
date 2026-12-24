#!/usr/bin/env python3
"""Say where treecost's samples of the kernel fell, by kind of call.

Usage: where.py OUT [KERNEL.DEBUG] [CALL...]

OUT is a console's text from run.sh with tc.profile=1. A Rach2 one has the
addresses of its samples, which KERNEL.DEBUG, the kernel's file with symbols,
resolves; a Linux one has names already. For each CALL, or for `unlink`,
`rmdir`, `link`, `mkdir` and `symlink`, the program prints the samples, the
functions where they fell and the functions that were on the stack, inlined
ones among them, each with its share of the call's samples.
"""
import collections
import re
import subprocess
import sys

RACH2 = re.compile(r"^(syscall|vector|thread) (\S+)((?: 0x[0-9a-f]+| [0-9a-f]+)+) (\d+)$")
NUMBERS = {83: "mkdir", 84: "rmdir", 86: "link", 87: "unlink", 88: "symlink", 263: "unlink",
           265: "link", 258: "mkdir", 266: "symlink", 162: "sync", 2: "open", 257: "open",
           217: "getdents"}
LINUX = {"unlinkat": "unlink", "unlink": "unlink", "rmdir": "rmdir", "link": "link", "linkat": "link",
         "mkdir": "mkdir", "mkdirat": "mkdir", "symlink": "symlink", "symlinkat": "symlink"}


def resolve(debug, addresses):
    """Map each address to its functions, the innermost inlined one first."""
    out = {}
    text = subprocess.run(["addr2line", "-a", "-f", "-i", "-e", debug], check=True, text=True,
                          input="\n".join(addresses), capture_output=True).stdout.splitlines()
    here = None
    line = 0
    while line < len(text):
        if text[line].startswith("0x"):
            here = out.setdefault(int(text[line], 16), [])
            line += 1
        else:
            here.append(text[line])
            line += 2
    return out


def main():
    """Print the table of each call."""
    path, rest = sys.argv[1], sys.argv[2:]
    debug = rest.pop(0) if rest and "/" in rest[0] else None
    wanted = rest or ["unlink", "rmdir", "link", "mkdir", "symlink"]
    chains = collections.defaultdict(list)
    raw = []
    with open(path, errors="replace") as f:
        for line in f:
            words = line.split()
            m = RACH2.match(line.strip())
            if m:
                raw.append((m[1], m[2], [int(x, 16) for x in m[3].split()], int(m[4])))
            elif words[:1] == ["chain"]:
                names = words[2:]
                call = next((LINUX[n[len("__x64_sys_"):]] for n in names
                             if n.startswith("__x64_sys_") and n[len("__x64_sys_"):] in LINUX), "other")
                chains[call].append((names, int(words[1])))
    if raw:
        # A caller's address is the one after its call, so the call's is one less.
        table = resolve(debug, sorted({hex(pc - (i > 0)) for _, _, pcs, _ in raw
                                       for i, pc in enumerate(pcs) if pc}))
        for how, number, pcs, n in raw:
            names = [name for i, pc in enumerate(pcs) if pc for name in table[pc - (i > 0)]]
            call = NUMBERS.get(int(number), number) if how == "syscall" and number.isdigit() else number
            chains[call if how == "syscall" else how].append((names, n))
    print("samples:", {c: sum(n for _, n in v) for c, v in chains.items()})
    for call in wanted:
        total = sum(n for _, n in chains[call])
        if not total:
            continue
        inner, on = collections.Counter(), collections.Counter()
        for names, n in chains[call]:
            inner[" < ".join(names[:3])] += n
            for name in set(names):
                on[name] += n
        print(f"\n{call}: {total} samples")
        for name, n in inner.most_common(22):
            print(f"  {100 * n / total:5.1f}%  {name}")
        print("  on the stack:")
        for name, n in on.most_common(45):
            print(f"  {100 * n / total:5.1f}%  {name}")


if __name__ == "__main__":
    main()
