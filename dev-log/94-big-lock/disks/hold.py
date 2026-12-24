# hold.py TREE: holds in the windows of the races on the table of the disks,
# the loop devices, the nodes that drivers register and kueventd's passes.
# prctl(0x52414346, 1, OFF, SPOT, NTH) arms the caller, and 6 the process NTH:
# its NTH visit of SPOT, its first for 6, waits until two processes have said
# prctl(.., 11), and then until prctl(.., 3) or 1.2e9 cycles, or as many times
# 1e9 as prctl(.., 7, N) said, so that a busy host cannot end the wait before
# the rival has begun; prctl(.., 2) says 1 while it waits, 2 once let go, 3
# once timed out, 4 when the two never came; 8 registers a node, or puts
# another in its slot; 9 reads its name and numbers; 10 withdraws and releases
# disk OFF. OFF undoes a protection for each bit: 1 a reader's hold of the
# disks' lock, 2 a table read aside, 4 a reader's hold of loop_lock, 8 a
# pass's mutex, 16 a caller's wait for the pass under way, 32 the old
# variables of a device that went, 64 the second look at a device before its
# add, 128 a reader's hold of the registry's lock, 256 the judgement of a disk
# after the wait for a scan, 512 the names of a table before its partitions,
# 1024 the second look at a stick, 8192 a stick entered whole. 65536 keeps
# kueventd asleep when a loop device is attached, so that the ioctl's own pass
# finds it. The guest writes the table of its disk 1, so devfs.c is built as a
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
void race_spot(int spot);
/* A spot that may be reached with the big lock, which is given back there. */
void race_open(int spot);
int race_is(unsigned int bit);
long race_ctl(long cmd, long off, long spot, long nth);

'''+s[i:])
header('proc/process.c','smp.h','../fs/devfs.h','../block/disk.h')
s=open(t+'proc/process.c').read()+'''
volatile unsigned int race_off;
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

void race_spot(int spot)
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
        __asm__ volatile("pause");
    }
    race_state = race_go ? 2 : 3;
}

void race_open(int spot)
{
    int depth;

    if (race_at == spot && current_proc && (int)current_proc->pid == race_pid) {
        depth = bkl_pause();
        race_spot(spot);
        bkl_resume(depth);
    }
}

static struct devfs_node race_nodes[2] = {{"racea", 200, 1, 0600, NULL, NULL, NULL, 0},
                                          {"raceb", 201, 2, 0600, NULL, NULL, NULL, 0}};

static void race_node(const char *name, uint32_t major, uint32_t minor, void *arg)
{
    (void)minor;
    if (name[0] == 'r' && name[1] == 'a' && name[2] == 'c' && name[3] == 'e') {
        *(long *)arg = (name[4] == 'a') == (major == 200) ? 1 : 2;
    }
}

long race_ctl(long cmd, long off, long spot, long nth)
{
    static int node;
    struct disk *d;
    long rc = 0;

    if (cmd == 1 || cmd == 6) {
        race_at = 0;
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_seen = 0;
        race_nth = cmd == 1 ? (int)nth : 1;
        race_pid = cmd == 1 ? (int)current_proc->pid : (int)nth;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd == 11) {
        __sync_fetch_and_add(&race_seen, 1);
    } else if (cmd == 7) {
        race_limit = (int)off;
    } else if (cmd == 8) {
        bkl_enter();
        devfs_node_unregister(&race_nodes[node]);
        node = off ? 1 - node : 0;
        rc = devfs_node_register(&race_nodes[node]);
        bkl_exit();
        return rc;
    } else if (cmd == 9) {
        devfs_each_char(race_node, &rc);
        return rc;
    } else if (cmd == 10) {
        bkl_enter();
        d = disk_at((int)off);
        bkl_exit();
        if (!d) {
            return -1;
        }
        bkl_enter();
        disk_withdraw(d);
        disk_release(d);
        bkl_exit();
        return 0;
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    long rc;\n','    long rc;\n\n    if (SC_ARG(params, 0) == 0x52414346u) {\n        int depth_ = bkl_pause();\n\n        rc = race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));\n        bkl_resume(depth_);\n        return rc;\n    }\n')])
for f in ('fs/devfs.c','block/diskinfo.c','block/partition.c','block/disk.c','fs/sysfs_dev.c','block/usbdisk.c','block/loop.c'):
    header(f,'../proc/process.h')
s=open(t+'fs/devfs.c').read(); open(t+'fs/devfs.c','w').write('#define RACH2_RECOVERY\n'+s)
# 1, 14: a row of the table, with the name copied, and with the disk found there
within('fs/devfs.c','\nstatic void disk_node_row(',[('    row->major = node','    if (view && d->number == 1) {\n        race_spot(1);\n        dev = &view->part.device;\n    }\n    row->major = node')])
within('fs/devfs.c','\nstatic int disk_node_among(',[('    if (of < 0) {','    if (node->part == 0 && node->disk->number == 2) {\n        race_spot(14);\n    }\n    if (of < 0) {')])
within('fs/devfs.c','\nint devfs_disk_row(',[('    int there;\n','    int there, off = race_is(1);\n'),('    flags = disks_lock();','    flags = off ? 0 : disks_lock();'),('    disks_unlock(flags);\n','    if (!off) {\n        disks_unlock(flags);\n    }\n')])
# 2: the lines of a disk, with its kind written
within('block/diskinfo.c','\nstatic void put_disk(',[('    for (k = 0; k < d','    if (d->number == 1) {\n        race_spot(2);\n    }\n    for (k = 0; k < d')])
within('block/diskinfo.c','\nint diskinfo_format_disks(',[('int n = 0, i;','int n = 0, i, off = race_is(1);'),('        flags = disks_lock();','        flags = off ? 0 : disks_lock();'),('        disks_unlock(flags);\n','        if (!off) {\n            disks_unlock(flags);\n        }\n')])
# 3: a scan with one partition of two read
s=open(t+'block/partition.c').read(); a='    e = &t->parts[t->count++];\n'; assert s.count(a)==1
open(t+'block/partition.c','w').write(s.replace(a,'    if (t->count == 1) {\n        race_open(3);\n    }\n'+a))
within('block/disk.c','\nstatic int scan_held(',[('    int rc;\n','    int rc, off = race_is(2);\n'),('part_scan(&scan_table, read','part_scan(off ? &d->table : &scan_table, read'),('    set_table(d, backing);\n','    if (off) {\n        scan_table = d->table;\n    }\n    set_table(d, backing);\n')])
# 9: a rescan judged, before the scan
within('block/disk.c','\nint disk_rescan(',[('    int rc;\n','    int rc, off = race_is(256), judged = off && (d->opens > 1 || devfs_disk_claimed(d));\n'),('    scan_take();\n','    race_open(9);\n    scan_take();\n'),('rc = d->opens > 1 || devfs_disk_claimed(d) ?','rc = (off ? judged : d->opens > 1 || devfs_disk_claimed(d)) ?')])
# 10: a table shown, before its names
within('block/disk.c','\nstatic void set_table(',[('    disks_unlock(flags);\n    devfs_disk_part_nodes(d);\n','    for (i = 0; race_is(512) && i < d->table.count; i++) {\n        d->views[i].present = 1;\n    }\n    disks_unlock(flags);\n    race_open(10);\n    devfs_disk_part_nodes(d);\n')])
# 15: a stick entered, before it is said to be one
within('block/disk.c','\nstatic struct disk *enter_disk(',[('    d->removable = removable;\n','    d->removable = (race_off & 8192u) ? 0 : removable;\n'),('    if (made) {\n','    if (removable) {\n        race_open(15);\n    }\n    d->removable = removable;\n    if (made) {\n')])
# 4: a loop device's line, with its size copied
within('block/loop.c','\nstatic int loop_shown(',[('    int there;\n','    int there, off = race_is(4);\n'),('    flags = spin_lock_irqsave(&loop_lock);\n','    flags = off ? 0 : spin_lock_irqsave(&loop_lock);\n'),('        k_memcpy(out->path','        race_spot(4);\n        k_memcpy(out->path'),('    spin_unlock_irqrestore(&loop_lock, flags);\n','    if (!off) {\n        spin_unlock_irqrestore(&loop_lock, flags);\n    }\n')])
# 5 and 6: a pass with a new device found, and with a changed one
within('fs/sysfs_dev.c','\nstatic void fixed_publish(',[('    int anchor = sysfs_anchor(node, key);\n','    int anchor;\n\n    if (kind == FIXED_BLOCK) {\n        race_open(5);\n    }\n    anchor = sysfs_anchor(node, key);\n'),('    if (!fixed_now(','    if (!(race_off & 64u) && !fixed_now('),('!same_text(now, id)) {','!same_text(now, id))) {')])
s=open(t+'fs/sysfs_dev.c').read(); s=s.replace('    if (!(race_off & 64u) && !fixed_now(kind, node, key, now, &size) || !same_text(now, id))) {','    if (!(race_off & 64u) && (!fixed_now(kind, node, key, now, &size) || !same_text(now, id))) {'); open(t+'fs/sysfs_dev.c','w').write(s)
within('fs/sysfs_dev.c','\nstatic void fixed_sync(',[('            f->sectors = sectors;\n','            f->sectors = sectors;\n            race_open(6);\n')])
within('fs/sysfs_dev.c','\nstatic void fixed_vars(',[('devfs_disk_row(f->key, &row) != 1) {\n','devfs_disk_row(f->key, &row) != 1) {\n        if (race_off & 32u) {\n            f->vars_len = 0;\n        }\n')])
within('fs/sysfs_dev.c','\nvoid sysfs_dev_sync(void)\n',[('    mutex_lock(&sync_mutex);\n','    int off = race_is(8);\n\n    if (race_off & 16u) {\n        if (!mutex_trylock(&sync_mutex)) {\n            return;\n        }\n    } else if (!off) {\n        mutex_lock(&sync_mutex);\n    }\n'),('    mutex_unlock(&sync_mutex);\n','    if (!off) {\n        mutex_unlock(&sync_mutex);\n    }\n')])
# 8: a registered node, with its numbers read
within('fs/devfs.c','\nvoid devfs_each_char(',[('    int i, there;\n','    int i, there, off = race_is(128);\n'),('        flags = spin_lock_irqsave(&reg_lock);\n','        flags = off ? 0 : spin_lock_irqsave(&reg_lock);\n'),('        k_memcpy(name','        if (major == 200) {\n            race_spot(8);\n        }\n        k_memcpy(name'),('        spin_unlock_irqrestore(&reg_lock, flags);\n','        if (!off) {\n            spin_unlock_irqrestore(&reg_lock, flags);\n        }\n')])
s=open(t+'fs/devfs.h').read(); a='#define DEVFS_SLOTS_SPARE   64'; assert s.count(a)==1; open(t+'fs/devfs.h','w').write(s.replace(a,'#define DEVFS_SLOTS_SPARE   1'))
# 11: a stick's line, with what it says of itself read
within('block/usbdisk.c','\nstatic int stick_line(',[('    at = put(out, size, at, "disk");\n','    race_spot(11);\n    at = put(out, size, at, "disk");\n')])
within('block/usbdisk.c','\nint usbdisk_describe(',[('    int len, there;\n','    int len, there, off = race_is(1024);\n'),('    } while (now.turn','    } while (!off && (now.turn'),('now.disk != s.disk);','now.disk != s.disk));')])
within('block/loop.c','\nstatic int loop_publish(',[('    if (rc == 0) {\n        sysfs_dev_kick();','    if (rc == 0 && !(race_off & 65536u)) {\n        sysfs_dev_kick();')])
