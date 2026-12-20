# thr.py PID OUT STOP: every 0.1 s append to OUT each thread of process PID:
# its id, state, the milliseconds it ran and waited on a run queue (schedstat)
# and its wchan, until the file STOP exists.
import os
import sys
import time

pid, out, stop = sys.argv[1], open(sys.argv[2], 'a', buffering=1), sys.argv[3]
base = '/proc/%s/task' % pid
while not os.path.exists(stop):
    parts = ['%.3f' % time.time()]
    try:
        tids = sorted(os.listdir(base), key=int)
    except OSError:
        break
    for t in tids:
        try:
            st = open('%s/%s/stat' % (base, t)).read()
            state = st[st.rindex(')') + 2]
            run, wait, _ = open('%s/%s/schedstat' % (base, t)).read().split()
            wchan = open('%s/%s/wchan' % (base, t)).read() or '-'
        except (OSError, ValueError):
            continue
        parts.append('%s:%s:%d:%d:%s' % (t, state, int(run) // 1000000, int(wait) // 1000000, wchan))
    out.write(' '.join(parts) + '\n')
    time.sleep(0.1)
