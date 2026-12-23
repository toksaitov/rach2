# hold.py TREE: holds in the windows of a listing, of a change of attributes and of a truncation without the big lock.
# prctl(0x52414346, 1, OFF, SPOT, NTH) arms the caller: its NTH visit of SPOT waits until prctl(.., 3) or 1.2e9 cycles;
# prctl(.., 2) says 1 while it waits, 2 once let go, 3 once timed out. OFF undoes a protection for each bit: 1 the share
# of a directory's lock in a listing, 2 the file's lock over a truncation and its cut of the mappings, 4 the node's lock
# over chown's plan and store, 8 the sequence of the rights, 16 the check of the walk, 32 a change's count as a writer of
# its mount. Test only.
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
# 1: the listing, between the check of its cursor and the read of the block
within('fs/ext2_dir.c','\nstatic int list_begin(struct ext2_mount *em',[('    ext2_dir_share(d);\n','    h->shared = !(race_off & 1u);\n    if (h->shared) {\n        ext2_dir_share(d);\n    }\n'),
 ('        return dir_realign(em, d, cursor, unread);\n    }\n','        return dir_realign(em, d, cursor, unread);\n    }\n    if (*cursor != 0) {\n        race_spot(1);\n    }\n')])
within('fs/ext2_dir.c','\nstatic void list_end(struct ext2_mount *em',[('    ext2_dir_unshare(d);\n','    if (h->shared) {\n        ext2_dir_unshare(d);\n    }\n')])
s=open(t+'fs/ext2_internal.h').read(); i=s.index('struct ext2_dir_handle {'); j=s.index('\n};',i); s=s[:j]+'\n    int shared;'+s[j:]; open(t+'fs/ext2_internal.h','w').write(s)
# 2 and 3: a truncation by path and by descriptor, between the file's cut and the mappings'
for f,l in (('\nstatic int32_t truncate_ref(','desc'),('\nstatic long ftruncate_fd(','entry->ofd')):
    within('syscall_fs.c',f,[('    own = file_lock(%s, &file);\n'%l,'    own = (race_off & 2u) ? 0 : file_lock(%s, &file);\n'%l)])
within('syscall_fs.c','\nstatic int32_t truncate_ref(',[('    if (rc == 0 && vfs_getattr(','    race_spot(2);\n    if (rc == 0 && vfs_getattr(')])
within('syscall_fs.c','\nstatic long ftruncate_fd(',[('    if (rc == 0 && own) {\n','    race_spot(3);\n    if (rc == 0 && own) {\n')])
# 4: chown, between the plan and the store
within('syscall_fs.c','\nstatic int32_t chown_vfs(',[('    int32_t rc;\n','    int32_t rc;\n    int locked = !(race_off & 4u);\n'),('    vfs_node_lock(ref);\n','    if (locked) {\n        vfs_node_lock(ref);\n    }\n'),('    vfs_node_unlock(ref);\n','    if (locked) {\n        vfs_node_unlock(ref);\n    }\n'),
 ('            rc = attr_store(ref, *what,','            race_spot(4);\n            rc = attr_store(ref, *what,')])
# 8: a change of attributes, between the last look at the mount's flag and the store; 32 counts no writer
within('fs/vfs.c','\nint vfs_setattr(struct vfs_mount *mnt,',[('    if ((what & ~(VFS_SET_FLAGS |','    race_spot(8);\n    if ((what & ~(VFS_SET_FLAGS |')])
within('syscall_fs.c','\nstatic int32_t attr_store(',[('fd_mount_write_begin(ref->mnt);\n','(race_off & 32u) ? 0 : fd_mount_write_begin(ref->mnt);\n'),
 ('        fd_mount_write_end(ref->mnt);\n','        if (!(race_off & 32u)) {\n            fd_mount_write_end(ref->mnt);\n        }\n')])
# 5 and 6: a reader of the rights, after the mode of a set-uid file and between the owner and the group of a file
within('fs/ext2.c','\nstatic void ext2_walk_attrs(',[('        st->mode = n->mode;\n','        st->mode = *(const volatile uint32_t *)&n->mode;\n        if ((st->mode & 0104000u) == 0104000u) {\n            race_spot(5);\n        }\n'),
 ('        st->uid = n->uid;\n','        st->uid = *(const volatile uint32_t *)&n->uid;\n        if ((st->mode & 0170000u) == 0100000u) {\n            race_spot(6);\n        }\n'),
 ('        st->gid = n->gid;\n','        st->gid = *(const volatile uint32_t *)&n->gid;\n'),
 ('while (node_seq_passed(n, at))','while (node_seq_passed(n, at) && !(race_off & 8u))')])
# 7: a change by path, between the walk and the file's lock
within('syscall_fs.c','\nstatic int32_t attr_change_unlocked(',[('            walk_gate(WALK_GATE_HANDOFF);\n','            race_spot(7);\n')])
within('syscall_fs.c','\nstatic int walk_handoff(',[('    return !st ||','    return !st || (race_off & 16u) ||')])
