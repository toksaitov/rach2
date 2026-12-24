#!/usr/bin/env python3
"""writes.py: list what a load of the ext2cut suite writes to its disk.

Usage: writes.py TREE KERNEL CASE OUT

The load of CASE, one of tests/system/ext2cut/check.py's, runs once on KERNEL
with the volume and the machine that script gives it, and no cut is judged. TREE
is a tree with that script and with the root it boots,
build/x86_64/images/ext2cut-test.krffs, or with ARCH=i686 build/images/. OUT gets a line for each request as
QEMU logged it: `flush`, or the first block, the number of blocks and what the
first is on the volume. A line at the end is printed: the requests, the
blocks, the flushes, and a digest of OUT by which two runs compare.
"""
import hashlib
import os
import shutil
import sys
import tempfile


def main(args):
    """Run the case that `args` name and write its list."""
    tree, kernel, name, out = args
    sys.path.insert(0, os.path.join(tree, "tests/system/ext2cut"))
    import check  # pylint: disable=import-outside-toplevel,import-error
    import replay  # pylint: disable=import-outside-toplevel,import-error

    replay.refuse_uring()
    words, own, _ = check.CASES[name]
    shape = dict(check.SHAPE, **own)
    words += " cut.seed=6315" + (" cut.trap" if shape["trap"] else "")
    with tempfile.TemporaryDirectory(prefix="writes.", dir=os.path.dirname(os.path.abspath(out))) as work:
        base = os.path.join(work, "base.img")
        trap = check.make_volume(work, base, shape)
        shutil.copyfile(base, os.path.join(work, "disk.img"))
        check.boot(work, kernel, words, shape, False, arch=os.environ.get("ARCH", "x86_64"),
                   trap=trap)
        with open(base, "rb") as f:
            volume = replay.Volume(f.read())
        entries = replay.parse(os.path.join(work, "log"))[0]
    lines = []
    for e in entries:
        if e.flush:
            lines.append("flush")
        else:
            block = e.disk // 4096
            lines.append("%d+%d %s" % (block, e.length // 4096, volume.role(block)))
    text = "\n".join(lines) + "\n"
    with open(out, "w", encoding="ascii") as f:
        f.write(text)
    writes = [e for e in entries if not e.flush]
    print("%s: %d requests of %d blocks, %d flushes, %s"
          % (name, len(writes), sum(e.length for e in writes) // 4096, len(entries) - len(writes),
             hashlib.sha256(text.encode()).hexdigest()[:12]), flush=True)


if __name__ == "__main__":
    main(sys.argv[1:])
