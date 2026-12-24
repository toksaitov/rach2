#!/usr/bin/env python3
"""vollist: every name of a mounted volume and all that a copy must keep of it.

Usage: vollist list [-n] DIRECTORY LIST
       vollist compare [-n] LIST LIST [EXCEPT ...]
       vollist attributes LIST
       vollist probe [-r] DIRECTORY

`list` writes one line for each name below DIRECTORY, sorted by the name's
bytes, with these columns:

  path    the name, with %XX for a byte that is not plain
  type    file, dir, link, fifo, socket, char or block
  mode    the rights with set-id and sticky bits, octal
  owner   uid:gid
  size    bytes; - for a directory, whose size is its file system's affair
  mtime   seconds.nanoseconds of the last change of the bytes
  atime   the same of the last reading
  target  a symbolic link's text, or a device's major:minor
  flags   the flags a user sets, by lsattr's letters, and any other as a number
  xattrs  every extended attribute, name=bytes in hexadecimal, ACLs among them
  names   how many names the file has, and the first of them in this order
  blocks  whole when the file has no hole, holes when it has
  sha256  of a regular file's bytes

What no copy keeps is not in it: ctime, the birth, the inode's number and its
generation, and which zeros are holes; that a file with none must stay so is,
since swap files and images depend on it. -n leaves out the bytes' sums, for a
second reading of the names. The last line gives the count, so that a list cut
short is no list.

`compare` prints each name that is in one list alone or whose columns differ,
with the columns, and exits 1 when there is one; the names given as EXCEPT may
differ, and -n leaves the sums out. `attributes` counts the names that have each
attribute. `probe` makes files with one attribute of each kind in DIRECTORY, which
must be on a volume of the kind that is to be listed, or with -r reads them
again: an attribute that this kernel does not show makes it exit 1, so that a
list never passes for one without attributes.
"""

import argparse
import concurrent.futures
import errno
import fcntl
import hashlib
import multiprocessing
import os
import stat
import struct
import sys
import time

COLUMNS = "path type mode owner size mtime atime target flags xattrs names blocks sha256".split()
HEAD = "vollist 1 " + " ".join(COLUMNS)
GETFLAGS = 0x80086601
LETTERS = {  # FS_*_FL of linux/fs.h that chattr sets
    0x1: "s",
    0x2: "u",
    0x4: "c",
    0x8: "S",
    0x10: "i",
    0x20: "a",
    0x40: "d",
    0x80: "A",
    0x400: "X",
    0x4000: "j",
    0x8000: "t",
    0x10000: "D",
    0x20000: "T",
    0x20000000: "P",
}
OWN = 0x1000 | 0x40000 | 0x80000  # an index, huge_file, extents: how, not what
KINDS = {
    stat.S_IFREG: "file",
    stat.S_IFDIR: "dir",
    stat.S_IFLNK: "link",
    stat.S_IFIFO: "fifo",
    stat.S_IFSOCK: "socket",
    stat.S_IFCHR: "char",
    stat.S_IFBLK: "block",
}
PLAIN = frozenset(range(0x21, 0x7F)) - set(b"%=,")
CHUNK = 400  # names one worker takes at a time
SHOWN = 100  # names whose differences are printed
TELL = 10  # seconds between two words on how far a list is


def plain(raw):
    """Bytes as text with no space, newline or separator in it."""
    return "".join(chr(b) if b in PLAIN else f"%{b:02X}" for b in raw)


def moment(ns):
    return f"{ns // 10**9}.{ns % 10**9:09d}"


def flags_of(fd):
    """The flags a user sets, "-" for none."""
    raw = struct.unpack("I", fcntl.ioctl(fd, GETFLAGS, b"\0\0\0\0")[:4])[0] & ~OWN
    letters = "".join(letter for bit, letter in LETTERS.items() if raw & bit)
    other = raw & ~sum(LETTERS)
    return letters + (f"+{other:#x}" if other else "") or "-"


def xattrs_of(path):
    """Every extended attribute, "-" for none. An error is an error."""
    names = os.listxattr(path, follow_symlinks=False)
    pairs = []
    for name in sorted(os.fsencode(n) for n in names):
        value = os.getxattr(path, name, follow_symlinks=False)
        pairs.append(f"{plain(name)}={value.hex()}")
    return ",".join(pairs) or "-"


def bytes_of(fd, size, sums):
    """Whether a regular file has holes, and the sum of its bytes."""
    blocks = "whole" if size == 0 or os.lseek(fd, 0, os.SEEK_HOLE) >= size else "holes"
    if not sums:
        return blocks, "-"
    os.lseek(fd, 0, os.SEEK_SET)
    digest, seen = hashlib.sha256(), 0
    while part := os.read(fd, 1 << 20):
        digest.update(part)
        seen += len(part)
    if seen != size:
        raise OSError(errno.EIO, f"{seen} bytes read of {size}")
    return blocks, digest.hexdigest()


def describe(top, path, sums):
    """The columns of one name, but for `names`, which needs all of them."""
    full = os.path.join(top, path) if path else top
    st = os.lstat(full)
    kind = KINDS[stat.S_IFMT(st.st_mode)]
    target, flags, blocks, digest = "-", "-", "-", "-"
    if kind == "link":
        target = plain(os.readlink(full))
    elif kind in ("char", "block"):
        target = f"{os.major(st.st_rdev)}:{os.minor(st.st_rdev)}"
    elif kind in ("file", "dir"):
        fd = os.open(full, os.O_RDONLY | os.O_NOFOLLOW | os.O_NOATIME | os.O_CLOEXEC)
        try:
            flags = flags_of(fd)
            if kind == "file":
                blocks, digest = bytes_of(fd, st.st_size, sums)
        finally:
            os.close(fd)
    return (
        *(kind, f"{stat.S_IMODE(st.st_mode):04o}", f"{st.st_uid}:{st.st_gid}"),
        "-" if kind == "dir" else str(st.st_size),
        *(moment(st.st_mtime_ns), moment(st.st_atime_ns), target, flags, xattrs_of(full)),
        (st.st_dev, st.st_ino, st.st_nlink),
        *(blocks, digest),
    )


def describe_all(top, paths, sums):
    """describe for a chunk of names; an error names the one it met."""
    out = []
    for path in paths:
        try:
            out.append(describe(top, path, sums))
        except (OSError, KeyError) as e:
            raise RuntimeError(f"{plain(path)}: {e}") from None
    return out


def walk(top):
    """Every name below top, and top itself as the empty one, sorted."""
    device, names, todo = os.lstat(top).st_dev, [b""], [b""]
    while todo:
        where = todo.pop()
        with os.scandir(os.path.join(top, where) if where else top) as entries:
            for entry in entries:
                path = os.path.join(where, entry.name) if where else entry.name
                names.append(path)
                if entry.is_dir(follow_symlinks=False):
                    if entry.stat(follow_symlinks=False).st_dev != device:
                        raise RuntimeError(f"{plain(path)}: another volume is mounted there")
                    todo.append(path)
    names.sort()
    return names


def make_list(top, out, sums, say=None):
    """Write the list of top to out; returns how many names it has. `say` is
    told every ten seconds how far it is."""
    top = os.fsencode(top)
    names = walk(top)
    chunks = [names[i : i + CHUNK] for i in range(0, len(names), CHUNK)]
    # Each worker reads one file at a time, so a few more than processors help.
    workers = (os.cpu_count() or 1) + 2
    fork = multiprocessing.get_context("fork")
    first, done, told = {}, 0, time.monotonic()
    with (
        concurrent.futures.ProcessPoolExecutor(workers, fork) as pool,
        open(out, "w", encoding="ascii") as f,
    ):
        print(HEAD, file=f)
        ends = pool.map(describe_all, [top] * len(chunks), chunks, [sums] * len(chunks))
        for chunk, columns in zip(chunks, ends, strict=True):
            for path, row in zip(chunk, columns, strict=True):
                device, inode, links = row[9]
                here = "/" + plain(path)
                if row[0] == "dir":
                    same = "-"
                else:
                    one = here if links == 1 else first.setdefault((device, inode), here)
                    same = f"{links}:{one}"
                print(here, *row[:9], same, *row[10:], file=f)
            done += len(chunk)
            if say and time.monotonic() - told >= TELL:
                told = time.monotonic()
                say(f"listed: {done} of {len(names)} names")
        print(f"end {len(names)}", file=f)
        f.flush()
        os.fsync(f.fileno())
    return len(names)


def rows(path):
    """The rows of a list, in order; an error for a list that is not whole."""
    with open(path, encoding="ascii") as f:
        if f.readline().rstrip("\n") != HEAD:
            raise RuntimeError(f"{path} is no list of this vollist")
        count = 0
        for line in f:
            words = line.rstrip("\n").split(" ")
            if words[0] == "end":
                if words != ["end", str(count)] or f.read().strip("\n"):
                    raise RuntimeError(f"{path} does not end where its count says")
                return
            if len(words) != len(COLUMNS):
                raise RuntimeError(f"{path}, name {count + 1}: a line of {len(words)} columns")
            count += 1
            yield words
    raise RuntimeError(f"{path} is cut short")


def differs(old, new):
    """The columns in which two rows differ. A file with holes may lose them;
    one without must not get any."""
    out = [n for n, (a, b) in enumerate(zip(old, new, strict=True)) if a != b]
    if old[11] == "holes" and 11 in out:
        out.remove(11)
    return out


def key(row):
    """The bytes of a row's name, by which a list is sorted."""
    head, *rest = row[0].split("%")
    return head.encode() + b"".join(bytes([int(r[:2], 16)]) + r[2:].encode() for r in rest)


def attributes(path):
    """The names of the attributes in a list, each with how many names have it."""
    count = {}
    for row in rows(path):
        for pair in row[9].split(",") if row[9] != "-" else ():
            name = pair.split("=")[0]
            count[name] = count.get(name, 0) + 1
    return sorted(count.items())


def pairs(old_path, new_path):
    """The rows of two lists side by side, None where one lacks the name."""
    olds, news = rows(old_path), rows(new_path)
    old, new = next(olds, None), next(news, None)
    while old or new:
        if new is None or (old and key(old) < key(new)):
            yield old, None
            old = next(olds, None)
        elif old is None or key(new) < key(old):
            yield None, new
            new = next(news, None)
        else:
            yield old, new
            old, new = next(olds, None), next(news, None)


def compare(old_path, new_path, but=(), sums=True):
    """Print what differs, of the first hundred names; returns how many differ
    and how many are the same."""
    but, same, bad = {"/" + plain(os.fsencode(p.strip("/"))) for p in but}, 0, 0
    for old, new in pairs(old_path, new_path):
        if old is None or new is None:
            bad += 1
            if bad <= SHOWN:
                print(f"only in {old_path if old else new_path}: {(old or new)[0]}")
            continue
        columns = [] if old[0] in but else differs(old, new)
        if not sums and 12 in columns:
            columns.remove(12)
        for n in columns if bad < SHOWN else ():
            print(f"{old[0]}: {COLUMNS[n]}: {old[n]} became {new[n]}")
        bad, same = bad + bool(columns), same + (not columns)
    return bad, same


ACL = struct.pack("<I", 2) + b"".join(  # user::rw-, user:1:r--, group::r--, mask, other
    struct.pack("<HHI", *entry)
    for entry in ((1, 6, 0xFFFFFFFF), (2, 4, 1), (4, 4, 0xFFFFFFFF), (16, 4, 0xFFFFFFFF))
    + ((32, 0, 0xFFFFFFFF),)
)
PROBES = (
    ("user.probe", b"1"),
    ("trusted.probe", b"\0\xff"),
    ("security.probe", b"3"),
    ("system.posix_acl_access", ACL),
)


def probe(where, again):
    """Make a file with an attribute of each kind, or read it again."""
    path = os.path.join(where, "vollist-probe")
    if not again:
        with open(path, "xb"):
            pass
        for name, value in PROBES:
            os.setxattr(path, name, value)
    shown = xattrs_of(path).split(",")
    return [n for n, value in PROBES if f"{n}={value.hex()}" not in shown]


def main():
    parser = argparse.ArgumentParser(usage=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    sub = commands.add_parser("list")
    sub.add_argument("-n", dest="names", action="store_true")
    sub.add_argument("directory")
    sub.add_argument("list")
    sub = commands.add_parser("attributes")
    sub.add_argument("list")
    sub = commands.add_parser("compare")
    sub.add_argument("-n", dest="names", action="store_true")
    sub.add_argument("old")
    sub.add_argument("new")
    sub.add_argument("but", nargs="*")
    sub = commands.add_parser("probe")
    sub.add_argument("-r", dest="again", action="store_true")
    sub.add_argument("directory")
    args = parser.parse_args()
    try:
        if args.command == "list":
            count = make_list(args.directory, args.list, not args.names)
            print(f"vollist: {count} names of {args.directory}")
            return 0
        if args.command == "compare":
            bad, same = compare(args.old, args.new, args.but, not args.names)
            print(f"vollist: result: {same} names the same, {bad} not")
            return 1 if bad else 0
        if args.command == "attributes":
            for name, count in attributes(args.list):
                print(name, count)
            return 0
        missing = probe(args.directory, args.again)
        if missing:
            print(f"vollist: not shown here: {' '.join(missing)}", file=sys.stderr)
        return 1 if missing else 0
    except (OSError, RuntimeError) as e:
        print(f"vollist: {e}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
