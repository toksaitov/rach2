# sched.py: every quarter second, the scheduler's record of each thread of
# the programs an SSH probe or a remote desktop connection goes through.
#
# Run as root on the machine under test: python3 -I sched.py > sched.log.
# Each round is a line `@ REALTIME UPTIME LATE_MS`, LATE_MS the round's
# lateness, then a line for each thread: `TID COMM STATE RUN_DELAY_US
# PCOUNT SYSCALL WCHAN`, RUN_DELAY_US the thread's whole wait on a run queue
# (/proc/PID/task/TID/schedstat), SYSCALL the number it is in or `running`.
# Processes of the owner's account, uid 1000, are not read.

import os
import sys
import time

NAMES = {
    "sshd", "sshd-session", "sshd-auth", "unix_chkpwd", "bash", "sh",
    "systemd-logind", "dbus-broker", "dbus-daemon", "rdpd", "rdp-session",
    "sleep", "cat", "true",
}
OWNER = 1000
STEP = 0.25


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return None


def threads():
    for pid in os.listdir("/proc"):
        if not pid.isdigit():
            continue
        try:
            if os.stat("/proc/" + pid).st_uid == OWNER:
                continue
        except OSError:
            continue
        comm = (read("/proc/%s/comm" % pid) or "").strip()
        if comm not in NAMES and not (pid == "1" and comm == "systemd"):
            continue
        try:
            tids = os.listdir("/proc/%s/task" % pid)
        except OSError:
            continue
        for tid in tids:
            yield pid, tid, comm


def main():
    out = sys.stdout
    up = open("/proc/uptime")
    due = time.monotonic()
    while True:
        late = (time.monotonic() - due) * 1000
        up.seek(0)
        out.write("@ %.3f %s %.0f\n" % (time.time(), up.read().split()[0], late))
        for pid, tid, comm in threads():
            base = "/proc/%s/task/%s/" % (pid, tid)
            stat = read(base + "stat")
            sched = read(base + "schedstat")
            if stat is None or sched is None:
                continue
            state = stat[stat.rfind(")") + 2:].split(" ", 1)[0]
            run, delay, count = (sched.split() + ["0", "0", "0"])[:3]
            call = (read(base + "syscall") or "?").split(" ", 1)[0].strip()
            wchan = (read(base + "wchan") or "?").strip() or "0"
            out.write("%s %s %s %d %s %s %s\n" % (tid, comm, state,
                      int(delay) // 1000, count, call, wchan))
        out.flush()
        due += STEP
        now = time.monotonic()
        if due < now:
            due = now
        time.sleep(due - now)


main()
