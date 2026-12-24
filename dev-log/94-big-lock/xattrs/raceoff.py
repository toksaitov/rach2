# raceoff.py TREE: a kernel on which off=BITS of its line leaves out one
# protection of the calls on extended attributes and file handles: 1 tmpfs's
# spinlock over an attribute that is read, 2 the same over an ACL, 4 the second
# reading of a list that grew, 8 the file's lock for a change the overlay makes
# in its upper layer, 16 the second look at a device's owner, 32 the look at the
# walk, 64 the count as a writer of the mount, 128 the file's lock for a change,
# 256 what a mount is, asked while the file holds it, 512 the reference on the
# mount of the working directory, 1024 the look at the file a handle's open
# found, 2048 the second search for it, 4096 ext2's lock of a file's attributes
# for a read. With any, and with 8192, which leaves nothing out, the windows are
# held open, what is freed is filled with a pattern, and a change of a tmpfs
# file's attributes without the file's lock is a panic.
import sys
T = sys.argv[1] + '/rach2/sys/'
def pause(n):
    return '{ unsigned int w; for (w = 0; XA_WAIT && w < %d; w++) __asm__ __volatile__("pause"); }' % n
HEAD = ('\nint kcmdline_has(const char *word);\nvoid ps2mouse_msleep(unsigned int ms);\n#define XA_OFF(bit) kcmdline_has("off=" #bit)\n'
        '#define XA_WAIT xa_wait()\n'
        'static __inline__ int xa_wait(void)\n{\n    static int known;\n    if (!known) {\n'
        '        known = 1 + (' + ' || '.join('XA_OFF(%d)' % (1 << i) for i in range(14)) + ');\n    }\n    return known == 2;\n}\n')
def edit(p, pairs, head=1):
    s = open(T + p).read()
    for a, b in pairs:
        assert s.count(a) == 1, (p, a, s.count(a))
        s = s.replace(a, b)
    if head:
        i = s.index('\n', s.rindex('\n#include "') + 1) + 1
        s = s[:i] + HEAD + s[i:]
    open(T + p, 'w').write(s)
edit('fs/tmpfs.c', [
    ('    const struct tmpfs_xattr *xa;\n    uint32_t flags = spin_lock_irqsave(&n->attrs);\n    int rc;\n',
     '    const struct tmpfs_xattr *xa;\n    int bare = acl ? XA_OFF(2) : XA_OFF(1);\n    uint32_t flags = bare ? 0 : spin_lock_irqsave(&n->attrs);\n    int rc;\n    struct posix_acl now;\n'),
    ('        rc = kept->count ? posix_acl_to_xattr(kept, arg->value, arg->size) : -ENODATA;\n    } else {\n',
     '        now = *kept;\n        ' + pause(400) + '\n        rc = now.count ? posix_acl_to_xattr(&now, arg->value, arg->size) : -ENODATA;\n    } else {\n'),
    ('        if (rc > 0 && arg->size != 0) {\n            k_memcpy(arg->value, xa->value, xa->size);\n',
     '        ' + pause(400) + '\n        if (rc > 0 && arg->size != 0) {\n            k_memcpy(arg->value, xa->value, xa->size);\n'),
    ('    spin_unlock_irqrestore(&n->attrs, flags);\n    return rc;\n}\n\n/**\n * Set or remove the attribute `arg->name` of `n`',
     '    if (!bare) spin_unlock_irqrestore(&n->attrs, flags);\n    return rc;\n}\n\n/**\n * Set or remove the attribute `arg->name` of `n`'),
    ('    if (arg->op == VFS_XATTR_SET) {\n        space =', '    ' + pause(300) + '\n    if (arg->op == VFS_XATTR_SET) {\n        space ='),
    ('        ispace_give(n->tm, xattr_space(old));\n        kfree(old);\n',
     '        ispace_give(n->tm, xattr_space(old));\n        if (XA_WAIT) k_memset(old, 0x6b, sizeof(*old) + 8);\n        kfree(old);\n'),
    ('    posix_acl_free(&was);\n    stamp(n, STAMP_C);\n    return 0;\n',
     '    if (XA_WAIT && was.e) k_memset(was.e, 0x6b, was.count * sizeof(*was.e));\n    posix_acl_free(&was);\n    stamp(n, STAMP_C);\n    return 0;\n'),
])
edit('fs/tmpfs.c', [
    ('    struct tmpfs_xattr *old = *link, *xa = NULL;\n    uint32_t len = (uint32_t)k_strlen(arg->name), flags;\n    uint64_t space = 0;\n\n',
     '    struct tmpfs_xattr *old = *link, *xa = NULL;\n    uint32_t len = (uint32_t)k_strlen(arg->name), flags;\n    uint64_t space = 0;\n\n'
     '    if (XA_WAIT) sleep_lock_assert(&n->lock, "attribute changed without the lock of its file");\n'),
], 0)
edit('fs/overlay/overlay.c', [
    ('        list.value = kmalloc(list.size);\n', '        ' + pause(1000) + '\n        list.value = kmalloc(list.size);\n'),
    ('    } while (rc == -ERANGE);\n', '    } while (rc == -ERANGE && !XA_OFF(4));\n'),
])
edit('fs/overlay/names.c', [
    ('    ref.node = node;\n    vfs_node_lock(&ref);\n    rc = vfs_xattr(ref.mnt, node, arg);\n    vfs_node_unlock(&ref);\n',
     '    ref.node = node;\n    if (!XA_OFF(8)) vfs_node_lock(&ref);\n    rc = vfs_xattr(ref.mnt, node, arg);\n    if (!XA_OFF(8)) vfs_node_unlock(&ref);\n'),
])
edit('fs/devfs.c', [
    ('    if (now.mode != was->mode || now.uid', '    if (!XA_OFF(16) && (now.mode != was->mode || now.uid'),
    (' || now.gid != was->gid) {', ' || now.gid != was->gid)) {'),
    ('        rc = posix_acl_take(arg, index, 1, mode, was.uid, &next);\n', '        rc = posix_acl_take(arg, index, 1, mode, was.uid, &next);\n        ' + pause(4000) + '\n'),
])
edit('fs/vfs.c', [
    ('    rc = mnt->type->ops->xattr(mount_base(mnt), node, arg);\n',
     '    if (arg->op >= VFS_XATTR_SET) ' + pause(1500) + '\n    if (XA_WAIT && arg->op >= VFS_XATTR_SET && mnt->bind_of) ps2mouse_msleep(5);\n    rc = mnt->type->ops->xattr(mount_base(mnt), node, arg);\n'),
    ('    if (m) {\n        kfree(m->visits_block);\n    }\n    kfree(m);\n',
     '    if (m) {\n        kfree(m->visits_block);\n        if (XA_WAIT) k_memset(m, 0x6b, sizeof(*m));\n    }\n    kfree(m);\n'),
])
edit('fs/ext2.c', [
    ('    if (!n->file_acl)\n        return 0;\n    *out = kmalloc(em->block_size);\n',
     '    acl = *(const volatile uint32_t *)&n->file_acl;\n    if (!acl)\n        return 0;\n    ' + pause(3000) + '\n    if (XA_OFF(4096)) ps2mouse_msleep(1);\n    *out = kmalloc(em->block_size);\n'),
    ('static int attr_read(struct ext2_mount *em, struct ext2_node *n, uint8_t **out)\n{\n    int rc;\n',
     'static int attr_read(struct ext2_mount *em, struct ext2_node *n, uint8_t **out)\n{\n    uint32_t acl;\n    int rc;\n'),
    ('(uint64_t)n->file_acl * em->block_size, *out,', '(uint64_t)acl * em->block_size, *out,'),
    ('                  void *value, uint32_t size)\n{\n    uint8_t *raw = NULL;\n    int rc;\n\n    sleep_lock_take(&n->xattr_lock);\n',
     '                  void *value, uint32_t size)\n{\n    uint8_t *raw = NULL;\n    int rc, bare = XA_OFF(4096);\n\n    if (!bare) sleep_lock_take(&n->xattr_lock);\n'),
    ('        n->acl_absent = 1;\n    sleep_lock_give(&n->xattr_lock);\n', '        n->acl_absent = 1;\n    if (!bare) sleep_lock_give(&n->xattr_lock);\n'),
])
edit('syscall_fs.c', [
    ('    int rc = fd_mount_write_begin(ref->mnt);\n\n    if (rc != 0)\n        return rc;\n    vfs_node_lock(ref);\n    rc = walk_handoff(st);\n',
     '    int rc = !XA_OFF(64) ? fd_mount_write_begin(ref->mnt) : vfs_mount_rdonly(ref->mnt) ? -EROFS : 0;\n\n    if (rc != 0)\n        return rc;\n    ' + pause(1500) + '\n    if (!XA_OFF(128)) vfs_node_lock(ref);\n    rc = XA_OFF(32) ? 0 : walk_handoff(st);\n'),
    ('        rc = vfs_xattr(ref->mnt, ref->node, arg);\n    vfs_node_unlock(ref);\n    fd_mount_write_end(ref->mnt);\n    return rc;\n',
     '        rc = vfs_xattr(ref->mnt, ref->node, arg);\n    if (!XA_OFF(128)) vfs_node_unlock(ref);\n    if (!XA_OFF(64)) fd_mount_write_end(ref->mnt);\n    return rc;\n'),
    ('    if (kst.st_mnt_id == 0 || (!(flags & AT_HANDLE_FID) && !kst.st_reopens)) {\n',
     '    if (XA_WAIT) ps2mouse_msleep(1);\n    if (XA_OFF(256) && kst.st_mnt_id) {\n        struct vfs_mount *now = vfs_mount_at((int)kst.st_mnt_id - 1);\n        kst.st_reopens = now && handle_decodable(now);\n    }\n    if (kst.st_mnt_id == 0 || (!(flags & AT_HANDLE_FID) && !kst.st_reopens)) {\n'),
    ('            if (vfs_readdir(l->dir.mnt, l->h, &l->cursor, de) <= 0) {\n', '            ' + pause(1500) + '\n            if (vfs_readdir(l->dir.mnt, l->h, &l->cursor, de) <= 0) {\n'),
    ('            *m = ref.mnt;\n            vfs_mount_get(*m);\n', '            *m = ref.mnt;\n            if (!XA_OFF(512)) vfs_mount_get(*m);\n'),
    ('        rc = handle_open(m, flags | O_NOFOLLOW, &want);\n    }\n    if (m',
     '        if (XA_WAIT && (int)SC_ARG(params, 0) == AT_FDCWD) ps2mouse_msleep(20);\n        rc = handle_open(m, flags | O_NOFOLLOW, &want);\n    }\n    if (!(XA_OFF(512) && (int)SC_ARG(params, 0) == AT_FDCWD) && m'),
    ('        walk_gate(WALK_GATE_HANDOFF);\n        rc = bkl_held() ? CALL_LOCKED : ', '        ' + pause(3000) + '\n        rc = bkl_held() ? CALL_LOCKED : '),
    ('    for (tries = 0; (rc == -ESTALE || rc == -ENOENT) && tries < NAME_TRIES; tries++) {\n',
     '    for (tries = 0; (rc == -ESTALE || rc == -ENOENT) && tries < (XA_OFF(2048) ? 1 : NAME_TRIES); tries++) {\n'),
    ('    if (!want) {\n        return 0;\n    }\n    if (vfs_synth_vpath(ref->mnt, ref->node) || vfs_mount_base(',
     '    if (!want || XA_OFF(1024)) {\n        return 0;\n    }\n    if (vfs_synth_vpath(ref->mnt, ref->node) || vfs_mount_base('),
])
