#!/usr/bin/env python3
"""wire.py DIRECTORY COMMAND: stands for ssh to the machine in cuts.py.

Runs COMMAND here, volpeer on the disk that cutdisk.c makes of DIRECTORY.
Every message of volmove and volpeer is counted in `messages`; at the one that
`lose` names the network goes. The odd ones end volpeer with it, the even ones
leave it as a machine whose network hangs would: with all that had arrived, and
no word that nobody is there any more.
"""

import os
import signal
import subprocess
import sys
import threading

MORE = {b"write": 4, b"data": 2}  # the field that says how many bytes follow


def number(name):
    """The number in the file name, 0 without one."""
    try:
        with open(os.path.join(sys.argv[1], name), encoding="ascii") as f:
            return int(f.read() or 0)
    except FileNotFoundError:
        return 0


class Count:
    """Counts the messages of both directions over all connections."""

    def __init__(self):
        self.lock = threading.Lock()
        self.file = os.path.join(sys.argv[1], "messages")
        self.lose = number("lose")

    def one(self):
        """Count one; its number when the network goes with it, else 0."""
        with self.lock:
            n = number("messages") + 1
            with open(self.file, "w", encoding="ascii") as f:
                f.write(str(n))
            return n if n == self.lose else 0


def relay(source, sink, count, gone):
    """Pass messages on until the source ends or the network goes."""
    try:
        while line := source.readline():
            words = line.split()
            follow = 0
            if words[0] in (b"sum", b"write") and len(words) > 3:
                follow = 8 * int(words[3])
            if words[0] in MORE:
                follow += int(words[MORE[words[0]]])
            lost = count.one()
            body = source.read(follow // 2 if lost else follow)
            sink.write(line + body)
            sink.flush()
            if lost:
                gone(lost)
        sink.close()
    except (OSError, ValueError):
        pass


def main():
    here, command = sys.argv[1], " ".join(sys.argv[2:])
    env = dict(os.environ, CUTDISK=here, PATH=f"{here}/bin:{os.environ['PATH']}")
    if "exec" not in command:
        os.execvpe("sh", ["sh", "-c", command], env)
    env["LD_PRELOAD"] = os.environ["CUTDISK_SO"]
    if not number("lose"):
        os.execvpe("sh", ["sh", "-c", command], env)
    pipe = subprocess.PIPE
    peer = subprocess.Popen(["sh", "-c", command], stdin=pipe, stdout=pipe, env=env)

    def gone(n):
        if n % 2:
            peer.kill()
            peer.wait()
        elif os.fork() == 0:
            # Hold volpeer's pipes, and nothing of ssh's, until it is ended.
            os.setsid()
            for fd in (0, 1, 2):
                os.close(fd)
            while os.path.exists(f"/proc/{peer.pid}/exe"):
                signal.sigtimedwait([], 0.02)
            os._exit(0)
        os._exit(255)

    count = Count()
    up = (sys.stdin.buffer, peer.stdin, count, gone)
    threading.Thread(target=relay, args=up, daemon=True).start()
    relay(peer.stdout, sys.stdout.buffer, count, gone)
    status = peer.wait()
    os._exit(status if status >= 0 else 255)


if __name__ == "__main__":
    main()
