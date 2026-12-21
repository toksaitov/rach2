# faults.py: every 100 ms, the page faults of the programs an SSH probe
# starts, beside the counts of the kernel's reclaim.
#
# Run as root on the machine under test: python3 -I faults.py > faults.log.
# Each round is a line `@ REALTIME UPTIME NAME=N...`, the counts of
# /proc/vmstat in NAMES, then a line for each thread whose counts moved or
# that sleeps in a fault: `PID COMM STATE MINFLT MAJFLT SWITCHES RUN_DELAY_US
# WCHAN PC`, PC the program's own address, which the first line of a process,
# `maps PID ...`, places in a file. Processes of the owner's account, uid
# 1000, are not read.

import os
import sys
import time

COMMS = ("sshd-session", "sshd-auth", "unix_chkpwd", "bash", "rdpd", "rdp-session")
NAMES = ("nr_free_pages", "nr_active_file", "nr_inactive_file", "pgsteal_kswapd",
         "pgsteal_direct", "workingset_refault_file", "workingset_activate_file",
         "pgmajfault", "allocstall_normal", "pgdeactivate")
OWNER = 1000
STEP = 0.1


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return ""


def main():
    out, last, comms = sys.stdout, {}, {}
    due = time.monotonic()
    while True:
        stats = dict(l.split(" ", 1) for l in read("/proc/vmstat").splitlines())
        out.write("@ %.3f %s %s\n" % (time.time(), read("/proc/uptime").split(" ", 1)[0],
                  " ".join("%s=%s" % (n, stats[n]) for n in NAMES if n in stats)))
        pids = [p for p in os.listdir("/proc") if p.isdigit()]
        comms = {p: c for p, c in comms.items() if p in pids}
        for pid in pids:
            base = "/proc/%s/" % pid
            if comms.get(pid) == "":
                continue
            try:
                if os.stat(base).st_uid == OWNER:
                    comms[pid] = ""
                    continue
            except OSError:
                continue
            comm = read(base + "comm").strip()
            if comm not in COMMS:
                continue
            stat = read(base + "stat")
            sched = read(base + "schedstat").split()
            if not stat or len(sched) < 3:
                continue
            f = stat[stat.rfind(")") + 2:].split()
            now = (f[7], f[9], sched[2])
            wchan = read(base + "wchan") or "0"
            if last.get(pid) == now and f[0] != "D":
                continue
            if comms.get(pid) != comm:
                comms[pid] = comm
                for m in read(base + "maps").splitlines():
                    if " r-xp " in m:
                        w = m.split()
                        out.write("maps %s %s %s %s\n" % (pid, w[0], w[2], w[-1]))
            last[pid] = now
            call = read(base + "syscall").split()
            out.write("%s %s %s %s %s %s %d %s %s\n" % (pid, comm, f[0], f[7], f[9],
                      sched[2], int(sched[1]) // 1000, wchan, call[-1] if call else "?"))
        out.flush()
        due = max(due + STEP, time.monotonic())
        time.sleep(due - time.monotonic() if due > time.monotonic() else 0)


main()
