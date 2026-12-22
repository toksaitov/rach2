# vcpu.py PID SECONDS: every 100 ms, whether the testing host ran the
# threads of the QEMU process PID, for the guest of guest.sh.
#
# A line `@ REALTIME LATE_MS LOAD STEAL` opens each round: LATE_MS the round's
# own lateness, LOAD the host's load over a minute, STEAL the ticks the
# hypervisor under the host took from it since the last round. Then a line for
# each vCPU thread and the main one: `COMM RUN_MS DELAY_MS STATE WCHAN`, the
# time it ran and the time it waited on the host's run queue since the last
# round (/proc/PID/task/TID/schedstat), its state and where it sleeps, so that
# a vCPU asleep in futex_* waits for QEMU's own lock and one in kvm_* has
# halted.

import os
import sys
import time

STEP = 0.1


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return ""


def main():
    pid, end = sys.argv[1], time.monotonic() + float(sys.argv[2])
    task = "/proc/%s/task/" % pid
    names = {}
    for tid in sorted(os.listdir(task), key=int):
        comm = read(task + tid + "/comm").strip()
        if tid == pid or comm.startswith("CPU "):
            names[tid] = comm.replace(" ", "")
    last, stolen = {}, None
    due = time.monotonic()
    while due < end and os.path.isdir(task):
        late = (time.monotonic() - due) * 1000
        steal = int(read("/proc/stat").split(None, 9)[8])
        print("@ %.3f %.0f %s %d" % (time.time(), late,
              read("/proc/loadavg").split(" ", 1)[0],
              steal - (steal if stolen is None else stolen)))
        stolen = steal
        for tid, comm in names.items():
            sched = read(task + tid + "/schedstat").split()
            stat = read(task + tid + "/stat")
            if len(sched) < 2 or not stat:
                continue
            now = [int(v) / 1e6 for v in sched[:2]]
            was = last.get(tid, now)
            last[tid] = now
            print("%s %.1f %.1f %s %s" % (comm, now[0] - was[0], now[1] - was[1],
                  stat[stat.rfind(")") + 2], read(task + tid + "/wchan") or "0"))
        due += STEP
        time.sleep(max(0.0, due - time.monotonic()))


main()
