#!/usr/bin/env python3
"""oldcut.py: cut the power while an older system writes its root, and start
each cut disk with a newer recovery system beside it.

The disk is the older checkout's sealed disk, `rach2-sealed.disk`: GRUB, its
menu, its kernel in both slots and its metal root on partition 3, whose init is
init-metal, as the GNU root's is. Partition 2 gets the newer checkout's
recovery, `boot/recovery` and `boot/recovery.krffs`. The load, load.sh beside
this file, runs on the older system at its console while QEMU's blklogwrites
driver logs every write and flush of the disk. A cut keeps what the last flush
covered and a random part of what came after it, as ext2cut's replay.py cuts;
half the cuts are just before a flush, where the most writes are in flight.

Each cut disk is started three ways:
* as it is, through GRUB, with the newer recovery on partition 2: which system
  comes up, whether it arms recovery's check, and what the check says;
* by the newer recovery's check alone, with `rach2.fsck=UUID` as the older
  `bootctl fsck` arms it, and then the older system through GRUB, ten times in
  a row on every third cut and once on the others, each start ending in
  `poweroff`;
* by the older recovery's check alone, to compare.
After each, the host reads partition 3: `e2fsck -fn`, its features, every file
the load synced and has not changed since, with its bytes, mode and owner,
every file the load and the system did not touch, and every file of the load,
which must hold lines of its own and no other file's.

RACH2_OLD and RACH2_NEW name the two checkouts, each with `make ARCH=x86_64
rach2-sealed-disk` (the older) and `make ARCH=x86_64 rach2-recovery
rach2-recovery-image` (the newer) built. It needs qemu-system-x86_64 with KVM,
mtools, debugfs, dumpe2fs and e2fsck.

Usage: python3 -I oldcut.py WORK load [ROUNDS]
       python3 -I oldcut.py WORK cuts [N] [SEED]

`load` makes WORK/base.disk and runs the load on a copy, keeping its log,
console and notes; `cuts` cuts it N times from SEED and writes each cut's
WORK/cut-NNN/result.json, keeping the disk of a cut with a fault.
"""

import hashlib
import json
import os
import random
import re
import shutil
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
NEW = os.environ.get("RACH2_NEW", "")
OLD = os.environ.get("RACH2_OLD", "")
if not (os.path.isdir(NEW) and os.path.isdir(OLD)):
    sys.exit("oldcut: RACH2_OLD and RACH2_NEW must name two built checkouts")
sys.path.insert(0, NEW + "/tests/system/ext2cut")
from replay import parse, prefix  # noqa: E402

OLD_DISK = OLD + "/build/x86_64/images/rach2-sealed.disk"
REC = {"new": (NEW + "/build/x86_64/rach2-recovery/kernel",
               NEW + "/build/x86_64/images/rach2-recovery.krffs"),
       "old": (OLD + "/build/x86_64/rach2-recovery/kernel",
               OLD + "/build/x86_64/images/rach2-recovery.krffs")}
PASSWORD = OLD + "/krffs/rach2_demo_password"
P2, P2LEN = 133120 * 512, 131072 * 512
P3, P3LEN = 266240 * 512, 2097152 * 512
DESK = "/home/test/desk/"
SILENCE = 120


class Failed(Exception):
    pass


def run(*argv, **kw):
    return subprocess.run(argv, check=True, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT, **kw).stdout.decode(errors="replace")


class Machine:
    """A QEMU on a raw disk, with its console in `log`."""

    def __init__(self, disk, logfile, wlog=None, kernel=None, append=None, noreboot=False):
        argv = ["qemu-system-x86_64", "-nodefaults", "-display", "none", "-accel", "kvm",
                "-cpu", "host", "-m", "1G", "-smp", "2", "-serial", "stdio", "-monitor", "none",
                "-nic", "user,model=virtio-net-pci"]
        if wlog:
            open(wlog, "wb").close()
            argv += ["-blockdev", "driver=file,filename=%s,node-name=disk" % disk,
                     "-blockdev", "driver=file,filename=%s,node-name=log" % wlog,
                     "-blockdev", "driver=blklogwrites,file=disk,log=log,log-sector-size=512,"
                     "node-name=cut", "-device", "virtio-blk-pci,drive=cut"]
        else:
            argv += ["-drive", "file=%s,format=raw,if=virtio" % disk]
        if kernel:
            argv += ["-kernel", kernel[0], "-initrd", kernel[1], "-append", append]
        if noreboot:
            argv += ["-no-reboot"]
        self.log = open(logfile, "a", encoding="utf-8")
        self.text = ""
        self.seen = 0
        self.heard = time.monotonic()
        self.qemu = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                     stderr=subprocess.STDOUT)
        threading.Thread(target=self.listen, daemon=True).start()

    def listen(self):
        while True:
            got = os.read(self.qemu.stdout.fileno(), 65536)
            if not got:
                return
            got = got.decode(errors="replace").replace("\r", "")
            self.log.write(got)
            self.log.flush()
            self.text += got
            self.heard = time.monotonic()

    def expect(self, want, never=None):
        while True:
            ended = self.qemu.poll() is not None
            text = self.text[self.seen:]
            found = re.search(want, text)
            bad = re.search(never, text) if never else None
            if bad and (not found or bad.start() < found.start()):
                raise Failed("'%s' came before '%s'" % (bad.group(), want))
            if found:
                self.seen += found.end()
                return found
            if ended:
                time.sleep(0.2)
                if re.search(want, self.text[self.seen:]):
                    continue
                raise Failed("the machine ended before '%s'" % want)
            if time.monotonic() - self.heard > SILENCE:
                raise Failed("%d s of silence before '%s'" % (SILENCE, want))
            time.sleep(0.02)

    def type(self, line):
        self.qemu.stdin.write(line.encode() + b"\n")
        self.qemu.stdin.flush()

    def login(self):
        self.expect(r"(?m)^\S* ?login: ")
        time.sleep(1)
        self.type("root")
        self.expect("assword: ")
        with open(PASSWORD, encoding="ascii") as f:
            self.type(f.read().strip())
        self.expect("[#] ")
        self.type("stty -echo; PS1=; echo REA''DY")
        self.expect("READY\n")

    def do(self, line):
        begin = self.seen
        self.type(line + "; echo DO''NE $?")
        m = self.expect(r"(?m)^DONE ([0-9]+)$")
        return self.text[begin:self.seen], int(m.group(1))

    def wait(self, limit=120):
        try:
            self.qemu.wait(limit)
        except subprocess.TimeoutExpired:
            self.kill()
            raise Failed("the machine did not end in %d s" % limit)

    def kill(self):
        if self.qemu.poll() is None:
            self.qemu.kill()
            self.qemu.wait()


def p3_of(disk, out):
    """Copy partition 3 of `disk` to `out`."""
    with open(disk, "rb") as f, open(out, "wb") as g:
        f.seek(P3)
        left = P3LEN
        while left:
            b = f.read(min(left, 8 << 20))
            if not b:
                break
            g.write(b)
            left -= len(b)


def debugfs(img, cmds):
    """Run debugfs commands on `img`; return each command's output."""
    script = img + ".cmds"
    with open(script, "w") as f:
        f.write("\n".join(cmds) + "\n")
    out = subprocess.run(["debugfs", "-f", script, img], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT).stdout.decode(errors="replace")
    os.unlink(script)
    parts = re.split(r"(?m)^debugfs: ", out)[1:]
    return [p.split("\n", 1)[1] if "\n" in p else "" for p in parts]


def tree(img):
    """Every name of the ext2 volume `img`: path -> (kind, mode, uid, gid,
    size, digest), the digest of a regular file's bytes or a link's target."""
    found = {}
    level = ["/"]
    while level:
        outs = debugfs(img, ['ls -p "%s"' % d for d in level])
        nxt = []
        for d, out in zip(level, outs):
            for m in re.finditer(r"(?m)^/(\d+)/(\d+)/(\d+)/(\d+)/(.*)/(\d*)/$", out):
                ino, mode, uid, gid, name, size = m.groups()
                if name in (".", "..") or ino == "0":
                    continue
                path = (d.rstrip("/") + "/" + name)
                mode = int(mode, 8)
                kind = {0o040000: "d", 0o100000: "f", 0o120000: "l"}.get(mode & 0o170000, "o")
                found[path] = [kind, mode & 0o7777, int(uid), int(gid), int(size or 0), None, int(ino)]
                if kind == "d":
                    nxt.append(path)
        level = nxt
    dump = img + ".dump"
    shutil.rmtree(dump, ignore_errors=True)
    os.mkdir(dump)
    subprocess.run(["debugfs", "-R", "rdump / %s" % dump, img], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    for path, v in found.items():
        local = dump + path
        if v[0] == "f":
            try:
                with open(local, "rb") as f:
                    data = f.read()
                v[5] = hashlib.sha256(data).hexdigest()
                if path.startswith(DESK):
                    v.append(data)
            except OSError as e:
                v[5] = "unreadable: %s" % e.strerror
        elif v[0] == "l":
            try:
                v[5] = os.readlink(local)
            except OSError:
                v[5] = "?"
    shutil.rmtree(dump, ignore_errors=True)
    return found


def features(img):
    out = run("dumpe2fs", "-h", img)
    feats = re.search(r"(?m)^Filesystem features:\s*(.*)$", out).group(1).split()
    state = re.search(r"(?m)^Filesystem state:\s*(.*)$", out).group(1).strip()
    return feats, state


def fsck(img):
    p = subprocess.run(["e2fsck", "-fn", img], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    return p.returncode, p.stdout.decode(errors="replace")


LINE = re.compile(rb"^(\S+) v(\d+) line (\d+) \.+$")


def own_bytes(tag, data):
    """Say what of `data` is not lines of the file `tag` itself: None when all
    is, or a description. NUL bytes are counted apart."""
    zeros = 0
    for line in data.split(b"\n")[:-1] if data.endswith(b"\n") else data.split(b"\n"):
        if not line.strip(b"\0"):
            zeros += len(line) + 1
            continue
        m = LINE.match(line.lstrip(b"\0"))
        if not m or m.group(1).decode() != tag:
            return "foreign: %r" % line[:60]
        if line.startswith(b"\0"):
            zeros += len(line) - len(line.lstrip(b"\0"))
    return "zeros %d" % zeros if zeros else None


def tag_of(rel):
    """The name the load gives the file at `rel`, under DESK."""
    if rel.startswith("small/"):
        return "small." + rel[6:]
    if rel.startswith("keep/"):
        return "keep." + rel[5:]
    if rel in ("grow.log",):
        return "grow"
    if rel in ("doc.txt", "doc.txt.tmp"):
        return "doc"
    if rel in ("save.txt", "save.txt.new"):
        return "save"
    m = re.match(r"tree/(\d+)/a/b/c/leaf$", rel)
    if m:
        return "leaf." + m.group(1)
    return None


def judge(work, img, cut):
    """The faults of the root `img` after a cut at entry `cut` and its repair,
    and a summary."""
    notes = json.load(open(os.path.join(work, "notes.json")))
    base = json.load(open(os.path.join(work, "base-tree.json")))
    system = set(json.load(open(os.path.join(work, "system.json"))))
    entries, _ = parse(os.path.join(work, "log"))
    faults, info = [], []
    rc, out = fsck(img)
    feats, state = features(img)
    if rc != 0:
        faults.append("e2fsck -fn: %d: %s" % (rc, " | ".join(
            l for l in out.splitlines() if l and not l.startswith("Pass") and "e2fsck" not in l)[:400]))
    basefeats = json.load(open(os.path.join(work, "features.json")))
    if feats != basefeats:
        faults.append("features %s, were %s" % (feats, basefeats))
    if state != "clean":
        faults.append("state %s" % state)
    t = tree(img)
    # Files the load did not touch, and that the system does not write.
    for path, v in base.items():
        if path.startswith(DESK) or path in system:
            continue
        w = t.get(path)
        if w is None:
            faults.append("%s is gone" % path)
        elif w[:6] != v[:6] and not (v[0] == "d" and w[:4] == v[:4]):
            faults.append("%s was %s and is %s" % (path, v[:6], w[:6]))
    # Files synced before the cut and not changed since.
    durable = {}
    for kind, rel, size, rest in notes:
        n = prefix(entries, size)
        if kind == "SYNCED" and n <= cut:
            durable[rel] = rest
        elif kind == "CHANGE" and n < cut:
            durable.pop(rel, None)
    for rel, (tag, sha, fsize, mode, uid, gid) in durable.items():
        w = t.get(DESK + rel)
        if w is None:
            faults.append("synced %s is gone" % rel)
        elif w[5] != sha or w[1] != int(mode, 8) or w[2] != int(uid) or w[3] != int(gid):
            faults.append("synced %s is %s %o %d:%d, was %s %s %s:%s" % (
                rel, (w[5] or "")[:12], w[1], w[2], w[3], sha[:12], mode, uid, gid))
    # Every file of the load holds its own bytes.
    zeros = []
    for path, w in t.items():
        if not path.startswith(DESK) or w[0] != "f":
            continue
        rel = path[len(DESK):]
        tag = tag_of(rel)
        if tag is None:
            faults.append("unknown file %s" % rel)
            continue
        said = own_bytes(tag, w[7])
        if said and said.startswith("foreign"):
            faults.append("%s holds %s" % (rel, said))
        elif said:
            zeros.append("%s %s" % (rel, said))
    lost = [p for p in t if p.startswith("/lost+found/")]
    info.append("%d synced files held" % len(durable))
    if zeros:
        info.append("unsynced files with NUL bytes: %s" % ", ".join(zeros))
    if lost:
        info.append("lost+found: %d" % len(lost))
    return faults, info, out


def make_base(work):
    """The disk: the older sealed disk, with the new recovery on partition 2
    and the load in /root."""
    base = os.path.join(work, "base.disk")
    run("cp", "--sparse=always", OLD_DISK, base)
    for rec, name in ((REC["new"][0], "recovery"), (REC["new"][1], "recovery.krffs")):
        run("mcopy", "-o", "-i", "%s@@%d" % (base, P2), rec, "::/boot/" + name)
    p3 = os.path.join(work, "p3.img")
    p3_of(base, p3)
    debugfs_w = ["write %s/load.sh /root/load.sh" % HERE,
                 "set_inode_field /root/load.sh mode 0100755"]
    subprocess.run(["debugfs", "-w", "-f", "/dev/stdin", p3], input="\n".join(debugfs_w).encode(),
                   stdout=subprocess.DEVNULL, check=True)
    with open(p3, "rb") as f, open(base, "r+b") as g:
        g.seek(P3)
        shutil.copyfileobj(f, g, 8 << 20)
    # The older recovery's partition, for the comparison.
    with open(OLD_DISK, "rb") as f:
        f.seek(P2)
        open(os.path.join(work, "p2-old.img"), "wb").write(f.read(P2LEN))
    with open(base, "rb") as f:
        f.seek(P2)
        open(os.path.join(work, "p2-new.img"), "wb").write(f.read(P2LEN))
    os.unlink(p3)
    return base


def load(work, rounds):
    """Run the load on a copy of the base disk with its writes logged."""
    base = make_base(work)
    disk = os.path.join(work, "disk.img")
    run("cp", "--sparse=always", base, disk)
    wlog = os.path.join(work, "log")
    m = Machine(disk, os.path.join(work, "console-load"), wlog=wlog)
    notes = []
    try:
        m.login()
        time.sleep(3)
        m.type("sh /root/load.sh %d" % rounds)
        m.expect("LOAD start\n")
        m.type("go")
        while True:
            g = m.expect(r"(?m)^(SYNCED|CHANGE|LOAD end)(.*)\n")
            if g.group(1) == "LOAD end":
                break
            size = os.path.getsize(wlog)
            words = g.group(2).split()
            rel = words[0]
            notes.append((g.group(1), rel, size, words[1:]))
            m.type("go")
        time.sleep(2)
    finally:
        m.kill()
    json.dump(notes, open(os.path.join(work, "notes.json"), "w"))
    # What the old system wrote outside the load: the base against the end.
    p3b, p3e = os.path.join(work, "p3-base.img"), os.path.join(work, "p3-end.img")
    p3_of(base, p3b)
    p3_of(disk, p3e)
    tb, te = tree(p3b), tree(p3e)
    for v in tb.values():
        v[:] = v[:7]
    json.dump(tb, open(os.path.join(work, "base-tree.json"), "w"))
    system = [p for p in set(tb) | set(te) if not p.startswith(DESK) and
              (p not in tb or p not in te or tb[p][:6] != te[p][:6])]
    json.dump(sorted(system), open(os.path.join(work, "system.json"), "w"))
    json.dump(features(p3b)[0], open(os.path.join(work, "features.json"), "w"))
    print("load: %d notes, log %d bytes; the system wrote %s" % (
        len(notes), os.path.getsize(wlog), sorted(system)))
    os.unlink(p3b)
    os.unlink(p3e)


def cut_points(work, n, seed):
    entries, _ = parse(os.path.join(work, "log"))
    notes = json.load(open(os.path.join(work, "notes.json")))
    start = prefix(entries, notes[0][2]) if notes else 0
    rng = random.Random(seed)
    flushes = [k for k, e in enumerate(entries) if e.flush and k >= start]
    cuts = []
    for _ in range(n):
        f = rng.choice(flushes)
        nxt = next((k for k in flushes if k > f), len(entries))
        if rng.random() < 0.5:
            c = nxt
        else:
            c = rng.randint(f + 1, nxt) if nxt > f + 1 else f + 1
        p = rng.random()
        kept = [k for k in range(f + 1, c) if not entries[k].flush and rng.random() < p]
        cuts.append((c, f, kept))
    cuts.append((len(entries), max(k for k, e in enumerate(entries) if e.flush),
                 [k for k in range(max(k for k, e in enumerate(entries) if e.flush) + 1,
                                   len(entries))]))
    return sorted(cuts)


def make_cut(work, c, f, kept, out):
    entries, log = parse(os.path.join(work, "log"))
    run("cp", "--sparse=always", os.path.join(work, "base.disk"), out)
    with open(out, "r+b") as g:
        for k in list(range(0, f)) + kept:
            e = entries[k]
            if not e.flush:
                g.seek(e.disk)
                g.write(log[e.data:e.data + e.length])


def put_p2(disk, which, work):
    with open(os.path.join(work, "p2-%s.img" % which), "rb") as f, open(disk, "r+b") as g:
        g.seek(P2)
        shutil.copyfileobj(f, g, 8 << 20)


def uuid_of(disk):
    with open(disk, "rb") as f:
        f.seek(P3 + 1024 + 104)
        u = f.read(16).hex()
    return "%s-%s-%s-%s-%s" % (u[:8], u[8:12], u[12:16], u[16:20], u[20:])


def summary(text):
    keep = re.compile(r"root: |ext2: (?!mounted)|ext2: mounted|init: fsck|init: e2fsck|bootctl: |"
                      r"e2fsck|/dev/disk0p3|recovery|panic")
    return [l.strip() for l in text.splitlines() if keep.search(l) and "GRUB" not in l][:40]


def old_boots(disk, logfile, times):
    """Start the older system `times` times through GRUB, each time logging in
    and powering off; return what each start said of its root."""
    said = []
    for i in range(times):
        m = Machine(disk, logfile)
        try:
            m.login()
            out, _ = m.do("grep ' / ' /proc/mounts; cat /proc/cmdline")
            m.type("poweroff")
            m.wait(60)
            s = [l for l in summary(m.text) if "bootctl: booted" not in l]
            ro = " ro" in out.split("\n")[1] if "\n" in out else False
            said.append({"root": [l for l in out.splitlines() if " / ext2 " in l][:1], "lines": s})
        except Failed as e:
            said.append({"failed": str(e), "lines": summary(m.text)[-8:]})
            m.kill()
            break
    return said


def one_cut(work, idx, c, f, kept, starts):
    d = os.path.join(work, "cut-%03d" % idx)
    os.makedirs(d, exist_ok=True)
    res = {"cut": c, "flush": f, "kept": len(kept)}
    raw = os.path.join(d, "raw.disk")
    make_cut(work, c, f, kept, raw)
    uuid = uuid_of(raw)
    p3 = os.path.join(d, "p3.img")
    # The volume as the cut left it.
    p3_of(raw, p3)
    res["cut-fsck"] = fsck(p3)[0]
    # 1. As it is, through GRUB, with the new recovery.
    disk = os.path.join(d, "natural.disk")
    run("cp", "--sparse=always", raw, disk)
    m = Machine(disk, os.path.join(d, "console-natural"))
    try:
        m.login()
        out, _ = m.do("grep ' / ' /proc/mounts")
        m.type("poweroff")
        m.wait(60)
        res["natural"] = {"lines": summary(m.text),
                          "root": [l for l in out.splitlines() if " / ext2 " in l][:1],
                          "boots": m.text.count("boot: Rach2 Booting")}
    except Failed as e:
        res["natural"] = {"failed": str(e), "lines": summary(m.text)[-12:],
                          "boots": m.text.count("boot: Rach2 Booting")}
        m.kill()
    p3_of(disk, p3)
    fl, info, _ = judge(work, p3, c)
    res["natural"].update(faults=fl, info=info)
    os.unlink(disk)
    # 2 and 3. Recovery's check alone, the new one and the old one.
    for which in ("new", "old"):
        disk = os.path.join(d, "%s.disk" % which)
        run("cp", "--sparse=always", raw, disk)
        put_p2(disk, which, work)
        m = Machine(disk, os.path.join(d, "console-%s" % which), kernel=REC[which],
                    append="console=ttyS0 rach2.root=ram rach2.slot=recovery rach2.fsck=%s" % uuid,
                    noreboot=True)
        r = {}
        try:
            g = m.expect(r"init: e2fsck: /dev/disk0p3: status (\d+)")
            r["status"] = int(g.group(1))
            try:
                m.expect(r"init: e2fsck: .*(restarting|stays up)")
            except Failed:
                pass
            m.wait(30)
        except Failed as e:
            r["failed"] = str(e)
            m.kill()
        r["lines"] = [l for l in summary(m.text) if "e2fsck" in l or "Pass" in l][:20]
        p3_of(disk, p3)
        fl, info, out = judge(work, p3, c)
        r.update(faults=fl, info=info)
        if which == "new":
            r["starts"] = old_boots(disk, os.path.join(d, "console-starts"), starts)
            p3_of(disk, p3)
            fl2, _, _ = judge(work, p3, c)
            r["after-starts"] = [x for x in fl2 if x not in fl]
        res[which] = r
        os.unlink(disk)
    os.unlink(p3)
    json.dump(res, open(os.path.join(d, "result.json"), "w"), indent=1)
    if not any(res[k].get("faults") or res[k].get("failed") for k in ("natural", "new", "old")):
        os.unlink(raw)
    return idx, res


def cuts(work, n, seed, starts, jobs):
    todo = cut_points(work, n, seed)
    print("cuts: %d, seed %d" % (len(todo), seed), flush=True)
    with ThreadPoolExecutor(jobs) as ex:
        futs = [ex.submit(one_cut, work, i, c, f, kept, starts if i % 3 == 0 else 1)
                for i, (c, f, kept) in enumerate(todo)]
        for fu in futs:
            try:
                idx, res = fu.result()
            except Exception as e:  # noqa: BLE001
                print("cut: error: %r" % e, flush=True)
                continue
            print("cut %03d: %s" % (idx, json.dumps(res)), flush=True)


def main():
    work = os.path.abspath(sys.argv[1])
    os.makedirs(work, exist_ok=True)
    if sys.argv[2] == "load":
        load(work, int(sys.argv[3]) if len(sys.argv) > 3 else 8)
    else:
        n = int(sys.argv[3]) if len(sys.argv) > 3 else 20
        seed = int(sys.argv[4]) if len(sys.argv) > 4 else 6427
        cuts(work, n, seed, 10, 8)


if __name__ == "__main__":
    main()
