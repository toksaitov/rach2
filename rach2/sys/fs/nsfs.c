/* nsfs.c: the file system whose files are namespaces, which a bind of
 * /proc/PID/ns/KIND shows and keeps (nsfs.h). */

#include "nsfs.h"
#include "../lib/kerrno.h"
#include "../lib/kint.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../proc/mutex.h"
#include "../proc/ns.h"
#include "../proc/process.h"
#include "procfs.h"
#include "synthfs.h"
#include "vfs.h"

/* A regular file's type bits of a mode, Linux's. */
#define NSFS_IFREG 0100000u

/* The kernel's one mount of nsfs, which a bind of a namespace shows; made at
 * the first bind, under `nsfs_making`, and never unmounted. Its own root is no
 * namespace. */
static struct vfs_mount *nsfs_kernel;
static struct mutex nsfs_making = {0,
                                   -1,
                                   0,
                                   {0}
#ifdef RACH2_LOCKDEP
                                   ,
                                   LOCKDEP_MAP_STATIC("nsfs_making")
#endif
};

/** A node is the namespace itself, and a hold on it is a reference. */
static void nsfs_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    if (node) {
        ns_get(node);
    }
}

/** The `hold_unless_gone` of nsfs: a namespace whose last reference went is no
 * one's to take. The kernel's mount has a root that is no namespace, NULL. */
static int nsfs_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    struct ns_common *c = node;

    (void)mnt;
    return !c || ref_get_live(&c->refs);
}

/** The last put of a namespace's node frees the namespace, when nothing
 * else holds it (`ns_put`), a grace period later. */
static void nsfs_put(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    ns_put(node);
}

/** The `put_unless_last` of nsfs: the end of a namespace may sleep, so its last
 * reference is left to `nsfs_put`. */
static int nsfs_put_unless_last(struct vfs_mount *mnt, void *node)
{
    struct ns_common *c = node;

    (void)mnt;
    return !c || ref_put_unless_last(&c->refs);
}

/** The `walk_attrs` of nsfs: what `nsfs_getattr` gives of them, which never
 * changes. */
static void nsfs_walk_attrs(void *node, struct vfs_stat *st)
{
    (void)node;
    st->mode = NSFS_IFREG | 0444u;
    st->uid = 0;
    st->gid = 0;
    st->flags = 0;
    st->flags_known = 0;
}

/** A namespace's file is a regular file of mode 0444, numbered by the
 * namespace's inode number, as Linux's nsfs gives it; stat(2) gives its
 * device as NSFS_DEV, the mount's `source_dev`. */
static int nsfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    const struct ns_common *c = node;

    (void)mnt;
    if (!c) {
        return -ENOENT;
    }
    k_memset(st, 0, sizeof(*st));
    st->mode = NSFS_IFREG | 0444u;
    st->nlink = 1;
    st->ino = c->inum;
    return 0;
}

/** A namespace's file has no names below it, under a walk's read section
 * either (`lookup_rcu`). */
static int nsfs_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    (void)mnt;
    (void)dir;
    (void)name;
    (void)node;
    return -ENOTDIR;
}

/** An open of a namespace's file takes a descriptor of its own
 * (`open_special` in syscall_fs.c, `nsfs_open`); what reaches the type
 * instead, such as truncate(2), is refused, as Linux's nsfs has no
 * operation for it. */
static int nsfs_open_node(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    (void)mnt;
    (void)node;
    (void)flags;
    (void)handle;
    return -EINVAL;
}

/** statfs(2) of a namespace's file: NSFS_MAGIC and nothing counted. */
static int nsfs_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    (void)mnt;
    st->magic = NSFS_MAGIC;
    st->bsize = 4096;
    st->namelen = 255;
    return 0;
}

/** No mount(2) makes nsfs: the type is not registered, and its one mount
 * is the kernel's. */
static int nsfs_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                      const char *options)
{
    (void)mnt;
    (void)dev;
    (void)flags;
    (void)options;
    return -EINVAL;
}

static const struct vfs_ops nsfs_ops = {
    nsfs_lookup,
    0, /* lookup_rest */
    nsfs_hold,
    nsfs_put,
    nsfs_getattr,
    0, /* setattr */
    nsfs_open_node,
    0, /* release */
    0, /* read */
    0, /* write */
    0, /* truncate */
    0, /* fsync */
    0, /* readdir */
    0, /* iterate */
    0, /* create */
    0, /* unlink */
    0, /* mkdir */
    0, /* rmdir */
    0, /* rename */
    0, /* link */
    0, /* readlink */
    nsfs_statfs,
    0, /* sync */
    0, /* prepare_unmount */
    0, /* abort_unmount */
    0, /* unmount */
    0, /* path: a namespace's file has no directory */
    0, /* symlink */
    0, /* mknod */
    0, /* pin: a hold keeps a node */
    0, /* unpin */
    0, /* remount */
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    0, /* xattr */
    0, /* cachestat */
    nsfs_put_unless_last,
    0, /* readlink_cached */
    0, /* read_frames */
    0, /* handle_node */
    0, /* writeback */
    0, /* lock_write */
    0, /* unlock_write */
    0, /* rename_flags */
    0, /* tmpfile */
    0, /* uncache */
    0, /* phase */
    0, /* data_at */
    0, /* check_acl */
    nsfs_walk_attrs,
    0,           /* unlink_absent */
    0,           /* flush */
    0,           /* map */
    0,           /* umount_begin */
    0,           /* open_cut */
    0,           /* create_open */
    0,           /* bmap */
    0,           /* node_lock */
    nsfs_lookup, /* lookup_rcu */
    nsfs_hold_unless_gone,
    0, /* dir_removed */
    0, /* lookup_name */
    0, /* give */
    0, /* removal_takes */
    0, /* append */
    0, /* seek_extent */
    0, /* write_data */
    0, /* known_ino */
    0, /* write_range */
    0, /* data_error */
    0, /* by_number */
};

const struct vfs_type vfs_nsfs_type = {"nsfs", nsfs_mount, &nsfs_ops,       1, 0,
                                       0,      0,          VFS_DIRECT_NONE, 0, 0};

int nsfs_is_kernel(const struct vfs_mount *m)
{
    return m && m == rcu_dereference(struct vfs_mount, nsfs_kernel);
}

/** The kernel's mount of nsfs, made if there is none yet; NULL when there is no
 * room for it. May sleep. */
static struct vfs_mount *nsfs_kernel_get(void)
{
    struct vfs_mount *m = rcu_dereference(struct vfs_mount, nsfs_kernel);

    if (m) {
        return m;
    }
    mutex_lock(&nsfs_making);
    m = nsfs_kernel;
    if (!m) {
        m = vfs_kernel_mount(&vfs_nsfs_type, NULL, 0);
        if (m) {
            m->source_dev = NSFS_DEV;
            rcu_assign_pointer(nsfs_kernel, m);
        }
    }
    mutex_unlock(&nsfs_making);
    return m;
}

struct ns_common *nsfs_node_ns(void *node)
{
    return node;
}

int nsfs_source(struct vfs_ref *ref)
{
    const struct vpath *vp;
    struct ns_common *c = NULL;
    struct vfs_mount *kernel = NULL;
    int rc;

    if (ref->mnt->type != &vfs_procfs_type) {
        return 0;
    }
    vp = vfs_synth_vpath(ref->mnt, ref->node);
    if (!vp || vp->kind != VNODE_PROC_NS_LINK) {
        return 0;
    }
    rc = procfs_resolve_id(vp);
    rc = rc < 0 ? -ENOENT : procfs_ns_hold(rc, vp->procfd, 0, &c);
    if (rc == 0 && c->kind == NS_MNT && c->inum <= proc_mntns(current_proc)->c.inum) {
        ns_put(c);
        rc = -EINVAL;
    }
    if (rc == 0 && (kernel = nsfs_kernel_get()) == NULL) {
        ns_put(c);
        rc = -ENOMEM;
    }
    vfs_ref_release(ref);
    if (rc != 0) {
        ref->mnt = NULL;
        ref->node = NULL;
        return rc;
    }
    ref->mnt = kernel;
    ref->node = c;
    (void)vfs_enter(kernel);
    return 1;
}
