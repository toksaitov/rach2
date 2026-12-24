# hold.py TREE: holds in the windows of the files in memory: a name made, a
# write, a fault on a mapping, a seal and a page of the quota. prctl(0x52414346,
# 1, OFF, SPOT, NTH) arms the caller: its NTH visit of SPOT waits until
# prctl(.., 3) or 1.2e9 cycles; prctl(.., 2) says 1 while it waits, 2 once let
# go, 3 once timed out. OFF undoes a protection for each bit: 1 a directory's
# lock, 2 a file's two locks, 4 the count of zaps by which a fault sees a
# truncation, 8 the look at the size under the lock of the pages, 16 the count
# of the writable mappings against a seal, 32 the one step of the quota's look
# and count. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def sub(f,pairs):
    s=open(t+f).read()
    for a,b in pairs:
        assert s.count(a)==1,(f,s.count(a),a[:80])
        s=s.replace(a,b)
    open(t+f,'w').write(s)
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c in pairs:
        assert b.count(a)==1,(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'extern volatile unsigned int race_off;\nvoid race_spot(int spot);\nlong race_ctl(long cmd, long off, long spot, long nth);\n\n'+s[i:])
s=open(t+'proc/process.c').read()+'''
volatile unsigned int race_off;
static volatile int race_at, race_pid, race_nth, race_state, race_go;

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
}

long race_ctl(long cmd, long off, long spot, long nth)
{
    if (cmd == 1) {
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_nth = (int)nth;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    long rc;\n','    long rc;\n\n    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));\n    }\n')])
# 1: a name made, between the look at its directory and the new entry; 1 and 2 the locks of a node
s=open(t+'fs/tmpfs.c').read()
s=s.replace('    sleep_lock_assert(','    if (!(race_off & 1u))\n        sleep_lock_assert(')
for op,l in (('lock_node','take(&((struct tmpfs_node *)node)->lock)'),('unlock_node','give(&((struct tmpfs_node *)node)->lock)'),
             ('lock_write','take(&((struct tmpfs_node *)node)->write_lock)'),('unlock_write','give(&((struct tmpfs_node *)node)->write_lock)')):
    a='    sleep_lock_'+l+';\n'
    assert s.count(a)==1,(op,s.count(a))
    s=s.replace(a,'    if (race_off & (is_dir((struct tmpfs_node *)node) ? 1u : 2u)) {\n        return;\n    }\n'+a)
open(t+'fs/tmpfs.c','w').write(s)
within('fs/tmpfs.c','\nstatic int make_node(struct vfs_mount *mnt',[('    rc = add_entry(d, name, n);\n','    race_spot(1);\n    rc = add_entry(d, name, n);\n')])
# 2: a write, between its look at the seals and the bytes, with its place in the file known
within('fs/tmpfs.c','\nstatic int32_t tmpfs_write(struct vfs_mount *mnt',[('    return shmem_write(','    race_spot(2);\n    return shmem_write(')])
# 7: a write that grows the file, between the look at the size and the new one
within('mm/shmem.c','\nint32_t shmem_write(struct shmem *sh',[('            shmem_size_set(sh, off + done);\n','            race_spot(7);\n            shmem_size_set(sh, off + done);\n')])
# 3 and 4: a fault with a page of the file in hand and the regions' lock let go: a store's, and a read's with the pages around
within('mm/paging.c','\nstatic int share_unlocked(struct mm *mm',[('    if (callback_end(mm, bkl) != 0) {\n','    race_spot(3);\n    if (callback_end(mm, bkl) != 0) {\n')])
within('mm/paging.c','\nstatic int region_same(struct mm *mm',[('mm->zaps == seq;','(mm->zaps == seq || (race_off & 4u));')])
within('mm/paging.c','\nstatic int shared_fault(struct mm *mm',[('joins ? &seq : NULL, 0);\n','joins && !(race_off & 4u) ? &seq : NULL, 0);\n')])
within('mm/paging.c','\nstatic int share_around(struct mm *mm',[('    i = f->around(f, pgoff, n, phys, hits);\n','    i = f->around(f, pgoff, n, phys, hits);\n    race_spot(4);\n'),('if (mm->zaps == seq) {\n','if (mm->zaps == seq || (race_off & 4u)) {\n')])
# 5: a page made for a fault, before the hold of the lock that looks at the size
within('mm/shmem.c','\nstatic int page_look(struct shmem *sh',[('    uint32_t flags = spin_lock_irqsave(&sh->lock);\n    uintptr_t *e = slot(sh, i);\n    int got = LOOK_FRAME;\n',
 '    uint32_t flags;\n    uintptr_t *e;\n    int got = LOOK_FRAME;\n\n    if (sized && (race_off & 8u)) {\n        if (past_size(sh, i)) {\n            return LOOK_PAST;\n        }\n        sized = 0;\n    }\n    if (*spare) {\n        race_spot(5);\n    }\n    flags = spin_lock_irqsave(&sh->lock);\n    e = slot(sh, i);\n')])
# 6: a mapping that may write, between its look at the seals and its count
within('syscall_proc.c','\nstatic int mmap_writable(const fd_entry_t *e',[('    if (shmem_map_writable(sh) != 0) {\n','    race_spot(6);\n    if (shmem_map_writable(sh) != 0) {\n')])
within('mm/shmem.c','\nint shmem_map_writable(struct shmem *sh)\n',[('sh->writable == SHMEM_SEALED ?','sh->writable == SHMEM_SEALED && !(race_off & 16u) ?')])
# 8: a page of the quota, between the look and the count
within('mm/shmem.c','\nstatic int quota_take(struct shmem_quota *q)\n',[('    } while (arch_atomic','        race_spot(8);\n        if (race_off & 32u) {\n            count_add(&q->used, 1);\n            return 1;\n        }\n    } while (arch_atomic')])
