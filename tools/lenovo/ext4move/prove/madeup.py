"""An old volume made up in the guest: many files as a PC's, nobody's data,
with every kind of name, attribute, flag, hole and link that a copy can lose,
and a root image inside. The same numbers make the same files."""

import concurrent.futures
import multiprocessing
import os
import random
import socket
import stat
import struct

import voljob

OLD = "none,ext_attr,resize_inode,filetype,sparse_super,large_file"
EACH = 40  # files in an ordinary directory
LARGE = 64 << 20  # bytes in each of the large files
POOL = random.Random(6989).randbytes(1 << 20)
TIMES = 1_700_000_000 * 10**9


def acl(*entries):
    """An ACL as the kernel takes it, from (tag, rights, who)."""
    return struct.pack("<I", 2) + b"".join(struct.pack("<HHI", *e) for e in entries)


NOBODY = 0xFFFFFFFF
ACCESS = acl((1, 7, NOBODY), (2, 5, 1234), (4, 5, NOBODY), (8, 1, 77), (16, 5, NOBODY), (32, 0, NOBODY))
FILE_ACL = "system.posix_acl_access"
CAPABILITY = struct.pack("<IIIII", 0x02000001, 1 << 13, 0, 0, 0)  # cap_net_raw+ep


def write(path, data, mode=0o644):
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        while data:
            data = data[os.write(fd, data) :]
        os.fchmod(fd, mode)
    finally:
        os.close(fd)


def some(rng, count):
    """count bytes that a seed decides."""
    out = b""
    while len(out) < count:
        at = rng.randrange(len(POOL) - 4096)
        out += POOL[at : at + min(count - len(out), len(POOL) - at)]
    return out


def ordinary(top, first, last, mean, seed, zeros):
    """The directories first to last, each with EACH names. In `zeros` of a
    hundred the files are of zeros, for which a disk in memory needs no room."""
    for number in range(first, last):
        rng = random.Random(seed * 1_000_003 + number)
        empty = number % 100 < zeros
        where = f"{top}/tree/{number % 199:03d}/{number // 199 % 97:02d}/d{number}"
        os.makedirs(where, exist_ok=True)
        for n in range(EACH):
            path, kind = f"{where}/{n:02d}-{rng.getrandbits(40):x}", rng.randrange(100)
            if kind < 6:
                os.symlink("../" * rng.randrange(1, 40) + f"to/{n}", path)
            elif kind < 12 and n:
                os.link(last_file, path)
                continue
            else:
                size = min(int(rng.expovariate(1 / mean)), mean * 40)
                write(path, bytes(size) if empty else some(rng, size), rng.choice((0o644, 0o600, 0o755, 0o444)))
                last_file = path
                if kind == 12:
                    os.setxattr(path, "user.mark", rng.randbytes(rng.randrange(1, 300)))
                elif kind == 13:
                    os.setxattr(path, FILE_ACL, ACCESS)
                elif kind == 14 and size > 65536:
                    os.truncate(path, size * 3)
            if n == 0:
                last_file = path
                if os.path.islink(path):
                    last_file = path + "f"
                    write(last_file, b"")
            os.chown(path, 1000 + number % 5, 100, follow_symlinks=False)
            when = TIMES + rng.randrange(10**17)
            os.utime(path, ns=(when + rng.randrange(10**15), when), follow_symlinks=False)
        when = TIMES + rng.randrange(10**17)
        os.utime(where, ns=(when + 5, when))


def names(top):
    """Names that a script reads wrongly."""
    for name in (b"a b", b"new\nline", b"tab\t", b"-rf", b"caf\xc3\xa9", b"\xff\xfe raw", b"%41", b"*?[x]"):
        write(top + b"/" + name, name)
    write(top + b"/" + b"n" * 255, b"longest")
    write(top + b"/.hidden~", b"")
    os.symlink(b"no\nwhere \xff", top + b"/link of odd text")
    os.symlink(b"/" + b"x" * 58, top + b"/short link")  # in the inode
    os.symlink(b"/" + b"y" * 59, top + b"/first in a block")
    os.symlink(b"z" * 4095, top + b"/longest link")


def kinds(top):
    """Every type of file, and the rights beyond rwx."""
    os.mkfifo(top + "/fifo", 0o620)
    with socket.socket(socket.AF_UNIX) as s:
        s.bind(top + "/socket")
    os.mknod(top + "/null", 0o666 | stat.S_IFCHR, os.makedev(1, 3))
    os.mknod(top + "/far", 0o600 | stat.S_IFCHR, os.makedev(511, 1048575))
    os.mknod(top + "/disk", 0o660 | stat.S_IFBLK, os.makedev(259, 300))
    write(top + "/setuid", b"#!/bin/sh\n", 0o4755)
    write(top + "/setgid", b"#!/bin/sh\n", 0o2755)
    os.chown(top + "/setgid", 0, 12)
    os.chmod(top + "/setgid", 0o2755)
    for name, mode in (("sticky", 0o1777), ("shared", 0o2775), ("closed", 0)):
        os.mkdir(f"{top}/{name}")
        os.chmod(f"{top}/{name}", mode)
    write(top + "/far-owner", b"x")
    os.chown(top + "/far-owner", 4_000_000_000, 3_000_000_000)


def attributes(top):
    """Attributes of every space, large and empty, on every type."""
    write(top + "/many", b"x")
    for n in range(30):
        os.setxattr(top + "/many", f"user.number{n}", bytes([n]) * n)
    write(top + "/large", b"x")
    os.setxattr(top + "/large", "user.large", POOL[:3900])
    write(top + "/ping", b"x", 0o755)
    os.setxattr(top + "/ping", "security.capability", CAPABILITY)
    os.mkdir(top + "/upper")
    os.setxattr(top + "/upper", "trusted.overlay.opaque", b"y")
    os.setxattr(top + "/upper", "trusted.overlay.impure", b"y")
    os.setxattr(top + "/upper", "system.posix_acl_default", ACCESS)
    os.setxattr(top + "/upper", FILE_ACL, ACCESS)
    os.symlink("nowhere", top + "/link")
    os.setxattr(top + "/link", "trusted.onlink", b"\0", follow_symlinks=False)
    os.mknod(top + "/device", 0o600 | stat.S_IFCHR, 0)
    os.setxattr(top + "/device", "trusted.ondevice", b"1")
    os.setxattr(top + "/device", "security.selinux", b"system_u:object_r:null_device_t:s0\0")


def holes(top, far):
    """Holes at every place, and files without one that look like it."""
    for name, size, parts in (
        ("all", 1 << 20, ()),
        ("front", 1 << 20, (1 << 19,)),
        ("back", (1 << 20) + 77, (0,)),
        ("between", 1 << 20, (0, 1 << 18, (1 << 20) - 4096)),
        ("tail-in-block", 5000, (0,)),
        ("far", far, (0, far - (1 << 20) + 4096)),
    ):
        with open(f"{top}/{name}", "xb") as f:
            for at in parts:
                f.seek(at)
                f.write(POOL[:4096] if name != "tail-in-block" else POOL[:5])
            f.truncate(size)
    os.link(top + "/between", top + "/between-again")
    write(top + "/zeros-whole", bytes(8 << 20))
    write(top + "/swap", bytes(4086) + b"SWAPSPACE2" + bytes(4 << 20))


def times(top):
    """Times before 1970, after 2038, and of an odd nanosecond."""
    for name, ns in (("before", -5 * 10**9), ("epoch", 0), ("half", -1), ("late", 4_000_000_000 * 10**9 + 1)):
        write(f"{top}/{name}", b"")
        os.utime(f"{top}/{name}", ns=(ns + 7, ns))
    os.symlink("x", top + "/link")
    os.utime(top + "/link", ns=(3, 10**18 + 1), follow_symlinks=False)


def flags(top):
    """Each flag that ext2 lets a user set, on a file and on a directory. Two
    of them refuse any later change of the file, which has two names here."""
    for bit, letter in voljob.vollist.LETTERS.items():
        for path in (f"{top}/file-{letter}", f"{top}/dir-{letter}"):
            if path.startswith(f"{top}/file"):
                write(path, letter.encode())
                if letter in "ia":
                    os.link(path, path + "-again")
            else:
                os.mkdir(path)
                write(path + "/inside", b"inside")
            try:
                voljob.set_flags(path, ~0, bit)
            except OSError as e:
                voljob.say(f"flag {letter} is not taken on {path.rsplit('/', 1)[1]}: {e.strerror}")


def odd(top, far):
    """The hand-made cases, a directory for each kind."""
    os.mkdir(top)
    for make in (kinds, attributes, times, flags):
        os.mkdir(f"{top}/{make.__name__}")
        make(f"{top}/{make.__name__}")
    os.mkdir(top + "/holes")
    holes(top + "/holes", far)
    os.mkdir(top + "/names")
    names(os.fsencode(top + "/names"))
    os.mkdir(top + "/large")
    for n in range(6000):
        os.close(os.open(f"{top}/large/entry-{n:05d}", os.O_WRONLY | os.O_CREAT))
    os.link(top + "/names/a b", top + "/large/one file")
    deep = top + "/deep"
    for _ in range(60):
        deep += "/deeper-and-deeper"
    os.makedirs(deep)


def large(top, count):
    """Files of LARGE zeros each, count in all: the bytes of a PC's games and
    films, which take the steps their time and a disk in memory no room."""
    os.mkdir(top)
    for n in range(count):
        write(f"{top}/{n:05d}", bytes(LARGE))


def fill(top, files, mean, seed, far, zeros=0, gib=0):
    """Fill a mounted volume with some `files` names, and gib GiB in large
    files."""
    odd(top + "/odd", far)
    if gib:
        large(top + "/large-files", (gib << 30) // LARGE)
    count = files // EACH
    step = max(count // 200, 1)
    fork = multiprocessing.get_context("fork")
    with concurrent.futures.ProcessPoolExecutor(os.cpu_count(), fork) as pool:
        work = [
            pool.submit(ordinary, top, at, min(at + step, count), mean, seed, zeros)
            for at in range(0, count, step)
        ]
        for n, part in enumerate(work):
            part.result()
            if n % 20 == 19:
                voljob.say(f"filled: {n + 1} of {len(work)} parts")


def make(device, label, uuid):
    voljob.run(
        *("mke2fs", "-q", "-F", "-t", "ext2", "-O", OLD, "-b", "4096", "-I", "256"),
        *("-i", "16384", "-L", label, "-U", uuid, "-m", "1", "-e", "remount-ro"),
        *("-E", "nodiscard", device),  # a discard makes holes in the root image
        env={**os.environ, "MKE2FS_CONFIG": "/dev/null"},
    )


def run(job):
    """Make the volume on the disk `old`: job["files"] names, with a mean size
    of job["mean"] bytes, one of job["far_mib"] MiB with holes, and a root
    image of job["root_mib"] MiB; job["zeros"] of a hundred directories have
    files of zeros. job["large"] GiB more are in large files of zeros. With no
    root_mib the volume is there already, and gets the names beside its own."""
    device, new = voljob.disk("old"), "root_mib" in job
    if new:
        make(device, "rach2-data", "69890000-1111-4222-8333-444455556666")
    with voljob.mounted(device, "/old", "rw,noatime") as top:
        if new:
            make_root(job, top + "/nixos")
        rest = job.get("zeros", 0), job.get("large", 0)
        fill(top, job["files"], job["mean"], 1, job["far_mib"] << 20, *rest)
        voljob.run("sync")
        voljob.say(voljob.run("df", top).splitlines()[-1])
    voljob.judge(device)


def make_root(job, where):
    """Make a root image, every block of it written."""
    os.mkdir(where)
    image = where + "/root.ext2"
    write(image, b"")
    with open(image, "r+b") as f:
        for _ in range(job["root_mib"]):
            f.write(bytes(1 << 20))
    with voljob.looped(image, True) as loop:
        make(loop, "rach2-root", "69890000-aaaa-4bbb-8ccc-ddddeeeeffff")
        with voljob.mounted(loop, "/tmp/root", "rw,noatime") as root:
            fill(root, job["root_files"], job["mean"], 2, 64 << 20)
    os.utime(image, ns=(TIMES + 1, TIMES + 2))
