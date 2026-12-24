# hold.py TREE: holds in the windows of the calls that copy, close a range, count cached pages and give advice.
# prctl(0x52414346, 1, OFF, SPOT, NTH) arms the caller: its NTH visit of SPOT waits until prctl(.., 3) or 1.2e9 cycles, 2e8
# where a spinlock is held; prctl(.., 2) says 1 while it waits, 2 once let go, 3 once timed out; prctl(.., 4) how often the
# held call then found what it had looked up gone. OFF undoes a protection for each bit: 1 the hold of a descriptor's entry
# in close_range, 2 the big lock over a copy of a KRFFS file, 4 the big lock over cachestat's judgement of a KRFFS file, 8
# the node's lock over ext2's count, 16 the file's lock over tmpfs's, 32 the regions' lock over vmsplice's look at a page,
# 64 the pipe's lock over vmsplice, 128 the one read of the window that fadvise64 stores. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start,s.count(start)); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c,*n in pairs:
        assert b.count(a)==(n[0] if n else 1),(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'extern volatile unsigned int race_off, race_stale;\nvoid race_spot(int spot);\nlong race_ctl(long cmd, long off, long spot, long nth);\n\n'+s[i:])
s=open(t+'proc/process.c').read()+'''
volatile unsigned int race_off, race_stale;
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
    while (!race_go && race_tsc() - t0 < (spot == 5 ? 200000000u : 1200000000u)) {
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
        race_stale = 0;
        race_nth = (int)nth;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd == 4) {
        return (long)race_stale;
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    switch (SC_ARG(params, 0)) {\n','    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)arg2, (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));\n    }\n    switch (SC_ARG(params, 0)) {\n')])
# 1: close_range, between the look at the slot and the mark
within('syscall_fs.c','\nlong sys_close_range(isr_params_t *params)\n',[
 ('fd_entry_t *e = fd_get(current_proc->fds, (int)fd);','fd_entry_t *e = (race_off & 1u) ? fd_slot(current_proc->fds, (int)fd) : fd_get(current_proc->fds, (int)fd);'),
 ('            fd_set_flags(','            race_spot(1);\n            if (!fd_in_table(current_proc->fds, e)) {\n                race_stale++;\n                continue;\n            }\n            fd_set_flags(')])
# 2: a copy, between the load of the node and the read of its head
within('syscall_fs.c','\nlong sys_copy_file_range(isr_params_t *params)\n',[('big = copy_lock(in, out);','big = (race_off & 2u) ? 0 : copy_lock(in, out);')])
within('fs/vfs.c','\nstatic int kfs_getattr(struct vfs_mount *mnt,',[('    k_memset(st, 0, sizeof(*st));\n','    k_memset(st, 0, sizeof(*st));\n    race_spot(2);\n')])
# 3: the judgement of a caller of cachestat, there too
within('syscall_fs.c','\nstatic int cachestat_allowed(fd_entry_t *e)\n',[('big = access_fd_unlocked(e) ? 0','big = (access_fd_unlocked(e) || (race_off & 4u)) ? 0')])
within('syscall_fs.c','\nstatic int32_t krffs_fill_stat64(struct kstat *kst,',[('    k_memset(kst, 0, sizeof(*kst));\n','    k_memset(kst, 0, sizeof(*kst));\n    race_spot(3);\n')])
# 4: ext2's count, between a pointer to a map block and the read of the block
within('fs/ext2_file.c','\nvoid ext2_cachestat(struct vfs_mount *mnt,',[('    ext2_node_lock(n);\n','    if (!(race_off & 8u)) {\n        ext2_node_lock(n);\n    }\n'),
 ('    ext2_node_unlock(n);\n','    if (!(race_off & 8u)) {\n        ext2_node_unlock(n);\n    }\n',2)])
within('fs/ext2_file.c','\nstatic void cache_branch(struct ext2_cache_walk *walk,',[('    sub = span / (','    race_spot(4);\n    sub = span / (')])
# 5: tmpfs's count, between the look at a leaf and its entries
within('mm/shmem.c','\nstatic uint64_t count_range(struct shmem *sh,',[('flags = spin_lock_irqsave(&sh->lock);\n','held = !(race_off & 16u), flags = held ? spin_lock_irqsave(&sh->lock) : 0;\n'),
 ('        for (i = from;','        if (frames) {\n            race_spot(5);\n            if (slot(sh, leaf * SHMEM_LEAF) != frames) {\n                race_stale++;\n                frames = NULL;\n            }\n        }\n        for (i = from;'),
 ('        spin_unlock_irqrestore(&sh->lock, flags);\n','        if (held) {\n            spin_unlock_irqrestore(&sh->lock, flags);\n        }\n')])
# 6: vmsplice's look at a page, between the region and its rights
within('ipc/pipe.c','\nstatic int pipe_pin_allows(uintptr_t addr)\n',[('    int ok;\n','    int ok, held = !(race_off & 32u);\n'),('    mmap_read_lock(mm);\n','    if (held) {\n        mmap_read_lock(mm);\n    }\n'),('    mmap_unlock(mm);\n','    if (held) {\n        mmap_unlock(mm);\n    }\n')])
within('mm/paging.c','\nstatic int pin_allows(struct mm *mm,',[('    int write = (flags & PIN_WRITE) != 0;\n','    int write = (flags & PIN_WRITE) != 0;\n\n    if (vma) {\n        race_spot(6);\n        if (vm_find(&mm->vm, page) != vma) {\n            race_stale++;\n            return 0;\n        }\n    }\n')])
# 7: vmsplice into a pipe, between the place in the ring and the copy
within('ipc/pipe.c','\nstatic int32_t pipe_put(fd_entry_t *e,',[('    int fresh = 1, opens;\n','    int fresh = 1, opens, own = !(race_off & 64u);\n'),('    pipe_lock(p, NULL);\n','    if (own) {\n        pipe_lock(p, NULL);\n    }\n'),('    pipe_unlock(p, NULL);\n','    if (own) {\n        pipe_unlock(p, NULL);\n    }\n'),
 ('        rc = pipe_put_copy(at,','        race_spot(7);\n        rc = pipe_put_copy(at,')])
# 8: a read's window, between the test of the advice's word and its use
within('mm/filecache.c','\nstatic uint32_t fc_max_pages(const struct open_file *ofd,',[('    block_device_t *dev = vfs_mount_base(ofd->vmnt)->dev;\n','''    block_device_t *dev = vfs_mount_base(ofd->vmnt)->dev;

    if (set) {
        race_spot(8);
        if (race_off & 128u) {
            max = io = *(const volatile uint32_t *)&ofd->ra.ra_pages;
        }
        race_stale += max == 0;
    }
''')])
