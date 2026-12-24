# hold.py TREE: holds in the windows of the races on FAT, exFAT, the overlay,
# FUSE and the calls that make a mount in steps. prctl(0x52414346, 1, OFF, SPOT,
# NTH) arms the caller: its NTH visit of SPOT waits until prctl(.., 3), or
# prctl(.., 4, 0, SPOT2), which has it wait at SPOT2 next, or 1.2e9 cycles;
# prctl(.., 2) says 1 while it waits, 2 once let go, 3 once timed out;
# prctl(.., 5) counts the lookups that found a node whose last hold had gone.
# OFF undoes a protection for each bit: 1 a read's look for a truncation, 2 a
# lookup's hold of the names, 4 a file's write lock, 8 the last put of a node of
# FAT or exFAT in one step with the list, 16 the lock of a file's copy up, 32 a
# write that goes on past a page of the buffer that was not there, 64 the last put
# of a node of FUSE under its connection's lock, 512 the lock of a mount's
# context, 1024 the end of the wait for a FUSE mount's lock by a SIGKILL, 2048 the
# lock of the list of FUSE's connections, 4096 the parent of a node of FAT or exFAT
# read once the node has left the list. On the kernel's line, race.wide
# waits 300 us before a request of FUSE is offered to the ring, and race.ring
# shows it on the device meanwhile. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def sub(f,pairs):
    s=open(t+f).read()
    for a,b in pairs:
        assert s.count(a)==1,(f,s.count(a),a[:80])
        s=s.replace(a,b)
    open(t+f,'w').write(s)
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start,s.count(start)); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c in pairs:
        assert b.count(a)==1,(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'extern volatile unsigned int race_off, race_seen;\nvoid race_spot(int spot);\nlong race_ctl(long cmd, long off, long spot, long nth);\n\n'+s[i:])
s=open(t+'proc/process.c').read()+'''
volatile unsigned int race_off, race_seen;
static volatile int race_at, race_pid, race_nth, race_state, race_go, race_next;

static uint64_t race_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void race_spot(int spot)
{
    uint64_t t0;

    if (race_at != spot || !current_proc || (int)current_proc->pid != race_pid || --race_nth > 0) {
        return;
    }
    race_at = 0;
    t0 = race_tsc();
    race_state = 1;
    while (!race_go && race_tsc() - t0 < 1200000000u) {
        __asm__ volatile("pause");
    }
    race_state = race_go ? 2 : 3;
    if (race_next) {
        race_go = 0;
        race_at = race_next;
        race_next = 0;
    }
}

long race_ctl(long cmd, long off, long spot, long nth)
{
    if (cmd == 1) {
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_seen = 0;
        race_next = 0;
        race_nth = (int)nth;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
    } else if (cmd == 3 || cmd == 4) {
        race_next = cmd == 4 ? (int)spot : 0;
        race_state = cmd == 4 ? 0 : race_state;
        race_go = 1;
    } else if (cmd == 5) {
        return (long)race_seen;
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    long rc;\n','    long rc;\n\n    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));\n    }\n')])
def header(f,line):
    s=open(t+f).read()
    if 'proc/process.h"' not in s:
        i=s.index('#include "'); s=s[:i]+line+s[i:]
        open(t+f,'w').write(s)
header('fs/fat32.c','#include "../proc/process.h"\n'); header('fs/exfat.c','#include "../proc/process.h"\n')
header('fs/overlay/copy.c','#include "../../proc/process.h"\n'); header('fs/fuse/inode.c','#include "../../proc/process.h"\n')
# 1: a read with its cluster found, before the bytes
within('fs/fat32.c','\nstatic int32_t read_reach(',[('        if (rc == 0) {\n            rc = fat_read','        race_spot(1);\n        if (rc == 0) {\n            rc = fat_read')])
within('fs/exfat.c','\nstatic int32_t read_reach(',[('        rc = ex_read_bytes(','        race_spot(1);\n        rc = ex_read_bytes(')])
within('fs/fat32.c','\nstatic int32_t fat_read(',[('&n->cuts != r.cuts)','&n->cuts != r.cuts && !(race_off & 1u))')])
within('fs/exfat.c','\nstatic int32_t ex_read(',[('&n->cuts != r.cuts)','&n->cuts != r.cuts && !(race_off & 1u))')])
# 2 and 10: a lookup with the entry found, before its node, and with it
within('fs/fat32.c','\nstatic int lookup_node(',[('{\n    struct fat_node *n = node_for(fm, dir_cluster, sc);\n','{\n    struct fat_node *n;\n\n    race_spot(2);\n    n = node_for(fm, dir_cluster, sc);\n    race_spot(10);\n')])
within('fs/exfat.c','\nstatic int lookup_name(',[('    *node = node_for(em, d, &set);\n','    race_spot(2);\n    *node = node_for(em, d, &set);\n    race_spot(10);\n')])
for f,l,v in (('fs/fat32.c','fat_lookup','fm'),('fs/exfat.c','ex_lookup','em')):
    within(f,'\nstatic int '+l+'(',[('    sleep_lock_take(&%s->names);\n'%v,'    if (!(race_off & 2u)) {\n        sleep_lock_take(&%s->names);\n    }\n'%v),('    sleep_lock_give(&%s->names);\n'%v,'    if (!(race_off & 2u)) {\n        sleep_lock_give(&%s->names);\n    }\n'%v)])
# 3 and 4: a piece of a write, before its bytes, and between two pieces, with the node's lock let go
for f,l in (('fs/fat32.c','fat'),('fs/exfat.c','ex')):
    for op,w in (('lock_write','take'),('unlock_write','give')):
        within(f,'\nstatic void %s_%s('%(l,op),[('    (void)mnt;\n','    (void)mnt;\n    if (race_off & 4u) {\n        return;\n    }\n')])
within('syscall_fs.c','\nstatic int32_t file_write_pieces(',[('        n = file_write_piece(ofd','        race_spot(3);\n        n = file_write_piece(ofd'),('        if (!state->own) {\n','        if (!state->own || (race_off & 32u)) {\n'),('        vfs_node_unlock(&state->file);\n','        vfs_node_unlock(&state->file);\n        race_spot(4);\n')])
# 5: the last put of a node of FAT and exFAT
for f,l,v,p in (('fs/fat32.c','fat','fat_mount *fm','fm'),('fs/exfat.c','ex','ex_mount *em','em')):
    within(f,'\nstatic int node_leaves(',[('    uint32_t flags = spin','    int early = (race_off & 8u) ? ref_put(&n->refs) : -1;\n    uint32_t flags;\n    int last;\n\n    race_spot(5);\n    flags = spin'),('    int last = ref_put(&n->refs);\n','    last = early >= 0 ? early : ref_put(&n->refs);\n')])
    within(f,'\nstatic struct %s_node *node_find('%l,[('    if (n) {\n        ref_get','    if (n) {\n        race_seen += n->refs == 0;\n        ref_get')])
    within(f,'\nstatic void %s_put('%l,[('_node *up;\n','_node *up, *early = n->up;\n'),('        up = n->up;','        up = (race_off & 4096u) ? early : n->up;'),('        call_rcu(&n->rcu, node_free);\n','        if (!(race_off & 8u)) {\n            call_rcu(&n->rcu, node_free);\n        }\n')])
# 6: a copy up, with the bytes copied, before it takes the file's name
within('fs/overlay/copy.c','\nstatic int copy_once(',[('mutex_lock_killable(&node->copying);','(race_off & 16u) ? 0 : mutex_lock_killable(&node->copying);'),('    mutex_unlock(&node->copying);\n','    if (!(race_off & 16u)) {\n        mutex_unlock(&node->copying);\n    }\n')])
within('fs/overlay/copy.c','\nstatic int copy_one(',[('        ovl_upper_hold(fs, node->parent, &parent);\n','        race_spot(6);\n        ovl_upper_hold(fs, node->parent, &parent);\n')])
# 7: the last put of a node of FUSE
within('fs/fuse/inode.c','\nvoid fuse_put(',[('    fuse_conn_enter(fc);\n    while (n && ref_put(&n->refs)) {\n        n = node_end(n);\n    }\n','    if (race_off & 64u) {\n        int last = ref_put(&n->refs);\n\n        race_spot(7);\n        fuse_conn_enter(fc);\n        n = last ? node_end(n) : NULL;\n    } else {\n        race_spot(7);\n        fuse_conn_enter(fc);\n    }\n    while (n && ref_put(&n->refs)) {\n        n = node_end(n);\n    }\n')])
within('fs/fuse/inode.c','\nstatic struct fuse_node *node_end(',[('    call_rcu(&n->rcu, node_free);\n','    if (!(race_off & 64u)) {\n        call_rcu(&n->rcu, node_free);\n    }\n')])
within('fs/fuse/inode.c','\nint fuse_take_entry(',[('    n = fuse_node_find(fs, out->nodeid);\n','    n = fuse_node_find(fs, out->nodeid);\n    race_seen += n && n->refs == 0;\n')])
# 8: a detached tree, between its descriptor's opening and its gift to it
within('fs/mountapi.c','\nstatic long tree_install(',[('    fd_slot(','    race_spot(8);\n    fd_slot(')])
# 9: a file system made by one of two calls on a context
within('fs/mountapi.c','\nstatic int config_create(',[('    rc = vfs_fs_make(','    race_spot(9);\n    rc = vfs_fs_make(')])
within('fs/mountapi.c','\nstatic int context_take(',[('    rc = sleep_lock_take_killable(&(*fc)->lock);\n','    rc = (race_off & 512u) ? 0 : sleep_lock_take_killable(&(*fc)->lock);\n')])
within('fs/mountapi.c','\nstatic void context_give(',[('    sleep_lock_give(&fc->lock);\n','    if (!(race_off & 512u)) {\n        sleep_lock_give(&fc->lock);\n    }\n')])
within('fs/vfs.c','\nvoid vfs_ns_lock(',[('    if (vfs_served(mnt)) {\n','    if (vfs_served(mnt) && !(race_off & 1024u)) {\n')])
# 11: a connection found in fusectl's list, before its hold. The type has no
# marks, so its lookup has the big lock, which this kernel gives back for it: the
# list's own lock alone is tried
header('fs/fuse/control.c','#include "../../proc/process.h"\n#include "../../proc/smp.h"\n')
within('fs/fuse/control.c','\nstatic int ctl_lookup(',[('    uint32_t flags;\n','    uint32_t flags;\n    int depth;\n'),('        flags = spin_lock_irqsave(&list_lock);\n','        depth = bkl_pause();\n        flags = (race_off & 2048u) ? 0 : spin_lock_irqsave(&list_lock);\n'),('        if (ctl) {\n            *out','        if (ctl) {\n            race_spot(11);\n            race_seen += ctl->refs == 0;\n            *out'),('        spin_unlock_irqrestore(&list_lock, flags);\n','        if (!(race_off & 2048u)) {\n            spin_unlock_irqrestore(&list_lock, flags);\n        }\n        bkl_resume(depth);\n')])
within('fs/fuse/control.c','\nstatic void control_put(',[('        kfree(ctl);\n','        if (!(race_off & 2048u)) {\n            kfree(ctl);\n        }\n')])
# the ring: a request between the queue and the ring
within('fs/fuse/connection.c','\nstatic void offer(',[('{\n    if (ring','{\n    if (ring && (fc->flags2 & FUSE_OVER_IO_URING) && kcmdline_has("race.wide")) {\n        if (kcmdline_has("race.ring")) {\n            request_set(fc, r, FUSE_QUEUED, 0);\n        }\n        k_udelay(300);\n    }\n    if (ring')])
s=open(t+'fs/fuse/connection.c').read(); i=s.index('#include "'); open(t+'fs/fuse/connection.c','w').write(s[:i]+'#include "../../cmdline.h"\n#include "../../udelay.h"\n'+s[i:])
