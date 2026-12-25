#!/usr/bin/env python3
"""guest_limit.py: start a QEMU guest and read one that stopped before ending it.

Usage: guest_limit.py LIMIT OUT QEMU [ARG...]

The command stands where a script by hand would have timeout(1): it runs one
guest and gives its status. A guest that has not ended after LIMIT seconds is
read into OUT and ended, with status 124. When its console goes to a file, by
`-serial file:PATH`, the growth of that file says that the guest went on, and
its last lines are copied to OUT. The checks of this tree import start() and
stopped(), which do the same with a limit of their own.

A guest can stop in two ways that look alike from outside: its kernel waits for
something that never comes, or QEMU slept over a request of the guest. stopped()
tells them apart. It first reads what QEMU's threads do and which wake-ups wait
in its eventfds, which disturbs nothing. Then it asks the monitor a question
that wakes QEMU's main loop and touches no processor, and watches: a guest that
ends now had finished its work, and only QEMU had not. Last it reads the
registers, twice, for which QEMU takes each processor out of the guest.

QEMU 10.2 and later, up to 11.1.2 at least, loses such a wake-up when their main
loop runs on io_uring (dev-log/upstream.md), so start() refuses io_uring
to the guest, and QEMU falls back to epoll. The monitor is a socket pair and not
a path, which another account of the host could open.
"""
import ctypes
import errno
import os
import select
import signal
import socket
import subprocess
import sys
import threading
import time

# How long a guest is watched after each question, in seconds.
WATCH = 1.5
REFUSED = threading.local()


class SockFilter(ctypes.Structure):
    """Linux's struct sock_filter, one instruction of a filter."""
    _fields_ = [("code", ctypes.c_ushort), ("jt", ctypes.c_ubyte), ("jf", ctypes.c_ubyte),
                ("k", ctypes.c_uint32)]


class SockFprog(ctypes.Structure):
    """Linux's struct sock_fprog, a program of `len` instructions."""
    _fields_ = [("len", ctypes.c_ushort), ("filter", ctypes.POINTER(SockFilter))]


def refuse_uring():
    """Refuse io_uring_setup(2) to this thread and every program it starts,
    with EPERM, as etude does to the cases it runs (posix_refuse_uring), so
    that a QEMU started here runs its main loop on epoll. It sets no_new_privs,
    under which a set-user-ID program runs as its caller. Do nothing on a system
    other than Linux, or the second time; raise OSError when Linux takes no
    filter."""
    if not sys.platform.startswith("linux") or getattr(REFUSED, "done", False):
        return
    libc = ctypes.CDLL(None, use_errno=True)
    # Load the call's number; io_uring_setup is 425 on i686 and x86-64 alike.
    code = (SockFilter * 4)(SockFilter(0x20, 0, 0, 0),
                            SockFilter(0x15, 0, 1, 425),
                            SockFilter(0x06, 0, 0, 0x00050000 | errno.EPERM),
                            SockFilter(0x06, 0, 0, 0x7fff0000))
    prog = SockFprog(len(code), code)
    one, zero = ctypes.c_ulong(1), ctypes.c_ulong(0)
    # PR_SET_NO_NEW_PRIVS is 38; PR_SET_SECCOMP 22 with SECCOMP_MODE_FILTER 2.
    if (libc.prctl(38, one, zero, zero, zero) != 0 or
            libc.prctl(22, ctypes.c_ulong(2), ctypes.byref(prog), zero, zero) != 0):
        e = ctypes.get_errno()
        raise OSError(e, "cannot refuse io_uring: %s" % os.strerror(e))
    REFUSED.done = True


def start(argv, **how):
    """Start the guest `argv` without io_uring and with a monitor for
    stopped(); `how` is Popen's. Return the Popen."""
    refuse_uring()
    ours, theirs = socket.socketpair()
    with theirs:
        qemu = subprocess.Popen(  # pylint: disable=consider-using-with
            list(argv) + ["-chardev", "socket,id=guest-limit,fd=%d" % theirs.fileno(),
                          "-mon", "chardev=guest-limit"],
            pass_fds=[theirs.fileno()], **how)
    qemu.guest_limit = ours
    return qemu


def slurp(path):
    """The text of a file of /proc, empty when the process is gone."""
    try:
        with open(path, encoding="ascii", errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def threads(pid):
    """A line for each thread of a process: its number, name, state, processor
    time in ticks, and the kernel's function it sleeps in."""
    lines = []
    try:
        tasks = sorted(os.listdir("/proc/%d/task" % pid), key=int)
    except OSError:
        return lines
    for task in tasks:
        at = "/proc/%d/task/%s/" % (pid, task)
        text = slurp(at + "stat")
        if text:
            rest = text[text.rindex(")") + 2:].split()
            lines.append("thread %s %s: %s, user %s, system %s, in %s"
                         % (task, text[text.index("(") + 1:text.rindex(")")], rest[0], rest[11],
                            rest[12], slurp(at + "wchan") or "?"))
    return lines


def wakes(pid):
    """The eventfds of a process that hold wake-ups nobody has taken, as a
    dictionary of descriptor and count."""
    held = {}
    try:
        fds = os.listdir("/proc/%d/fd" % pid)
    except OSError:
        return held
    for fd in fds:
        for line in slurp("/proc/%d/fdinfo/%s" % (pid, fd)).splitlines():
            if line.startswith("eventfd-count:") and int(line.split()[1], 16):
                held[int(fd)] = int(line.split()[1], 16)
    return held


def ask(monitor, command):
    """What the monitor answers to `command` until its next prompt, for three
    seconds at most, without the echo of the command."""
    answer = b""
    try:
        while select.select([monitor], [], [], 0)[0] and monitor.recv(1 << 20):
            pass  # its greeting, or the end of an answer that came late
        monitor.sendall(command.encode() + b"\n")
        end = time.monotonic() + 3
        while not answer.endswith(b"\n(qemu) "):
            if not select.select([monitor], [], [], max(0, end - time.monotonic()))[0]:
                break
            part = monitor.recv(1 << 20)
            if not part:
                break
            answer += part
    except OSError as e:
        answer += b"\n" + str(e).encode()
    text = answer.decode("utf-8", "replace").replace("\r", "")
    return text.partition("\n")[2].removesuffix("(qemu) ")


def watch(qemu, said, console):
    """What the guest does within WATCH seconds, None for nothing: `said` is
    how much it had said by `console` before."""
    end = time.monotonic() + WATCH
    while time.monotonic() < end:
        if qemu.poll() is not None:
            return "QEMU ended"
        if console and console() != said:
            return "the guest said more"
        time.sleep(0.05)
    return None


def stopped(qemu, out, console=None):
    """Read the guest `qemu` of start(), which has stopped, into the file `out`,
    and watch what the reading sets going. `console` is a function that gives
    how much the guest has said. Leave the guest running, unless it ends by
    itself, and return what was found, in a line."""
    said = console() if console else 0
    found = None
    with open(out, "w", encoding="utf-8") as f:
        f.write("%s, load %s" % (time.strftime("%Y-%m-%d %H:%M:%S"), slurp("/proc/loadavg")))
        first = wakes(qemu.pid)
        f.write("\n".join(threads(qemu.pid)) + "\n")
        time.sleep(1)
        # What waits a second later too was not on its way.
        held = {fd: n for fd, n in wakes(qemu.pid).items() if fd in first}
        f.write("\n".join(threads(qemu.pid)) + "\n")
        f.write("wake-ups that QEMU has not taken, by eventfd: %s\n" % (held or "none"))
        for what, questions in (("once its monitor was asked", ("info status",)),
                                ("once its processors were read",
                                 ("info registers -a", "info lapic", "info registers -a"))):
            for question in questions:
                f.write("%s:\n%s" % (question, ask(qemu.guest_limit, question)))
            found = watch(qemu, said, console)
            if found:
                found += " " + what
                break
        found = (found or "the guest stands, its monitor asked and its processors read") + (
            "; QEMU had not taken %d wake-ups" % sum(held.values()) if held else "")
        f.write("result: %s\n" % found)
    return found


def main(args):
    """Run the guest that `args` name."""
    if len(args) < 3:
        print(__doc__.split("\n\n")[1], file=sys.stderr)
        return 2
    limit, out, command = float(args[0]), args[1], args[2:]
    paths = [word[5:] for option, word in zip(command, command[1:])
             if option == "-serial" and word.startswith("file:")]
    path = paths[0] if paths else None

    def size():
        return os.path.getsize(path) if os.path.exists(path) else 0

    # Whoever ends this program ends the guest with it.
    for number in (signal.SIGHUP, signal.SIGTERM):
        signal.signal(number, lambda number, _: sys.exit(128 + number))
    qemu = start(command, stdin=subprocess.DEVNULL)
    try:
        return qemu.wait(limit)
    except subprocess.TimeoutExpired:
        found = stopped(qemu, out, size if path else None)
        if path and os.path.exists(path):
            with open(path, "rb") as f, open(out, "a", encoding="utf-8") as to:
                f.seek(max(0, size() - 4096))
                to.write("the console's end:\n" + f.read().decode("utf-8", "replace"))
        print("guest_limit: not ended after %g s: %s: %s" % (limit, found, out), file=sys.stderr)
        return 124
    finally:
        if qemu.poll() is None:
            qemu.kill()
            qemu.wait()


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
