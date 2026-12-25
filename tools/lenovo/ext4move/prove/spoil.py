"""Spoil one thing of each kind on a new volume, in the guest, so that the
comparison of the lists can show that it finds every one."""

import json
import os

import voljob


def split(path):
    """Make one of two names a file of its own, with the same bytes."""
    with open(path, "rb") as f:
        data = f.read()
    st = os.lstat(path)
    os.unlink(path)
    with open(path, "xb") as f:
        f.write(data)
    os.chmod(path, st.st_mode & 0o7777)
    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))


def turn(path):
    """Change one byte and nothing else that can be seen."""
    st = os.lstat(path)
    with open(path, "r+b") as f:
        was = f.read(1)
        f.seek(0)
        f.write(bytes([was[0] ^ 1]))
    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))


def punch(path):
    """Write a file again with holes for its zeros."""
    st = os.lstat(path)
    with open(path, "r+b") as f:
        f.truncate(0)
        f.truncate(st.st_size)
    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns))


def again(path, make):
    """Make a name anew, with the owner and times it had."""
    st = os.lstat(path)
    os.unlink(path)
    make(path)
    os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns), follow_symlinks=False)


# The name, the column that must tell, and the change.
SPOILS = (
    ("/odd/kinds/setuid", "mode", lambda p: os.chmod(p, 0o755)),
    ("/odd/kinds/far-owner", "owner", lambda p: os.chown(p, 1, 3_000_000_000)),
    ("/odd/times/half", "mtime", lambda p: os.utime(p, ns=(6, 0))),
    ("/odd/times/before", "atime", lambda p: os.utime(p, ns=(0, -5 * 10**9))),
    ("/odd/names/longest%20link", "target", lambda p: again(p, lambda q: os.symlink("z" * 4094, q))),
    ("/odd/kinds/far", "target", lambda p: again(p, lambda q: os.mknod(q, 0o20600, os.makedev(511, 9)))),
    ("/odd/flags/file-i", "flags", lambda p: voljob.set_flags(p, voljob.vollist.OWN, 0)),
    ("/odd/flags/dir-A", "flags", lambda p: voljob.set_flags(p, voljob.vollist.OWN, 0)),
    ("/odd/attributes/ping", "xattrs", lambda p: os.removexattr(p, "security.capability")),
    ("/odd/attributes/upper", "xattrs", lambda p: os.removexattr(p, "system.posix_acl_default")),
    ("/odd/attributes/link", "xattrs", lambda p: os.setxattr(p, "trusted.onlink", b"1", follow_symlinks=False)),
    ("/odd/attributes/large", "xattrs", lambda p: os.setxattr(p, "user.large", b"small")),
    ("/odd/holes/between-again", "names", split),
    ("/odd/holes/zeros-whole", "blocks", punch),
    ("/odd/names/caf%C3%A9", "sha256", turn),
    ("/odd/kinds/fifo", "type", lambda p: again(p, lambda q: open(q, "xb").close())),
    ("/odd/names/%2541", "only", os.unlink),
)


def run(_):
    """Spoil the volume on the disk `new` and compare its list with old.list."""
    device = voljob.disk("new")
    with voljob.mounted(device, "/new", voljob.WRITE) as top:
        for name, _, change in SPOILS:
            change(os.fsencode(top) + b"/" + voljob.raw_name(name))
    with voljob.mounted(device, "/new", voljob.READ) as top:
        voljob.listed(top, "spoiled.list")
    # The columns of each name that differ, by the rows themselves.
    found = {}
    for old, new in voljob.vollist.pairs("/notes/old.list", "/notes/spoiled.list"):
        name = (old or new)[0]
        columns = ["only"] if not old or not new else voljob.vollist.differs(old, new)
        if columns:
            found[name] = [c if c == "only" else voljob.vollist.COLUMNS[c] for c in columns]
    for name, column, _ in SPOILS:
        if column not in found.get(name, ()):
            raise voljob.Fault(f"{name}: {column} was spoiled, and the lists say {found.get(name)}")
    spoiled = {name for name, _, _ in SPOILS}
    beside = {name.rsplit("/", 1)[0] for name in spoiled}
    beside |= {"/odd/holes/between", "/odd/flags/file-i-again"}  # the other names of two files
    beside |= {"/nixos/root.ext2"}  # not as the old one
    if more := set(found) - spoiled - beside:
        raise voljob.Fault(f"the lists differ in what was not spoiled: {more}")
    voljob.say(f"spoiled: {json.dumps(found)}")
