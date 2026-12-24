# hold.py TREE: holds in the windows of the races on the claims, the opens and
# the scans of the disks, the loop devices, the staging buffers, the mounts'
# flags, the check of a FAT volume and the names of tmpfs.
# prctl(0x52414346, 1, OFF, SPOT, NTH) arms the caller: its NTH visit of SPOT
# waits until two processes have said prctl(.., 11), and then until prctl(.., 3)
# or 1.2e9 cycles, or as many times 1e9 as prctl(.., 7, N) said; prctl(.., 2)
# says 1 while it waits, 2 once let go, 3 once timed out, 4 when the two never
# came. 12 fails a write of the block device of the number OFF, as the cache
# does; 13 says whether the record that spot 10 held was freed there; 14 has the
# next mount of a tmpfs size the table of names again; 15 sets OFF alone. OFF
# undoes a protection for each bit:
#  1 the window found and claimed in one hold      2 the look at the window in the hold that counts an open
#  4 one hold for the look and the writer's mark   8 the look for a mount in the hold that unpublishes a loop device
#  16 the mark of a loop device being let go       32 the look for a medium that went, as a loop device is published
#  64 the look for an open node, as one clears     128 the look for a mapping, as a loop device is published
#  256 the count of a mount's stops                512 the turn of a check of a FAT volume
#  1024 the read section of a device's failure     2048 the hold of the first tmpfs mount
#  4096 the claims among what holds a disk         8192 the turn at the static staging buffer
#  32768 the turn of a scan                        65536 one hold for a free loop slot and its claim
#  131072 the turn of a seek at a description that a read holds
#  262144 the wait for a mapped file's release that another thread took over
# 16384 leaves the staging buffers of the heap out. devfs.c is built as a
# recovery kernel's, which alone lets a program write a disk. Test only.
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
s=open(t+'proc/process.h').read(); i=s.rindex('#endif')
open(t+'proc/process.h','w').write(s[:i]+'''extern volatile unsigned int race_off;
extern void *volatile race_freed;
extern volatile int race_note, race_names;
void race_spot(int spot);
/* A spot outside a read section, which gives way as it waits. */
void race_way(int spot);
int race_is(unsigned int bit);
int race_armed(int spot);
long race_ctl(long cmd, long off, long spot, long nth);

'''+s[i:])
header('proc/process.c','smp.h','../fs/devfs.h','../fs/vfs.h')
s=open(t+'proc/process.c').read()+'''
volatile unsigned int race_off;
void *volatile race_freed;
volatile int race_note, race_names;
static volatile int race_at, race_pid, race_nth, race_state, race_go, race_limit;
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

int race_armed(int spot)
{
    return race_at == spot && current_proc && (int)current_proc->pid == race_pid;
}

static void race_wait(int spot, int way)
{
    uint64_t t0, limit = race_limit ? (uint64_t)race_limit * 1000000000u : 1200000000u;

    if (race_at != spot || !current_proc || (int)current_proc->pid != race_pid || --race_nth > 0) {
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
        __asm__ volatile("pause");
    }
    t0 = race_tsc();
    while (!race_go && race_tsc() - t0 < limit) {
        if (way) {
            sched_service_point();
        }
        __asm__ volatile("pause");
    }
    race_state = race_go ? 2 : 3;
}

void race_spot(int spot)
{
    race_wait(spot, 0);
}

void race_way(int spot)
{
    race_wait(spot, 1);
}

long race_ctl(long cmd, long off, long spot, long nth)
{
    const struct block_device *view;

    if (cmd == 1) {
        race_at = 0;
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_seen = 0;
        race_nth = (int)nth;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd == 11) {
        __sync_fetch_and_add(&race_seen, 1);
    } else if (cmd == 7) {
        race_limit = (int)off;
    } else if (cmd == 12) {
        view = devfs_number_view((uint32_t)off);
        if (!view) {
            return -1;
        }
        vfs_device_failed((struct block_device *)(uintptr_t)view, 7, -5);
        return 0;
    } else if (cmd == 13) {
        return race_note;
    } else if (cmd == 14) {
        race_names = 1;
    } else if (cmd == 15) {
        race_off = (unsigned int)off;
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    char name[sizeof(current_proc->comm)];\n','''    char name[sizeof(current_proc->comm)];

    if (SC_ARG(params, 0) == 0x52414346u) {
        int depth_ = bkl_pause();
        long rc_ = race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));

        bkl_resume(depth_);
        return rc_;
    }
''')])
for f in ('fs/devfs.c','block/partition.c','block/disk.c','block/loop.c','fs/vfs.c','fs/fatcommon.c','fs/tmpfs.c'):
    header(f,'../proc/process.h')
s=open(t+'fs/devfs.c').read(); open(t+'fs/devfs.c','w').write('#define RACH2_RECOVERY\n'+s)
# 1: a window found, before its claim
within('fs/devfs.c','\nstatic int found_claim(',[('    rc = w->present ? window_claim(w) : -ENOENT;\n','''    if (race_is(1) && w->present) {
        disks_unlock(flags);
        race_spot(1);
        flags = disks_lock();
        rc = window_claim(w);
    } else {
        race_spot(1);
        rc = w->present ? window_claim(w) : -ENOENT;
    }
''')])
# 2 and 3: an open, before its hold, and with the look for a writer made
within('fs/devfs.c','\nstatic int window_hold(',[('    irq = disks_lock();\n    d = window_disk(dev);\n    if (!w->present ||','    was = race_is(2) && w->present;\n    race_spot(2);\n    irq = disks_lock();\n    d = window_disk(dev);\n    if (!was && (!w->present ||'),('dev->minor) != rdev) {','dev->minor) != rdev)) {'),('    uint32_t irq;\n','    uint32_t irq;\n    int was;\n'),('    if (rc == 0) {\n        grubcore_held |=','''    if (race_is(4)) {
        disks_unlock(irq);
        race_spot(3);
        irq = disks_lock();
    } else {
        race_spot(3);
    }
    if (rc == 0) {
        grubcore_held |=''')])
# 12: the staging buffer filled, before it is copied out
within('fs/devfs.c','\nstatic uint8_t *raw_batch_take(',[('pooled = raw_batches_out < RAW_BATCH_POOL;','pooled = raw_batches_out < RAW_BATCH_POOL && !(race_off & 16384u);'),('taken = raw_batch_holder == -1;','taken = raw_batch_holder == -1 || (race_off & 8192u);')])
s=open(t+'fs/devfs.c').read(); a='        rc = block_request(part, 0, lba, sectors, batch);\n'; assert s.count(a)==1; open(t+'fs/devfs.c','w').write(s.replace(a,a+'        race_spot(12);\n'))
# what holds a disk
within('block/disk.c','\nint disk_holds(',[('d->opens + devfs_disk_claims(d)','d->opens + ((race_off & 4096u) ? 0 : devfs_disk_claims(d))')])
# 13: a scan with one partition read
s=open(t+'block/partition.c').read(); a='    e = &t->parts[t->count++];\n'; assert s.count(a)==1
open(t+'block/partition.c','w').write(s.replace(a,'    if (t->count == 1) {\n        race_spot(13);\n    }\n'+a))
within('block/disk.c','\nstatic void scan_take(',[('while (scan_busy) {','while (scan_busy && !(race_off & 32768u)) {')])
# 14: a loop device's slot found free
within('block/loop.c','\nstatic int loop_claim(',[('    loop = &loops[index];\n    loop->used = 1;\n','''    loop = &loops[index];
    if (race_is(65536)) {
        spin_unlock_irqrestore(&loop_lock, flags);
        race_spot(14);
        flags = spin_lock_irqsave(&loop_lock);
    } else {
        race_spot(14);
    }
    loop->used = 1;
''')])
# 6: a loop device about to be published
within('block/loop.c','\nstatic int loop_publish(',[('vfs_mount_gone(f->mnt) ','vfs_mount_gone(f->mnt) && !race_is(32) '),('filemap_memory_shared_writable(f->mnt, f->node) ?','filemap_memory_shared_writable(f->mnt, f->node) && !race_is(128) ?')])
within('block/loop.c','\nstatic int loop_attach_from(',[('    rc = loop_publish(loop, &f);\n','    race_spot(6);\n    rc = loop_publish(loop, &f);\n')])
# 4 and 7: a detach whose sync is done, and with the look at the holders made
within('block/loop.c','\nstatic int loop_detach_from(',[('        flags = spin_lock_irqsave(&loop_lock);\n        rc = loop->claim != claim ? -ENXIO : loop_detachable(loop, clearing);\n','''        if (clearing) {
            race_spot(7);
        }
        flags = spin_lock_irqsave(&loop_lock);
        rc = loop->claim != claim ? -ENXIO : loop_detachable(loop, clearing && !race_is(64));
        if (race_is(8)) {
            spin_unlock_irqrestore(&loop_lock, flags);
            race_spot(4);
            flags = spin_lock_irqsave(&loop_lock);
        } else {
            race_spot(4);
        }
''')])
# 5: a device let go of, before its slot is free
within('block/loop.c','\nstatic int loop_detachable(',[('    if (loop->releasing) {','    if (loop->releasing && !(race_off & 16u)) {')])
within('block/loop.c','\nstatic int loop_idle(',[('!loop->releasing','(!loop->releasing || (race_off & 16u))')])
within('block/loop.c','\nstatic void loop_release(',[('    bcache_invalidate(&loop->dev);\n','    race_spot(5);\n    bcache_invalidate(&loop->dev);\n')])
# 8: a remount whose type has made its part
within('fs/vfs.c','\nstatic void remount_store(',[('m->stops != stops','m->stops != stops && !race_is(256)')])
within('fs/vfs.c','\nstatic int remount_held(',[('    vfs_seq_begin();\n    remount_store(','    race_spot(8);\n    vfs_seq_begin();\n    remount_store(')])
# 9: the bitmap of a check taken
within('fs/fatcommon.c','\nint fat_walk_acquire(',[('while (arch_atomic_xchg(&walk_busy, 1)) {','while (arch_atomic_xchg(&walk_busy, 1) && !(race_off & 512u)) {'),('    k_memset(walk_bits, 0, (uint32_t)pages * PAGE_SIZE);\n','    k_memset(walk_bits, 0, (uint32_t)pages * PAGE_SIZE);\n    race_spot(9);\n')])
# 10: a failed device's mount found
within('fs/vfs.c','\nvoid vfs_device_failed(',[('    rcu_read_lock();\n','    if (!race_is(1024)) {\n        rcu_read_lock();\n    }\n'),('    rcu_read_unlock();\n','    if (!race_is(1024)) {\n        rcu_read_unlock();\n    }\n'),('            continue;\n        }\n','''            continue;
        }
        race_note = 0;
        race_freed = NULL;
        if (race_is(1024)) {
            race_way(10);
        } else {
            race_spot(10);
        }
        if (race_freed == m) {
            race_note = 1;
            vfs_seq_end();
            return;
        }
''')])
within('fs/vfs.c','\nstatic void mount_memory_free(',[('    mount_record_free(','    race_freed = head;\n    mount_record_free(')])
# 11: a mount's device claimed, before it has a record
within('fs/vfs.c','\nstatic int mount_new(',[('    rc = mount_claim(ask);\n','    rc = mount_claim(ask);\n    race_spot(11);\n')])
# 15: the table of names made, before it takes the old one's place
within('fs/tmpfs.c','\nstatic void names_init(',[('    if (done) {\n','    if (race_names) {\n        race_names = 0;\n        done = 0;\n    }\n    if (done) {\n'),('    mutex_lock(&tmpfs_starting);\n','    if (!(race_off & 2048u)) {\n        mutex_lock(&tmpfs_starting);\n    }\n'),('    mutex_unlock(&tmpfs_starting);\n','    if (!(race_off & 2048u)) {\n        mutex_unlock(&tmpfs_starting);\n    }\n'),('        if (table) {\n','        race_spot(15);\n        if (table) {\n')])
# a seek of a device, whose read stands at 12
for call, after in (('\nstatic long raw_lseek(', '    return rc != 0'), ('\nstatic int32_t llseek_raw(', '    if (rc != 0) {')):
    let = '    if (!(race_off & 131072u)) {\n        fd_ofd_%s(entry->ofd);\n    }\n'
    within('syscall_fs.c',call,[('    fd_ofd_lock(entry->ofd);\n',let%'lock'),('        fd_ofd_unlock(entry->ofd);\n        return -ENXIO;',let%'unlock'+'        return -ENXIO;'),('    fd_ofd_unlock(entry->ofd);\n'+after,let%'unlock'+after)])
# a thread that has put a mapped file, and another that takes it to release
within('mm/mm.c','\nvoid mm_reap(',[('    if (!mine && !vm_file_dead()) {\n','''    if (mine && race_armed(16)) {
        int n;

        race_way(16);
        for (n = 0; vm_file_dead() && n < 100000000; n++) {
            __asm__ volatile("pause");
        }
    }
    if (race_is(262144)) {
        mine = 0;
    }
    if (!mine && !vm_file_dead()) {
''')])
