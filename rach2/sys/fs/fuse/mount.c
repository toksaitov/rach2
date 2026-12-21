/* The mount options, access boundary and lifetime of a FUSE superblock. */

#include "control.h"
#include "device.h"
#include "fusefs.h"

#include "../vfs_tree.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"

#define FUSE_SUPER_MAGIC 0x65735546u

struct fuse_options {
    uint32_t fd, rootmode, uid, gid;
    uint32_t max_read, blksize;
    uint32_t seen;
    int allow_other;
    int default_permissions;
    const char *subtype; /* in the option text, `subtype_len` bytes */
    uint32_t subtype_len;
};

#define HAS_FD       0x01u
#define HAS_ROOTMODE 0x02u
#define HAS_UID      0x04u
#define HAS_GID      0x08u
#define HAS_REQUIRED (HAS_FD | HAS_ROOTMODE | HAS_UID | HAS_GID)

/** Whether a comma-delimited mount option begins with the given key. */
static int option_key(const char *option, const char *key)
{
    while (*key && *option == *key) {
        option++;
        key++;
    }
    return !*key;
}

/** Read an unsigned mount option in the supplied radix without wrapping. */
static int option_number(const char *p, const char *end, uint32_t base, uint32_t *number)
{
    uint32_t value = 0;

    if (p == end) {
        return -EINVAL;
    }
    for (; p != end; p++) {
        uint32_t digit = (uint32_t)(*p - '0');

        if (digit >= base || value > (0xffffffffu - digit) / base) {
            return -EINVAL;
        }
        value = value * base + digit;
    }
    *number = value;
    return 0;
}

/** Apply one FUSE mount option, refusing unknown or repeated required keys. */
static int mount_option(struct fuse_options *o, const char *p, const char *end)
{
    uint32_t *number;
    uint32_t seen = 0, base = 10;

    if (end - p == 11 && option_key(p, "allow_other")) {
        o->allow_other = 1;
        return 0;
    }
    if (end - p == 19 && option_key(p, "default_permissions")) {
        o->default_permissions = 1;
        return 0;
    }
    if (option_key(p, "subtype=")) {
        o->subtype = p + 8;
        o->subtype_len = (uint32_t)(end - p - 8);
        return o->subtype_len && o->subtype_len <= VFS_NAME_MAX ? 0 : -EINVAL;
    }
    if (option_key(p, "fd=")) {
        p += 3;
        number = &o->fd;
        seen = HAS_FD;
    } else if (option_key(p, "rootmode=")) {
        p += 9;
        number = &o->rootmode;
        seen = HAS_ROOTMODE;
        base = 8;
    } else if (option_key(p, "user_id=")) {
        p += 8;
        number = &o->uid;
        seen = HAS_UID;
    } else if (option_key(p, "group_id=")) {
        p += 9;
        number = &o->gid;
        seen = HAS_GID;
    } else if (option_key(p, "max_read=")) {
        p += 9;
        number = &o->max_read;
    } else if (option_key(p, "blksize=")) {
        p += 8;
        number = &o->blksize;
    } else {
        return -EINVAL;
    }
    if (o->seen & seen) {
        return -EINVAL;
    }
    o->seen |= seen;
    return option_number(p, end, base, number);
}

/** Import options and require a directory root and a valid FD number. */
static int mount_options(struct fuse_options *o, const char *p)
{
    const char *end;

    k_memset(o, 0, sizeof(*o));
    while (p && *p) {
        for (end = p; *end && *end != ','; end++) {
        }
        if (mount_option(o, p, end) != 0) {
            return -EINVAL;
        }
        p = *end ? end + 1 : end;
    }
    if (o->seen != HAS_REQUIRED || o->fd > 0x7fffffffu ||
        (o->rootmode & FUSE_MODE_TYPE) != FUSE_MODE_DIR || (o->rootmode & ~0177777u) != 0) {
        return -EINVAL;
    }
    return 0;
}

int fuse_permission(struct fuse_fs *fs)
{
    process_t *p = current_proc;
    struct userns *owner, *ns;

    if (!p || proc_is_kthread(p)) {
        return 0;
    }
    if (!fs->allow_other) {
        return p->ruid == fs->uid && p->euid == fs->uid && p->suid == fs->uid &&
                       proc_fsuid(p) == fs->uid && p->rgid == fs->gid && p->egid == fs->gid &&
                       p->sgid == fs->gid && proc_fsgid(p) == fs->gid
                   ? 0
                   : -EACCES;
    }
    owner = fuse_conn_userns(fs->conn);
    if (!owner || !owner->level) {
        return 0;
    }
    for (ns = p->userns; ns; ns = ns->parent) {
        if (ns == owner) {
            return 0;
        }
    }
    return -EACCES;
}

/** The judgement of access to a file of a mount without
 * default_permissions, which Linux leaves to the daemon at each request:
 * every mode and ACL check of the VFS passes, unless the daemon took
 * FUSE_POSIX_ACL, which turns default_permissions on, as Linux's
 * `process_init_reply` does. The owner check of `fuse_permission` still
 * applies at each request, and an execute bit is still needed to run a
 * regular file, which the VFS asks first. */
static int daemon_judges(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    const struct fuse_fs *fs = mnt->priv;

    if (fuse_conn_flags(fs->conn, 0) & FUSE_POSIX_ACL) {
        return fuse_may_access(mnt, node, want, use_real);
    }
    return 0;
}

/** Export the mount owner and permission policy in the mount tables. */
static void show_options(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    const struct fuse_fs *fs = mnt->priv;
    const struct userns *ns = fuse_conn_userns(fs->conn);

    emit(out, "user_id", ns_uid_from_kernel(ns, fs->uid), VFS_OPT_DEC);
    emit(out, "group_id", ns_gid_from_kernel(ns, fs->gid), VFS_OPT_DEC);
    if (fs->default_permissions) {
        emit(out, "default_permissions", 0, VFS_OPT_WORD);
    }
    if (fs->allow_other) {
        emit(out, "allow_other", 0, VFS_OPT_WORD);
    }
}

/** Translate mount ownership in the daemon's user namespace. A setuid
 * helper may mount its caller's file system with the ordinary restrictions. */
static int assign_owner(struct fuse_fs *fs, const struct fuse_options *o)
{
    struct userns *ns = fuse_conn_userns(fs->conn);
    int64_t uid = ns_uid_to_kernel(ns, o->uid);
    int64_t gid = ns_gid_to_kernel(ns, o->gid);

    if (uid < 0 || gid < 0) {
        return -EINVAL;
    }
    if (current_proc->ruid && (uid != current_proc->ruid || gid != current_proc->rgid)) {
        return -EPERM;
    }
    fs->uid = (uint32_t)uid;
    fs->gid = (uint32_t)gid;
    fs->default_permissions = o->default_permissions;
    fs->allow_other = o->allow_other;
    return 0;
}

/** Record the subtype of the option "subtype=" on `mnt` when the type's name
 * gave none, as Linux's FUSE takes either. 0 or -ENOMEM. */
static int take_subtype(struct vfs_mount *mnt, const struct fuse_options *o)
{
    char name[VFS_NAME_MAX + 1];
    const char *copy;

    if (!o->subtype || (mnt->subtype && mnt->subtype[0])) {
        return 0;
    }
    k_memcpy(name, o->subtype, o->subtype_len);
    name[o->subtype_len] = '\0';
    copy = vfs_text_copy(name);
    if (!copy) {
        return -ENOMEM;
    }
    vfs_text_free(mnt->subtype);
    mnt->subtype = copy;
    return 0;
}

/** Attach a fresh device connection and send INIT without waiting for the
 * daemon. It may start serving only after its mount helper has returned.
 * The device must have been opened in the mounter's user namespace, as
 * Linux's `fuse_fill_super` requires, so that a namespace's mount cannot
 * serve IDs another namespace mapped. */
static int fuse_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                      const char *options)
{
    struct fuse_options o;
    struct fuse_fs *fs;
    int rc = mount_options(&o, options);

    (void)flags;
    if (rc != 0 || (o.blksize && !dev)) {
        return rc ? rc : -EINVAL;
    }
    fs = kzalloc(sizeof(*fs));
    if (!fs) {
        return -ENOMEM;
    }
    wait_queue_init(&fs->dirs);
    wait_queue_init(&fs->wb_wait);
    fs->mnt = mnt;
    fs->conn = fuse_device_conn((int)o.fd);
    if (!fs->conn) {
        kfree(fs);
        return -EINVAL;
    }
    rc = fuse_conn_userns(fs->conn) == proc_userns(current_proc) ? 0 : -EINVAL;
    if (!rc) {
        rc = take_subtype(mnt, &o);
    }
    if (!rc) {
        rc = assign_owner(fs, &o);
    }
    if (!rc && !(mnt->root = fuse_root(fs))) {
        rc = -ENOMEM;
    }
    if (!rc) {
        rc = fuse_control_add(mnt, fs);
    }
    if (!rc) {
        rc = fuse_conn_start(fs->conn);
    }
    if (rc != 0) {
        fuse_control_remove(fs->ctl);
        fuse_put(mnt, mnt->root);
        mnt->root = NULL;
        fuse_conn_put(fs->conn);
        kfree(fs);
        return rc;
    }
    if (fs->uid) {
        mnt->flags |= VFS_MS_NODEV | VFS_MS_NOSUID;
    }
    fs->max_read = o.max_read && o.max_read < FUSE_IO_MAX ? o.max_read : FUSE_IO_MAX;
    fs->destroy = dev != NULL;
    mnt->priv = fs;
    mnt->show_options = show_options;
    mnt->nodev_sync = VFS_NODEV_SYNCFS;
    mnt->names_after_call = 1;
    mnt->sb_posixacl = 1;
    fuse_conn_set_notify(fs->conn, fuse_notify, fs);
    if (!fs->default_permissions) {
        mnt->permission = daemon_judges;
    }
    return 0;
}

int fuse_mount_conn(struct vfs_mount *mnt, struct fuse_conn *fc)
{
    struct fuse_fs *fs = kzalloc(sizeof(*fs));
    int rc;

    if (!fs) {
        return -ENOMEM;
    }
    wait_queue_init(&fs->dirs);
    wait_queue_init(&fs->wb_wait);
    fs->mnt = mnt;
    fs->conn = fc;
    fs->default_permissions = 1;
    fs->allow_other = 1;
    fs->sync_fs = 1;
    fs->destroy = 1;
    fs->max_read = FUSE_IO_MAX;
    mnt->root = fuse_root(fs);
    if (!mnt->root) {
        fuse_conn_abort(fc);
        kfree(fs);
        return -ENOMEM;
    }
    fuse_conn_get(fc);
    rc = fuse_conn_start(fc);
    if (rc == 0) {
        rc = fuse_conn_ready(fc);
    }
    if (rc != 0) {
        fuse_conn_abort(fc);
        fuse_put(mnt, mnt->root);
        mnt->root = NULL;
        fuse_conn_put(fc);
        kfree(fs);
        return rc;
    }
    mnt->priv = fs;
    mnt->nodev_sync = VFS_NODEV_SYNC;
    mnt->names_after_call = 1;
    mnt->sb_posixacl = 1;
    fuse_conn_set_notify(fc, fuse_notify, fs);
    return 0;
}

/** Abort when a forced unmount needs to drain the mount's upcalls. */
static void fuse_umount_begin(struct vfs_mount *mnt)
{
    struct fuse_fs *fs = mnt->priv;

    fuse_conn_abort(fs->conn);
}

/**
 * End the mounted use of the connection, after the VFS has put its root. The
 * names kept go first, which returns the daemon its lookup references with
 * FORGET, and the connection's notifications stop reaching the mount. A
 * fuseblk mount then sends DESTROY and waits for its answer, as Linux's
 * `fuse_send_destroy` does, so that a daemon such as ntfs-3g has written
 * its volume back before the unmount returns. Only SIGKILL ends that wait.
 */
static void fuse_unmount(struct vfs_mount *mnt)
{
    struct fuse_fs *fs = mnt->priv;
    struct fuse_args args = {0};

    fuse_conn_set_notify(fs->conn, NULL, NULL);
    fuse_names_drop(fs);
    if (fs->destroy && fuse_conn_minor(fs->conn) != 0) {
        args.wait = FUSE_WAIT_KILL;
        fuse_call(fs->conn, FUSE_DESTROY, 0, &args);
    }
    fuse_conn_abort(fs->conn);
    fuse_control_remove(fs->ctl);
    fuse_conn_put(fs->conn);
    kfree(fs);
}

/** Obtain file-system statistics without exposing fields past the reply. */
static int fuse_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    struct fuse_fs *fs = mnt->priv;
    struct fuse_statfs_out out;
    struct fuse_args args = {0};
    int rc = fuse_permission(fs);

    if (rc != 0) {
        return rc;
    }
    args.out = &out;
    args.min = sizeof(out);
    args.max = sizeof(out);
    rc = fuse_call(fs->conn, FUSE_STATFS, FUSE_ROOT, &args);
    if (rc < 0) {
        return rc;
    }
    st->magic = FUSE_SUPER_MAGIC;
    st->bsize = out.frsize ? out.frsize : out.bsize;
    st->blocks = out.blocks;
    st->bfree = out.bfree;
    st->reserved = out.bavail < out.bfree ? out.bfree - out.bavail : 0;
    st->files = out.files;
    st->ffree = out.ffree;
    st->namelen = out.namelen;
    return 0;
}

/** Write back the pages of the writeback cache, whose failures go to fsync
 * and close and do not stop an unmount, then ask a daemon with SYNCFS for
 * the volume's write-through barrier, on a transport that asks for it.
 * /dev/fuse does not, as on Linux, where only virtiofs sets `sync_fs`:
 * sync(2) of every user would otherwise wait for any user's daemon, so
 * sync(2) leaves a `fuse` mount out and syncfs(2) of one of its files comes
 * here (`nodev_sync`). Other writes reach the daemon before they return. */
static int fuse_sync(struct vfs_mount *mnt)
{
    struct fuse_fs *fs = mnt->priv;
    uint64_t in = 0;
    struct fuse_args args = {0};
    int rc;

    (void)fuse_writeback_all(fs);
    if (!fs->sync_fs || fuse_conn_minor(fs->conn) < 34) {
        return 0;
    }
    args.in = &in;
    args.len = sizeof(in);
    rc = fuse_call(fs->conn, FUSE_SYNCFS, FUSE_ROOT, &args);
    if (rc == -ENOSYS) {
        fs->sync_fs = 0;
        rc = 0;
    }
    return rc;
}

/** Judge one option given through fsconfig(2), as the mount would judge it
 * in its data string: 0 or -EINVAL. */
static int fuse_option(const char *key, const char *value)
{
    char text[64];
    struct fuse_options o;
    uint32_t n = (uint32_t)k_strlen(key);

    k_memset(&o, 0, sizeof(o));
    if (n + (value ? k_strlen(value) + 1 : 0) >= sizeof(text)) {
        return -EINVAL;
    }
    k_memcpy(text, key, n);
    if (value) {
        text[n++] = '=';
        k_memcpy(text + n, value, k_strlen(value));
        n += (uint32_t)k_strlen(value);
    }
    text[n] = '\0';
    return mount_option(&o, text, text + n);
}

static struct vfs_ops fuse_ops;
static const struct vfs_type fuse_type = {"fuse", fuse_mount,     &fuse_ops,  0, 1, 0, 0, 0, 0,
                                          0,      VFS_DIRECT_ANY, fuse_option};
static const struct vfs_type fuseblk_type = {
    "fuseblk", fuse_mount, &fuse_ops, 0, 0, 0, 0, 0, 0, 0, VFS_DIRECT_ANY, fuse_option};

const struct vfs_ops *fuse_mount_ops(void)
{
    return &fuse_ops;
}

int fuse_mount_is(const struct vfs_mount *base)
{
    return base->type == &fuse_type || base->type == &fuseblk_type;
}

int fuse_mount_register(void)
{
    int rc;

    fuse_ops.lookup = fuse_lookup;
    fuse_ops.hold = fuse_hold;
    fuse_ops.put = fuse_put;
    fuse_ops.getattr = fuse_getattr;
    fuse_ops.setattr = fuse_setattr;
    fuse_ops.open = fuse_open;
    fuse_ops.release = fuse_release;
    fuse_ops.read = fuse_read;
    fuse_ops.write = fuse_write;
    fuse_ops.truncate = fuse_truncate;
    fuse_ops.open_cut = fuse_open_cut;
    fuse_ops.fsync = fuse_fsync;
    fuse_ops.readdir = fuse_readdir;
    fuse_ops.create = fuse_create;
    fuse_ops.unlink = fuse_unlink;
    fuse_ops.mkdir = fuse_mkdir;
    fuse_ops.rmdir = fuse_rmdir;
    fuse_ops.rename = fuse_rename;
    fuse_ops.link = fuse_link;
    fuse_ops.readlink = fuse_readlink;
    fuse_ops.statfs = fuse_statfs;
    fuse_ops.sync = fuse_sync;
    fuse_ops.unmount = fuse_unmount;
    fuse_ops.path = fuse_path;
    fuse_ops.symlink = fuse_symlink;
    fuse_ops.mknod = fuse_mknod;
    fuse_ops.fdatasync = fuse_fdatasync;
    fuse_ops.handle_node = fuse_handle_node;
    fuse_ops.rename_flags = fuse_rename_flags;
    fuse_ops.flush = fuse_flush;
    fuse_ops.map = fuse_map;
    fuse_ops.umount_begin = fuse_umount_begin;
    fuse_ops.fallocate = fuse_fallocate;
    fuse_ops.create_open = fuse_create_open;
    fuse_ops.xattr = fuse_xattr;
    fuse_ops.check_acl = fuse_check_acl;
    fuse_cache_register();
    rc = vfs_register_type(&fuse_type);
    return rc ? rc : vfs_register_type(&fuseblk_type);
}
