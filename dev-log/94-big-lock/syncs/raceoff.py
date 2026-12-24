# raceoff.py TREE: a kernel on which off=BITS of its line leaves out one
# protection of the syncs, the write of given files and the record of a failed
# write: 1 the read section of RCU in which sync(2) enters a mount, 2 the same
# of a removal's write of another volume, 4 that of the walk of a failed
# device's mounts, 8 the lock over the mark of such a write, 16 the look at the
# write error by a remount's last store, 32 the lock over a mount's flags for a
# failed write, 64 the record of an error by the base alone, for which the
# earlier look at the slots before it stands, 128 the big lock for the sync of
# a KRFFS that sync(2) walks to, 256 that for the sync of a file of one. With
# any, and with 8192, which leaves nothing out, the windows are held open, a
# freed mount is filled with a pattern, and two writers of one volume's given
# files, a KRFFS's sync without the big lock and a failed write whose error no
# walk recorded are a panic.
import sys
T = sys.argv[1] + '/rach2/sys/'
def pause(n):
    return '{ unsigned int w; for (w = 0; XA_WAIT && w < %d; w++) __asm__ __volatile__("pause"); }' % n
HEAD = ('\nint kcmdline_has(const char *word);\nvoid ps2mouse_msleep(unsigned int ms);\n#define XA_OFF(bit) kcmdline_has("off=" #bit)\n'
        '#define XA_WAIT xa_wait()\n'
        'static __inline__ int xa_wait(void)\n{\n    static int known;\n    if (!known) {\n'
        '        known = 1 + (' + ' || '.join('XA_OFF(%d)' % (1 << i) for i in range(14)) + ');\n    }\n    return known == 2;\n}\n')
SEEN = '''static int seen_before(const block_device_t *dev, const struct vfs_mount *base, int i)
{
    int j;
    for (j = 0; j < i; j++) {
        const struct vfs_mount *m = vfs_mount_at(j);
        if (m && m->dev == dev && vfs_mount_base(m) == base) return 1;
    }
    return 0;
}

'''
p = T + 'fs/vfs.c'
s = open(p).read()
def edit(a, b, n=1):
    global s
    assert s.count(a) == n, (a, s.count(a))
    s = s.replace(a, b)
edit('        kfree(m->visits_block);\n    }\n    kfree(m);\n',
     '        kfree(m->visits_block);\n        if (XA_WAIT) k_memset(m, 0x6b, sizeof(*m));\n    }\n    kfree(m);\n')
edit('        rcu_read_lock();\n        m = mount_slot(i);\n        got = sync_enter(m, m && sync_writes(m, base), &end);\n        rcu_read_unlock();\n',
     '        if (!XA_OFF(1)) rcu_read_lock();\n        m = mount_slot(i);\n        got = sync_enter(m, m && sync_writes(m, base), &end);\n        if (!XA_OFF(1)) rcu_read_unlock();\n')
edit('        rcu_read_lock();\n        m = mount_slot(i);\n        got = sync_enter(m, given_other(m, base, bit), &end);\n        rcu_read_unlock();\n',
     '        if (!XA_OFF(2)) rcu_read_lock();\n        m = mount_slot(i);\n        got = sync_enter(m, given_other(m, base, bit), &end);\n        if (!XA_OFF(2)) rcu_read_unlock();\n')
edit('    uint32_t flags = spin_lock_irqsave(&given_lock);\n    int rc = m->giving ? -EAGAIN : (m->given_by & bit) != 0;\n\n',
     '    int bare = XA_OFF(8);\n    uint32_t flags = bare ? 0 : spin_lock_irqsave(&given_lock);\n    int rc = m->giving ? -EAGAIN : (m->given_by & bit) != 0;\n\n    ' + pause(2000) + '\n')
edit('        m->given_new = 0;\n    }\n    spin_unlock_irqrestore(&given_lock, flags);\n    return rc;\n',
     '        m->given_new = 0;\n    }\n    if (!bare) spin_unlock_irqrestore(&given_lock, flags);\n    return rc;\n')
edit('    rc = vfs_mount_gone(m) || !m->type->ops->give ? -EIO : m->type->ops->give(m);\n',
     '    if (XA_WAIT && __sync_lock_test_and_set(&given_writer, m) == m) k_panic("given: two writers of one volume at once");\n'
     '    rc = vfs_mount_gone(m) || !m->type->ops->give ? -EIO : m->type->ops->give(m);\n'
     '    if (given_writer == m) given_writer = NULL;\n')
edit('static int given_write(struct vfs_mount *m, uint32_t bit)\n{\n', 'static struct vfs_mount *volatile given_writer;\nstatic int given_write(struct vfs_mount *m, uint32_t bit)\n{\n')
edit('    if (m->write_error) {\n        flags |= VFS_MS_RDONLY;\n    }\n    m->flags = (m->flags & ~VFS_MS_SUPER)',
     '    if (m->write_error && !XA_OFF(16)) {\n        flags |= VFS_MS_RDONLY;\n    }\n    m->flags = (m->flags & ~VFS_MS_SUPER)')
edit('    vfs_seq_begin();\n    mount_super_set(m, flags);\n', '    if (XA_WAIT) ps2mouse_msleep(16);\n    vfs_seq_begin();\n    mount_super_set(m, flags);\n')
edit('    uint32_t irq = spin_lock_irqsave(&mount_table_lock);\n    int wrote = !(base->flags & VFS_MS_RDONLY);\n',
     '    int bare = XA_OFF(32);\n    uint32_t irq = bare ? 0 : spin_lock_irqsave(&mount_table_lock), was = base->flags;\n    int wrote = !(was & VFS_MS_RDONLY);\n')
edit("    base->flags |= VFS_MS_RDONLY; /* the file system's, as SB_RDONLY */\n    spin_unlock_irqrestore(&mount_table_lock, irq);\n",
     '    ' + pause(4000) + '\n    base->flags = was | VFS_MS_RDONLY;\n    if (!bare) spin_unlock_irqrestore(&mount_table_lock, irq);\n')
edit('                       struct vfs_mount **made)\n{\n    struct vfs_mount *m =\n', '                       struct vfs_mount **made)\n{\n    struct vfs_mount *m;\n\n    if (XA_OFF(64) || XA_OFF(8192)) ps2mouse_msleep(10);\n    m =\n')
edit('/** A mount made on the device meanwhile, a bind, may be passed by.', SEEN + '/** A mount made on the device meanwhile, a bind, may be passed by.')
edit('    int i;\n\n    vfs_seq_begin();\n    rcu_read_lock();\n    for (i = 0; i < vfs_mount_slots(); i++) {\n        struct vfs_mount *m = vfs_mount_at(i);\n\n        if (!m || m->dev != dev) {\n',
     '    int i, met = 0, told = 0;\n\n    vfs_seq_begin();\n    if (!XA_OFF(4)) rcu_read_lock();\n    for (i = 0; i < vfs_mount_slots(); i++) {\n        struct vfs_mount *m = vfs_mount_at(i);\n\n        ' + pause(4000) + '\n        if (XA_OFF(64) || XA_OFF(8192)) ' + pause(30000) + '\n        if (!m || m->dev != dev) {\n')
edit('        (void)vfs_mount_failed(m, rc);\n        if (', '        if (XA_OFF(4) && m->bind_of) {\n            klog(KLOG_WARN, "race", "window 4: a bind");\n            ps2mouse_msleep(8);\n            klog(KLOG_WARN, "race", "window 4: slot %s", vfs_mount_at(i) == m ? "kept" : "left");\n        } else ' + pause(4000) + '\n        (void)vfs_mount_failed(m, rc);\n        if (')
edit('    return vfs_enter_sync(m, end) == 0 ?', '    if (XA_OFF(1) || XA_OFF(2)) ps2mouse_msleep(8); else ' + pause(3000) + '\n    return vfs_enter_sync(m, end) == 0 ?')
edit('        if (!m->bind_of) {\n            vfs_wb_err_set(m, rc);', '        met = 1;\n        if (XA_OFF(64) ? !seen_before(dev, vfs_mount_base(m), i) : !m->bind_of) {\n            told = 1;\n            vfs_wb_err_set(m, rc);')
edit('(int)lba, rc);\n    }\n    rcu_read_unlock();\n    vfs_seq_end();\n', '(int)lba, rc);\n    }\n    if (!XA_OFF(4)) rcu_read_unlock();\n    if (XA_WAIT && met && !told) k_panic("vfs: a failure recorded for no sync");\n    vfs_seq_end();\n')
edit('    int big = node_lock(m);\n    int rc = m->type->ops->sync ?', '    int big = XA_OFF(128) ? 0 : node_lock(m);\n    int rc = m->type->ops->sync ?')
edit('    vfs_ns_lock(mnt);\n    rc = kfs_fsync_locked(mnt, handle);\n', '    if (XA_WAIT && !bkl_held()) k_panic("krffs: fsync without the big lock");\n    vfs_ns_lock(mnt);\n    rc = kfs_fsync_locked(mnt, handle);\n')
def close():
    i = s.index('\n', s.rindex('\n#include "') + 1) + 1
    open(p, 'w').write(s[:i] + ('#include "../panic.h"\n#include "../proc/smp.h"\n' if 'fs/' in p else '') + HEAD + s[i:])
close()
p = T + 'fs/krffsmount.c'
s = open(p).read()
edit('    uint64_t at;\n    int rc;\n\n    vfs_ns_lock(mnt);\n    if (o && vol->fs.halted) {\n',
     '    uint64_t at;\n    int rc;\n\n    if (XA_WAIT && !bkl_held()) k_panic("krffs: a volume\'s sync without the big lock");\n    vfs_ns_lock(mnt);\n    if (o && vol->fs.halted) {\n')
close()
p = T + 'syscall_fs.c'
s = open(p).read()
edit('        int big = mnt_krffs(e->ofd->vmnt) ? big_take() : 0;\n', '        int big = mnt_krffs(e->ofd->vmnt) && !XA_OFF(256) ? big_take() : 0;\n')
close()
