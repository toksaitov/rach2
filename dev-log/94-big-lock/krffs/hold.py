# hold.py TREE: holds in the windows of the races of KRFFS and of the page
# cache. prctl(0x52414346, 1, OFF, SPOT, NTH) arms the caller: its NTH visit of
# SPOT waits until prctl(.., 3) or 1.2e9 cycles; prctl(.., 2) says 1 while it
# waits, 2 once let go, 3 once timed out; prctl(.., 5) counts the records found
# with no hold left and the second records of one node. prctl(.., 6) gives back
# every page of the cache that it may, 7 writes the dirty ones, and 8 with an
# offset stores eight bytes there. OFF undoes a protection for each bit: 1 a
# read's look for a move, 2 a lookup's hold of `ring`, 4 the last put in one step
# with the list, 8 an open's hold of `ring`, 16 a file's write lock, 32 a change
# of attributes under `ring`, 64 a change of names under `ring`, 128 a reap under
# the namespace lock, 256 the look for a record another lookup made, 512 the wait
# for a page's fill, 1024 a page clean before its write and not after, 2048 the
# hold of the first page of a store of two, 4096 a sync's wait for writes in
# flight. Test only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start,s.count(start)); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c in pairs:
        assert b.count(a)==1,(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'extern volatile unsigned int race_off, race_seen;\nvoid race_spot(int spot);\nuint32_t race_piece(uint32_t len);\nlong race_ctl(long cmd, long off, long spot, long nth);\n\n'+s[i:])
s=open(t+'proc/process.c').read()+'''
volatile unsigned int race_off, race_seen;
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

/* Half of `len` for the write that is to stop at spot 5. */
uint32_t race_piece(uint32_t len)
{
    return race_at == 5 && current_proc && (int)current_proc->pid == race_pid ? len / 2 : len;
}

extern uint32_t pc_shrink(uint32_t want, int can_write, uint32_t *written);
extern int pc_sync(void);
extern int pc_copy_in(uint32_t off, const void *buf, uint32_t size);

long race_ctl(long cmd, long off, long spot, long nth)
{
    uint32_t written;

    if (cmd == 1) {
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_seen = 0;
        race_nth = (int)nth;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd == 5) {
        return (long)race_seen;
    } else if (cmd == 6) {
        return (long)pc_shrink(1000000, 1, &written);
    } else if (cmd == 7) {
        return pc_sync();
    } else if (cmd == 8) {
        return pc_copy_in((uint32_t)off, "ZZZZZZZZ", 8);
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    char name[sizeof(current_proc->comm)];\n','    char name[sizeof(current_proc->comm)];\n\n    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));\n    }\n')])
s=open(t+'fs/krffs.c').read(); i=s.index('#include "'); open(t+'fs/krffs.c','w').write(s[:i]+'extern volatile unsigned int race_off, race_seen;\nvoid race_spot(int spot);\n'+s[i:])
k='fs/krffsmount.c'
def ring(fn,bit,take,give,v='&vol->ring'):
    within(k,fn,[('    sleep_lock_%s(%s);\n'%(take,v),'    if (!(race_off & %du)) {\n        sleep_lock_%s(%s);\n    }\n'%(bit,take,v)),('    sleep_lock_%s(%s);\n'%(give,v),'    if (!(race_off & %du)) {\n        sleep_lock_%s(%s);\n    }\n'%(bit,give,v))])
# 1: a read with the file's place known, before its bytes
within(k,'\nstatic int32_t kv_read(',[('        if (got > 0 && krffs_bytes_at','        race_spot(1);\n        if (got > 0 && krffs_bytes_at'),('->changes != seen)','->changes != seen && !(race_off & 1u))')])
# 2: a lookup with the node found, before its record
ring('\nstatic int kv_lookup(',2,'share','unshare')
within(k,'\nstatic int kv_lookup(',[('    uint64_t found;\n','    uint64_t found = 0;\n'),('    if (rc == 0) {\n        rc = inode_for','    race_spot(2);\n    if (rc == 0) {\n        rc = inode_for')])
# 3: the last put of a record
within(k,'\nstatic int inode_leaves(',[('    uint32_t flags = spin_lock_irqsave(&vol->lock);\n    int last = ref_put(&n->refs);\n    struct krffs_inode **link;\n','    int early = (race_off & 4u) ? ref_put(&n->refs) : -1;\n    uint32_t flags;\n    int last;\n    struct krffs_inode **link;\n\n    race_spot(3);\n    flags = spin_lock_irqsave(&vol->lock);\n    last = early >= 0 ? early : ref_put(&n->refs);\n'),('*link != n; link','*link && *link != n; link'),('        *link = n->next;\n','        race_seen += *link == NULL;\n        if (*link) {\n            *link = n->next;\n        }\n')])
within(k,'\nstatic struct krffs_inode *inode_find(',[('        ref_get(&n->refs);\n','        race_seen += n->refs == 0;\n        ref_get(&n->refs);\n')])
# 4: an open that found its directory there, before it counts
ring('\nstatic int kv_open(',8,'share','unshare','&n->vol->ring')
within(k,'\nstatic int kv_open(',[('        kv_hold(mnt, n);\n','        race_spot(4);\n        kv_hold(mnt, n);\n')])
# 5: a write that has let the namespace lock go for a fault on its buffer; the
# armed write has its first piece cut short, as a page that is not there cuts it
within('syscall_fs.c','\nstatic int32_t file_write_pieces(',[('from + done, count - done, *pos','from + done, race_piece(count - done), *pos'),('        vfs_node_unlock(&state->file);\n','        vfs_node_unlock(&state->file);\n        race_spot(5);\n')])
for op in ('lock_write','unlock_write'):
    within(k,'\nstatic void kv_%s('%op,[('    (void)mnt;\n','    (void)mnt;\n    if (race_off & 16u) {\n        return;\n    }\n')])
# 6: a change of both times, between the two
ring('\nstatic int kv_setattr(',32,'take','give')
within('fs/krffs.c','\nstatic int krffs_put_attrs(',[('    if (what & KRFFS_SET_MTIME) {\n','    race_spot(6);\n    if (what & KRFFS_SET_MTIME) {\n')])
within('fs/krffs.c','\nint krffs_store_attrs_at(',[('    if (rc == 0 && (what & KRFFS_SET_MTIME)) {\n','    race_spot(6);\n    if (rc == 0 && (what & KRFFS_SET_MTIME)) {\n')])
# 7: a rename over a name, with the old file off it and the new one not on it
within(k,'\nstatic int names_begin(',[('    sleep_lock_take(&vol->ring);\n','    if (!(race_off & 64u)) {\n        sleep_lock_take(&vol->ring);\n    }\n')])
within(k,'\nstatic int names_end(',[('    sleep_lock_give(&vol_of(mnt)->ring);\n','    if (!(race_off & 64u)) {\n        sleep_lock_give(&vol_of(mnt)->ring);\n    }\n')])
within('fs/krffs.c','\nint krffs_rename_err(',[('    if (krffs_barrier(mount) != 0) {\n        mount->check_owed = owed;\n','    race_spot(7);\n    if (krffs_barrier(mount) != 0) {\n        mount->check_owed = owed;\n')])
# 8: a reap with the headers beside the node read, before it stores any
within(k,'\nstatic void kv_put(',[('        vfs_ns_lock(vol->mnt);\n','        if (!(race_off & 128u)) {\n            vfs_ns_lock(vol->mnt);\n        }\n'),('        vfs_ns_unlock(vol->mnt);\n','        if (!(race_off & 128u)) {\n            vfs_ns_unlock(vol->mnt);\n        }\n'),('    call_rcu(&n->rcu, memory_free);\n','    if (!(race_off & 4u)) {\n        call_rcu(&n->rcu, memory_free);\n    }\n')])
within('fs/krffs.c','\nstatic int krffs_remove_err(',[('    if (krffs_free_type(mount, offset, heir) != 0) {\n','    race_spot(8);\n    if (krffs_free_type(mount, offset, heir) != 0) {\n')])
# 9: a record made for a node that had none, before the list
within(k,'\nstatic struct krffs_inode *inode_add(',[('    uint32_t flags = spin_lock_irqsave(&vol->lock);\n    struct krffs_inode *other = find_locked(vol, n->offset);\n','    uint32_t flags;\n    struct krffs_inode *other;\n\n    race_spot(9);\n    flags = spin_lock_irqsave(&vol->lock);\n    other = find_locked(vol, n->offset);\n    if (race_off & 256u) {\n        race_seen += other != NULL;\n        other = NULL;\n    }\n')])
# 10: an unlink that holds the file it takes the name off
within(k,'\nstatic int kv_unlink(',[('    if (held) {\n','    race_spot(10);\n    if (held) {\n')])
# 11: a page's read from the backing, and 12 and 13: a write of dirty pages before and after it
p='mm/pagecache.c'
within(p,'\nstatic int pc_fill(',[('    rc = pc_read(disk_off, e->page);\n','    race_spot(11);\n    rc = pc_read(disk_off, e->page);\n')])
within(p,'\nstatic int32_t pc_bring(',[('pc_slots[slot].filling) {','pc_slots[slot].filling && !(race_off & 512u)) {')])
within(p,'\nstatic int32_t pc_writeback(',[('        pc_mark_clean(run[i]);\n','        if (!(race_off & 1024u)) {\n            pc_mark_clean(run[i]);\n        }\n'),('    rc = pc_write(at, from, n);\n','    race_spot(12);\n    rc = pc_write(at, from, n);\n    race_spot(13);\n'),('            run[i]->failed_pass = 0;\n','            run[i]->failed_pass = 0;\n            if ((race_off & 1024u) && run[i]->dirty) {\n                pc_mark_clean(run[i]);\n            }\n')])
within(p,'\nstatic int pc_copy(',[('            pc_slots[slots[got]].held++;\n','            pc_slots[slots[got]].held += !(race_off & 2048u);\n'),('            pc_slots[slots[k]].held--;\n','            pc_slots[slots[k]].held -= !(race_off & 2048u);\n')])
within('syscall_fs.c','\nint pc_sync_wait(',[('        if (!(rc & PC_SYNC_BUSY)) {\n','        if (!(rc & PC_SYNC_BUSY) || (race_off & 4096u)) {\n')])
