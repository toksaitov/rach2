# stopwatch.py LOG DIR PORT KERNEL: follow lruread.py's LOG as it grows and,
# when two readings in a row find the free count under the min mark with
# kswapd busy and the lists' scans grown by fewer than STOP pages between
# them, take a snapshot of the guest with snap.py through QEMU's gdb stub on
# PORT, into DIR/snap-N.txt: at most SNAPS of them, a second apart at least,
# and only once the free count has been under the min mark and then above
# ARM, as after case 2's stall load, so that the snapshots are of the load
# that makes progress. It ends when LOG has not grown for a minute. Run from
# the worktree, with the stub started.
import os, subprocess, sys, time

MIN = 20476
STOP = 2000
SNAPS = 4
ARM = 2000000
here = os.path.dirname(os.path.abspath(__file__))


def fields(line):
    w = line.split()
    return {w[i]: float(w[i + 1]) for i in range(1, len(w) - 1, 2)}


def main():
    log, out, port, kernel = sys.argv[1:5]
    pos, prev, taken, last, quiet = 0, None, 0, 0.0, time.time()
    short = armed = False
    while taken < SNAPS and time.time() - quiet < 60:
        time.sleep(0.2)
        with open(log) as f:
            f.seek(pos)
            lines = f.readlines()
            if lines and not lines[-1].endswith('\n'):
                lines.pop()
            pos += sum(len(x) for x in lines)
        if lines:
            quiet = time.time()
        for line in lines:
            try:
                v = fields(line)
            except (ValueError, IndexError):
                continue
            short = short or v['free'] < MIN
            armed = armed or (short and v['free'] > ARM)
            stopped = (armed and prev is not None and v['free'] < MIN and prev['free'] < MIN and
                       v['busy'] == 1 and
                       v['scan_anon'] + v['scan_file'] - prev['scan_anon'] - prev['scan_file'] < STOP)
            prev = v
            if not stopped or time.time() - last < 1.0 or line is not lines[-1]:
                continue
            taken += 1
            name = os.path.join(out, 'snap-%d.txt' % taken)
            with open(name, 'w') as s:
                s.write('stopwatch: at %s: %s' % (time.strftime('%H:%M:%S'), line))
                s.flush()
                subprocess.run(['sh', 'dev-log/92-apps/stall-runaway/ahci.sh', 'in', 'gdb', '-batch',
                                '-nx', '-ex', 'target remote 127.0.0.1:%s' % port, '-x',
                                os.path.join(here, 'snap.py'), kernel], stdout=s,
                               stderr=subprocess.STDOUT, timeout=120)
            last = time.time()
            print('stopwatch: %s' % name, flush=True)


main()
