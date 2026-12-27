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
        return cred_ids_all(p->cred, fs->uid, fs->gid) && current_fsuid() == fs->uid &&
                       current_fsgid() == fs->gid
                   ? 0
                   : -EACCES;
    }
    owner = fuse_conn_userns(fs->conn);
    if (!owner || !owner->level) {
        return 0;
    }
    for (ns = p->cred->userns; ns; ns = ns->parent) {
        if (ns == owner) {
            return 0;
        }
    }
    return -EACCES;
}

/** The judgement of access to a file of a mount without
 * default_permissions, as Linux's `fuse_permission` makes it: whoever may use
 * the mount passes (`fuse_node_permission`), since each request that follows
 * has the daemon judge the caller, and where none need follow, with
 * VFS_MAY_ACCESS in `want`, the daemon is asked now (`fuse_ask_access`). A
 * daemon that took FUSE_POSIX_ACL has the kernel judge
 * (`fuse_may_access`), as Linux's `process_init_reply` turns
 * default_permissions on for it, so that the answer to INIT is waited for
 * first. An execute bit is still needed to run a regular file, which the VFS
 * asks for. */
static int daemon_judges(struct vfs_mount *mnt, void *node, int want, int use_real)
{
    const struct fuse_fs *fs = mnt->priv;
    struct fuse_node *n = node ? node : mnt->root;
    int rc = fuse_node_permission(n);

    if (rc != 0 || (fuse_conn_minor(fs->conn) && !(want & VFS_MAY_ACCESS) &&
                    !(fuse_conn_flags(fs->conn, 0) & FUSE_POSIX_ACL))) {
        return rc;
    }
    fuse_conn_enter(fs->conn);
    rc = fuse_conn_ready(fs->conn);
    if (rc == 0 && (fuse_conn_flags(fs->conn, 0) & FUSE_POSIX_ACL)) {
        rc = fuse_may_access(mnt, node, want & ~VFS_MAY_ACCESS, use_real);
    } else if (rc == 0 && (want & VFS_MAY_ACCESS)) {
        rc = fuse_ask_access(n, want, use_real);
    }
    fuse_conn_leave(fs->conn);
    return rc;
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
    if (current_proc->cred->ruid &&
        (uid != current_proc->cred->ruid || gid != current_proc->cred->rgid)) {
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

/** Give the namespace lock of `mnt`, a mount being made, whose lock nobody has
 * taken, a class of its own for the lock checker. A write through passthrough
 * holds it while it takes the locks of the backing file, which on some types
 * are a file's write lock and then their mount's namespace lock. */
static void mount_lock_class(struct vfs_mount *mnt)
{
#ifdef RACH2_LOCKDEP
    static struct lockdep_key key;

    lockdep_init_map(&mnt->ns.dep, "fuse mount", &key);
#endif
    (void)mnt;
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
    mount_lock_class(mnt);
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
    fs->destroy = dev != NULL;
    if (!rc && (!(mnt->root = fuse_root(fs, o.rootmode)) ||
                (fs->destroy && !(fs->destroying = fuse_request_ahead(0))))) {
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
        fuse_request_drop(fs->destroying);
        fuse_conn_put(fs->conn);
        kfree(fs);
        return rc;
    }
    if (fs->uid) {
        mnt->flags |= VFS_MS_NODEV | VFS_MS_NOSUID;
    }
    fs->max_read = o.max_read && o.max_read < FUSE_IO_MAX ? o.max_read : FUSE_IO_MAX;
    mnt->priv = fs;
    mnt->show_options = show_options;
    mnt->nodev_sync = VFS_NODEV_SYNCFS;
    mnt->names_after_call = VFS_NAMES_SERVED;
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
    mount_lock_class(mnt);
    fs->mnt = mnt;
    fs->conn = fc;
    fs->default_permissions = 1;
    fs->allow_other = 1;
    fs->sync_fs = 1;
    fs->destroy = 1;
    fs->max_read = FUSE_IO_MAX;
    fs->destroying = fuse_request_ahead(0);
    mnt->root = fs->destroying ? fuse_root(fs, 0) : NULL;
    if (!mnt->root) {
        fuse_request_drop(fs->destroying);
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
        fuse_request_drop(fs->destroying);
        fuse_conn_put(fc);
        kfree(fs);
        return rc;
    }
    mnt->priv = fs;
    mnt->nodev_sync = VFS_NODEV_SYNC;
    mnt->names_after_call = VFS_NAMES_SERVED;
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

/** Free the record of a mount at `head`, once no walk can read it. */
static void fs_free(struct rcu_head *head)
{
    kfree(head);
}

/**
 * End the mounted use of the connection, after the VFS has put its root. The
 * names kept go first, which returns the daemon its lookup references with
 * FORGET, and the connection's notifications stop reaching the mount. A
 * fuseblk mount then sends DESTROY and waits for its answer, as Linux's
 * `fuse_send_destroy` does, so that a daemon such as ntfs-3g has written
 * its volume back before the unmount returns. Only SIGKILL ends that wait. The
 * request is the one the mount had made, so that none of this asks for memory.
 * The nodes kept for their failures go with the names, and again after the
 * connection's end, which ends each RELEASE still out and with it perhaps the
 * last hold of another such node (`fuse_put`).
 * A walk without locks may still be at a node of the mount, whose connection
 * it asks about ACLs (`fuse_check_acl`), so the mount's record goes after a
 * grace period, as the nodes and the connection's do.
 */
static void fuse_unmount(struct vfs_mount *mnt)
{
    struct fuse_fs *fs = mnt->priv;
    struct fuse_args args = {0};
    struct fuse_request *r;

    fuse_conn_set_notify(fs->conn, NULL, NULL);
    fuse_conn_enter(fs->conn);
    fuse_names_drop(fs);
    fuse_kept_drop(fs);
    fuse_conn_leave(fs->conn);
    args.wait = FUSE_WAIT_KILL;
    args.ahead = fs->destroying;
    if (fs->destroy && fuse_conn_minor(fs->conn) != 0 &&
        fuse_submit(fs->conn, FUSE_DESTROY, 0, &args, &r) == 0) {
        (void)fuse_finish(fs->conn, r, &args);
    } else {
        fuse_request_drop(fs->destroying);
    }
    fuse_conn_abort(fs->conn);
    fuse_conn_enter(fs->conn);
    fuse_kept_drop(fs);
    fuse_conn_leave(fs->conn);
    fuse_control_remove(fs->ctl);
    fuse_conn_put(fs->conn);
    call_rcu(&fs->rcu, fs_free);
}

/** Obtain file-system statistics without exposing fields past the reply. */
int fuse_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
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
int fuse_sync(struct vfs_mount *mnt)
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

/* The types' calls run under the connection's own lock (ops.c). The names are
 * the daemon's, which the cache of cache.c keeps for as long as it says, so the
 * VFS keeps none and asks for each. A change of names takes the mount's
 * namespace lock, and a write no lock of the VFS. What all mounts share is the
 * list of control.c, which has a lock of its own. */
static struct vfs_ops fuse_ops;
static const struct vfs_type fuse_type = {
    "fuse", fuse_mount, &fuse_ops, 1, VFS_NAMES_ASKED, 0, 0, VFS_DIRECT_ANY, fuse_option, 1};
static const struct vfs_type fuseblk_type = {
    "fuseblk", fuse_mount, &fuse_ops, 0, VFS_NAMES_ASKED, 0, 0, VFS_DIRECT_ANY, fuse_option, 1};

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

    fuse_ops_fill(&fuse_ops);
    fuse_ops.unmount = fuse_unmount;
    fuse_ops.umount_begin = fuse_umount_begin;
    fuse_cache_register();
    rc = vfs_register_type(&fuse_type);
    return rc ? rc : vfs_register_type(&fuseblk_type);
}
