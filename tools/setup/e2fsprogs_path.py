"""e2fsprogs_path.py: put e2fsprogs on the path where a package manager keeps
it off, for the Python cases, in the places e2fsprogs_path.sh looks for the
shell scripts: the path first, then the Homebrew keg, which is keg-only and
never linked, then /sbin and /usr/sbin, where Debian keeps the administrator's
programs, sfdisk and dumpe2fs among them, off an ordinary user's path.

A script calls add() before it runs any of them; the programs it starts
with os.environ, or with an environment made from it, then find them.
"""

import os

# Where a package manager may keep e2fsprogs off the path, in the order
# e2fsprogs_path.sh adds them.
PLACES = ("/opt/homebrew/opt/e2fsprogs/sbin", "/usr/local/opt/e2fsprogs/sbin", "/sbin",
          "/usr/sbin")


def add(environ=None):
    """Add to the end of PATH in `environ`, os.environ when None, each
    directory of PLACES that exists and is not on it, and move first the
    first directory of the path that has mke2fs, debugfs and e2fsck, so that
    the three come from one installation and an older e2fsck found earlier
    is not paired with a newer mke2fs. A second call changes nothing."""
    env = os.environ if environ is None else environ
    dirs = [d for d in env.get("PATH", os.defpath).split(os.pathsep) if d]
    dirs += [d for d in PLACES if d not in dirs and os.path.isdir(d)]
    for d in dirs:
        if all(os.access(os.path.join(d, n), os.X_OK) for n in ("mke2fs", "debugfs", "e2fsck")):
            dirs.remove(d)
            dirs.insert(0, d)
            break
    env["PATH"] = os.pathsep.join(dirs)
