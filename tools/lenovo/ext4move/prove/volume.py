#!/usr/bin/env python3
"""volume: make up an old volume in a file, in the guest.

Usage: volume.py GUEST FILE MIB FILES MEAN ROOT_MIB ROOT_FILES FAR_MIB
"""

import os
import sys
import tempfile

HERE = os.path.dirname(os.path.realpath(__file__))
sys.path.insert(0, os.path.dirname(HERE))
from movelib import guest  # noqa: E402


def make(where, path, mib, files, mean, root_mib, root_files, far_mib):
    """Make the volume; MIB is the file's size, most of it holes."""
    with open(path, "xb") as f:
        f.truncate(mib << 20)
    job = {"job": "madeup", "program": "madeup", "files": files, "mean": mean}
    job.update(root_mib=root_mib, root_files=root_files, far_mib=far_mib)
    with tempfile.TemporaryDirectory(dir=os.path.dirname(os.path.abspath(path))) as share:
        guest.start(where, share, job, [("old", path, True)], programs=(HERE + "/madeup.py",))


if __name__ == "__main__":
    if len(sys.argv) != 9:
        sys.exit(__doc__)
    make(sys.argv[1], sys.argv[2], *(int(word) for word in sys.argv[3:]))
