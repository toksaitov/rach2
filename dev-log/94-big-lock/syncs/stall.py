# stall.py PATTERN SECONDS: stop each QEMU whose command line has PATTERN for 20
# to 300 ms at random moments, as a loaded host does, for SECONDS.
import os, random, signal, subprocess, sys, threading, time
end = time.time() + float(sys.argv[2])
def stall(pid):
    r = random.Random(pid)
    try:
        while time.time() < end:
            time.sleep(r.uniform(0.02, 0.25))
            os.kill(pid, signal.SIGSTOP)
            try:
                time.sleep(r.uniform(0.02, 0.3))
            finally:
                os.kill(pid, signal.SIGCONT)
    except ProcessLookupError:
        pass
seen = set()
while time.time() < end:
    for p in subprocess.run(['pgrep', '-f', '^qemu-system.*' + sys.argv[1]], capture_output=True, text=True).stdout.split():
        if p not in seen:
            seen.add(p)
            threading.Thread(target=stall, args=(int(p),)).start()
    time.sleep(0.2)
