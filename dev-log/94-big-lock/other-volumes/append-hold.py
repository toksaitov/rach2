# append-hold.py TREE: a hold in a write that appends, between its reading of the
# file's size and its bytes, for append.c. prctl(0x52414346, 1, OFF, PID) arms
# the process PID, which waits there until prctl(.., 3), or 30e9 cycles, and OFF
# undoes the look whether SIGKILL kept a caller from the lock
# (`vfs_node_lock_killable`); prctl(.., 2) says 1 while it waits, 2 once let go,
# 3 once timed out. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def sub(f,a,b):
    s=open(t+f).read(); assert s.count(a)==1,(f,s.count(a),a[:80]); open(t+f,'w').write(s.replace(a,b))
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'''extern volatile int race_off;
void race_spot(void);
long race_ctl(long cmd, long off, long pid);

'''+s[i:])
s=open(t+'proc/process.c').read()+'''
volatile int race_off;
static volatile int race_pid, race_state, race_go;

static uint64_t race_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void race_spot(void)
{
    uint64_t t0;

    if (!race_pid || !current_proc || (int)current_proc->pid != race_pid) {
        return;
    }
    race_pid = 0;
    t0 = race_tsc();
    race_state = 1;
    while (!race_go && race_tsc() - t0 < 30000000000ull) {
        __asm__ volatile("pause");
    }
    race_state = race_go ? 2 : 3;
}

long race_ctl(long cmd, long off, long pid)
{
    if (cmd == 1) {
        race_off = (int)off;
        race_go = race_state = 0;
        race_pid = (int)pid;
    } else if (cmd == 3) {
        race_go = 1;
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
s=open(t+'syscall_proc.c').read(); i=s.index('\nlong sys_prctl(isr_params_t *params)\n'); a='    long rc;\n'; j=s.index(a,i)
open(t+'syscall_proc.c','w').write(s[:j]+a+'''
    if (SC_ARG(params, 0) == 0x52414346u) {
        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3));
    }
'''+s[j+len(a):])
sub('syscall_fs.c','        pos = vst.size;\n    }\n    if (count > 0 && vfs_fsize_refused','        pos = vst.size;\n        race_spot();\n    }\n    if (count > 0 && vfs_fsize_refused')
sub('fs/nodelock.c','    return vfs_served(base) && ','    return !race_off && vfs_served(base) && ')
