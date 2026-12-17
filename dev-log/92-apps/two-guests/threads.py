"""threads.py OUT PID...: every 0.2 s, write each thread of each QEMU, its
state, CPU ticks and wait channel, and the host's pressure and reclaim
counters, kept in memory and written to OUT on SIGTERM."""
import os, signal, sys, time

VM = ("compact_stall", "allocstall_normal", "allocstall_movable", "pgmajfault",
      "thp_fault_fallback", "compact_fail", "pgscan_direct", "nr_dirty", "nr_writeback")


def main():
    path, pids = sys.argv[1], sys.argv[2:]
    keep = []

    def dump(*_):
        with open(path, "a") as f:
            f.write("".join(keep))
        os._exit(0)
    signal.signal(signal.SIGTERM, dump)
    while True:
        t = time.time()
        rows = []
        for p in pids:
            try:
                tids = os.listdir("/proc/%s/task" % p)
            except OSError:
                continue
            for tid in tids:
                try:
                    st = open("/proc/%s/task/%s/stat" % (p, tid)).read()
                    wc = open("/proc/%s/task/%s/wchan" % (p, tid)).read()
                except OSError:
                    continue
                comm = st[st.index("(") + 1:st.rindex(")")]
                f = st[st.rindex(")") + 2:].split()
                rows.append("T %.3f %s %s %s %s %d %s" % (t, p, tid, comm.replace(" ", "_"), f[0], int(f[11]) + int(f[12]), wc or "-"))
        ps = []
        for k in ("cpu", "memory", "io"):
            for l in open("/proc/pressure/" + k):
                w = l.split()
                ps.append("%s_%s=%s" % (k, w[0], w[4].split("=")[1]))
        vm = {}
        for l in open("/proc/vmstat"):
            k, v = l.split()
            if k in VM:
                vm[k] = v
        rows.append("P %.3f %s %s" % (t, " ".join(ps), " ".join("%s=%s" % kv for kv in sorted(vm.items()))))
        keep.append("\n".join(rows) + "\n")
        time.sleep(max(0, 0.2 - (time.time() - t)))


main()
