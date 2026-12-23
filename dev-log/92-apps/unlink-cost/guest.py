#!/usr/bin/env python3
"""guest.py: run one guest, and read one that has not ended before it is ended.

Usage: guest.py LIMIT OUT QEMU [ARG...]

The command is started with a monitor of its own. A guest that has not ended
after LIMIT seconds is read twice, a second apart: the processor time of each of
QEMU's threads and the registers of every processor, which go to OUT with the
time and the machine's load; then it is ended. A QEMU that ends by itself when
its monitor is opened had only missed the guest's request to power off, and OUT
says so. The status is the command's, or 124 for a guest that passed its limit.
"""
import os
import socket
import subprocess
import sys
import tempfile
import time


def threads(pid):
    """Each thread of a process: its name, state and processor time in ticks."""
    lines = []
    for task in sorted(os.listdir("/proc/%d/task" % pid), key=int):
        with open("/proc/%d/task/%s/stat" % (pid, task), encoding="ascii", errors="replace") as f:
            text = f.read()
        rest = text[text.rindex(")") + 2:].split()
        lines.append("%s %s %s user %s system %s"
                     % (task, text[text.index("(") + 1:text.rindex(")")], rest[0], rest[11], rest[12]))
    return "\n".join(lines)


def ask(path, command):
    """What the monitor at `path` answers to `command`, until it is silent."""
    answer = b""
    with socket.socket(socket.AF_UNIX) as s:
        s.settimeout(3)
        try:
            s.connect(path)
            s.sendall(command.encode() + b"\n")
            while answer.count(b"(qemu)") < 2:
                part = s.recv(1 << 20)
                if not part:
                    break
                answer += part
        except OSError as error:
            answer += str(error).encode()
    return answer.decode("utf-8", "replace")


def main(args):
    """Run the guest that `args` name."""
    limit, out, command = float(args[0]), args[1], args[2:]
    with tempfile.TemporaryDirectory(prefix="guest.") as work:
        monitor = os.path.join(work, "monitor")
        with subprocess.Popen(command + ["-monitor", "unix:%s,server=on,wait=off" % monitor],
                              stdin=subprocess.DEVNULL) as guest:
            try:
                return guest.wait(limit)
            except subprocess.TimeoutExpired:
                with open(out, "w", encoding="utf-8") as f, open("/proc/loadavg", encoding="ascii") as load:
                    f.write("%s load %s" % (time.strftime("%H:%M:%S"), load.read()))
                    for _ in range(2):
                        if guest.poll() is not None:
                            f.write("QEMU ended by itself when its monitor was opened\n")
                            break
                        f.write(threads(guest.pid) + "\n")
                        f.write(ask(monitor, "info registers -a") + "\n")
                        time.sleep(1)
                print("guest.py: not ended after %g s: see %s" % (limit, out), file=sys.stderr)
                guest.kill()
                return 124
            except BaseException:
                guest.kill()
                raise


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
