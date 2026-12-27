#!/usr/bin/env python3
"""run.py: cut a grow by resize2fs at every write, and see whether growroot run
again grows the volume and keeps its files.

Usage: python3 -I run.py BUILD [KIND...]

BUILD is a directory in which e2fsprogs with the patches of vendor/e2fsprogs was
built for the host, with debugfs. A KIND is one of KINDS below; all of them
without one, which takes some two minutes with twelve processors.

resize2fs grows a volume with 40 files while writes.c records what it writes. A
state is the volume before the grow with the first N writes, for each N, or with
those up to a flush and some of the writes up to the next one, chosen at random,
since a disk may keep any of them. again.c does to each what growroot does. The
state is right when the volume was grown, checks clean and has every file. Then
the second run is cut in the same way, for some of the first cuts, and a volume
with a real fault is given to growroot, which must refuse it and write nothing.
It ends with 0 when no state went wrong.
Everything it makes is in a directory of TMPDIR, best on a tmpfs, that goes at
the end.
"""
import collections
import concurrent.futures
import functools
import hashlib
import os
import random
import shutil
import signal
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.join(HERE, "../../..")
ETC = os.path.join(REPO, "vendor/e2fsprogs")

# A kind of volume: mke2fs's words, and the MiB before and after the grow.
KINDS = {
    "ext2-1k": ("-t ext2 -b 1024", 16, 96),
    "ext2-4k": ("-t ext2 -b 4096", 128, 700),
    "ext3-4k": ("-t ext3 -b 4096", 128, 700),
    "ext4-1k": ("-t ext4 -b 1024", 16, 96),
    "ext4-1k-one": ("-t ext4 -b 1024", 6, 8),
    "ext4-1k-far": ("-t ext4 -b 1024", 16, 600),
    "ext4-4k": ("-t ext4 -b 4096", 128, 700),
    "ext4-4k-one": ("-t ext4 -b 4096", 40, 100),
    "ext4-4k-two": ("-t ext4 -b 4096", 200, 700),
    "ext4-4k-uninit": ("-t ext4 -b 4096 -O uninit_bg,^metadata_csum", 256, 900),
    "ext4-4k-huge": ("-t ext4 -T huge", 256, 900),
}

TEAR = "tear"  # not a command of debugfs: a wrong checksum of the superblock
DAMAGE = {
    "a lost inode": ["clri a/f0"],
    "a lost name": ["unlink a/f2"],
    "a wrong count of links": ["sif a/f4 links_count 5"],
    "a wrong block": ["sif a/f6 block[0] 0x7fffffff"],
    "a wrong count of blocks": ["sif a/f8 blocks 2"],
    "a lost directory": ["clri a/b"],
    "a lost inode and a cut": ["clri a/f0", "sif <7> block[DIND] 0"],
    "a lost inode and a torn superblock": ["clri a/f0", TEAR],
}

say = functools.partial(print, flush=True)


class Tools:
    """The programs of a build, and the two of this directory."""

    def __init__(self, build, work):
        self.build, self.work = os.path.abspath(build), work
        self.env = dict(os.environ, LC_ALL="C", E2FSPROGS=self.build,
                        MKE2FS_CONFIG=os.path.join(ETC, "mke2fs.conf"),
                        E2FSCK_CONFIG=os.path.join(ETC, "e2fsck.conf"))
        for source, words in (("writes.c", ["-shared", "-fPIC"]),
                              ("again.c", ["-I" + os.path.join(REPO, "utils"),
                                           os.path.join(REPO, "utils/gptdisk.c")])):
            subprocess.run(["cc", "-O2", "-o", os.path.join(work, source[:-2]),
                            os.path.join(HERE, source), *words], check=True)

    def run(self, *argv, **env):
        """Run a program and return its status and what it said. One that does
        not end in 10 s is killed and has the status 99."""
        with tempfile.TemporaryFile() as said:
            p = subprocess.Popen(argv, env=dict(self.env, **env), stdin=subprocess.DEVNULL,
                                 stdout=said, stderr=subprocess.STDOUT, start_new_session=True)
            try:
                status = p.wait(10)
            except subprocess.TimeoutExpired:
                os.killpg(p.pid, signal.SIGKILL)
                p.wait()
                status = 99
            said.seek(0)
            return status, said.read().decode(errors="replace")

    def debugfs(self, image, command, *words):
        """Run a command of debugfs."""
        return self.run(self.build + "/debugfs/debugfs", *words, "-R", command, image)

    def again(self, image, **env):
        """Run growroot's steps on a volume whose entry has its size already."""
        return self.run(self.work + "/again", image, **env)

    def files(self, image):
        """Return a digest of the names and the bytes of a volume's files."""
        digest, out = hashlib.sha256(), image + ".files"
        os.mkdir(out)
        self.debugfs(image, "rdump / " + out)
        for where, dirs, names in os.walk(out):
            dirs.sort()
            for name in sorted(names):
                path = os.path.join(where, name)
                with open(path, "rb") as f:
                    digest.update(os.path.relpath(path, out).encode() + b"\0" + f.read())
        shutil.rmtree(out)
        return digest.digest()

    def writes(self, image, run):
        """Call `run` with the words that have writes.c record the writes to
        `image`; return its answer and the writes, None for a flush."""
        log, ops, at = image + ".writes", [], 0
        said = run(LD_PRELOAD=self.work + "/writes.so", WRITES_OF=image, WRITES_TO=log)
        with open(log, "ab+") as f:
            f.seek(0)
            raw = f.read()
        os.unlink(log)
        while at < len(raw):
            where, n = struct.unpack_from("<QQ", raw, at)
            ops.append((where, raw[at + 16:at + 16 + n]) if n else None)
            at += 16 + n
        return said, ops


def copy(old, new, writes=()):
    """Copy a sparse file, and write to the copy."""
    subprocess.run(["cp", "--sparse=always", old, new], check=True)
    with open(new, "r+b") as f:
        for at, data in writes:
            f.seek(at)
            f.write(data)
    return new


def tear(image):
    """Change the last word of a superblock, where ext4 has its checksum."""
    with open(image, "r+b") as f:
        f.seek(2044)
        word = f.read(4)
        f.seek(2044)
        f.write(bytes(b ^ 0x5a for b in word))


def cuts(ops, rnd):
    """Yield a name and the writes of each state that a cut can leave."""
    before, part, epoch = [], [], 0
    done = [op for op in ops if op]
    for n in range(len(done) + 1):
        yield "after write %d" % n, done[:n]
    for op in ops + [None]:
        if op:
            part.append(op)
            continue
        for k in range(min(24, 2 * len(part)) if len(part) > 1 else 0):
            share = rnd.choice((.2, .5, .8))
            yield ("some of flush %d, %d" % (epoch, k),
                   before + [w for w in part if rnd.random() < share])
        before, part, epoch = before + part, [], epoch + 1


def judge(tools, base, want, name, writes):
    """Give growroot one state and return what went wrong, or nothing."""
    image = copy(base, "%s.%s" % (base, name.replace(" ", "-")), writes)
    status, said = tools.again(image)
    if status:
        wrong = said.strip().splitlines()[-1].split(": ", 2)[-1].split(";")[0]
    elif tools.run(tools.build + "/e2fsck/e2fsck", "-fn", image)[0]:
        wrong = "grown and not clean"
    else:
        wrong = "" if tools.files(image) == want else "grown and a file lost"
    os.unlink(image)
    return wrong


def judge_all(tools, pool, base, want, what, states):
    """Judge states side by side, say how many went wrong and return that."""
    names, writes = zip(*states)
    wrong = collections.defaultdict(list)
    for name, w in zip(names, pool.map(lambda s: judge(tools, base, want, *s),
                                       zip(names, writes))):
        if w:
            wrong[w].append(name)
    say("  %s: %d states, %d not grown, clean and whole" %
        (what, len(names), sum(map(len, wrong.values()))))
    for w, where in wrong.items():
        say("    %d: %s: %s" % (len(where), w, ", ".join(where[:3])))
    return sum(map(len, wrong.values()))


def kind(tools, pool, name):
    """Cut a grow of one kind of volume, and the run after it; return how many
    states went wrong."""
    words, before, after = KINDS[name]
    rnd, bad = random.Random(7193), 0
    base = os.path.join(tools.work, name)
    source = base + ".source"
    os.makedirs(source + "/a/b")
    for i in range(40):
        with open("%s/a/%sf%d" % (source, "b/" if i % 2 else "", i), "wb") as f:
            f.write(rnd.randbytes(rnd.randrange(1, 150000)))
    status, said = tools.run(tools.build + "/misc/mke2fs", "-q", "-F", *words.split(), "-d",
                             source, base, "%dM" % before)
    if status:
        sys.exit("run.py: mke2fs: " + said)
    shutil.rmtree(source)
    os.truncate(base, after << 20)
    want = tools.files(base)
    grown = copy(base, base + ".grown")
    (status, said), ops = tools.writes(
        grown, lambda **env: tools.run(tools.build + "/resize/resize2fs", grown, **env))
    os.unlink(grown)
    if status:
        sys.exit("run.py: resize2fs: " + said)
    done = [op for op in ops if op]
    say("%s: %d writes, %d flushes" % (name, len(done), len(ops) - len(done)))
    bad += judge_all(tools, pool, base, want, "cut once", list(cuts(ops, rnd)))

    twice = []
    for n in sorted(rnd.sample(range(2, len(done)), min(8, len(done) - 2))):
        first = copy(base, base + ".first", done[:n])
        (status, said), more = tools.writes(first, lambda **env: tools.again(first, **env))
        os.unlink(first)
        more = [op for op in more if op]
        twice += [("after writes %d and %d" % (n, k), done[:n] + more[:k])
                  for k in range(0, len(more) + 1, max(1, len(more) // 30))]
    bad += judge_all(tools, pool, base, want, "cut twice", twice)

    for what, commands in DAMAGE.items():
        image = copy(base, base + ".damage")
        for command in commands:
            if command == TEAR:
                tear(image)
            else:
                tools.debugfs(image, command, "-w")
        with open(image, "rb") as f:
            old = hashlib.file_digest(f, "sha256").digest()
        status, said = tools.again(image)
        with open(image, "rb") as f:
            same = hashlib.file_digest(f, "sha256").digest() == old
        os.unlink(image)
        if status == 0 or not same:
            say("  %s: status %d, %s" % (what, status, "as it was" if same else "written"))
            bad += 1
    os.unlink(base)
    return bad


def main():
    names = sys.argv[2:] or list(KINDS)
    if len(sys.argv) < 2 or set(names) - set(KINDS):
        sys.exit("usage: run.py BUILD [%s]..." % "|".join(KINDS))
    with tempfile.TemporaryDirectory(prefix="cut-grow.") as work:
        tools = Tools(sys.argv[1], work)
        os.rename(work + "/writes", work + "/writes.so")
        with concurrent.futures.ThreadPoolExecutor(12) as pool:
            bad = sum(kind(tools, pool, name) for name in names)
    say("wrong: %d" % bad)
    sys.exit(bad != 0)


main()
