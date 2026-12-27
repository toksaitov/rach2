/*
 * debugfs.c: the debug file system, a tree of directories and files the
 * kernel registers, each file with operations its open binds to the
 * descriptor, as Linux's debugfs_create_file gives them.
 */

#include "debugfs.h"

#include "vfs.h"
#include "krffs.h"
#include "walkseq.h"
#include "../drm/drm.h"
#include "../mm/kheap.h"
#include "../mm/usercopy.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../lib/spinlock.h"
#include "../proc/mutex.h"
#include "../syscall_internal.h"

#define DFS_IFDIR 0040000u
#define DFS_IFREG 0100000u
#define DFS_IFLNK 0120000u

/*
 * A directory, a file or a symbolic link. A directory's children are a
 * list in the order they were made, which is the order it lists them.
 * `refs` counts the tree's own reference, the holds of the walks and those of
 * the descriptions open on the node; a node taken out (`removed`) is off its
 * parent's list without the tree's, and its last put drops its hold on its
 * owner and frees it a grace period later, for a walk that found it and holds
 * nothing (`dfs_lookup_rcu`). `parent`, `children`, `next`, `removed` and what
 * a setattr or a truncation changes are under `tree_lock`; the parent of a
 * node taken out may be gone. The rest stays as it was when the node was
 * entered.
 */
struct debugfs_node {
    char name[DEBUGFS_NAME_MAX + 1];
    struct debugfs_node *parent;
    struct debugfs_node *children; /* a directory's, oldest first */
    struct debugfs_node *next;     /* the next child of the parent */
    uint32_t mode;                 /* the S_IF type bits and the permission bits */
    uint32_t uid, gid;
    uint64_t ino;
    volatile unsigned int refs; /* refcount.h */
    int removed;
    const struct file_ops *ops;            /* a file's */
    debugfs_open_fn open;                  /* a file's, or NULL */
    const struct debugfs_text_ops *text;   /* a text file's, or NULL */
    void *data;                            /* a file's registrant's, its descriptors' `priv` */
    char *target;                          /* a link's, kmalloc'd */
    uint64_t size;                         /* a file's, 0 until a truncation sets it */
    const struct debugfs_owner *owner_ops; /* what the node holds, or NULL */
    void *owner;
    /* Its access, modification and change times, each of its making until
     * a setattr or a truncation stores another, as seconds and nanoseconds. */
    int64_t atime_s, atime_ns, mtime_s, mtime_ns, ctime_s, ctime_ns;
    struct rcu_head rcu;
};

/* The root directory, which lasts the life of the kernel. Linux's default
 * mode is 0700, root's: no one else may look below /sys/kernel/debug. */
static struct debugfs_node root = {"",   &root, NULL, NULL, DFS_IFDIR | 0700u,
                                   0,    0,     1,    1,    0,
                                   NULL, NULL,  NULL, NULL, NULL,
                                   0,    NULL,  NULL, 0,    0,
                                   0,    0,     0,    0,    {NULL, NULL}};
static uint64_t last_ino = 1;

/* The tree, its nodes' attributes, `last_ino` and `mount_options`: a leaf,
 * under which nothing allocates or reaches a user's memory. */
static struct spinlock tree_lock = SPINLOCK_INIT_NAMED("debugfs_tree");

/* Whether the kernel's own files are registered, which the first mount does
 * under `starting`. */
static int started;
static struct mutex starting = {0,
                                -1,
                                0,
                                {0}
#ifdef RACH2_LOCKDEP
                                ,
                                LOCKDEP_MAP_STATIC("debugfs_starting")
#endif
};

/** Whether `n` is a directory. */
static int is_dir(const struct debugfs_node *n)
{
    return (n->mode & 0170000u) == DFS_IFDIR;
}

/** Whether the string `s` is the `len` bytes at `name`. */
static int same_name(const char *s, const char *name, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len && s[i] == name[i]; i++) {
    }
    return i == len && s[len] == '\0';
}

/** The child of `d` named by the `len` bytes at `name`, or NULL, under
 * `tree_lock`. */
static struct debugfs_node *child(const struct debugfs_node *d, const char *name, uint32_t len)
{
    struct debugfs_node *c;

    for (c = d->children; c; c = c->next) {
        if (same_name(c->name, name, len)) {
            return c;
        }
    }
    return NULL;
}

/** A new node of `mode`, its type bits among them, which `enter` names and puts
 * in the tree, with the reference the tree has; NULL when the heap has no
 * room. */
static struct debugfs_node *blank(uint32_t mode)
{
    struct debugfs_node *n = kzalloc(sizeof(*n));

    if (n) {
        n->mode = mode;
        n->refs = 1;
    }
    return n;
}

/** Put the new node `n` at the end of `d`'s list as `name[0..len)`, stamped now
 * and holding its owner, `d`'s for one that has none. Under `tree_lock`. */
static void enter(struct debugfs_node *d, struct debugfs_node *n, const char *name, uint32_t len)
{
    struct debugfs_node **link;

    k_memcpy(n->name, name, len);
    n->name[len] = '\0';
    n->parent = d;
    n->ino = ++last_ino;
    if (!n->owner_ops) {
        n->owner_ops = d->owner_ops;
        n->owner = d->owner;
    }
    if (n->owner_ops) {
        n->owner_ops->get(n->owner);
    }
    get_current_time(&n->atime_s, &n->atime_ns);
    n->mtime_s = n->ctime_s = n->atime_s;
    n->mtime_ns = n->ctime_ns = n->atime_ns;
    for (link = &d->children; *link; link = &(*link)->next) {
    }
    *link = n;
}

/** Free the node whose last reference went a grace period ago. */
static void node_free(struct rcu_head *head)
{
    struct debugfs_node *n =
        (struct debugfs_node *)(void *)((char *)head - offsetof(struct debugfs_node, rcu));

    kfree(n->target);
    kfree(n);
}

/** Drop a reference to `n`. The last one, of a node taken out, lets go of its
 * owner, which may free what the owner's files use, and frees the node a grace
 * period later. */
static void node_drop(struct debugfs_node *n)
{
    if (ref_put(&n->refs)) {
        if (n->owner_ops) {
            n->owner_ops->put(n->owner);
        }
        call_rcu(&n->rcu, node_free);
    }
}

/**
 * Walk `path` from the root: the length of its next component in `*len`
 * and its start in the return, past the slashes before it, or NULL at the
 * end. -1 in `*len` for a component that is empty past a slash, `.`, `..`
 * or longer than DEBUGFS_NAME_MAX.
 */
static const char *next_name(const char *path, int *len)
{
    const char *c;

    while (*path == '/') {
        path++;
    }
    if (*path == '\0') {
        return NULL;
    }
    for (c = path; *c && *c != '/'; c++) {
    }
    *len = (int)(c - path);
    if (*len > DEBUGFS_NAME_MAX ||
        (path[0] == '.' && (*len == 1 || (*len == 2 && path[1] == '.')))) {
        *len = -1;
    }
    return path;
}

/** Whether `path` names a node that may be made: at least one component, each
 * of them a name `next_name` takes. */
static int path_ok(const char *path)
{
    const char *name;
    int len, n = 0;

    while (path && (name = next_name(path, &len)) != NULL) {
        if (len < 0) {
            return 0;
        }
        path = name + len;
        n++;
    }
    return n > 0;
}

/**
 * Enter `n` in the tree as `path`, which `path_ok` admits, with the directories
 * on the way that are not there, under `tree_lock`, where none can be
 * allocated: 1 when one is missing and `*spare` is NULL, for the caller to put
 * a blank one there and call again, which goes on where this ended; 0 with `n`
 * the tree's; or -EEXIST or -ENOTDIR as `debugfs_create_file` gives them.
 */
static int32_t enter_path(const char *path, struct debugfs_node *n, struct debugfs_node **spare)
{
    struct debugfs_node *d = &root, *c;
    const char *name, *rest = path;
    int len;

    for (;;) {
        name = next_name(rest, &len);
        rest = name + len;
        c = child(d, name, (uint32_t)len);
        if (!next_name(rest, &len)) {
            break;
        }
        if (c && !is_dir(c)) {
            return -ENOTDIR;
        }
        if (!c) {
            if (!*spare) {
                return 1;
            }
            c = *spare;
            *spare = NULL;
            enter(d, c, name, (uint32_t)(rest - name));
        }
        d = c;
    }
    if (c) {
        return -EEXIST;
    }
    enter(d, n, name, (uint32_t)(rest - name));
    return 0;
}

/**
 * Make `n`, whole but for its name and its place, the node `path`, with the
 * directories on the way, as one change of what paths name (`vfs_seq_begin`):
 * 0; or -EINVAL, -EEXIST, -ENOTDIR or -ENOMEM as `debugfs_create_file` gives
 * them, with `n` freed. `n` may be NULL, for a caller whose heap had no room.
 */
static int32_t create(const char *path, struct debugfs_node *n)
{
    struct debugfs_node *spare = NULL;
    int32_t rc = !path_ok(path) ? -EINVAL : !n ? -ENOMEM : 1;
    uint32_t flags;

    vfs_seq_begin();
    while (rc == 1) {
        flags = spin_lock_irqsave(&tree_lock);
        rc = enter_path(path, n, &spare);
        spin_unlock_irqrestore(&tree_lock, flags);
        if (rc == 1) {
            spare = blank(DFS_IFDIR | 0755u);
            rc = spare ? 1 : -ENOMEM;
        }
    }
    vfs_seq_end();
    kfree(spare);
    if (rc != 0 && n) {
        kfree(n->target);
        kfree(n);
    }
    return rc;
}

int32_t debugfs_create_file(const char *path, uint32_t mode, const struct file_ops *ops,
                            debugfs_open_fn open, void *data)
{
    struct debugfs_node *n;

    if (!ops) {
        return -EINVAL;
    }
    n = blank(DFS_IFREG | (mode & 07777u));
    if (n) {
        n->ops = ops;
        n->open = open;
        n->data = data;
    }
    return create(path, n);
}

static const struct file_ops text_ops;

int32_t debugfs_create_text(const char *path, uint32_t mode, const struct debugfs_text_ops *ops,
                            void *data)
{
    struct debugfs_node *n;

    if (!ops || !ops->show) {
        return -EINVAL;
    }
    n = blank(DFS_IFREG | (mode & 07777u));
    if (n) {
        n->ops = &text_ops;
        n->text = ops;
        n->data = data;
    }
    return create(path, n);
}

int32_t debugfs_create_dir(const char *path, const struct debugfs_owner *ops, void *owner)
{
    struct debugfs_node *n = blank(DFS_IFDIR | 0755u);

    if (n && ops) {
        n->owner_ops = ops;
        n->owner = owner;
    }
    return create(path, n);
}

int32_t debugfs_create_symlink(const char *path, const char *target)
{
    struct debugfs_node *n;
    uint32_t len;

    if (!target) {
        return -EINVAL;
    }
    n = blank(DFS_IFLNK | 0777u);
    if (n) {
        len = (uint32_t)k_strlen(target);
        n->target = kmalloc(len + 1u);
        if (!n->target) {
            kfree(n);
            return -ENOMEM;
        }
        k_memcpy(n->target, target, len + 1u);
    }
    return create(path, n);
}

/** Take `n` and every node below it out of the tree, under `tree_lock`, onto
 * the list `*gone` by their `next`, each with the reference the tree had. */
static void take_out(struct debugfs_node *n, struct debugfs_node **gone)
{
    struct debugfs_node **link;

    while (n->children) {
        take_out(n->children, gone);
    }
    for (link = &n->parent->children; *link != n; link = &(*link)->next) {
    }
    *link = n->next;
    n->removed = 1;
    n->next = *gone;
    *gone = n;
}

/** The node `path`, or NULL for one that is not there, under `tree_lock`. */
static struct debugfs_node *node_at(const char *path)
{
    struct debugfs_node *n = &root;
    const char *name;
    int len;

    while (n && (name = next_name(path, &len)) != NULL) {
        n = len < 0 || !is_dir(n) ? NULL : child(n, name, (uint32_t)len);
        path = name + (len < 0 ? 0 : len);
    }
    return n;
}

void debugfs_remove(const char *path)
{
    struct debugfs_node *n, *gone = NULL;
    uint32_t flags;

    vfs_seq_begin();
    flags = spin_lock_irqsave(&tree_lock);
    n = node_at(path);
    if (n && n != &root) {
        take_out(n, &gone);
    }
    spin_unlock_irqrestore(&tree_lock, flags);
    vfs_seq_end();
    while ((n = gone) != NULL) {
        gone = n->next;
        node_drop(n);
    }
}

static int32_t text_bind(const struct debugfs_node *n, fd_entry_t *e);

int32_t debugfs_bind(void *node, fd_entry_t *e, int flags)
{
    struct debugfs_node *n = node;

    if (!vfs_consume_still()) {
        return VFS_AGAIN;
    }
    if (n->removed) {
        return -ENOENT;
    }
    if (n->text) {
        return text_bind(n, e);
    }
    e->ops = n->ops;
    e->priv = n->data;
    return n->open ? n->open(e, flags) : 0;
}

/* The VFS operations. A node handle is a `struct debugfs_node`; NULL is the
 * root. */

/** The node `dir` names, the root for NULL. */
static struct debugfs_node *node_of(void *dir)
{
    return dir ? (struct debugfs_node *)dir : &root;
}

/** The node `name` of the directory `d`, in `*node`, not held: `.`, `..`, which
 * at the root is the root, or a name in it; -ENOTDIR for a file, -ENOENT for a
 * name that is not there or a directory taken out. Under `tree_lock`. */
static int lookup(struct debugfs_node *d, const char *name, struct debugfs_node **node)
{
    if (!is_dir(d)) {
        return -ENOTDIR;
    }
    if (d->removed) {
        return -ENOENT;
    }
    if (name[0] == '.' && name[1] == '\0') {
        *node = d;
    } else if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
        *node = d->parent;
    } else {
        *node = child(d, name, (uint32_t)k_strlen(name));
    }
    return *node ? 0 : -ENOENT;
}

/** The `lookup` of debugfs, with the node held: one in the tree has the tree's
 * reference. */
static int dfs_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct debugfs_node *n;
    uint32_t flags = spin_lock_irqsave(&tree_lock);
    int rc = lookup(node_of(dir), name, &n);

    (void)mnt;
    if (rc == 0) {
        ref_get(&n->refs);
        *node = n;
    }
    spin_unlock_irqrestore(&tree_lock, flags);
    return rc;
}

/** The `lookup_rcu` of debugfs, whose node the caller's read section keeps,
 * since its last reference frees it a grace period later (`node_drop`). */
static int dfs_lookup_rcu(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct debugfs_node *n;
    uint32_t flags = spin_lock_irqsave(&tree_lock);
    int rc = lookup(node_of(dir), name, &n);

    spin_unlock_irqrestore(&tree_lock, flags);
    (void)mnt;
    if (rc == 0) {
        *node = n;
    }
    return rc;
}

/** The `hold` of debugfs. */
static void dfs_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    ref_get(&node_of(node)->refs);
}

/** The `hold_unless_gone` of debugfs: a node whose last reference went is no
 * one's to take. */
static int dfs_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_get_live(&node_of(node)->refs);
}

/** The `put` of debugfs: a node taken out goes with its last hold. */
static void dfs_put(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    node_drop(node_of(node));
}

/** The `put_unless_last` of debugfs: the end of a node's owner may sleep, so
 * the last hold is left to `dfs_put`. */
static int dfs_put_unless_last(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_put_unless_last(&node_of(node)->refs);
}

/** The `getattr` of debugfs: a directory has two links and one for each
 * subdirectory, a file or a symbolic link one, and each a size of 0 until a
 * truncation sets a file's, as Linux's debugfs has. */
static int dfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct debugfs_node *n = node_of(node), *c;
    uint32_t flags;

    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    flags = spin_lock_irqsave(&tree_lock);
    st->mode = n->mode;
    st->uid = n->uid;
    st->gid = n->gid;
    st->nlink = 1;
    st->size = n->size;
    if (is_dir(n)) {
        st->nlink = n->removed ? 0 : 2;
        for (c = n->children; c; c = c->next) {
            st->nlink += is_dir(c);
        }
    }
    st->ino = n->ino;
    st->atime_sec = n->atime_s;
    st->atime_nsec = n->atime_ns;
    st->mtime_sec = n->mtime_s;
    st->mtime_nsec = n->mtime_ns;
    st->ctime_sec = n->ctime_s;
    st->ctime_nsec = n->ctime_ns;
    spin_unlock_irqrestore(&tree_lock, flags);
    return 0;
}

/** The `walk_attrs` of debugfs: the mode and the owner that one change left. */
static void dfs_walk_attrs(void *node, struct vfs_stat *st)
{
    const struct debugfs_node *n = node_of(node);
    uint32_t flags = spin_lock_irqsave(&tree_lock);

    st->mode = n->mode;
    st->uid = n->uid;
    st->gid = n->gid;
    st->flags = 0;
    st->flags_known = 0;
    spin_unlock_irqrestore(&tree_lock, flags);
}

/** Set the change time of `n` to now, and its modification time with it
 * when `data` says the size changed. Under `tree_lock`. */
static void stamp(struct debugfs_node *n, int data)
{
    get_current_time(&n->ctime_s, &n->ctime_ns);
    if (data) {
        n->mtime_s = n->ctime_s;
        n->mtime_ns = n->ctime_ns;
    }
}

/**
 * The `setattr` of debugfs, as Linux's debugfs_setattr and simple_setattr:
 * the permission bits of `st->mode`, the type kept, the owner, the group,
 * the access and modification times and a file's size, as `what` selects,
 * and the change time set to now for every call, a VFS_SET_CTIME call with
 * nothing else among them. The caller has judged the permission. A size on
 * a directory is -EISDIR, and VFS_SET_FLAGS -EOPNOTSUPP, since debugfs
 * keeps no inode flags; both change nothing. 0 otherwise.
 */
static int dfs_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct debugfs_node *n = node_of(node);
    uint32_t flags;

    (void)mnt;
    if (what & VFS_SET_FLAGS) {
        return -EOPNOTSUPP;
    }
    if ((what & VFS_SET_SIZE) && is_dir(n)) {
        return -EISDIR;
    }
    flags = spin_lock_irqsave(&tree_lock);
    if (what & VFS_SET_SIZE) {
        n->size = st->size;
    }
    if (what & VFS_SET_MODE) {
        n->mode = (n->mode & 0170000u) | (st->mode & 07777u);
    }
    if (what & VFS_SET_UID) {
        n->uid = st->uid;
    }
    if (what & VFS_SET_GID) {
        n->gid = st->gid;
    }
    if (what & VFS_SET_ATIME) {
        n->atime_s = st->atime_sec;
        n->atime_ns = st->atime_nsec;
    }
    stamp(n, (what & VFS_SET_SIZE) != 0);
    if (what & VFS_SET_MTIME) {
        n->mtime_s = st->mtime_sec;
        n->mtime_ns = st->mtime_nsec;
    }
    spin_unlock_irqrestore(&tree_lock, flags);
    return 0;
}

/** The entry at `*cursor` of the directory `d`, under `tree_lock`:
 * `dfs_readdir`. */
static int entry_at(const struct debugfs_node *d, uint32_t *cursor, struct vfs_dirent *ent)
{
    const struct debugfs_node *c;
    uint32_t i;

    if (d->removed) {
        return -ENOENT;
    }
    if (*cursor < 2) {
        ent->name[0] = '.';
        ent->name[1] = *cursor == 1 ? '.' : '\0';
        ent->ino = *cursor == 0 ? d->ino : d->parent->ino;
        ent->is_dir = 1;
        ent->type = VFS_DT_DIR;
        (*cursor)++;
        return 1;
    }
    i = 2;
    for (c = d->children; c && i < *cursor; c = c->next) {
        i++;
    }
    if (!c) {
        return 0;
    }
    k_strncpy(ent->name, c->name, VFS_NAME_MAX);
    ent->ino = c->ino;
    ent->is_dir = is_dir(c);
    ent->type = (int)VFS_DT_OF(c->mode);
    (*cursor)++;
    return 1;
}

/** The `readdir` of debugfs: 0 is ".", 1 is "..", and the children follow
 * in their order, the cursor counting them. 1 with `ent` filled, 0 at the
 * end, -ENOTDIR, or -ENOENT for a directory taken out. */
static int dfs_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                       struct vfs_dirent *ent)
{
    const struct debugfs_node *d = node_of(handle);
    uint32_t flags;
    int rc;

    (void)mnt;
    if (!is_dir(d)) {
        return -ENOTDIR;
    }
    k_memset(ent, 0, sizeof(*ent));
    flags = spin_lock_irqsave(&tree_lock);
    rc = entry_at(d, cursor, ent);
    spin_unlock_irqrestore(&tree_lock, flags);
    return rc;
}

/** The `truncate` of debugfs, as Linux's simple_setattr: a file keeps no
 * bytes, so it takes the size, which stat reports, and the modification and
 * change times of now, as a truncation sets them. */
static int dfs_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct debugfs_node *n = node_of(handle);
    uint32_t flags;

    (void)mnt;
    if (is_dir(n)) {
        return -EISDIR;
    }
    if (size > 0x7FFFFFFFu) {
        return -EFBIG;
    }
    flags = spin_lock_irqsave(&tree_lock);
    n->size = size;
    if (stamp_times) {
        stamp(n, 1);
    }
    spin_unlock_irqrestore(&tree_lock, flags);
    return 0;
}

/** The `readlink` of debugfs: a link's target, cut to `cap` bytes, without
 * a NUL; its length, or -EINVAL for a node that is no link. */
static int dfs_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct debugfs_node *n = node_of(node);
    uint32_t len;

    (void)mnt;
    if (!n->target) {
        return -EINVAL;
    }
    len = (uint32_t)k_strlen(n->target);
    len = len < cap ? len : cap;
    k_memcpy(buf, n->target, len);
    return (int)len;
}

/** The `readlink_cached` of debugfs: the target, which stays as it was made. */
static int dfs_readlink_cached(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const char *target = node_of(node)->target;
    uint32_t len = target ? (uint32_t)k_strlen(target) : cap;

    (void)mnt;
    if (len >= cap) {
        return -1;
    }
    k_memcpy(buf, target, len + 1u);
    return (int)len;
}

/** The `statfs` of debugfs, which has no blocks. */
static int dfs_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    st->magic = DEBUGFS_MAGIC;
    st->bsize = 4096;
    st->namelen = VFS_NAME_MAX;
    return 0;
}

/** The names from the root to the directory `n`, at the end of the `cap` bytes
 * at `buf`, NUL last: their length with the NUL, 1 for the root itself; or
 * -ENOENT or -ENAMETOOLONG as `dfs_path` gives them. Under `tree_lock`. */
static int path_back(const struct debugfs_node *n, char *buf, uint32_t cap)
{
    uint32_t len = 1;

    buf[cap - 1] = '\0';
    if (n->removed) {
        return -ENOENT;
    }
    for (; n != &root; n = n->parent) {
        uint32_t nl = (uint32_t)k_strlen(n->name);

        if (len + nl + 1u > cap) {
            return -ENAMETOOLONG;
        }
        len += nl + 1u;
        k_memcpy(buf + cap - len + 1u, n->name, nl);
        buf[cap - len] = '/';
    }
    return (int)len;
}

/** The `path` of debugfs: the directory `node` from the root, "/" for the
 * root. -ENOTDIR for a file, -ENOENT for a directory taken out, or
 * -ENAMETOOLONG when it does not fit `cap`. */
static int dfs_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const struct debugfs_node *n = node_of(node);
    uint32_t flags;
    int len;

    (void)mnt;
    if (!is_dir(n)) {
        return -ENOTDIR;
    }
    if (cap < 2) {
        return -ENAMETOOLONG;
    }
    flags = spin_lock_irqsave(&tree_lock);
    len = path_back(n, buf, cap);
    spin_unlock_irqrestore(&tree_lock, flags);
    if (len < 0) {
        return len;
    }
    if (len == 1) {
        buf[0] = '/';
        buf[1] = '\0';
        return 0;
    }
    k_memmove(buf, buf + cap - (uint32_t)len, (uint32_t)len);
    return 0;
}

static int dfs_remount(struct vfs_mount *mnt, uint32_t flags, const char *options);

const struct vfs_ops debugfs_vops = {
    dfs_lookup,
    0, /* lookup_rest */
    dfs_hold,
    dfs_put,
    dfs_getattr,
    dfs_setattr,  /* setattr */
    0,            /* open */
    0,            /* release */
    0,            /* read: the descriptor's operations read a file */
    0,            /* write */
    dfs_truncate, /* truncate */
    0,            /* fsync */
    dfs_readdir,
    0,            /* iterate */
    0,            /* create */
    0,            /* unlink */
    0,            /* mkdir */
    0,            /* rmdir */
    0,            /* rename */
    0,            /* link */
    dfs_readlink, /* readlink */
    dfs_statfs,
    0, /* sync */
    0, /* prepare_unmount */
    0, /* abort_unmount */
    0, /* unmount */
    dfs_path,
    0, /* symlink */
    0, /* mknod */
    0, /* pin */
    0, /* unpin */
    dfs_remount,
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    0, /* xattr */
    0, /* cachestat */
    dfs_put_unless_last,
    dfs_readlink_cached,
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
    dfs_walk_attrs,
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    0, /* node_lock */
    dfs_lookup_rcu,
    dfs_hold_unless_gone,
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

struct dfs_options {
    uint32_t mode, uid, gid;
    uint32_t supplied; /* VFS_SET bits for the options supplied */
};

static struct dfs_options mount_options = {0700u, 0, 0, 0};

/** Read one complete unsigned option, leaving the next comma in *end. */
static int option_number(const char *s, uint32_t base, const char **end, uint32_t *out)
{
    uint32_t v = 0;
    const char *start = s;

    while (*s >= '0' && *s < (char)('0' + base)) {
        uint32_t digit = (uint32_t)(*s++ - '0');

        if (v > (0xffffffffu - digit) / base) {
            return -EINVAL;
        }
        v = v * base + digit;
    }
    if (s == start || (*s && *s != ',')) {
        return -EINVAL;
    }
    *end = s;
    *out = v;
    return 0;
}

/** Whether the option at `s` starts with `key`, which ends in `=`. */
static int option_is(const char *s, const char *key)
{
    while (*key && *s == *key) {
        s++;
        key++;
    }
    return *key == '\0';
}

/** Parse a complete list before changing the root or its mount options. */
static int root_options(const char *s, struct dfs_options *opts)
{
    while (s && *s) {
        if (option_is(s, "mode=")) {
            if (option_number(s + 5, 8, &s, &opts->mode) != 0) {
                return -EINVAL;
            }
            opts->mode &= 07777u;
            opts->supplied |= VFS_SET_MODE;
        } else if (option_is(s, "uid=") || option_is(s, "gid=")) {
            int uid = *s == 'u';
            uint32_t *id = uid ? &opts->uid : &opts->gid;

            if (option_number(s + 4, 10, &s, id) != 0 || *id == 0xffffffffu) {
                return -EINVAL;
            }
            opts->supplied |= uid ? VFS_SET_UID : VFS_SET_GID;
        } else {
            while (*s && *s != ',') {
                s++;
            }
        }
        s += *s == ',';
    }
    return 0;
}

/** Save the option set; update only the root attributes the caller supplied. */
static void apply_options(const struct dfs_options *opts)
{
    uint32_t flags = spin_lock_irqsave(&tree_lock);

    mount_options = *opts;
    if (opts->supplied & VFS_SET_MODE) {
        root.mode = DFS_IFDIR | opts->mode;
    }
    if (opts->supplied & VFS_SET_UID) {
        root.uid = opts->uid;
    }
    if (opts->supplied & VFS_SET_GID) {
        root.gid = opts->gid;
    }
    spin_unlock_irqrestore(&tree_lock, flags);
}

/** Apply a full remount to the singleton superblock. */
static int dfs_remount(struct vfs_mount *mnt, uint32_t flags, const char *options)
{
    struct dfs_options opts = {0700u, 0, 0, 0};
    int rc = root_options(options, &opts);

    (void)mnt;
    (void)flags;
    if (rc == 0) {
        apply_options(&opts);
    }
    return rc;
}

/*
 * The operations of a text file (`debugfs_create_text`): a `struct
 * dfs_text` in the descriptor's `priv` with the registrant's hooks and
 * data and the text the last read from offset 0 made, read at the
 * description's offset.
 */
struct dfs_text {
    const struct debugfs_text_ops *ops;
    void *data;
    struct mutex lock; /* one read at a time, Linux's of a seq_file */
    char *text;        /* kmalloc'd, or NULL before the first read */
    uint32_t len;
};

/** Make `t`'s text anew through its `show`, sizing it first and again if
 * it grew between the two calls. 0, `show`'s -errno or -ENOMEM. Under
 * `t`'s lock. */
static int32_t text_fill(struct dfs_text *t)
{
    int32_t len, n;
    char *text;

    for (;;) {
        len = t->ops->show(t->data, NULL, 0);
        if (len < 0) {
            return len;
        }
        text = kmalloc((uint32_t)len + 1u);
        if (!text) {
            return -ENOMEM;
        }
        n = t->ops->show(t->data, text, (uint32_t)len + 1u);
        if (n >= 0 && n <= len) {
            break;
        }
        kfree(text);
        if (n < 0) {
            return n;
        }
    }
    kfree(t->text);
    t->text = text;
    t->len = (uint32_t)n;
    return 0;
}

/** `text_read` under the text's lock. */
static int32_t text_read_locked(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct dfs_text *t = e->priv;
    struct open_file *ofd = e->ofd;
    uint64_t off = ofd->offset;
    uint32_t n;
    int32_t rc;

    if (off == 0 || !t->text) {
        rc = text_fill(t);
        if (rc != 0) {
            return rc;
        }
    }
    if (off >= t->len) {
        return 0;
    }
    n = t->len - (uint32_t)off;
    n = n < count ? n : count;
    if (copy_to_user(buf, t->text + off, n) != 0) {
        return -EFAULT;
    }
    ofd->offset = off + n;
    return (int32_t)n;
}

/** Read the text from the description's offset, made anew at offset 0, as
 * seq_read does; bytes read, 0 at its end, `show`'s -errno, -ENOMEM or
 * -EFAULT. Another reader of the description waits meanwhile, since it
 * would free the text this one copies. */
static int32_t text_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    struct dfs_text *t = e->priv;
    int32_t rc;

    mutex_lock(&t->lock);
    rc = text_read_locked(e, buf, count);
    mutex_unlock(&t->lock);
    return rc;
}

/** Give a write to the file's `store`; -EINVAL for a file without one. */
static int32_t text_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    struct dfs_text *t = e->priv;

    return t->ops->store ? t->ops->store(t->data, buf, count) : -EINVAL;
}

/** Move the description's offset in the text, as seq_lseek: SEEK_SET and
 * SEEK_CUR, -EINVAL for a negative result or another `whence`. */
static int64_t text_llseek(fd_entry_t *e, int64_t offset, int whence)
{
    int64_t base = whence == 1 ? (int64_t)e->ofd->offset : 0;

    if ((whence != 0 && whence != 1) || base + offset < 0) {
        return -EINVAL;
    }
    return base + offset;
}

/** Free the text at the last close. */
static void text_close(fd_entry_t *e)
{
    struct dfs_text *t = e->priv;

    kfree(t->text);
    kfree(t);
    e->priv = NULL;
}

static const struct file_ops text_ops = {text_read,  text_write, NULL,        NULL,
                                         text_close, NULL,       text_llseek, 0};

/** Bind the text file `n` to `e`: a `struct dfs_text` with no text yet.
 * 0, or -ENOMEM. */
static int32_t text_bind(const struct debugfs_node *n, fd_entry_t *e)
{
    struct dfs_text *t = kzalloc(sizeof(*t));

    if (!t) {
        return -ENOMEM;
    }
    t->ops = n->text;
    t->data = n->data;
    mutex_init(&t->lock, "debugfs_text");
    e->ops = &text_ops;
    e->priv = t;
    return 0;
}

/** sync/info's text: the software timelines and their points as
 * `sw_sync_info` writes them. */
static int32_t sync_info_show(void *data, char *buf, uint32_t cap)
{
    (void)data;
    return (int32_t)sw_sync_info(buf, cap);
}

static const struct debugfs_text_ops sync_info_ops = {sync_info_show, NULL};

/** The creators of live descriptions, including those with no descriptor. */
static int32_t file_creators_show(void *data, char *buf, uint32_t cap)
{
    (void)data;
    return fd_files_creators(buf, cap);
}

static const struct debugfs_text_ops file_creators_ops = {file_creators_show, NULL};

/** Dispatch sw_sync's open, whose descriptor is a timeline of its own. */
static int32_t sw_sync_bind(fd_entry_t *e, int flags)
{
    (void)flags;
    return sw_sync_open(e);
}

/* sync/sw_sync's operations until `sw_sync_open` replaces them. */
static const struct file_ops sw_sync_unbound = {NULL, NULL, NULL, NULL, NULL, NULL, NULL, 0};

/** Emit the options that set ownership and mode of the debugfs root. */
static void debugfs_options(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    struct dfs_options now;
    uint32_t flags = spin_lock_irqsave(&tree_lock);

    now = mount_options;
    spin_unlock_irqrestore(&tree_lock, flags);
    (void)mnt;
    if (now.uid != 0) {
        emit(out, "uid", now.uid, VFS_OPT_DEC);
    }
    if (now.gid != 0) {
        emit(out, "gid", now.gid, VFS_OPT_DEC);
    }
    if (now.mode != 0700u) {
        emit(out, "mode", now.mode, VFS_OPT_OCT);
    }
}

/** Register the kernel's own files, once, with the root's attributes of the
 * first mount: 0, or -ENOMEM with none of them there. Under `starting`. */
static int start(const struct dfs_options *opts)
{
    int32_t a, b, c;

    if (started) {
        return 0;
    }
    a = debugfs_create_file("sync/sw_sync", 0644u, &sw_sync_unbound, sw_sync_bind, NULL);
    b = debugfs_create_text("sync/info", 0444u, &sync_info_ops, NULL);
    c = debugfs_create_text("files/creators", 0400u, &file_creators_ops, NULL);
    if (a != 0 || b != 0 || c != 0) {
        debugfs_remove("sync");
        debugfs_remove("files");
        return -ENOMEM;
    }
    apply_options(opts);
    started = 1;
    return 0;
}

int debugfs_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags, const char *options)
{
    struct dfs_options opts = {0700u, 0, 0, 0};
    int rc = root_options(options, &opts);

    if (rc != 0) {
        return rc;
    }
    (void)dev;
    (void)flags;
    mutex_lock(&starting);
    rc = start(&opts);
    mutex_unlock(&starting);
    if (rc != 0) {
        return rc;
    }
    mnt->priv = NULL;
    mnt->root = &root;
    mnt->show_options = debugfs_options;
    ref_get(&root.refs);
    return 0;
}
