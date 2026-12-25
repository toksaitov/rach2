"""The way to the machine: ssh, volpeer behind it, and what volmove says while
a move goes on."""

import collections
import contextlib
import os
import queue
import shlex
import struct
import subprocess
import sys
import threading
import time

from .durable import Stopped
from .extfs import Refused
from .image import digest

WINDOW = 8  # requests on their way at once
SILENCE = 60  # seconds without a byte after which a connection is lost
QUIET = 240  # seconds without progress after which volmove says so
PAUSE = 2  # seconds before a lost connection is tried again

FIELDS = ("ssh", "model", "serial", "part", "start", "sectors", "guid", "uuid")


class Lost(Exception):
    """The connection is gone; what was on its way is asked for again."""


def load_target(path, needed=FIELDS):
    """The machine, its disk and the partition, from `name = value` lines, of
    which those in needed must be there."""
    out = {}
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                line = line.strip()
                if line and not line.startswith("#"):
                    name, _, value = line.partition("=")
                    out[name.strip()] = value.strip()
    except FileNotFoundError:
        raise Refused(f"{path} is not there: it names the machine and the partition") from None
    missing = [name for name in needed if not out.get(name)]
    unknown = [name for name in out if name not in FIELDS]
    if missing or unknown:
        raise Refused(f"{path}: missing {missing or 'nothing'}, unknown {unknown or 'nothing'}")
    if needed != FIELDS:
        return {name: out[name] for name in needed}
    for name in ("part", "start", "sectors"):
        out[name] = int(out[name])
    out["bytes"] = out["sectors"] * 512
    return out


def command(ssh, text, data=b""):
    """Run a short command on the machine; its status and output, or Lost."""
    try:
        done = subprocess.run(
            [*ssh, text],
            input=data,
            stdout=subprocess.PIPE,
            timeout=SILENCE,
            check=False,
            start_new_session=True,
        )
    except subprocess.TimeoutExpired:
        raise Lost("the machine does not answer") from None
    if done.returncode == 255 or done.returncode < 0:
        raise Lost("ssh does not reach the machine")
    return done.returncode, done.stdout.decode("utf-8", "replace")


class Progress:
    """Says how far a step is, and that nothing moves."""

    def __init__(self):
        self.lock = threading.Lock()
        self.what, self.total, self.done, self.first = "", 0, 0, 0
        self.at, self.why = None, ""
        self.began = self.moved = self.said = time.monotonic()
        threading.Thread(target=self._watch, daemon=True).start()

    def say(self, text):
        print(f"volmove: {text}", file=sys.stderr, flush=True)

    def begin(self, what, total, done=0):
        """A step of total pieces begins, done of which are done."""
        with self.lock:
            self.what, self.total, self.done = what, total, done
            self.first, self.at, self.why = done, None, ""
            self.began = self.moved = self.said = time.monotonic()
        self.say(f"{what}: {total - done} of {total} pieces to do")

    def step(self, n):
        """Piece n is done."""
        with self.lock:
            now = time.monotonic()
            self.done, self.at, self.moved, self.why = self.done + 1, n, now, ""
            if now - self.said < 30 and self.done != self.total:
                return
            self.said = now
            rate = (self.done - self.first) / max(now - self.began, 0.001)
            left = (self.total - self.done) / max(rate, 0.001) / 60
            text = (
                f"{self.what}: {self.done} of {self.total} pieces, {rate * 16:.0f} MiB/s, "
                f"{left:.0f} min left"
            )
        self.say(text)

    def end(self):
        """No step is under way: silence means nothing."""
        with self.lock:
            self.what = ""

    def _watch(self):
        while True:
            time.sleep(1)
            with self.lock:
                still = time.monotonic() - self.moved
                if not self.what or still < QUIET:
                    continue
                self.moved += QUIET
                last = "none yet" if self.at is None else f"the last was piece {self.at}"
                text = (
                    f"{self.what}: NO PROGRESS for {QUIET // 60} more minutes, {last}"
                    f"{': ' + self.why if self.why else ''}; still trying"
                )
            self.say(text)


class Link:
    """One connection to one volpeer."""

    def __init__(self, target, peer, room, writing):
        self.waiting, self.answers = 0, queue.Queue()
        self.heard = time.monotonic()
        self.ssh = shlex.split(target["ssh"])
        self._send_peer(peer, room)
        self.pipe = subprocess.Popen(
            [*self.ssh, f"exec {room}/volpeer {room}"],
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            start_new_session=True,
        )
        self.open = True
        threading.Thread(target=self._read, daemon=True).start()
        threading.Thread(target=self._watch, daemon=True).start()
        mode = "write" if writing else "read"
        self.waiting = 1
        try:
            self.send(
                f"open {mode} {target['part']} {target['start']} {target['sectors']} "
                f"{target['guid']}\nmodel {target['model']}\nserial {target['serial']}\n"
            )
            kind, _, text, _ = self.answer()
            if kind == "refused":
                raise Refused(f"the machine: {text}")
            if kind != "ready":
                raise Lost(f"volpeer began with {kind}")
        except BaseException:
            self.close()
            raise

    def _send_peer(self, peer, room):
        """Have this volpeer in the machine's memory, whole."""
        with open(peer, "rb") as f:
            program = f.read()
        want = digest(program)
        look = f"sha256sum {room}/volpeer 2>/dev/null"
        if command(self.ssh, look)[1][:64] == want:
            return
        command(
            self.ssh,
            f"cat > {room}/volpeer.new && chmod 700 {room}/volpeer.new && "
            f"mv -f {room}/volpeer.new {room}/volpeer",
            program,
        )
        if command(self.ssh, look)[1][:64] != want:
            raise Lost("volpeer did not arrive whole")

    def send(self, line, *data):
        """Send one request."""
        try:
            for part in (line.encode(), *data):
                view = memoryview(part)
                while view:
                    n = self.pipe.stdin.write(view[: 1 << 16])
                    self.heard = time.monotonic()
                    view = view[n:]
            self.pipe.stdin.flush()
        except (OSError, ValueError) as e:
            raise Lost("the connection broke") from e

    def ask(self, word, number, base, runs=None, data=None):
        """Ask for a read, a sum, a write or a flush."""
        self.waiting += 1
        if word == "flush":
            self.send(f"flush {number}\n")
        elif word == "read":
            self.send(f"read {number} {base} {runs}\n")
        else:
            table = b"".join(struct.pack("<II", *run) for run in runs)
            more = "" if data is None else f" {len(data)} {digest(data)}"
            self.send(f"{word} {number} {base} {len(runs)}{more}\n", table, data or b"")

    def answer(self):
        """The next answer: its word, number, sum or text, and bytes."""
        got = self.answers.get()
        if got is None:
            raise Lost("the connection ended")
        self.waiting -= 1
        if got[0] == "fault":
            raise Stopped(f"the machine's disk, request {got[1]}: {got[2]}")
        return got

    def call(self, word, base, runs=None, data=None):
        """Ask for one thing, with nothing else on its way, and wait."""
        self.ask(word, 0, base, runs, data)
        return self.answer()

    def _read(self):
        """The thread that takes the answers off the connection."""
        out = self.pipe.stdout
        try:
            while True:
                line = out.readline(1024)
                if not line.endswith(b"\n"):
                    break
                self.heard = time.monotonic()
                word, _, rest = line.decode("ascii", "replace").rstrip("\n").partition(" ")
                if word in ("ready", "refused"):
                    self.answers.put((word, 0, rest, b""))
                    continue
                number, _, rest = rest.partition(" ")
                data = b""
                if word == "data":
                    count, _, rest = rest.partition(" ")
                    data = self._bytes(out, int(count))
                    if data is None:
                        break
                if word not in ("data", "sum", "wrote", "flushed", "fault"):
                    break
                self.answers.put((word, int(number), rest, data))
        except (OSError, ValueError):
            pass
        self.answers.put(None)

    def _bytes(self, out, count):
        parts = []
        while count:
            part = out.read1(min(count, 1 << 18))
            if not part:
                return None
            self.heard = time.monotonic()
            parts.append(part)
            count -= len(part)
        return b"".join(parts)

    def _watch(self):
        """End a connection that says nothing while it owes an answer."""
        while self.open and self.pipe.poll() is None:
            time.sleep(1)
            if self.waiting and time.monotonic() - self.heard > SILENCE:
                self.pipe.kill()

    def close(self):
        """End the connection, and its ssh."""
        if self.open:
            self.open = False
            self.pipe.kill()
            self.pipe.wait()
            with contextlib.suppress(OSError):  # what was not sent
                self.pipe.stdin.close()


class Machine:
    """The machine as a move sees it: a connection when one is needed, made
    again when it is lost, for as long as patience lasts."""

    def __init__(self, target, peer, room, progress, patience):
        self.target, self.peer, self.room = target, peer, room
        self.progress, self.patience = progress, patience
        self.writing, self.link = False, None
        self.since = None

    def connect(self):
        """The connection there is, or a new one."""
        if self.link is None:
            self.link = Link(self.target, self.peer, self.room, self.writing)
        return self.link

    def lost(self, why):
        """Drop the connection and wait before the next, or give up."""
        self.drop()
        now = time.monotonic()
        if self.since is None:
            self.since = now
            self.progress.say(f"the connection is lost: {why}; trying again")
        self.progress.why = str(why)
        if self.patience is not None and now - self.since >= self.patience:
            raise Stopped(f"the machine has not answered for {self.patience} s: {why}")
        time.sleep(PAUSE)

    def drop(self):
        if self.link is not None:
            self.link.close()
            self.link = None

    def once(self, act):
        """Do act(link), again from its start over each new connection."""
        while True:
            try:
                out = act(self.connect())
                self.since = None
                return out
            except Lost as e:
                self.lost(e)

    def each(self, numbers, ask, got):
        """Ask for each of numbers with ask(link, n), WINDOW at a time, and
        give each answer to got(n, sum, bytes). What a lost connection took
        with it is asked for again."""
        left, on_way = collections.deque(numbers), set()
        while left or on_way:
            try:
                link = self.connect()
                while left and len(on_way) < WINDOW:
                    n = left.popleft()
                    on_way.add(n)
                    ask(link, n)
                _, n, text, data = link.answer()
            except Lost as e:
                left.extendleft(sorted(on_way, reverse=True))
                on_way.clear()
                self.lost(e)
                continue
            self.since = None
            on_way.discard(n)
            got(n, text, data)

    def run(self, text):
        """Run a command there and return its status and output."""
        while True:
            try:
                return command(shlex.split(self.target["ssh"]), text)
            except Lost as e:
                self.lost(e)


def keep_awake():
    """Keep a Mac awake until this process ends."""
    if sys.platform == "darwin":
        subprocess.Popen(["/usr/bin/caffeinate", "-dims", "-w", str(os.getpid())])
