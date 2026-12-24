# hold.py TREE: holds in the windows of the races of seccomp's filters, of the
# eBPF programs, maps and attachments, and of a clone into a group, for races.c.
# prctl(0x52414346, 1, OFF, SPOT, 0) arms the caller: its first visit of SPOT
# waits until two threads have said prctl(.., 11), and then until prctl(.., 3)
# or 1.2e9 cycles; prctl(.., 2) says 1 while it waits, 2 once let go, 3 once
# timed out, 4 when the two never came. 14 says how often a call met a record
# that was freed under it, which it then leaves alone; 20 is the count of what
# descriptor OFF is open on, of its filter's shares for a socket; 21 adds one to
# it; 22 says how many programs a work has freed. OFF undoes a protection for
# each bit; the comments below name them. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start,s.count(start)); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c in pairs:
        assert b.count(a)==1,(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
def header(f,name):
    s=open(t+f).read(); i=s.index('#include "')
    if '/'+name.split('/')[-1]+'"' not in s: open(t+f,'w').write(s[:i]+'#include "%s"\n'%name+s[i:])
def end(f,text):
    s=open(t+f).read(); open(t+f,'w').write(s+text)
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'''extern volatile unsigned int race_off, race_bad, race_works;
extern void *volatile race_freed; /* the record last freed under a call */
void race_spot(int spot);
int race_is(unsigned int bit);
/* Whether `p` was freed while the caller stood at its spot, counted. */
int race_gone(const void *p);
long race_ctl(long cmd, long off, long spot);
volatile unsigned int *race_count(int fd);

'''+s[i:])
header('proc/process.c','smp.h')
end('proc/process.c','''
volatile unsigned int race_off, race_bad, race_works;
void *volatile race_freed;
static volatile int race_at, race_pid, race_state, race_go;
static volatile unsigned int race_seen;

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

static void race_pause(void)
{
    unsigned long flags;

    __asm__ volatile("pushf; pop %0" : "=r"(flags));
    if (!(flags & 0x200u)) {
        smp_service();
    }
    __asm__ volatile("pause");
}

void race_spot(int spot)
{
    uint64_t t0;

    if (race_at != spot || !current_proc || (int)current_proc->pid != race_pid) {
        return;
    }
    race_at = 0;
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
    volatile unsigned int *count;

    switch (cmd) {
    case 1:
        race_at = 0;
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_seen = 0;
        race_bad = 0;
        race_freed = 0;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
        break;
    case 3:
        race_go = 1;
        break;
    case 11:
        __sync_fetch_and_add(&race_seen, 1);
        break;
    case 14:
        return (long)race_bad;
    case 20:
    case 21:
        count = race_count((int)off);
        if (!count) {
            return -EBADF;
        }
        return (long)(cmd == 21 ? __sync_add_and_fetch(count, 1) : *count);
    case 22:
        return (long)race_works;
    default:
        break;
    }
    return race_state;
}
''')
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    switch (SC_ARG(params, 0)) {\n','    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3));\n    }\n    switch (SC_ARG(params, 0)) {\n')])
# 1: the signal state's lock not taken by an install. Spot 1: every thread's
# chain found to be part of the caller's.
within('proc/seccomp.c','\nstatic int32_t set_mode_filter(',[
 ('    state = signal_state_lock();\n','    state = race_is(1) ? 0 : signal_state_lock();\n'),
 ('    signal_state_unlock(state);\n','    if (!race_is(1)) {\n        signal_state_unlock(state);\n    }\n')])
within('proc/seccomp.c','\nstatic int32_t filter_attach(',[('    f->prev = self->seccomp;\n','    race_spot(1);\n    f->prev = self->seccomp;\n')])
b='proc/device-bpf/bpf.c'
m='proc/device-bpf/map.c'
header(m,'../process.h')
# 2: the lock of the list of programs. Spot 2: the head of the list read.
within(b,'\nstatic void prog_list(',[
 ('irq = spin_lock_irqsave(&progs_lock);','irq = race_is(2) ? 0 : spin_lock_irqsave(&progs_lock);'),
 ('    progs = prog;\n    spin_unlock_irqrestore(&progs_lock, irq);\n','    race_spot(2);\n    progs = prog;\n    if (!race_is(2)) {\n        spin_unlock_irqrestore(&progs_lock, irq);\n    }\n')])
# 4: a program found by its id referenced though its last reference went. Spot
# 3: the last went. A program freed with a reference is counted and kept.
within(b,'\nstatic long prog_get_fd_by_id(',[('!ref_get_live(&prog->refs)','!((race_off & 4) ? (ref_get(&prog->refs), 1) : ref_get_live(&prog->refs))')])
within(b,'\nstatic void prog_put(struct devbpf_prog *prog)\n{',[('    irq = spin_lock_irqsave(','    race_spot(3);\n    irq = spin_lock_irqsave(')])
within(b,'\nstatic void prog_free(struct devbpf_prog *prog)\n{',[('    for (i = 0;','    if (prog->refs) {\n        race_freed = prog;\n        (void)race_gone(prog);\n        return;\n    }\n    for (i = 0;')])
within(b,'\nstatic void prog_free_late(',[('    prog_free(','    __sync_fetch_and_add(&race_works, 1);\n    prog_free(')])
# 8: the maps' lock in an update of a hash. Spot 4: the key looked for.
within(m,'\nstatic int hash_set(',[
 ('irq = devbpf_lock();','irq = race_is(8) ? 0 : devbpf_lock();'),
 ('    if (rc == 0 && !at && map->count >=','    race_spot(4);\n    if (rc == 0 && !at && map->count >='),
 ('    devbpf_unlock(irq);\n','    if (!race_is(8)) {\n        devbpf_unlock(irq);\n    }\n')])
# 16: the same in a deletion. Spot 5: the key found.
within(m,'\nint devbpf_map_delete(',[
 ('    irq = devbpf_lock();\n','    irq = race_is(16) ? 0 : devbpf_lock();\n'),
 ('    if (at) {\n','    race_spot(5);\n    if (at) {\n'),
 ('    devbpf_unlock(irq);\n','    if (!race_is(16)) {\n        devbpf_unlock(irq);\n    }\n')])
# 32: the same in an update of a trie. Spot 6: room found.
within(m,'\nstatic int prefix_set(',[
 ('    irq = devbpf_lock();\n','    irq = race_is(32) ? 0 : devbpf_lock();\n'),
 ('    left = rc ?','    race_spot(6);\n    left = rc ?'),
 ('    devbpf_unlock(irq);\n','    if (!race_is(32)) {\n        devbpf_unlock(irq);\n    }\n')])
# 64: cgroup_mutex in an attachment. Spot 7: the group's flags and list judged.
within(b,'\nstatic long prog_attach(',[
 ('    cgroup_lock();\n','    if (!race_is(64)) {\n        cgroup_lock();\n    }\n'),
 ('    cgroup_unlock();\n','    if (!race_is(64)) {\n        cgroup_unlock();\n    }\n')])
within(b,'\nstatic int attach_locked(',[('    rc = attach_slot(s, flags, prog, old, &l);\n','    rc = attach_slot(s, flags, prog, old, &l);\n    race_spot(7);\n')])
# 128: the same in a detachment. Spot 8: the program found.
within(b,'\nstatic long prog_detach(',[
 ('    cgroup_lock();\n','    if (!race_is(128)) {\n        cgroup_lock();\n    }\n'),
 ('    cgroup_unlock();\n','    if (!race_is(128)) {\n        cgroup_unlock();\n    }\n')])
within(b,'\nstatic int detach_locked(',[('    link_drop(s, list, link);\n','    {\n        struct devbpf_link *l = *link;\n\n        race_spot(8);\n        if (race_gone(l)) {\n            return -EIO;\n        }\n    }\n    link_drop(s, list, link);\n')])
within(b,'\nstatic void link_drop(',[('    kfree(l);\n','    race_freed = l;\n    kfree(l);\n')])
# 256: the same in a query. Spot 9: a program of the list met.
within(b,'\nstatic long prog_query(',[
 ('    cgroup_lock();\n','    if (!race_is(256)) {\n        cgroup_lock();\n    }\n'),
 ('    cgroup_unlock();\n','    if (!race_is(256)) {\n        cgroup_unlock();\n    }\n')])
within(b,'\nstatic int query_locked(',[('        q->ids[i++] = l->prog->id;\n','        race_spot(9);\n        if (race_gone(l)) {\n            break;\n        }\n        q->ids[i++] = l->prog->id;\n')])
# 512, 1024, 2048: the counts of a map, of a program and of a filter's shares
# read, held at spots 10, 11 and 12, and written, in place of one operation.
def split(f,fn,call,p,bit,spot,by,then=''):
    within(f,fn,[(call,'    if (race_is(%d)) {\n        unsigned int was = *%s;\n\n        race_spot(%d);\n        *%s = was %s 1u;\n%s    } else {\n        race_spot(%d);\n        %s\n    }\n'%(bit,p,spot,p,by,then,spot,call.strip()))])
split(b,'\nstatic int map_place(','    ref_get(&map->refs);\n','&map->refs',512,10,'+')
split(b,'\nint devbpf_sock_filter(','    ref_get(&prog->refs);\n','&prog->refs',1024,11,'+')
within(b,'\nstatic void sock_put(',[('    if (ref_put(&f->shares)) {\n','''    if (race_is(2048)) {
        unsigned int was = f->shares;

        race_spot(12);
        f->shares = was - 1u;
        return;
    }
    race_spot(12);
    if (ref_put(&f->shares)) {
''')])
header(b,'../../network/socket/socket.h')
end(b,'''
volatile unsigned int *race_count(int fd)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);

    if (e && e->ops == &prog_ops) {
        return &((struct devbpf_prog *)e->priv)->refs;
    }
    if (e && e->ops == &map_ops) {
        return &((struct devbpf_map *)e->priv)->refs;
    }
    return e && e->type == FD_TYPE_SOCKET && e->sock && e->sock->filter ? &e->sock->filter->shares : NULL;
}
''')
# 4096: cgroup_mutex in a clone into a group. Spot 13: the child is its member.
within('fs/cgroup2/mount.c','\nint cgroup_clone_into(',[
 ('    cgroup_lock();\n','    if (!race_is(4096)) {\n        cgroup_lock();\n    }\n'),
 ('    if (rc) {\n','    race_spot(13);\n    if (rc && !race_is(4096)) {\n')])
