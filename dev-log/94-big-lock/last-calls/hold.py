# hold.py TREE: holds in the windows of the races that the last takes of the
# big lock on files kept shut, for races.c.
# prctl(0x52414346, 1, OFF, SPOT, 0) arms the caller: its first visit of SPOT
# waits until two threads have said prctl(.., 11), and then until prctl(.., 3)
# or 1.2e9 cycles; prctl(.., 2) says 1 while it waits, 2 once let go, 3 once
# timed out, 4 when the two never came. 14 says how often a call met a record
# that was freed under it, which it then leaves alone, or made a thing twice;
# 20 whether a record of the race was freed at all. OFF undoes a protection for
# each bit; the comments below name them. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start,s.count(start)); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c in pairs:
        assert b.count(a)==1,(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
def header(f,*names):
    s=open(t+f).read(); i=s.index('#include "')
    for n in names:
        if '/'+n.split('/')[-1]+'"' not in s: s=s[:i]+'#include "%s"\n'%n+s[i:]
    open(t+f,'w').write(s)
def end(f,text):
    s=open(t+f).read(); open(t+f,'w').write(s+text)
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'''extern volatile unsigned int race_off;
/* The caller stands at `spot` with the record `p`, or NULL. */
void race_spot(int spot, const void *p);
/* `p` is freed, or is taken for freed. */
void race_free(const void *p);
int race_is(unsigned int bit);
/* Whether `p` was freed while the caller stood at its spot, counted. */
int race_gone(const void *p);
void race_twice(void);
long race_ctl(long cmd, long off, long spot);

'''+s[i:])
header('proc/process.c','smp.h')
end('proc/process.c','''
volatile unsigned int race_off;
static const void *volatile race_watch, *volatile race_freed;
static volatile int race_at, race_pid, race_state, race_go;
static volatile unsigned int race_seen, race_bad;

static uint64_t race_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

int race_is(unsigned int bit)
{
    return (race_off & bit) && current_proc && (int)current_proc->pid == race_pid;
}

int race_gone(const void *p)
{
    if (!p || race_freed != p) {
        return 0;
    }
    __sync_fetch_and_add(&race_bad, 1);
    return 1;
}

void race_free(const void *p)
{
    if (p && p == race_watch) {
        race_freed = p;
    }
}

void race_twice(void)
{
    __sync_fetch_and_add(&race_bad, 1);
}

static void race_pause(void)
{
    unsigned long flags;

    __asm__ volatile("pushf; pop %0" : "=r"(flags));
    if (!(flags & 0x200u)) {
        smp_service();
    }
    __asm__ volatile("pause");
}

void race_spot(int spot, const void *p)
{
    uint64_t t0;

    if (race_at != spot || !current_proc || (int)current_proc->pid != race_pid) {
        return;
    }
    race_at = 0;
    race_watch = p;
    t0 = race_tsc();
    race_state = 1;
    while (race_seen < 2) {
        if (race_tsc() - t0 > 30000000000ull) {
            race_state = 4;
            return;
        }
        race_pause();
    }
    t0 = race_tsc();
    while (!race_go && race_tsc() - t0 < 1200000000u) {
        race_pause();
    }
    race_state = race_go ? 2 : 3;
}

long race_ctl(long cmd, long off, long spot)
{
    if (cmd == 1) {
        race_at = 0;
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_seen = 0;
        race_bad = 0;
        race_freed = 0;
        race_watch = 0;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd == 11) {
        __sync_fetch_and_add(&race_seen, 1);
    } else if (cmd == 14) {
        return (long)race_bad;
    } else if (cmd == 20) {
        return race_freed != 0;
    }
    return race_state;
}
''')
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('\n    switch (SC_ARG(params, 0)) {','\n    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3));\n    }\n    switch (SC_ARG(params, 0)) {')])
header('fs/fuse/control.c','../../proc/process.h')
for f in ('tty/pty.c','ipc/pipe.c','pstore/inode.c'): header(f,'../proc/process.h')
# 1: the list's lock not taken by a lookup of a connection. Spot 1: it is found.
within('fs/fuse/control.c','\nstatic int ctl_lookup(',[
 ('        flags = spin_lock_irqsave(&list_lock);\n','        flags = race_is(1) ? 0 : spin_lock_irqsave(&list_lock);\n'),
 ('        if (ctl) {\n            *out = &ctl->nodes[CTL_DIR];','        if (ctl) {\n            race_spot(1, ctl);\n            if (race_gone(ctl)) {\n                ctl = NULL;\n            }\n        }\n        if (ctl) {\n            *out = &ctl->nodes[CTL_DIR];'),
 ('        spin_unlock_irqrestore(&list_lock, flags);\n','        if (!race_is(1)) {\n            spin_unlock_irqrestore(&list_lock, flags);\n        }\n')])
within('fs/fuse/control.c','\nstatic void control_put(',[('        kfree(ctl);\n','        race_free(ctl);\n        kfree(ctl);\n')])
# 2: an open file counts for nothing at the end of its connection. Spot 2: a
# read has seen the connection there.
within('fs/fuse/control.c','\nvoid fuse_control_remove(',[('        control_put(ctl);\n','        if (race_off & 2u) {\n            race_free(ctl);\n        }\n        control_put(ctl);\n')])
within('fs/fuse/control.c','\nstatic int32_t ctl_read(',[('    value = n->kind == CTL_WAITING','    race_spot(2, n->ctl);\n    if (race_gone(n->ctl)) {\n        return -EIO;\n    }\n    value = n->kind == CTL_WAITING')])
# 4: a pair is freed at once. Spot 3: a listing has found one.
within('tty/pty.c','\nstatic void pty_free(struct pty *p)\n',[('    call_rcu(&p->rcu, pty_free_rcu);\n','    if (race_off & 4u) {\n        race_free(p);\n    }\n    call_rcu(&p->rcu, pty_free_rcu);\n')])
within('tty/pty.c','\nstatic void pty_free_rcu(',[('    kfree(','    race_free((char *)head - offsetof(struct pty, rcu));\n    kfree(')])
within('tty/pty.c','\nint pts_nth(int pts, int n)\n',[('        least = found ?','        if (found) {\n            race_spot(3, found);\n            if (race_gone(found)) {\n                found = NULL;\n            }\n        }\n        least = found ?')])
# 8: a process's record is freed at once. Spot 4: the owner of a lock is found.
within('proc/process.c','\nvoid proc_ref_put(process_t *p)\n',[('        call_rcu(','        if (race_off & 8u) {\n            race_free(p);\n        }\n        call_rcu(')])
within('proc/process.c','\nstatic void proc_free_rcu(',[('    kfree(p);\n','    race_free(p);\n    kfree(p);\n')])
within('proc/ns.c','\nuint32_t pid_seen_by(',[('            h = p ? NULL','            if (p) {\n                race_spot(4, p);\n                if (race_gone(p)) {\n                    p = NULL;\n                }\n            }\n            h = p ? NULL')])
# 16: the lock of the pipes' counts not taken by a resize. Spot 5: the limit
# leaves room.
within('ipc/pipe.c','\nstatic int32_t pipe_charge(',[
 ('    uint32_t irq = spin_lock_irqsave(&pipes_lock);\n','    uint32_t irq = race_is(16) ? 0 : spin_lock_irqsave(&pipes_lock);\n'),
 ('            spin_unlock_irqrestore(&pipes_lock, irq);\n            return -EPERM;','            if (!race_is(16)) {\n                spin_unlock_irqrestore(&pipes_lock, irq);\n            }\n            return -EPERM;'),
 ('    p->nr_accounted = want / PAGE_SIZE;\n    spin_unlock_irqrestore(&pipes_lock, irq);\n','    race_spot(5, NULL);\n    p->nr_accounted = want / PAGE_SIZE;\n    if (!race_is(16)) {\n        spin_unlock_irqrestore(&pipes_lock, irq);\n    }\n')])
# 32: the lock of pstore's making not taken by a mount. Spot 6: there is none.
within('pstore/inode.c','\nstatic int pstore_mount(',[
 ('    mutex_lock(&pstore_making);\n','    if (!race_is(32)) {\n        mutex_lock(&pstore_making);\n    }\n'),
 ('    if (!base) {\n','    if (!base) {\n        race_spot(6, NULL);\n        if (pstore_base) {\n            race_twice();\n        }\n'),
 ('    mutex_unlock(&pstore_making);\n','    if (!race_is(32)) {\n        mutex_unlock(&pstore_making);\n    }\n')])
print('hold.py: six spots')
