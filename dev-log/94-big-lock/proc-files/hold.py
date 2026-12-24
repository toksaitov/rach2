# hold.py TREE: holds in the windows of the reads of /proc, /sys and a cgroup's
# files. prctl(0x52414346, 1, OFF, SPOT, NTH) arms the calling thread: its NTH
# visit of SPOT waits until prctl(.., 3) or 1.2e9 cycles; prctl(.., 2) says 1
# while it waits, 2 once let go, 3 once timed out; 4 says whether it went on with
# a record that was gone, 5 counts the records freed while it waited, and 6 makes
# one of the changes no program can ask for (`race_change`). OFF undoes a
# protection for each bit, named in races.c and net.c; what is freed too early
# then stays in the heap, so that the count tells and the kernel goes on. Test
# only.
import sys
t=sys.argv[1]+'/rach2/sys/'
def within(f,start,pairs):
    s=open(t+f).read(); assert s.count(start)==1,(f,start,s.count(start)); i=s.index(start); j=s.index('\n}\n',i)+1; b=s[i:j]
    for a,c in pairs:
        assert b.count(a)==1,(f,start,b.count(a),a[:80])
        b=b.replace(a,c)
    open(t+f,'w').write(s[:i]+b+s[j:])
s=open(t+'lib/kint.h').read(); i=s.rindex('#endif')
open(t+'lib/kint.h','w').write(s[:i]+'''extern volatile unsigned int race_off;
void race_spot(int spot);
void race_gone(const void *p);
void race_look(const void *p);
void race_bad(int bad);
long race_ctl(long cmd, long off, long spot, long nth);

'''+s[i:])
s=open(t+'proc/process.c').read()+'''
#include "../drm/drm.h"
#include "../evdev.h"
#include "../fs/synthfs.h"
#include "../fs/sysfs.h"
#include "../pci.h"

volatile unsigned int race_off;
static volatile int race_at, race_pid, race_nth, race_state, race_go, race_wrong, race_freed, race_looked;
#define RACE_GONE 4096
static const void *volatile race_dead[RACE_GONE];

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

/* The record p is given back to the heap, noted while the armed thread waits. */
void race_gone(const void *p)
{
    int i;

    if (race_state != 1) {
        return;
    }
    i = __sync_fetch_and_add(&race_freed, 1);
    if (i < RACE_GONE) {
        race_dead[i] = p;
    }
}

/* Whether this is the armed thread's first step after its wait. */
static int race_first(void)
{
    if (!current_proc || (int)current_proc->pid != race_pid || race_state < 2 || race_looked) {
        return 0;
    }
    race_looked = 1;
    return 1;
}

/* The armed thread goes on with the record p. */
void race_look(const void *p)
{
    int i;

    for (i = race_first() ? 0 : RACE_GONE; i < race_freed && i < RACE_GONE; i++) {
        if (race_dead[i] == p) {
            race_wrong++;
            return;
        }
    }
}

void race_bad(int bad)
{
    if (race_first()) {
        race_wrong += bad;
    }
}

static int race_dir, race_file;
static int *race_obj;

static int32_t race_show(void *obj, int arg, char *buf, uint32_t cap)
{
    (void)arg;
    race_look(obj);
    if (cap < 5) {
        return -EINVAL;
    }
    k_memcpy(buf, *(int *)obj == 1 ? "live" : "dead", 5);
    buf[4] = 10;
    return 5;
}

/* 1 makes /sys/class/race/value, 2 removes it and frees its object, 3 takes the
 * PCI slot `arg` off the list and 4 lists it again, 5 removes the keyboard's
 * port and 6 makes it again, 7 unplugs the DRM device `arg` with the commit lock
 * held as the hand-over of the i915 does. */
static long race_change(long which, long arg)
{
    static const struct sysfs_attr attr = {"value", 0444u | SYSFS_SHOW_FREE, race_show, NULL};
    struct drm_device *dev;
    long rc = 0;

    bkl_enter();
    if (which == 1) {
        race_obj = kmalloc(sizeof(int));
        *race_obj = 1;
        race_dir = sysfs_add_dir(sysfs_anchor(SYSFS_CLASS, 0), "race");
        race_file = sysfs_add_attr(race_dir, &attr, race_obj, 0);
        rc = race_file;
    } else if (which == 2) {
        sysfs_remove(race_dir);
        *race_obj = 0;
        race_gone(race_obj);
        if (!(race_off & 1u)) {
            kfree(race_obj);
        }
    } else if (which == 3) {
        rc = pci_slot_remove(0, (uint8_t)arg);
    } else if (which == 4) {
        rc = pci_slot_add(0, (uint8_t)arg);
    } else if (which == 5) {
        evdev_sysfs_serio_remove(0);
    } else if (which == 6) {
        evdev_sysfs_serio_add(0);
        evdev_sysfs_sync();
        evdev_sysfs_sync();
    } else if (which == 7) {
        dev = drm_dev_at((int)arg);
        rc = -ENODEV;
        if (dev) {
            drm_dev_get(dev);
            drm_modeset_lock_nointr(dev);
            drm_dev_unplug(dev);
            drm_modeset_unlock(dev);
            drm_dev_put(dev);
            rc = 0;
        }
    }
    bkl_exit();
    return rc;
}

long race_ctl(long cmd, long off, long spot, long nth)
{
    if (cmd == 1) {
        race_off = (unsigned int)off;
        race_go = 0;
        race_state = 0;
        race_wrong = 0;
        race_freed = 0;
        race_looked = 0;
        race_nth = (int)nth;
        race_pid = (int)current_proc->pid;
        race_at = (int)spot;
    } else if (cmd == 3) {
        race_go = 1;
    } else if (cmd == 4) {
        return race_wrong;
    } else if (cmd == 5) {
        return race_freed;
    } else if (cmd == 6) {
        return race_change(off, spot);
    }
    return race_state;
}
'''
open(t+'proc/process.c','w').write(s)
within('syscall_proc.c','\nlong sys_prctl(isr_params_t *params)\n',[('    long rc;\n','    long rc;\n\n    if (SC_ARG(params, 0) == 0x52414346u) {\n        return race_ctl((long)SC_ARG(params, 1), (long)SC_ARG(params, 2), (long)SC_ARG(params, 3), (long)SC_ARG(params, 4));\n    }\n')])
# 1: a file of /sys, between the count of its read and the driver's function; bit 1, the wait of the removal
within('fs/sysfs.c','\nint32_t sysfs_node_show(int handle, char *buf, uint32_t cap)\n',[('    live = show_begin(handle, &n);\n','    live = show_begin(handle, &n);\n    race_spot(1);\n')])
within('fs/sysfs.c','\nvoid sysfs_remove(int handle)\n',[('    if (!shows_ended(NULL)) {','    if (!(race_off & 1u) && !shows_ended(NULL)) {')])
# 2: a connector's file, before the commit lock; bit 2, the end of its wait at an unplug
within('drm/drm_sysfs.c','\nstatic int32_t show_connector(void *obj',[('    if (locked && drm_modeset_lock_plugged(c->dev) != 0) {\n','    if (locked) {\n        race_spot(2);\n    }\n    if (locked && (race_off & 2u)) {\n        drm_modeset_lock_nointr(c->dev);\n    } else if (locked && drm_modeset_lock_plugged(c->dev) != 0) {\n')])
# 3: the walk of the terminals for /proc/PID/stat; bit 4, the grace period of a terminal's record
within('tty/pty.c','\nstatic void pty_free_rcu(struct rcu_head *head)\n',[('    kfree(','    race_gone((char *)head - offsetof(struct pty, rcu));\n    kfree(')])
within('tty/pty.c','\nstatic void pty_free(struct pty *p)\n',[('    call_rcu(&p->rcu, pty_free_rcu);\n','    if (race_off & 4u) {\n        race_gone(p);\n        return;\n    }\n    call_rcu(&p->rcu, pty_free_rcu);\n')])
within('tty/pty.c','\nint tty_controlling(const process_t *proc',[('        if (tty_is_ctty(&p->slave, proc)) {\n','        race_spot(3);\n        race_look(p);\n        if (tty_is_ctty(&p->slave, proc)) {\n')])
# 4: a read, between the text and its copy; bit 8, the lock of the open file's record
within('fs/procfs.c','\nstatic int procfs_regen(struct procfs_file *f)\n',[('    kfree(f->data);\n','    race_gone(f->data);\n    if (!(race_off & 8u)) {\n        kfree(f->data);\n    }\n')])
within('fs/procfs.c','\nstatic int32_t procfs_read_locked(struct procfs_file *f',[('    left = (uint32_t)copy_to_user_left(buf, f->data + off, n);\n','    {\n        const char *text = f->data;\n\n        race_spot(4);\n        race_look(text);\n        left = (uint32_t)copy_to_user_left(buf, text + off, n);\n    }\n')])
within('fs/procfs.c','\nstatic int32_t procfs_read(fd_entry_t *e',[('    mutex_lock(&f->lock);\n','    if (race_off & 8u) {\n        return procfs_read_locked(f, e->ofd, buf, count);\n    }\n    mutex_lock(&f->lock);\n')])
# 5: a host's name, half written; bit 16, the lock of the names for a reader
within('syscall.c','\nstatic void uts_set(char *field',[('    k_memcpy(field, name, len);\n','    k_memcpy(field, name, len / 2);\n    race_spot(5);\n    k_memcpy(field, name, len);\n')])
within('syscall.c','\nvoid uts_names(const struct utsns *ns',[('    uint32_t flags = spin_lock_irqsave(&uts_lock);\n','    int bare = (race_off & 16u) != 0;\n    uint32_t flags = bare ? 0 : spin_lock_irqsave(&uts_lock);\n'),('    spin_unlock_irqrestore(&uts_lock, flags);\n','    if (!bare) {\n        spin_unlock_irqrestore(&uts_lock, flags);\n    }\n')])
# 6: the entry of a PCI function, between its place in the list and its copy; bit 32, the list's lock for a reader
within('pci.c','\nstatic bool pci_list_copy(int key',[('    flags = spin_lock_irqsave(&pci_list_lock);\n','    bare = (race_off & 32u) != 0;\n    flags = bare ? 0 : spin_lock_irqsave(&pci_list_lock);\n'),('    int i;\n','    int i, bare;\n'),('            *p = pci_list[i];\n','            if (key == 0x50) {\n                race_spot(6);\n            }\n            *p = pci_list[i];\n            race_bad(pci_place_key(p) != key || i >= pci_list_len);\n'),('    spin_unlock_irqrestore(&pci_list_lock, flags);\n','    if (!bare) {\n        spin_unlock_irqrestore(&pci_list_lock, flags);\n    }\n')])
# 7: a group found by its name, before the hold; bit 64, the grace period of a group
within('proc/cgroup/cgroup.c','\nstatic void group_free(struct cgroup *group',[('    while (states != 0) {\n','    race_gone(group);\n    if (race_off & 64u) {\n        return;\n    }\n    while (states != 0) {\n')])
within('proc/cgroup/cgroup.c','\nstatic void dead_pass(void)\n',[('    synchronize_rcu();\n','    if (!(race_off & 64u)) {\n        synchronize_rcu();\n    }\n')])
within('fs/cgroup2/mount.c','\nstatic int cg2_lookup_rcu(struct vfs_mount *mnt',[('            return -ENOENT;\n        }\n    }\n','            return -ENOENT;\n        }\n        race_spot(7);\n        race_look(group);\n    }\n')])
# 8: a group's name, half written; bit 128, the count of the renames for a reader
within('proc/cgroup/cgroup.c','\nvoid cgroup_rename(struct cgroup *group',[('    k_memcpy(group->name, name, k_strlen(name) + 1);\n','    k_memcpy(group->name, name, k_strlen(name) / 2);\n    race_spot(8);\n    k_memcpy(group->name, name, k_strlen(name) + 1);\n')])
within('proc/cgroup/cgroup.c','\nuint32_t cgroup_names_begin(void)\n',[('    while ((seq = rename_seq) & 1u) {','    while (((seq = rename_seq) & 1u) && !(race_off & 128u)) {')])
within('proc/cgroup/cgroup.c','\nint cgroup_names_retry(uint32_t seq)\n',[('    return rename_seq != seq;','    return rename_seq != seq && !(race_off & 128u);')])
# 10: a thread's memory policy, between its address and the hold; bit 256, the lock of the thread's record
within('mm/mempolicy.c','\nlong sys_set_mempolicy(isr_params_t *params)\n',[('    vm_policy_put(old);\n','    if (old && (race_off & 256u)) {\n        race_gone(old);\n        return 0;\n    }\n    vm_policy_put(old);\n')])
within('fs/procfs.c','\nstatic int procfs_gen_numa_maps(struct procfs_text *t',[('    flags = task_lock(p);\n    own = vm_policy_get(p->mempolicy);\n    task_unlock(p, flags);\n','    if (race_off & 256u) {\n        own = p->mempolicy;\n        race_spot(10);\n        race_look(own);\n        own = vm_policy_get(own);\n    } else {\n        flags = task_lock(p);\n        own = p->mempolicy;\n        race_spot(10);\n        race_look(own);\n        own = vm_policy_get(own);\n        task_unlock(p, flags);\n    }\n')])
# 11: an input device in /proc/bus/input/devices; bit 512, the lock of the records for a reader
within('evdev_sysfs.c','\nuint32_t evdev_proc_text(int file',[(' = sync_enter();\n',' = (race_off & 512u) ? 0 : sync_enter();\n'),('        emit_proc_device(&e, &records[next]);\n','        if (sysfs_node_parent(records[next].holder) == parents.serio[0]) {\n            race_spot(11);\n            race_bad(records[next].gen == 0);\n        }\n        emit_proc_device(&e, &records[next]);\n')])
# 12: a region in the maps of another process; bit 1024, the lock of its regions
within('fs/procfs.c','\nstatic int procfs_gen_maps(struct procfs_text *t, process_t *p)\n',[('    if (mm_read_begin_killable(mm) != 0) {\n','    if (!(race_off & 1024u) && mm_read_begin_killable(mm) != 0) {\n'),('        ap_maps_line(t, mm, r, &names);\n','        if (r->start == 0x20000000u) {\n            race_spot(12);\n            race_bad(vm_find(&mm->vm, 0x20000000u) != r);\n            if (vm_find(&mm->vm, 0x20000000u) != r) {\n                break;\n            }\n        }\n        ap_maps_line(t, mm, r, &names);\n'),('    mm_read_end(mm);\n','    if (!(race_off & 1024u)) {\n        mm_read_end(mm);\n    }\n')])
# 13: the last mount of a table; bit 2048, the lock of the mounts' tree
within('fs/procfs.c','\nstatic int procfs_gen_mountinfo(struct procfs_text *t',[("        ap_mount_ids(t, places[k].slot, m);\n","        if (k == n - 1) {\n            race_spot(13);\n            race_bad(vfs_mount_at(places[k].slot) != m);\n            if (vfs_mount_at(places[k].slot) != m) {\n                break;\n            }\n        }\n        ap_mount_ids(t, places[k].slot, m);\n")])
within('fs/procfs.c','\nstatic int procfs_render(struct procfs_text *t, const struct vpath *vp, int pid, int *key,\n                         const struct mount_view *view)\n{',[('        vfs_tree_lock();\n','        int bare = (race_off & 2048u) != 0;\n\n        if (!bare) {\n            vfs_tree_lock();\n        }\n'),('        vfs_tree_unlock();\n','        if (!bare) {\n            vfs_tree_unlock();\n        }\n')])
# 14: a real-time interval timer, between the old setting and the new; bit 4096, the timers' lock
within('proc/process.c','\nuint64_t proc_alarm_set_ns(process_t *p',[('    uint32_t flags = spin_lock_irqsave(&alarm_lock);\n    uint64_t now, left;\n','    int bare = (race_off & 4096u) != 0;\n    uint32_t flags = bare ? 0 : spin_lock_irqsave(&alarm_lock);\n    uint64_t now, left;\n'),('    p->alarm_interval = ns != 0 ? interval : 0;\n','    race_spot(14);\n    p->alarm_interval = ns != 0 ? interval : 0;\n'),('    spin_unlock_irqrestore(&alarm_lock, flags);\n    return left;\n','    if (!bare) {\n        spin_unlock_irqrestore(&alarm_lock, flags);\n    }\n    return left;\n')])
# 15: a process found by its number, before the hold; bit 8192, the grace period of a process's record
within('proc/process.c','\nvoid proc_ref_put(process_t *p)\n',[('        call_rcu(&p->rcu, proc_free_rcu);\n','        if (race_off & 8192u) {\n            race_gone(p);\n            return;\n        }\n        call_rcu(&p->rcu, proc_free_rcu);\n')])
within('proc/process.c','\nstatic void proc_free_rcu(struct rcu_head *head)\n',[('    ns_release(p);\n','    race_gone(p);\n    ns_release(p);\n')])
within('fs/procfs.c','\nstatic process_t *procfs_proc_ref(int pid)\n',[('        p = procfs_proc(pid);\n','        p = procfs_proc(pid);\n        if (p) {\n            race_spot(15);\n            race_look(p);\n        }\n')])
# 16: an address of an interface, between the interface and the copy; bit 16384, the network's lock for a reader (net.c)
within('fs/procfs.c','\nstatic int net_addr6_at(int n',[('    uint32_t flags = net_lock();\n','    int bare = (race_off & 16384u) != 0;\n    uint32_t flags = bare ? 0 : net_lock();\n'),('    if (found > 0) {\n','    if (found > 0 && nd->name[0] == 0x76) {\n        race_spot(16);\n        race_bad(netdev_seen_at(n) != nd);\n        if (netdev_seen_at(n) != nd) {\n            return -1;\n        }\n    }\n    if (found > 0) {\n'),('    net_unlock(flags);\n','    if (!bare) {\n        net_unlock(flags);\n    }\n')])
# 17: the right to read a process's fdinfo, before it is judged; bit 32768, the question whether the process is there asked before it and not after
within('syscall_fs.c','\nstatic int32_t synth_open(const struct vfs_ref *ref',[('        may = procfs_may_read(procfs_resolve_pid(vp->pid, vp->view.pidns_ino));\n','        if ((race_off & 32768u) && procfs_resolve_id(vp) < 0) {\n            return -ENOENT;\n        }\n        race_spot(17);\n        may = procfs_may_read(procfs_resolve_pid(vp->pid, vp->view.pidns_ino));\n        if ((race_off & 32768u) && !may) {\n            return -EACCES;\n        }\n')])
