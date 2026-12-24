#!/usr/bin/env python3
"""Time the first two unlinks after making a hard-linked runtime copy.

Usage: loader.py SOURCE PARENT synced|unsynced [other]

SOURCE is the installed platform's files directory, PARENT a writable
scratch directory on the same volume. The copy is made in PARENT, removed
on exit, and the installed tree is left in place. With `other` the first
unlink is bin/ls and the second is the 64-bit loader; otherwise the two
loaders are unlinked. Sync before the copy, and again before the first
unlink if `synced` is given. Report link counts and wall seconds.
"""
import json
import os
import subprocess
import sys
import tempfile
import time


def main():
    """Time the two unlinks on the throwaway hard-linked copy."""
    source, parent, mode = sys.argv[1:4]
    if mode not in ("synced", "unsynced"):
        raise ValueError(mode)
    names = ["lib/x86_64-linux-gnu/ld-2.31.so", "lib/i386-linux-gnu/ld-2.31.so"]
    if sys.argv[4:] == ["other"]:
        names = ["bin/ls", names[0]]
    os.sync()
    with tempfile.TemporaryDirectory(prefix="steam-loader.", dir=parent) as work:
        tree = os.path.join(work, "tree")
        subprocess.run(["cp", "-al", source, tree], check=True)
        if mode == "synced":
            os.sync()
        for name in names:
            path = os.path.join(tree, name)
            links = os.lstat(path).st_nlink
            then = time.monotonic()
            os.unlink(path)
            print(json.dumps({"mode": mode, "name": name, "links": links,
                              "seconds": time.monotonic() - then}), flush=True)


if __name__ == "__main__":
    main()
