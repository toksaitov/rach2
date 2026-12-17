"""Count, once a second, what the host sees of each virtual processor.

Usage: hostsample.py STATE OUT

STATE is the state directory of tests/system/installed-desktop/run.sh,
RACH2_DESKTOP, with QEMU's pid in STATE/pid; QEMU must have a second QMP
socket at STATE/qmp2, which RACH2_DESKTOP_DEVICES gives it as
"-qmp unix:STATE/qmp2,server=on,wait=off". For each processor of that QEMU
it writes the change over the second of KVM's own counters, read through
QMP's query-stats without taking the processor out of the guest, and of its
host thread's times from /proc:

  MS cpuN st=S run=MS wait=MS guest=TICKS exits= halt= intr= inj= wake=
     hwait=MS sig= reqirq= win= yield= io= mmio= pf= tlb= preempt=
     reload= emul= blk=B

exits is every exit, halt the HLT exits, intr the exits for a host
interrupt, inj the interrupts injected, wake the wakes from a halt, hwait
the time spent halted, blk whether the processor is halted now, run and
wait the thread's time on a host processor and in the host's run queue;
the rest are KVM's counters of the same names (signal_exits,
request_irq_exits, irq_window_exits, directed_yield_attempted, io_exits,
mmio_exits, pf_taken, tlb_flush, preemption_reported, host_state_reload,
insn_emulation). Each second also gets one line for the host:

  MS host load=L qemus=N qcpu=S users=U:S,... usr= sys= idle= guest=

with the number of QEMU processes on the host and the host processor
seconds they used in the second, in all and by account, and the host's
share of its processors' time in user mode (less guests), in the kernel,
idle and in guests. It connects again whenever QEMU starts again, and runs
until killed.
"""
import json
import os
import pwd
import socket
import sys
import time

state, out = sys.argv[1], sys.argv[2]
log = open(out, "a", buffering=1)
HZ = os.sysconf("SC_CLK_TCK")
WANT = [("exits", "exits"), ("halt", "halt_exits"), ("intr", "irq_exits"),
        ("inj", "irq_injections"), ("wake", "halt_wakeup"),
        ("hwait", "halt_wait_ns"), ("sig", "signal_exits"),
        ("reqirq", "request_irq_exits"), ("win", "irq_window_exits"),
        ("yield", "directed_yield_attempted"), ("io", "io_exits"),
        ("mmio", "mmio_exits"), ("pf", "pf_taken"), ("tlb", "tlb_flush"),
        ("preempt", "preemption_reported"), ("reload", "host_state_reload"),
        ("emul", "insn_emulation")]


class Qmp:
    def __init__(self, p):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(5)
        self.s.connect(p)
        self.f = self.s.makefile("rwb", buffering=0)
        self.recv()
        self.cmd("qmp_capabilities")

    def recv(self):
        while True:
            line = self.f.readline()
            if not line:
                raise EOFError
            msg = json.loads(line)
            if "event" not in msg:
                return msg

    def cmd(self, name, **args):
        self.f.write((json.dumps({"execute": name, "arguments": args}) + "\n").encode())
        return self.recv()


def read(path):
    try:
        with open(path) as f:
            return f.read()
    except OSError:
        return None


def thread(pid, tid):
    """State, user+system ticks, guest ticks, run ns, wait ns of a thread."""
    st = read("/proc/%d/task/%d/stat" % (pid, tid))
    ss = read("/proc/%d/task/%d/schedstat" % (pid, tid))
    if not st or not ss:
        return None
    f = st[st.rindex(")") + 2:].split()
    run, wait = ss.split()[:2]
    return f[0], int(f[11]) + int(f[12]), int(f[40]), int(run), int(wait)


def qemus():
    """Host ticks used so far by each QEMU process, with its account."""
    seen = {}
    for d in os.listdir("/proc"):
        if not d.isdigit():
            continue
        cmd = read("/proc/%s/cmdline" % d)
        if not cmd or "qemu-system" not in cmd.split("\0")[0]:
            continue
        st = read("/proc/%s/stat" % d)
        if not st:
            continue
        f = st[st.rindex(")") + 2:].split()
        try:
            user = pwd.getpwuid(os.stat("/proc/" + d).st_uid).pw_name
        except (KeyError, OSError):
            user = "?"
        seen[int(d)] = (user, int(f[11]) + int(f[12]))
    return seen


def cpustat():
    """The host's ticks so far: user, system, idle, guest."""
    f = read("/proc/stat").split("\n", 1)[0].split()[1:]
    v = [int(x) for x in f]
    return v[0] + v[1], v[2] + v[5] + v[6], v[3] + v[4], v[8] + v[9]


last_stat = [None]


def host_line(now, before, after, dt):
    load = read("/proc/loadavg").split()[0]
    cs, share = cpustat(), ""
    if last_stat[0]:
        d = [a - b for a, b in zip(cs, last_stat[0])]
        tot = float(sum(d[:3])) or 1.0
        share = " usr=%.0f%% sys=%.0f%% idle=%.0f%% guest=%.0f%%" % tuple(
            100.0 * x / tot for x in (d[0] - d[3], d[1], d[2], d[3]))
    last_stat[0] = cs
    total, users = 0.0, {}
    for pid, (user, ticks) in after.items():
        if pid in before:
            s = (ticks - before[pid][1]) / HZ / dt
            total += s
            users[user] = users.get(user, 0.0) + s
    u = ",".join("%s:%.1f" % (k.replace("toksaitov-", ""), v) for k, v in sorted(users.items()))
    log.write("%d host load=%s qemus=%d qcpu=%.1f users=%s%s\n" % (now, load, len(after), total, u, share))


def kvm(q):
    r = q.cmd("query-stats", target="vcpu", providers=[{"provider": "kvm"}])
    vals = {}
    for v in r.get("return", []):
        vals[v.get("qom-path")] = {st["name"]: st["value"] for st in v.get("stats", [])
                                   if isinstance(st.get("value"), int)}
    return vals


def run(q, pid):
    cpus = q.cmd("query-cpus-fast").get("return", [])
    log.write("%d connected pid %d, %d cpus, threads %s\n" % (
        int(time.time() * 1000), pid, len(cpus),
        " ".join("%d:%d" % (c["cpu-index"], c["thread-id"]) for c in cpus)))
    first = kvm(q)
    if first:
        log.write("%d names %s\n" % (int(time.time() * 1000), " ".join(sorted(next(iter(first.values()))))))
    prev_k, prev_t, prev_q, prev_m = first, {}, qemus(), time.monotonic()
    for c in cpus:
        prev_t[c["cpu-index"]] = thread(pid, c["thread-id"])
    while True:
        time.sleep(max(0.0, 1.0 - (time.monotonic() - prev_m)))
        m = time.monotonic()
        now = int(time.time() * 1000)
        dt = m - prev_m
        k = kvm(q)
        qs = qemus()
        host_line(now, prev_q, qs, dt)
        for c in cpus:
            i, path = c["cpu-index"], c["qom-path"]
            t = thread(pid, c["thread-id"])
            a, b = prev_k.get(path, {}), k.get(path, {})
            parts = []
            for short, name in WANT:
                if name in b and name in a:
                    d = b[name] - a[name]
                    parts.append("%s=%d" % (short, d // 1000000 if name.endswith("_ns") else d))
            if "blocking" in b:
                parts.append("blk=%d" % b["blocking"])
            if t and prev_t.get(i):
                p = prev_t[i]
                parts[0:0] = ["st=%s" % t[0], "run=%d" % ((t[3] - p[3]) // 1000000),
                              "wait=%d" % ((t[4] - p[4]) // 1000000), "guest=%d" % (t[2] - p[2])]
            prev_t[i] = t
            log.write("%d cpu%d %s\n" % (now, i, " ".join(parts)))
        prev_k, prev_q, prev_m = k, qs, m


while True:
    try:
        pid = int(read(os.path.join(state, "pid")) or "0")
    except ValueError:
        pid = 0
    sock = os.path.join(state, "qmp2")
    if not pid or not os.path.exists(sock) or not os.path.exists("/proc/%d" % pid):
        time.sleep(0.5)
        continue
    try:
        run(Qmp(sock), pid)
    except (OSError, EOFError, ValueError, KeyError, AttributeError) as e:
        log.write("%d disconnected: %s\n" % (int(time.time() * 1000), e))
        time.sleep(0.5)
