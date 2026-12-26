/* The overlay's nodes: the table that finds one by its directory and name, and
 * the holds that keep one. */

#include "overlay.h"

#include "../ext2.h"
#include "../walkseq.h"
#include "../../io/inotify.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/refcount.h"
#include "../../mm/kheap.h"

int ovl_equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

int ovl_dots(const char *name)
{
    return name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]));
}

/** The hash of `name` in `parent`. */
static uint32_t hash_of(const struct ovl_node *parent, const char *name)
{
    return k_bytes_hash((uintptr_t)parent, name, k_strlen(name));
}

/** The place of a node's own name, which `ovl_node_new` made with it. */
static char *first_name(struct ovl_node *n)
{
    return (char *)&n->real[n->fs->layers];
}

/** Whether layer `i` of `fs` is on ext2, whose last close of an inode passes
 * over the hold of an overlay node (`ext2_kept`). */
static int closes(const struct ovl_fs *fs, unsigned i)
{
    return fs->layer[i].mnt && ext2_drives(fs->layer[i].mnt->type);
}

void ovl_real_set(struct ovl_node *n, unsigned i, void *real)
{
    struct vfs_ref r;

    if (closes(n->fs, i)) {
        ext2_kept(real, 1);
    } else {
        r.mnt = n->fs->layer[i].mnt;
        r.node = real;
        vfs_ref_hold(&r);
    }
    n->real[i] = real;
}

void ovl_upper_hold(const struct ovl_fs *fs, const struct ovl_node *n, struct vfs_ref *upper)
{
    upper->mnt = fs->work.mnt;
    upper->node = n ? n->real[0] : NULL;
    if (upper->node) {
        vfs_ref_hold(upper);
    }
}

/** Take `n`, which is in the table, out of its chain. Under `fs->lock`. */
static void chain_out(struct ovl_node *n)
{
    *n->prev = n->next;
    if (n->next) {
        n->next->prev = n->prev;
    }
}

/** Take `n` out of the table, if it is in it. Under `fs->lock`. */
static void name_out(struct ovl_node *n)
{
    if (n->prev) {
        chain_out(n);
        n->prev = NULL;
        n->next = NULL;
    }
}

/** Put `n` in the table by its parent and name. Under `fs->lock`. */
static void name_in(struct ovl_node *n)
{
    struct ovl_node **chain;

    n->hash = hash_of(n->parent, n->name);
    chain = &n->fs->names[n->hash & (OVL_CHAINS - 1u)];
    n->next = *chain;
    n->prev = chain;
    if (n->next) {
        n->next->prev = &n->next;
    }
    *chain = n;
}

/** Free a node a grace period after its last hold (`drop`). The overlay's own
 * record may be gone by then: its callback can run before this one, on another
 * processor's list. */
static void node_free(struct rcu_head *head)
{
    kfree(head);
}

/** Free `name`, which was that of `n`, unless it is the one made with the
 * node. No reader is left once it is out of the table or changed, since a name
 * is read under `fs->lock` or with a hold that keeps it. */
static void name_free(struct ovl_node *n, char *name)
{
    if (name != first_name(n)) {
        kfree(name);
    }
}

/** End the watches on `mnt` of the file of `n`, whose name was removed and
 * whose last hold has gone, unless the file has a link left: the first of a
 * file's removed names to go once the last link has takes the watches with it,
 * as on Linux (`vfs_name_unused`). */
static void watches_end(struct vfs_mount *mnt, struct ovl_node *n)
{
    struct vfs_stat st;

    if (inotify_mount_watched(mnt) && mnt->type->ops->getattr(mnt, n, &st) == 0 &&
        (n->ended == OVL_ENDED || st.nlink == 0)) {
        inotify_gone(mnt, st.ino);
    }
}

/** Give back a hold on `n`, a node of the mount `mnt`, which may be NULL for a
 * directory with a name. The last ends the watches of a removed file, takes the
 * name out of the table, puts the backing nodes and gives back the hold on the
 * parent, which may be the last of that one too. */
static void drop(struct vfs_mount *mnt, struct ovl_node *n)
{
    while (n && ref_put(&n->refs)) {
        struct ovl_fs *fs = n->fs;
        struct ovl_node *parent = n->parent;
        uint32_t flags = spin_lock_irqsave(&fs->lock);
        unsigned i;

        name_out(n);
        spin_unlock_irqrestore(&fs->lock, flags);
        if (n->ended && mnt) {
            watches_end(mnt, n);
        }
        name_free(n, n->name);
        for (i = 0; i < fs->layers; i++) {
            if (n->real[i] && closes(fs, i)) {
                ext2_kept(n->real[i], -1);
            }
            ovl_put_real(fs->layer[i].mnt, n->real[i]);
        }
        call_rcu(&n->rcu, node_free);
        n = parent;
    }
}

struct ovl_node *ovl_node_new(struct ovl_fs *fs, struct ovl_node *parent, const char *name)
{
    uint32_t len = (uint32_t)k_strlen(name);
    struct ovl_node *n = kzalloc(sizeof(*n) + (fs->layers - 1u) * sizeof(n->real[0]) + len + 1u);

    if (!n) {
        return NULL;
    }
    n->fs = fs;
    n->refs = 1;
    n->end = fs->layers;
    mutex_init(&n->copying, "overlay copy");
    n->name = first_name(n);
    k_memcpy(n->name, name, len + 1u);
    if (parent) {
        n->parent = parent;
        ref_get(&parent->refs);
    }
    return n;
}

/** The node of `name`, whose hash is `hash`, in `parent`, held, or NULL. A node
 * whose last hold has gone is on its way out of the table and is passed over.
 * Under `fs->lock`. */
static struct ovl_node *find_locked(struct ovl_node *parent, const char *name, uint32_t hash)
{
    struct ovl_node *n = parent->fs->names[hash & (OVL_CHAINS - 1u)];

    for (; n; n = n->next) {
        if (n->hash == hash && n->parent == parent && ovl_equal(n->name, name) &&
            ref_get_live(&n->refs)) {
            break;
        }
    }
    return n;
}

struct ovl_node *ovl_node_find(struct ovl_node *parent, const char *name)
{
    uint32_t hash = hash_of(parent, name);
    uint32_t flags = spin_lock_irqsave(&parent->fs->lock);
    struct ovl_node *n = find_locked(parent, name, hash);

    spin_unlock_irqrestore(&parent->fs->lock, flags);
    return n;
}

struct ovl_node *ovl_node_up(struct ovl_node *node)
{
    uint32_t flags = spin_lock_irqsave(&node->fs->lock);
    struct ovl_node *up = node->parent ? node->parent : node;

    ref_get(&up->refs);
    spin_unlock_irqrestore(&node->fs->lock, flags);
    return up;
}

struct ovl_node *ovl_node_add(struct ovl_node *node)
{
    struct ovl_fs *fs = node->fs;
    uint32_t flags = spin_lock_irqsave(&fs->lock);
    struct ovl_node *n = find_locked(node->parent, node->name, hash_of(node->parent, node->name));

    if (!n) {
        name_in(node);
        n = node;
    }
    spin_unlock_irqrestore(&fs->lock, flags);
    return n;
}

void ovl_forget(struct ovl_node *node, int last)
{
    uint32_t flags = spin_lock_irqsave(&node->fs->lock);

    name_out(node);
    node->ended = last ? OVL_ENDED : OVL_UNNAMED;
    spin_unlock_irqrestore(&node->fs->lock, flags);
}

void ovl_node_move(struct ovl_node *node, struct ovl_node *dir, char *name)
{
    struct ovl_fs *fs = node->fs;
    struct ovl_node *old = node->parent;
    char *was = node->name;
    uint32_t flags;

    ref_get(&dir->refs);
    flags = spin_lock_irqsave(&fs->lock);
    if (node->prev) {
        chain_out(node); /* `prev` stays set, for `ovl_dir_removed` */
    }
    node->parent = dir;
    node->name = name;
    name_in(node);
    if (old != dir) {
        vfs_seq_dir_moved();
    }
    spin_unlock_irqrestore(&fs->lock, flags);
    name_free(node, was);
    drop(NULL, old);
}

void ovl_hold(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    ref_get(&((struct ovl_node *)node)->refs);
}

/** The `hold_unless_gone` of the overlay. */
static int ovl_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_get_live(&((struct ovl_node *)node)->refs);
}

void ovl_put(struct vfs_mount *mnt, void *node)
{
    drop(mnt, node);
}

/** The `put_unless_last` of the overlay: 1 with one hold fewer, or 0 with
 * nothing changed for the last, whose put puts the backing nodes. */
static int ovl_put_unless_last(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_put_unless_last(&((struct ovl_node *)node)->refs);
}

/** The `dir_removed` of the overlay: only the root has no name otherwise. */
static int ovl_dir_removed(const void *dir)
{
    const struct ovl_node *n = dir;

    return n->parent && !*(struct ovl_node * *const volatile *)&n->prev;
}

/** Build the path relative to the overlay's root while the name is live. */
static int ovl_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct ovl_node *n = node;
    struct ovl_fs *fs = n->fs;
    uint32_t end = cap, len, flags;
    int rc = 0;

    if (cap < 2) {
        return -ENAMETOOLONG;
    }
    buf[--end] = 0;
    flags = spin_lock_irqsave(&fs->lock);
    while (n != mnt->root) {
        if (!n->prev) {
            rc = -ENOENT;
            break;
        }
        len = (uint32_t)k_strlen(n->name);
        if (len >= end) {
            rc = -ENAMETOOLONG;
            break;
        }
        end -= len;
        k_memcpy(buf + end, n->name, len);
        buf[--end] = '/';
        n = n->parent;
    }
    spin_unlock_irqrestore(&fs->lock, flags);
    if (rc) {
        return rc;
    }
    if (end == cap - 1) {
        buf[--end] = '/';
    }
    k_memmove(buf, buf + end, cap - end);
    return 0;
}

/* The put of a node that others hold leaves its parent alone. */
int overlay_put_writes_nothing(const void *node)
{
    const struct ovl_node *n = node;
    struct ovl_fs *fs = n->fs;
    uint32_t flags = spin_lock_irqsave(&fs->lock);
    int nothing = 1;
    unsigned i;

    for (; n && nothing && n->refs < 2; n = n->parent) {
        for (i = 0; i < fs->layers && nothing; i++) {
            nothing = !n->real[i] || !closes(fs, i) ||
                      ext2_put_writes_nothing(vfs_mount_base(fs->layer[i].mnt), n->real[i]);
        }
    }
    spin_unlock_irqrestore(&fs->lock, flags);
    return nothing;
}

void ovl_node_ops(struct vfs_ops *ops)
{
    ops->hold = ovl_hold;
    ops->hold_unless_gone = ovl_hold_unless_gone;
    ops->put = ovl_put;
    ops->put_unless_last = ovl_put_unless_last;
    ops->dir_removed = ovl_dir_removed;
    ops->path = ovl_path;
}
