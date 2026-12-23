/* The overlay's nodes: the table that finds one by its directory and name,
 * the holds that keep one, and the uses that say when a backing file on ext2
 * has had its last close. */

#include "overlay.h"

#include "../ext2.h"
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

/** Whether layer `i` of `fs` is on ext2, whose inodes the overlay holds twice
 * while it uses them (`ovl_real_set`). */
static int closes(const struct ovl_fs *fs, unsigned i)
{
    return fs->layer[i].mnt && fs->layer[i].mnt->type == &vfs_ext2_type;
}

void ovl_real_set(struct ovl_node *n, unsigned i, void *real)
{
    if (closes(n->fs, i)) {
        ext2_kept(real, 1);
    }
    n->real[i] = real;
}

/** Hold for a use the backing nodes of `n` whose last close counts. */
static void use_real(struct ovl_node *n)
{
    struct ovl_fs *fs = n->fs;
    unsigned i;

    for (i = 0; fs->counted && i < fs->layers; i++) {
        if (n->real[i] && closes(fs, i)) {
            struct vfs_ref r;

            r.mnt = fs->layer[i].mnt;
            r.node = n->real[i];
            vfs_ref_hold(&r);
        }
    }
}

/** Give back the holds of `use_real`, with `upper` what `real[0]` was at the
 * end of the use, since a copy-up in a later one may have set it. */
static void unuse_real(struct ovl_node *n, void *upper)
{
    struct ovl_fs *fs = n->fs;
    unsigned i;

    for (i = 0; fs->counted && i < fs->layers; i++) {
        if (closes(fs, i)) {
            ovl_put_real(fs->layer[i].mnt, i ? n->real[i] : upper);
        }
    }
}

/** Count one more use of `n`, which the caller has a hold on. The first takes
 * the hold all uses share, and is a use of the parent. Under `fs->lock`. */
static void use_add(struct ovl_node *n)
{
    for (; n && ref_add(&n->uses, 1u) == 0; n = n->parent) {
        ref_get(&n->refs);
        use_real(n);
    }
}

/** `use_add` for a node found with no hold: 1, or 0 when its last hold has
 * gone. Under `fs->lock`. */
static int use_found(struct ovl_node *n)
{
    if (!ref_get_live(&n->refs)) {
        return 0;
    }
    use_add(n);
    (void)ref_put(&n->refs); /* the uses have one now */
    return 1;
}

/** Take `n` out of the table, if it is in it. Under `fs->lock`. */
static void name_out(struct ovl_node *n)
{
    if (n->prev) {
        *n->prev = n->next;
        if (n->next) {
            n->next->prev = n->prev;
        }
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

/** Free a node a grace period after its last hold (`ref_drop`). */
static void node_free(struct rcu_head *head)
{
    struct ovl_node *n = (struct ovl_node *)head;

    if (n->name != first_name(n)) {
        kfree(n->name);
    }
    kfree(n);
}

/** Give back one of `n->refs`. The last takes the name out of the table, puts
 * the backing nodes and gives back the hold on the parent, which may be the
 * last of that one too. */
static void ref_drop(struct ovl_node *n)
{
    while (n && ref_put(&n->refs)) {
        struct ovl_fs *fs = n->fs;
        struct ovl_node *parent = n->parent;
        uint32_t flags = spin_lock_irqsave(&fs->lock);
        unsigned i;

        name_out(n);
        spin_unlock_irqrestore(&fs->lock, flags);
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
    n->uses = 1;
    n->refs = 1;
    n->end = fs->layers;
    n->name = first_name(n);
    k_memcpy(n->name, name, len + 1u);
    if (parent) {
        n->parent = parent;
        ref_get(&parent->refs);
        ovl_hold(NULL, parent);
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
        if (n->hash == hash && n->parent == parent && ovl_equal(n->name, name) && use_found(n)) {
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

    use_add(up);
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

void ovl_forget(struct ovl_node *node)
{
    uint32_t flags = spin_lock_irqsave(&node->fs->lock);

    name_out(node);
    spin_unlock_irqrestore(&node->fs->lock, flags);
}

/* The caller uses the node, so it has a use of its parent as well as a hold on
 * it, and the new parent gets both. */
void ovl_node_move(struct ovl_node *node, struct ovl_node *dir, char *name)
{
    struct ovl_fs *fs = node->fs;
    struct ovl_node *old = node->parent;
    char *was = node->name;
    uint32_t flags;

    ref_get(&dir->refs);
    ovl_hold(NULL, dir);
    flags = spin_lock_irqsave(&fs->lock);
    name_out(node);
    node->parent = dir;
    node->name = name;
    name_in(node);
    spin_unlock_irqrestore(&fs->lock, flags);
    if (was != first_name(node)) {
        kfree(was);
    }
    ovl_put(NULL, old);
    ref_drop(old);
}

void ovl_hold(struct vfs_mount *mnt, void *node)
{
    struct ovl_node *n = node;
    uint32_t flags;

    (void)mnt;
    if (!ref_get_live(&n->uses)) {
        flags = spin_lock_irqsave(&n->fs->lock);
        use_add(n);
        spin_unlock_irqrestore(&n->fs->lock, flags);
    }
}

/** The `hold_unless_gone` of the overlay. */
static int ovl_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    struct ovl_node *n = node;
    uint32_t flags;
    int held = 1;

    (void)mnt;
    if (!ref_get_live(&n->uses)) {
        flags = spin_lock_irqsave(&n->fs->lock);
        held = use_found(n);
        spin_unlock_irqrestore(&n->fs->lock, flags);
    }
    return held;
}

/* The last use ends that of the parent too, once the backing nodes of this one
 * are put, and leaves the node to the name cache or to nobody. */
void ovl_put(struct vfs_mount *mnt, void *node)
{
    struct ovl_node *n = node;

    (void)mnt;
    while (n && !ref_put_unless_last(&n->uses)) {
        struct ovl_node *up;
        void *upper;
        uint32_t flags = spin_lock_irqsave(&n->fs->lock);
        int last = ref_put(&n->uses);

        up = n->parent;
        upper = n->real[0];
        spin_unlock_irqrestore(&n->fs->lock, flags);
        if (!last) {
            break;
        }
        unuse_real(n, upper);
        ref_drop(n);
        n = up;
    }
}

/** The `put_unless_last` of the overlay: 1 with one use fewer, or 0 with
 * nothing changed for the last, whose put may put a backing node. */
static int ovl_put_unless_last(struct vfs_mount *mnt, void *node)
{
    struct ovl_node *n = node;

    (void)mnt;
    return ref_put_unless_last(&n->uses);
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

/* A hold of the name cache is no use where uses are counted. The cache took
 * it with `hold` while its caller used the node too, so the use it gives up
 * here is not the last; and it gives the hold back with `put`, which ends a
 * use, so it takes one first. */
void overlay_name_held(void *node, int delta)
{
    struct ovl_node *n = node;

    if (!n->fs->counted) {
        return;
    }
    if (delta > 0) {
        ref_get(&n->refs);
        (void)ref_put(&n->uses);
    } else {
        ovl_hold(NULL, n);
        (void)ref_put(&n->refs);
    }
}

/* A node in use ends with none of the cache's holds, nor does one above it. */
int overlay_put_writes_nothing(const void *node)
{
    const struct ovl_node *n = node;
    struct ovl_fs *fs = n->fs;
    uint32_t flags;
    int nothing = 1;
    unsigned i;

    if (!fs->counted) {
        return 1;
    }
    flags = spin_lock_irqsave(&fs->lock);
    for (; n && nothing && !n->uses; n = n->parent) {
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
