# Record the share's daemon and address it through a Linux pidfd.

import os
from pathlib import Path
import select
import signal
import sys


def boot_id():
    """Return the identity of the boot in which the PID was assigned."""
    return Path("/proc/sys/kernel/random/boot_id").read_text().strip()


def start_time(pid):
    """Return the process's start time in clock ticks since boot."""
    stat = Path("/proc/%d/stat" % pid).read_bytes()
    return int(stat.rsplit(b")", 1)[1].split()[19])


def run(state, command):
    """Record this process's identity atomically, then exec the daemon."""
    pid = os.getpid()
    temp = state / "pid.new"
    temp.write_text("%d %s %d\n" % (pid, boot_id(), start_time(pid)))
    temp.replace(state / "pid")
    os.execvp(command[0], command)


def terminate(state, sig):
    """Signal the recorded process and wait for its exit.

    A vanished process or a different process at the same PID is already
    stopped. A record without an identity is an error.
    """
    try:
        record = (state / "pid").read_text()
    except FileNotFoundError:
        return
    pid, boot, ticks = record.split()
    pid, ticks = int(pid), int(ticks)
    if pid <= 0 or ticks < 0:
        raise ValueError("invalid daemon identity")
    if boot != boot_id():
        return
    try:
        fd = os.pidfd_open(pid)
    except ProcessLookupError:
        return
    try:
        if start_time(pid) != ticks:
            return
        signal.pidfd_send_signal(fd, sig)
        poller = select.poll()
        poller.register(fd, select.POLLIN)
        if not poller.poll(10000):
            signal.pidfd_send_signal(fd, signal.SIGKILL)
            if not poller.poll(10000):
                raise OSError("virtiofsd did not exit")
    except (FileNotFoundError, ProcessLookupError):
        return
    finally:
        os.close(fd)


def main():
    """Run the daemon or wait for a requested termination."""
    action, state, *args = sys.argv[1:]
    try:
        if action == "run":
            run(Path(state), args)
        else:
            terminate(Path(state), signal.Signals[args[0]])
    except (OSError, ValueError) as error:
        sys.exit("share: %s" % error)


if __name__ == "__main__":
    main()
