#!/usr/bin/env python3
"""makes: prove volmake, in memory, with a made-up volume and disks that fail.

Usage: makes.py [-k WORD] GUEST DIRECTORY

The old volume is made up in DIRECTORY and goes through `list`, `root` and
`new`. Then one thing of each kind is spoiled on a copy, and the comparison
must name every one. A root image that changed since `root` is refused. In
each step that uses a disk, the disk then goes away at several places, and
volmake is killed once: it must say so and leave no file under the final name,
and the same command must then end well. Prints one line for each case and
exits 1 when one failed.
"""

import argparse
import contextlib
import json
import os
import shutil
import signal
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.realpath(__file__))
TOP = os.path.dirname(HERE)
sys.path[:0] = [TOP, HERE]
from movelib import guest  # noqa: E402
import volume  # noqa: E402


def gone(path, event, count):
    """QEMU's description of a disk that fails for good at the count-th read or
    write."""
    steps = [{"event": event, "state": n, "new_state": n + 1} for n in range(1, count)]
    return {
        "driver": "blkdebug",
        "image": {"driver": "file", "filename": path},
        "set-state": steps,
        "inject-error": [
            {"event": kind, "state": count, "errno": 5, "once": False, "immediately": False}
            for kind in ("read_aio", "write_aio", "flush_to_disk")
        ],
    }


class Bench:
    def __init__(self, where, directory, word):
        self.guest, self.top, self.word = where, directory, word
        self.notes = os.path.join(directory, "notes")
        self.bad = self.count = 0

    def at(self, name):
        return os.path.join(self.top, name)

    def words(self, *words, extra=None):
        more = ("--extra", json.dumps(extra)) if extra else ()
        return [TOP + "/volmake", "-n", self.notes, "-g", self.guest, *more, *words]

    def volmake(self, *words, extra=None):
        done = subprocess.run(
            self.words(*words, extra=extra), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False
        )
        return done.returncode, done.stdout.decode("utf-8", "replace")

    def case(self, name, body):
        """Run a case whose body returns None or what is wrong."""
        if self.word not in name:
            return
        self.count += 1
        begun, wrong = time.monotonic(), body()
        self.bad += bool(wrong)
        print(f"makes: {'FAILED' if wrong else 'ok'}: {name}, {time.monotonic() - begun:.0f} s", flush=True)
        if wrong:
            print("  " + str(wrong)[-1500:].replace("\n", "\n  "), flush=True)

    def well(self, *words):
        status, text = self.volmake(*words)
        return None if status == 0 else f"exit {status}: {text}"

    def lost(self, made, words, disk, event, count):
        """The disk goes away; then the same command ends well."""
        made = made and self.at(made)
        if made and os.path.exists(made):
            os.unlink(made)
        path = self.at(disk + ".img") + (".making" if disk == words[0] else "")
        status, text = self.volmake(*words, extra={disk: {"file": gone(path, event, count)}})
        if status != 1 or "stopped" not in text:
            return f"exit {status}, not 1: {text}"
        if made and os.path.exists(made):
            return "the file has its name although the disk was lost"
        return self.well(*words)

    def killed(self, made, words, after):
        """volmake is killed; then the same command ends well."""
        if os.path.exists(self.at(made)):
            os.unlink(self.at(made))
        with subprocess.Popen(
            self.words(*words), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, start_new_session=True
        ) as process:
            for line in process.stdout:
                if after in line:
                    break
            os.killpg(process.pid, signal.SIGKILL)
        if os.path.exists(self.at(made)):
            return "the file has its name although volmake was killed"
        return self.well(*words)

    def refused(self, words, text):
        status, said = self.volmake(*words)
        return None if status == 3 and text in said else f"exit {status}: {said}"

    def changed(self, words):
        """A bit of the root image's file changes after it was made; `new`
        refuses it, and takes it once it is right again."""
        path, made = self.at("root.img"), self.at("new.img")
        with contextlib.suppress(FileNotFoundError):
            os.unlink(made)
        with open(path, "r+b") as f:
            at = os.path.getsize(path)
            block = b""
            while len(set(block)) < 100:  # the last block of a file's bytes
                at -= 4096
                f.seek(at)
                block = f.read(4096)
            f.seek(at)
            f.write(bytes([block[0] ^ 1]))
            f.flush()
            status, text = self.volmake(*words)
            f.seek(at)
            f.write(block[:1])
        if status != 1 or "is not the root image that `root` made" not in text:
            return f"exit {status}: {text}"
        if os.path.exists(made):
            return "the file has its name although the root image was another"
        return self.well(*words)

    def spoil(self):
        """Every spoiled thing is named by the comparison."""
        copy = self.at("spoiled.img")
        subprocess.run(["cp", "--sparse=always", self.at("new.img"), copy], check=True)
        job = {"job": "spoil", "program": "spoil"}
        share = os.path.join(self.notes, "lists")
        try:
            guest.start(self.guest, share, job, [("new", copy, True)], programs=(HERE + "/spoil.py",))
        except guest.Stopped as e:
            return e
        finally:
            os.unlink(copy)
        return None


def main():
    parser = argparse.ArgumentParser(usage=__doc__)
    parser.add_argument("-k", dest="word", default="")
    parser.add_argument("guest")
    parser.add_argument("directory")
    args = parser.parse_args()
    os.makedirs(os.path.join(args.directory, "notes"))
    bench = Bench(os.path.abspath(args.guest), os.path.abspath(args.directory), args.word)
    old, root, new = (bench.at(name) for name in ("old.img", "root.img", "new.img"))
    steps = {"list": ("list", old), "root": ("root", old, root), "new": ("new", old, root, new)}
    try:
        volume.make(bench.guest, old, 640, 2400, 6000, 160, 400, 64)
        early = bench.refused(steps["root"], "no list of the old volume")
        bench.case("root before the list is refused", lambda: early)
        for step, words in steps.items():
            if wrong := bench.well(*words):
                sys.exit(f"makes: {step}: {wrong}")
        bench.case("each spoiled thing is named", bench.spoil)
        bench.case("a file that is there is refused", lambda: bench.refused(steps["new"], "is there already"))
        bench.case("new: a changed root image is refused", lambda: bench.changed(steps["new"]))
        for step, disk, event, counts in (
            ("list", "old", "read_aio", (3, 100, 1000)),
            ("root", "old", "read_aio", (30, 150)),
            ("root", "root", "write_aio", (5, 40)),
            ("new", "old", "read_aio", (30, 600)),
            ("new", "root", "read_aio", (2, 20)),
            ("new", "new", "write_aio", (5, 100, 200)),
        ):
            made = {"list": None, "root": "root.img", "new": "new.img"}[step]
            for count in counts:
                bench.case(
                    f"{step}: the disk {disk} is lost at {event} {count}",
                    lambda *a, m=made, w=steps[step], d=disk, e=event, c=count: bench.lost(m, w, d, e, c),
                )
        bench.case("new: killed", lambda: bench.killed("new.img", steps["new"], b"copied: the files"))
    finally:
        shutil.rmtree(args.directory)
    print(f"makes: result: {bench.count} cases, {bench.bad} failed")
    return 1 if bench.bad else 0


if __name__ == "__main__":
    sys.exit(main())
