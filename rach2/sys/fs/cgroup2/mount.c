/* The single cgroup hierarchy as a mountable virtual file system. */

#include "cgroup2.h"

#include "../fd.h"
#include "../sysfs.h"
#include "../synthfs.h"
#include "../vfs.h"
#include "../krffs.h"
#include "../../io/inotify.h"
#include "../../klog.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/rcu.h"
#include "../../lib/refcount.h"
#include "../../lib/spinlock.h"
#include "../../mm/kheap.h"
#include "../../panic.h"
#include "../../proc/process.h"
#include "../../syscall_internal.h"

#define S_IFDIR 0040000u
#define S_IFREG 0100000u
#define S_IFMT  0170000u

#define CGROUP2_MAGIC      0x63677270u
#define CGROUP2_RECORD_MAX 4096u

static const struct {
    const char *name;
    unsigned int mode;
    int nonroot;
} control_files[CG2_CONTROLLER_FILE] = {{NULL, 0, 0},
                                        {"cgroup.procs", 0644, 0},
                                        {"cgroup.threads", 0644, 0},
                                        {"cgroup.controllers", 0444, 0},
                                        {"cgroup.subtree_control", 0644, 0},
                                        {"cgroup.type", 0444, 1},
                                        {"cgroup.events", 0444, 1},
                                        {"cgroup.kill", 0200, 1},
                                        {"cgroup.stat", 0444, 0},
                                        {"cpu.stat", 0444, 0},
                                        {"io.pressure", 0444, 0},
                                        {"memory.pressure", 0444, 0},
                                        {"cpu.pressure", 0444, 0}};

static struct vfs_ops cg2_ops;
static int nsdelegate;

/* Held to change a node's mode and owners, which several mounts reach, and the
 * changes so far, twice, odd while one is under way, for a reader without the
 * lock (`cgroup2_attrs`), as Linux's kernfs keeps an inode's under
 * `kernfs_iattr_rwsem`. */
static struct spinlock attr_lock = SPINLOCK_INIT_NAMED("cgroup2_attrs");
static volatile uint32_t attr_moves;

/** Return the controller file at index i, or NULL beyond the file table. */
static const struct cgroup_file *controller_file(unsigned int i,
                                                 const struct cgroup_controller **owner)
{
    const struct cgroup_controller *c;
    unsigned int at;

    for (at = 0; (c = cgroup_controller_at(at)) != NULL; at++) {
        if (i < c->file_count) {
            *owner = c;
            return &c->files[i];
        }
        i -= c->file_count;
    }
    return NULL;
}

/** Allocate the group's fixed set of inodes once, including hidden files. No
 * reader finds the group yet. */
static int make_nodes(struct cgroup *group, uint32_t mode, uint32_t uid, uint32_t gid)
{
    const struct cgroup_controller *c;
    unsigned int at, n = CG2_CONTROLLER_FILE;

    for (at = 0; (c = cgroup_controller_at(at)) != NULL; at++) {
        n += c->file_count;
    }
    group->nodes = kzalloc(n * sizeof(*group->nodes));
    if (!group->nodes) {
        return -ENOMEM;
    }
    for (at = 0; at < n; at++) {
        struct cgroup_node *node = &group->nodes[at];

        node->group = group;
        node->file = at;
        node->uid = uid;
        node->gid = gid;
        if (at < CG2_CONTROLLER_FILE) {
            node->mode = at == CG2_DIR ? S_IFDIR | mode : S_IFREG | control_files[at].mode;
        } else {
            const struct cgroup_file *file = controller_file(at - CG2_CONTROLLER_FILE, &c);

            node->mode = S_IFREG | file->mode;
        }
    }
    return 0;
}

/** Return the visible name of a file, or NULL for a hidden file. */
static const char *file_name(const struct cgroup *group, unsigned int file)
{
    const struct cgroup_controller *c;
    const struct cgroup_file *f;

    if (file < CG2_CONTROLLER_FILE) {
        return control_files[file].nonroot && !group->parent ? NULL : control_files[file].name;
    }
    f = controller_file(file - CG2_CONTROLLER_FILE, &c);
    return f && cgroup_enabled(group, c) ? f->name : NULL;
}

/** Return the number of the group's directory or file inode. */
static uint64_t node_ino(const struct cgroup *group, unsigned int file)
{
    return (group->ino << 16) | file;
}

/** Find a child group with this name, in a read section of RCU, which then
 * keeps it, or under `cgroup_mutex`. */
static struct cgroup *find_child(const struct cgroup *group, const char *name)
{
    struct cgroup *child;
    size_t len = k_strlen(name);
    uint32_t seq;

    do {
        seq = cgroup_names_begin();
        child = rcu_dereference(struct cgroup, group->children);
        while (child && !cgroup_name_eq(child->name, name, len)) {
            child = rcu_dereference(struct cgroup, child->next);
        }
    } while (cgroup_names_retry(seq));
    return child;
}

/** Find a visible control file with this name. Return its index or 0. */
static unsigned int find_file(const struct cgroup *group, const char *name)
{
    const struct cgroup_controller *c;
    unsigned int i = 1;
    size_t len = k_strlen(name);

    for (; i < CG2_CONTROLLER_FILE || controller_file(i - CG2_CONTROLLER_FILE, &c); i++) {
        const char *s = file_name(group, i);

        if (s && cgroup_name_eq(s, name, len)) {
            return i;
        }
    }
    return 0;
}

/** The `lookup_rcu` of cgroup2: a file or a child of the group whose directory
 * is `dir`, found with no lock. */
static int cg2_lookup_rcu(struct vfs_mount *mnt, void *dir, const char *name, void **out)
{
    const struct cgroup_node *node = dir;
    struct cgroup *group = node->group;
    unsigned int file;

    (void)mnt;
    if (node->file) {
        return -ENOTDIR;
    }
    if (group->removed) {
        return -ENOENT;
    }
    file = find_file(group, name);
    if (!file) {
        group = find_child(group, name);
        if (!group) {
            return -ENOENT;
        }
    }
    *out = &group->nodes[file];
    return 0;
}

/** The `hold_unless_gone` of cgroup2: a group whose last reference went is
 * freed a grace period later. */
static int cg2_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    struct cgroup *group = ((struct cgroup_node *)node)->group;

    (void)mnt;
    return group == cgroup_root() || ref_get_live(&group->refs);
}

/** Find one component, returning a held inode. */
static int cg2_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **out)
{
    struct cgroup_node *node = dir ? dir : mnt->root;
    struct cgroup *group = node->group;
    int rc;

    if (node->file) {
        return -ENOTDIR;
    }
    if (group->removed) {
        return -ENOENT;
    }
    if (cgroup_name_eq(".", name, k_strlen(name))) {
        *out = group->nodes;
    } else if (cgroup_name_eq("..", name, k_strlen(name))) {
        if (group != ((struct cgroup_node *)mnt->root)->group) {
            group = group->parent;
        }
        *out = group->nodes;
    } else {
        rcu_read_lock();
        rc = cg2_lookup_rcu(mnt, node, name, out);
        if (rc == 0 && !cg2_hold_unless_gone(mnt, *out)) {
            rc = -ENOENT;
        }
        rcu_read_unlock();
        return rc;
    }
    cgroup_get(group);
    return 0;
}

/** Retain a cgroup inode through its group. */
static void cg2_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    cgroup_get(((struct cgroup_node *)node)->group);
}

/** Release a cgroup inode's group. */
static void cg2_put(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    cgroup_put(((struct cgroup_node *)node)->group);
}

/** The `put_unless_last` of cgroup2: the last reference leaves the group to
 * the hierarchy's thread, so any may go in any context. */
static int cg2_put_unless_last(struct vfs_mount *mnt, void *node)
{
    cg2_put(mnt, node);
    return 1;
}

/** The `walk_attrs` of cgroup2: a change of the mode or of an owner beside it
 * is met before or after, each by itself, as Linux's permission check reads
 * an inode's. */
static void cg2_walk_attrs(void *vnode, struct vfs_stat *st)
{
    const struct cgroup_node *node = vnode;

    st->mode = node->mode;
    st->uid = node->uid;
    st->gid = node->gid;
    st->flags = 0;
    st->flags_known = 0;
}

void cgroup2_attrs(const struct cgroup_node *node, struct vfs_stat *st)
{
    const volatile struct cgroup_node *now = node;
    uint32_t moves;

    k_memset(st, 0, sizeof(*st));
    st->ino = node_ino(node->group, node->file);
    for (;;) {
        moves = attr_moves;
        k_barrier();
        st->mode = now->mode;
        st->uid = now->uid;
        st->gid = now->gid;
        k_barrier();
        if (!(moves & 1u) && attr_moves == moves) {
            break;
        }
        arch_relax();
    }
    if (!node->group->removed) {
        st->nlink = node->file ? 1 : 2 + node->group->subdirs;
    }
}

/** Get attributes of a directory or control file. */
static int cg2_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    (void)mnt;
    cgroup2_attrs(node, st);
    return 0;
}

/** Change a node's ownership or permissions after the VFS checks them. */
static int cg2_setattr(struct vfs_mount *mnt, void *vnode, int what, const struct vfs_stat *st)
{
    struct cgroup_node *node = vnode;
    uint32_t flags;

    (void)mnt;
    if (node->group->removed) {
        return -ENOENT;
    }
    if ((what & VFS_SET_FLAGS) || ((what & VFS_SET_SIZE) && st->size != 0)) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&attr_lock);
    attr_moves++;
    k_barrier();
    if (what & VFS_SET_MODE) {
        node->mode = (node->mode & S_IFMT) | (st->mode & 07777u);
    }
    if (what & VFS_SET_UID) {
        node->uid = st->uid;
    }
    if (what & VFS_SET_GID) {
        node->gid = st->gid;
    }
    k_barrier();
    attr_moves++;
    spin_unlock_irqrestore(&attr_lock, flags);
    return 0;
}

/** Accept the zero-length truncate that shells use when opening controls. */
static int cg2_truncate(struct vfs_mount *mnt, void *node, uint64_t length, int times)
{
    (void)mnt;
    (void)node;
    (void)times;
    return length == 0 ? 0 : -EINVAL;
}

/** Reject mappings of controls, whose bytes are generated on each read. */
static int cg2_map(struct vfs_mount *mnt, void *node, int shared, uint32_t prot)
{
    (void)mnt;
    (void)node;
    (void)shared;
    (void)prot;
    return -ENODEV;
}

/** Read a control file, using the registered controller for its files. */
static int32_t cg2_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                        uint64_t offset)
{
    struct cgroup_node *node = handle;
    const struct cgroup_controller *c;
    const struct cgroup_file *f;

    (void)mnt;
    if (node->file == CG2_DIR) {
        return -EISDIR;
    }
    if (node->group->removed || !file_name(node->group, node->file)) {
        return -ENODEV;
    }
    if (node->file < CG2_CONTROLLER_FILE) {
        return cgroup2_read_control(node, buf, count, offset);
    }
    f = controller_file(node->file - CG2_CONTROLLER_FILE, &c);
    return f && f->read ? f->read(node->group, cgroup_state(node->group, c), buf, count, offset)
                        : -EINVAL;
}

/** Apply a control write after copying and validating the complete record. */
static int32_t cg2_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                         uint64_t offset)
{
    struct cgroup_node *node = handle;
    const struct cgroup_file *f;
    const struct cgroup_controller *c;
    char *copy;
    int32_t rc;

    (void)offset;
    if (node->file == CG2_DIR) {
        return -EISDIR;
    }
    if (node->group->removed || !file_name(node->group, node->file)) {
        return -ENODEV;
    }
    if (count >= CGROUP2_RECORD_MAX) {
        return -E2BIG;
    }
    if (cgroup2_nsdelegate() && cgroup_private_root(current_proc) == node->group &&
        node->file != CG2_PROCS && node->file != CG2_THREADS && node->file != CG2_SUBTREE) {
        return -EPERM;
    }
    copy = kmalloc(count + 1);
    if (!copy) {
        return -ENOMEM;
    }
    k_memcpy(copy, buf, count);
    copy[count] = 0;
    if (k_strlen(copy) != count) {
        rc = -EINVAL;
    } else if (node->file < CG2_CONTROLLER_FILE) {
        rc = cgroup2_write_control(mnt, node, copy, count);
    } else {
        f = controller_file(node->file - CG2_CONTROLLER_FILE, &c);
        rc = f && f->write ? f->write(node->group, cgroup_state(node->group, c), copy, count)
                           : -EINVAL;
    }
    kfree(copy);
    return rc;
}

/** Copy the name of a group whole into `out`, beside a rename. */
static void name_copy(const struct cgroup *group, char *out)
{
    uint32_t seq;

    do {
        seq = cgroup_names_begin();
        k_strncpy(out, group->name, CGROUP_NAME_MAX);
        out[CGROUP_NAME_MAX] = 0;
    } while (cgroup_names_retry(seq));
}

/** `cg2_readdir` in a read section of RCU, which keeps the children. */
static int readdir_next(const struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                        struct vfs_dirent *ent)
{
    struct cgroup *group = ((struct cgroup_node *)handle)->group;
    struct cgroup *base = ((struct cgroup_node *)mnt->root)->group;
    const struct cgroup_controller *c;
    const char *name = NULL;
    unsigned int i = 1;
    uint32_t at = *cursor;

    if (group->removed) {
        return -ENOENT;
    }
    if (at < 2) {
        name = at ? ".." : ".";
        if (at && group != base) {
            group = group->parent;
        }
        i = CG2_DIR;
    } else {
        for (; i < CG2_CONTROLLER_FILE || controller_file(i - CG2_CONTROLLER_FILE, &c); i++) {
            name = file_name(group, i);
            if (name && at-- == 2) {
                break;
            }
        }
        if (i >= CG2_CONTROLLER_FILE && !controller_file(i - CG2_CONTROLLER_FILE, &c)) {
            group = rcu_dereference(struct cgroup, group->children);
            while (group && at-- > 2) {
                group = rcu_dereference(struct cgroup, group->next);
            }
            if (!group) {
                return 0;
            }
            name = NULL;
            i = CG2_DIR;
        }
    }
    if (name) {
        k_memcpy(ent->name, name, k_strlen(name) + 1);
    } else {
        name_copy(group, ent->name);
    }
    ent->ino = node_ino(group, i);
    ent->is_dir = i == CG2_DIR;
    ent->type = ent->is_dir ? VFS_DT_DIR : VFS_DT_REG;
    (*cursor)++;
    return 1;
}

/** Find the next visible file or child for the directory cursor. */
static int cg2_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                       struct vfs_dirent *ent)
{
    int rc;

    rcu_read_lock();
    rc = readdir_next(mnt, handle, cursor, ent);
    rcu_read_unlock();
    return rc;
}

/** Add a child cgroup with the caller's file-system ownership. */
static int cg2_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct cgroup *parent = ((struct cgroup_node *)(dir ? dir : mnt->root))->group;
    struct cgroup *child;
    int rc = -EEXIST;

    cgroup_lock();
    if (!find_file(parent, name) && !find_child(parent, name)) {
        rc = cgroup_create(parent, name, &child);
        if (!rc) {
            rc = make_nodes(child, mode & 07777u, current_fsuid(), current_fsgid());
            if (rc) {
                cgroup_discard(child);
            } else {
                cgroup_link(child);
            }
        }
    }
    cgroup_unlock();
    return rc;
}

/** Remove an empty named child and retire its control files. The watches of the
 * directory and of the files stay, and hear of what is done through a
 * description open on them, as on Linux, whose kernfs tells no watch that a
 * node was removed (`kernfs_iop_rmdir`, fs/kernfs/dir.c of 6.18): no later
 * group takes the numbers they are kept by. */
static int cg2_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct cgroup *parent = ((struct cgroup_node *)(dir ? dir : mnt->root))->group;
    struct cgroup *child;
    int rc;

    cgroup_lock();
    child = find_child(parent, name);
    if (!child) {
        rc = find_file(parent, name) ? -ENOTDIR : -ENOENT;
        cgroup_unlock();
        return rc;
    }
    rc = cgroup_remove(child);
    cgroup_unlock();
    return rc;
}

/** `cg2_rename` within the directory of `parent`, under `cgroup_mutex`. */
static int rename_child(struct cgroup *parent, const char *oldname, const char *newname)
{
    struct cgroup *child = find_child(parent, oldname);

    if (!child) {
        return -EPERM;
    }
    if (find_file(parent, newname) || find_child(parent, newname)) {
        return -EEXIST;
    }
    cgroup_rename(child, newname);
    return 0;
}

/** Rename a group within its parent. Moving the hierarchy is prohibited. */
static int cg2_rename(struct vfs_mount *mnt, void *olddir, const char *oldname, void *newdir,
                      const char *newname)
{
    struct cgroup *parent = ((struct cgroup_node *)(olddir ? olddir : mnt->root))->group;
    int rc;

    if ((olddir ? olddir : mnt->root) != (newdir ? newdir : mnt->root)) {
        return -EXDEV;
    }
    cgroup_lock();
    rc = rename_child(parent, oldname, newname);
    cgroup_unlock();
    return rc;
}

/** Return the cgroup path relative to the mount root. */
static int cg2_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct cgroup *group = ((struct cgroup_node *)node)->group;
    uint32_t flags;
    int rc = -ENOENT;

    if (!group->removed) {
        flags = css_set_lock_take();
        rc = cgroup_path(group, ((struct cgroup_node *)mnt->root)->group, buf, cap);
        css_set_lock_give(flags);
    }
    return rc;
}

/** Report Linux's cgroup2 magic and its directory name limit. */
static int cg2_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    st->magic = CGROUP2_MAGIC;
    st->bsize = 4096;
    st->namelen = CGROUP_NAME_MAX;
    return 0;
}

/** Parse the supported mount option before publishing any change. */
static int cg2_options(const char *options)
{
    if (!options || !options[0]) {
        return 0;
    }
    return cgroup_name_eq("nsdelegate", options, k_strlen(options)) ? 1 : -EINVAL;
}

/** Mount the unified hierarchy, starting at the caller's namespace root. */
static int cg2_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                     const char *options)
{
    struct cgroup *group = cgroup_ns_root(current_proc);
    int opt = cg2_options(options);
    int rc = 0;

    (void)dev;
    (void)flags;
    if (opt < 0 || group->removed) {
        return opt < 0 ? opt : -ENOENT;
    }
    cgroup_lock();
    if (!group->nodes) {
        rc = make_nodes(group, 0755, 0, 0);
    }
    cgroup_unlock();
    if (rc) {
        return rc;
    }
    if (opt && !cgroup_private_root(current_proc)) {
        nsdelegate = 1;
    }
    /* The root's hold, which the unmount gives back through `put`. */
    cgroup_get(group);
    mnt->root = group->nodes;
    return 0;
}

/** Change namespace delegation only from the initial namespace. */
static int cg2_remount(struct vfs_mount *mnt, uint32_t flags, const char *options)
{
    int opt = cg2_options(options);

    (void)mnt;
    (void)flags;
    if (opt < 0) {
        return opt;
    }
    if (!cgroup_private_root(current_proc)) {
        nsdelegate = opt;
    }
    return 0;
}

int cgroup2_nsdelegate(void)
{
    return nsdelegate;
}

/** Judge one option for fsconfig(2). */
static int cg2_option(const char *key, const char *value)
{
    return !value && cg2_options(key) > 0 ? 0 : -EINVAL;
}

static const struct vfs_type cg2_type = {"cgroup2", cg2_mount, &cg2_ops,        1,          0,
                                         0,         0,         VFS_DIRECT_NONE, cg2_option, 0};

/* A file of a group whose text changed: the inodes of the group's directory and
 * of the file, and the file's name. */
struct changed_file {
    uint64_t dir, ino;
    const char *name;
};

/** Tell the watches on one mount of the file `arg` that it changed, those of
 * its directory first, as Linux's kernfs_notify_workfn does. */
static void changed_on(struct vfs_mount *mnt, void *arg)
{
    const struct changed_file *f = arg;

    if (inotify_mount_watched(mnt)) {
        inotify_child(mnt, f->dir, f->name, IN_MODIFY, 0);
        inotify_file(mnt, f->ino, IN_MODIFY);
    }
}

/** Tell the watches on each independently mounted view that `file` of the
 * group changed, when the group has it. */
static void file_changed(struct cgroup *group, unsigned int file)
{
    struct changed_file f;

    if (inotify_watches == 0) {
        return;
    }
    f.dir = node_ino(group, CG2_DIR);
    f.ino = node_ino(group, file);
    f.name = file_name(group, file);
    if (f.name) {
        vfs_type_visit(&cg2_type, changed_on, &f);
    }
}

/** Tell of a change of the group's cgroup.events. */
static void population_changed(struct cgroup *group)
{
    file_changed(group, CG2_EVENTS);
}

/** `cgroup_clone_into` under `cgroup_mutex`. */
static int clone_into(struct process *child, int fd)
{
    fd_entry_t *entry = fd_get(current_proc->fds, fd);
    struct cgroup_node *node;
    struct vfs_mount *mnt;
    int rc;

    if (!entry || !entry->ofd || !entry->ofd->vmnt) {
        return -EBADF;
    }
    mnt = entry->ofd->vmnt;
    if (mnt->type != &cg2_type) {
        return -EBADF;
    }
    node = entry->ofd->vnode;
    if (!node || node->file) {
        return -EBADF;
    }
    if (node->group->removed) {
        return -ENODEV;
    }
    if (vfs_mount_rdonly(mnt) || (vfs_mount_flags(mnt) & VFS_MS_RDONLY)) {
        return -EROFS;
    }
    rc = cgroup2_may_move(mnt, cgroup_member(current_proc), node->group);
    if (rc) {
        return rc;
    }
    return cgroup_fork_into(child, node->group);
}

int cgroup_clone_into(struct process *child, int fd)
{
    int rc;

    cgroup_lock();
    rc = clone_into(child, fd);
    if (rc) {
        cgroup_unlock();
    }
    return rc;
}

void cgroup2_file_changed(struct cgroup *group, const struct cgroup_file *file)
{
    const struct cgroup_controller *c;
    unsigned int i;

    for (i = 0; controller_file(i, &c); i++) {
        if (controller_file(i, &c) == file) {
            break;
        }
    }
    if (controller_file(i, &c) && !group->removed) {
        file_changed(group, CG2_CONTROLLER_FILE + i);
    }
}

int cgroup2_fd_group(int fd, struct cgroup **out)
{
    fd_entry_t *entry = fd_get(current_proc->fds, fd);
    struct cgroup_node *node;

    if (!entry || !entry->ofd || !entry->ofd->vmnt || entry->ofd->vmnt->type != &cg2_type) {
        return -EBADF;
    }
    node = entry->ofd->vnode;
    if (!node || node->file) {
        return -EBADF;
    }
    if (node->group->removed) {
        return -ENOENT;
    }
    *out = node->group;
    return 0;
}

void cgroup2_start(void)
{
    int sys, fs;

    cg2_ops.lookup = cg2_lookup;
    cg2_ops.hold = cg2_hold;
    cg2_ops.put = cg2_put;
    cg2_ops.getattr = cg2_getattr;
    cg2_ops.setattr = cg2_setattr;
    cg2_ops.read = cg2_read;
    cg2_ops.write = cg2_write;
    cg2_ops.truncate = cg2_truncate;
    cg2_ops.readdir = cg2_readdir;
    cg2_ops.mkdir = cg2_mkdir;
    cg2_ops.rmdir = cg2_rmdir;
    cg2_ops.rename = cg2_rename;
    cg2_ops.statfs = cg2_statfs;
    cg2_ops.path = cg2_path;
    cg2_ops.remount = cg2_remount;
    cg2_ops.map = cg2_map;
    cg2_ops.lookup_rcu = cg2_lookup_rcu;
    cg2_ops.hold_unless_gone = cg2_hold_unless_gone;
    cg2_ops.put_unless_last = cg2_put_unless_last;
    cg2_ops.walk_attrs = cg2_walk_attrs;
    if (vfs_register_type(&cg2_type)) {
        k_panic("cgroup2: cannot register file system");
    }
    sys = sysfs_anchor(SYSFS_ROOT, 0);
    fs = sys > 0 ? sysfs_node_child(sys, "fs", 2) : sys;
    if (fs == 0) {
        fs = sysfs_add_dir(sys, "fs");
    }
    if (fs <= 0 || sysfs_add_dir(fs, "cgroup") < 0) {
        k_panic("cgroup2: cannot register mount point");
    }
    cgroup_set_population_notify(population_changed);
}

void cgroup2_mount_boot(void)
{
    int rc = vfs_mount_in_sys(&cg2_type, "/sys/fs/cgroup", "cgroup2",
                              VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC);

    if (rc) {
        klog(KLOG_ERR, "cgroup2", "mount: /sys/fs/cgroup: %d", rc);
    } else {
        nsdelegate = 1;
    }
}
