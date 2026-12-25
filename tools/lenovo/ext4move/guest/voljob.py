"""voljob: what the guest does, one job a start, then it is off.

/job/job.json names the job, or a test's program that has it, and /notes is the caller's directory, where the
lists and the answer go. The disks are found by their serials: `old`, `root`
and `new`. The answer is a file that repeats the caller's token, so that an
earlier one is never taken for it.
"""

import contextlib
import fcntl
import hashlib
import importlib
import json
import os
import struct
import subprocess
import sys
import time
import traceback

sys.path.insert(0, os.path.dirname(os.path.realpath(__file__)))
import vollist  # noqa: E402

# Named one by one, so that no mke2fs.conf decides. Rach2 writes all of them.
FEATURES = (
    *("has_journal", "ext_attr", "resize_inode", "dir_index", "orphan_file"),
    *("filetype", "extent", "64bit", "flex_bg", "metadata_csum_seed"),
    *("sparse_super", "large_file", "huge_file", "dir_nlink", "extra_isize"),
    "metadata_csum",
)
KIB_PER_INODE = 32
SETFLAGS = 0x40086602
ROOT_SUM = "/notes/root.sum"
STARTED = time.monotonic()


class Fault(Exception):
    """The job cannot be done; the text says why."""


def say(text):
    print(f"voljob: {time.monotonic() - STARTED:.0f} s: {text}", flush=True)


def run(*words, good=(0,), **more):
    """Run a program and return what it printed; Fault when it fails."""
    done = subprocess.run(words, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False, **more)
    text = done.stdout.decode("utf-8", "backslashreplace")
    if done.returncode not in good:
        raise Fault(f"{' '.join(words[:3])} ends with {done.returncode}: {text.strip()[-1500:]}")
    return text


def disk(serial):
    """The device of the disk with this serial."""
    for name in os.listdir("/sys/block"):
        with contextlib.suppress(OSError), open(f"/sys/block/{name}/serial", encoding="ascii") as f:
            if f.read().strip() == serial:
                return "/dev/" + name
    raise Fault(f"there is no disk {serial}")


def forget():
    """Drop what is cached, so that the next reading is the disk's."""
    run("sync")
    with open("/proc/sys/vm/drop_caches", "w", encoding="ascii") as f:
        f.write("3")


@contextlib.contextmanager
def mounted(device, where, options):
    """An ext volume, by the ext4 driver, which also tells holes in ext2."""
    run("mount", "-t", "ext4", "-o", options, device, where)
    try:
        yield where
    except BaseException:
        # What went wrong is the answer, and not that a file is still open.
        run("umount", "-l", where, good=(0, 1))
        raise
    run("umount", where)


READ = "ro,noload,noatime,nodev,nosuid,noexec"
WRITE = "rw,noatime,nodev,nosuid,noexec"


@contextlib.contextmanager
def looped(path, writable=False):
    """A file inside a mounted volume as a device."""
    device = run("losetup", "-f").strip()
    run("losetup", *(() if writable else ("-r",)), device, path)
    try:
        yield device
    except BaseException:
        run("losetup", "-d", device, good=(0, 1))
        raise
    run("losetup", "-d", device)


def judge_kernel():
    """That this kernel shows every kind of attribute, read back from a disk."""
    image = "/tmp/probe.img"
    with open(image, "wb") as f:
        f.truncate(32 << 20)
    run("mke2fs", "-q", "-F", "-t", "ext4", image)
    os.makedirs("/tmp/probe", exist_ok=True)
    for options, again in ((WRITE, False), (READ, True)):
        with looped(image, not again) as device, mounted(device, "/tmp/probe", options) as where:
            if missing := vollist.probe(where, again):
                raise Fault(f"this kernel does not show {' '.join(missing)}")
    os.unlink(image)


def head(device):
    """The superblock's fields as dumpe2fs names them."""
    lines = run("dumpe2fs", "-h", device).splitlines()
    return {k.strip(): v.strip() for k, _, v in (line.partition(":") for line in lines)}


def judge(device):
    """That e2fsck finds nothing to say about the volume."""
    text = run("e2fsck", "-fn", device)
    say(f"e2fsck -fn: {text.strip().splitlines()[-1]}")


def listed(where, name, sums=True):
    """Write the list of a mounted volume into the notes, under its name only
    once it is whole."""
    path = "/notes/" + name
    forget()
    count = vollist.make_list(where, path + ".making", sums, say)
    os.replace(path + ".making", path)
    say(f"{name}: {count} names")
    return path


def same(old, new, but=(), sums=True):
    """That two lists say the same."""
    bad, count = vollist.compare(old, new, but, sums)
    if bad:
        raise Fault(f"{bad} names of {os.path.basename(new)} differ from {os.path.basename(old)}")
    say(f"{os.path.basename(new)}: {count} names as in {os.path.basename(old)}")


def make(device, old, inodes):
    """Make an empty ext4 volume that keeps the old one's label, UUID, share
    of reserved blocks and answer to errors."""
    blocks = int(old["Block count"])
    share = 100 * int(old["Reserved block count"]) / blocks
    errors = {"Continue": "continue", "Remount read-only": "remount-ro", "Panic": "panic"}
    label = old["Filesystem volume name"]
    run(
        *("mke2fs", "-q", "-F", "-t", "ext4", "-O", "none," + ",".join(FEATURES)),
        *("-b", "4096", "-I", "256", "-N", str(inodes), "-m", f"{share:.6f}"),
        *("-L", "" if label == "<none>" else label, "-U", old["Filesystem UUID"]),
        *("-e", errors[old["Errors behavior"]]),
        *("-E", "lazy_itable_init=0,lazy_journal_init=0", device),
        env={**os.environ, "MKE2FS_CONFIG": "/dev/null"},
    )
    new = head(device)
    if set(new["Filesystem features"].split()) != set(FEATURES):
        raise Fault(f"the volume was made with {new['Filesystem features']}")
    for field in ("Filesystem UUID", "Filesystem volume name", "Block count", "Errors behavior"):
        if new[field] != old[field]:
            raise Fault(f"{field} became {new[field]}, not {old[field]}")
    say(f"made: {new['Block count']} blocks, {new['Inode count']} inodes, journal {new['Total journal size']}")


def raw_name(text):
    """A name of a list as bytes, without its first slash."""
    return vollist.key([text])[1:]


def copy(old, new, names, but=()):
    """Copy every file of old to new. A file with holes goes first, sparsely;
    the rest are written whole, so that one without holes gets none."""
    with open("/tmp/holes", "wb") as f:
        for row in vollist.rows(names):
            if row[11] == "holes" and row[0] not in but:
                f.write(raw_name(row[0]) + b"\0")
    # -U keeps the times of reading; the volumes are mounted without them.
    words = ("rsync", "-aHAXU", "--numeric-ids", *(f"--exclude={name}" for name in but))
    run(*words, "-S", "--from0", "--files-from=/tmp/holes", old + "/", new + "/")
    say("copied: the files with holes")
    run(*words, old + "/", new + "/")
    say("copied: the rest")


def set_flags(path, keep, bits):
    """Give a file these flags, and of those it has the ones in keep."""
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NOATIME)
    try:
        had = struct.unpack("I", fcntl.ioctl(fd, vollist.GETFLAGS, bytes(4)))[0]
        fcntl.ioctl(fd, SETFLAGS, struct.pack("I", had & keep | bits))
    finally:
        os.close(fd)


def finish(new, names):
    """Set from the list what rsync leaves: the times of a directory's
    reading, which its copying changed, and then the flags. A file with the
    flag i or a takes no times any more, and may have a second name."""
    flags = {letter: bit for bit, letter in vollist.LETTERS.items()}
    top, count = os.fsencode(new), 0
    for row in vollist.rows(names):
        times = tuple(int(s) * 10**9 + int(ns) for s, ns in (row[n].split(".") for n in (6, 5)))
        os.utime(os.path.join(top, raw_name(row[0])), ns=times, follow_symlinks=False)
    for row in vollist.rows(names):
        if row[8] == "-":
            continue
        letters, _, other = row[8].partition("+")
        bits = sum(flags[c] for c in letters) | int(other or "0", 16)
        set_flags(os.path.join(top, raw_name(row[0])), vollist.OWN, bits)
        count += 1
    say(f"set: the times, and the flags of {count} names")


def put_image(device, old, new):
    """Write a disk's bytes into a new file, every block of it, with the rights,
    owner and attributes of the old one. Returns the bytes' sum."""
    st, digest = os.lstat(old), hashlib.sha256()
    with open(device, "rb", buffering=0) as f, open(new, "xb", buffering=0) as to:
        os.posix_fallocate(to.fileno(), 0, st.st_size)
        left = st.st_size
        while left:
            part = f.read(min(left, 1 << 20))
            if not part:
                raise Fault(f"the root image ends {left} bytes early")
            digest.update(part)
            to.write(part)
            left -= len(part)
        os.fchown(to.fileno(), st.st_uid, st.st_gid)
        os.fchmod(to.fileno(), st.st_mode & 0o7777)
        for name in os.listxattr(old):
            os.setxattr(to.fileno(), name, os.getxattr(old, name))
        os.fsync(to.fileno())
    return digest.hexdigest()


def note_sum(device):
    """Leave the sum of the root image that was made, for the step after."""
    digest = hashlib.sha256()
    with open(device, "rb", buffering=0) as f:
        while part := f.read(1 << 20):
            digest.update(part)
    with open(ROOT_SUM, "w", encoding="ascii") as f:
        f.write(digest.hexdigest() + "\n")
        f.flush()
        os.fsync(f.fileno())


def noted_sum():
    """The sum that note_sum left."""
    try:
        with open(ROOT_SUM, encoding="ascii") as f:
            return f.read().strip()
    except FileNotFoundError:
        raise Fault("there is no sum of the root image; `root` makes both") from None


def row_of(names, path):
    """The row of one name of a list."""
    for row in vollist.rows(names):
        if row[0] == path:
            return row
    raise Fault(f"{path} is not in {os.path.basename(names)}")


def job_list(_):
    """Step 3: the old volume's list, and its names a second time."""
    device = disk("old")
    judge(device)
    with mounted(device, "/old", READ) as where:
        names = listed(where, "old.list")
        same(names, listed(where, "old.names", sums=False), sums=False)
    os.unlink("/notes/old.names")
    for name, count in vollist.attributes(names):
        say(f"attribute {name}: {count} names")


def job_root(job):
    """Step 4: the root image made new, by the same steps as the volume."""
    device = disk("root")
    with mounted(disk("old"), "/old", READ) as volume, looped(volume + job["root"]) as image:
        judge(image)
        fields = head(image)
        with mounted(image, "/tmp/root", READ) as where:
            names = listed(where, "root-old.list")
            make(device, fields, int(fields["Inode count"]))
            with mounted(device, "/new", WRITE) as new:
                copy(where, new, names)
                finish(new, names)
    look_again(device, names, "root-new.list")
    note_sum(device)


def look_again(device, names, name, but=()):
    """That a new volume is clean and has the list of the old one."""
    judge(device)
    with mounted(device, "/new", READ) as where:
        new = listed(where, name)
    same(names, new, but)
    return new


def job_new(job):
    """Step 5: the new volume, with the new root image under its old name."""
    device, names, root = disk("new"), "/notes/old.list", job["root"]
    old = disk("old")
    fields = head(old)
    used = int(fields["Inode count"]) - int(fields["Free inodes"])
    inodes = max(int(fields["Block count"]) * 4 // KIB_PER_INODE, used * 5 // 4)
    if row_of(names, root)[10] != f"1:{root}":
        raise Fault(f"{root} has more than one name")
    noted = noted_sum()
    make(device, fields, inodes)
    with mounted(old, "/old", READ) as where, mounted(device, "/new", WRITE) as new:
        copy(where, new, names, (root,))
        digest = put_image(disk("root"), where + root, new + root)
        say(f"{root}: {digest}")
        if digest != noted:
            raise Fault(f"the file for {root} is not the root image that `root` made")
        finish(new, names)
    made = row_of(look_again(device, names, "new.list", (root,)), root)
    was = row_of(names, root)
    if made[11:] != ["whole", digest]:
        raise Fault(f"{root} is {made[11]} with the sum {made[12]}, not whole with {digest}")
    if was[:11] != made[:11]:
        raise Fault(f"{root} has not the old one's rights, size, times and attributes")


JOBS = {"list": job_list, "root": job_root, "new": job_new}


def main():
    with open("/job/job.json", encoding="ascii") as f:
        job = json.load(f)
    os.makedirs("/tmp/root", exist_ok=True)
    try:
        judge_kernel()
        if "program" in job:
            importlib.import_module(job["program"]).run(job)
        else:
            JOBS[job["job"]](job)
        answer = "done"
    except (Fault, OSError, RuntimeError, KeyError, ValueError) as e:
        if not isinstance(e, Fault):
            traceback.print_exc()
        answer = str(e) if isinstance(e, Fault) else f"{type(e).__name__}: {e}"
    say(f"result: {answer}")
    with open("/notes/answer.making", "w", encoding="utf-8", errors="backslashreplace") as f:
        json.dump({"token": job["token"], "answer": answer}, f)
        f.flush()
        os.fsync(f.fileno())
    os.replace("/notes/answer.making", "/notes/answer")


if __name__ == "__main__":
    main()
