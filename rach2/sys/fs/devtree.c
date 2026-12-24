/* The directories and symbolic links that root makes under /dev, as Linux's
 * devtmpfs keeps what udev makes there (devtree.h). */
#include "devtree.h"

#include "../irq.h"
#include "fd.h"
#include "krffs.h"
#include "synthfs.h"
#include "walkseq.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../proc/process.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/kuser.h"
#include "../lib/spinlock.h"
#include "../syscall_internal.h"

#define DT_IFDIR 0040000u
#define DT_IFLNK 0120000u
#define DT_IFMT  0170000u

/* An entry: a node of the list of all of them, in the order they were made, of
 * the chain of its name and of that of its id, which a removed one stays on
 * while something holds it. */
struct devtree_node {
    struct devtree_node *next, *prev;
    struct devtree_node *name_next;
    struct devtree_node *id_next;
    uint32_t holds;   /* of `devtree_hold` */
    uint32_t entries; /* a directory's, the directories among them in `subdirs` */
    uint32_t subdirs;
    int removed;
    int id;        /* above 0, never given twice */
    int parent;    /* DEVTREE_ROOT, DEVTREE_ROW(r) or a directory's id */
    uint32_t mode; /* DT_IFDIR or DT_IFLNK and the permission bits */
    uint32_t uid;
    uint32_t gid;
    char *name;   /* from the heap, NUL-terminated */
    char *target; /* a link's text from the heap, NULL for a directory */
    int64_t atime, mtime, ctime;
    int64_t atime_ns, mtime_ns, ctime_ns;
};

#define CHAINS 256u /* of each table, a power of two */

/* The list, by rising ids, the tables, and what the entries hold. The helpers
 * here run under `nodes_lock`, and the functions of devtree.h take it, for a
 * chain or two at a time, since every walk below a made directory does. */
static struct spinlock nodes_lock = SPINLOCK_INIT_NAMED("devtree");
static struct devtree_node *nodes, *last;
static struct devtree_node *names[CHAINS];
static struct devtree_node *ids[CHAINS];
static int next_id = 1;
static int count;

/** The entry `id`, there or removed and held, or NULL. */
static struct devtree_node *by_id_held(int id)
{
    struct devtree_node *n = ids[(uint32_t)id % CHAINS];

    while (n && n->id != id) {
        n = n->id_next;
    }
    return n;
}

/** The entry `id`, or NULL for none and for a removed one. */
static struct devtree_node *by_id(int id)
{
    struct devtree_node *n = by_id_held(id);

    return n && !n->removed ? n : 0;
}

/** The chain of the `len` bytes at `name` in `parent`. */
static struct devtree_node **name_chain(int parent, const char *name, uint32_t len)
{
    uint32_t hash = 2166136261u ^ (uint32_t)parent;

    while (len-- > 0) {
        hash = (hash ^ (unsigned char)*name++) * 16777619u;
    }
    return &names[(hash ^ (hash >> 16)) % CHAINS];
}

/** Whether the `len` bytes at `s` are the string `name`. */
static int same_name(const char *name, const char *s, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (name[i] != s[i] || name[i] == '\0') {
            return 0;
        }
    }
    return name[len] == '\0';
}

/** The entry `len` bytes at `name` names in `parent`, or NULL. */
static struct devtree_node *find(int parent, const char *name, uint32_t len)
{
    struct devtree_node *n;

    for (n = *name_chain(parent, name, len); n; n = n->name_next) {
        if (n->parent == parent && same_name(n->name, name, len)) {
            return n;
        }
    }
    return 0;
}

/** Whether `parent` is /dev, a row of its table, or a directory here. */
static int parent_valid(int parent)
{
    struct devtree_node *d;

    if (parent == DEVTREE_ROOT) {
        return 1;
    }
    if (parent < 0) {
        return synth_dev_dir_at(DEVTREE_ROW(0) - parent) != 0;
    }
    d = by_id(parent);
    return d && (d->mode & DT_IFMT) == DT_IFDIR;
}

/** Count the entry `n` in, by 1, or out, by -1, of its parent when that is a
 * directory made here. */
static void count_in(const struct devtree_node *n, int by)
{
    struct devtree_node *d = n->parent > 0 ? by_id(n->parent) : 0;

    if (d) {
        d->entries += (uint32_t)by;
        d->subdirs += (n->mode & DT_IFMT) == DT_IFDIR ? (uint32_t)by : 0;
    }
}

/** Put the entry `n` on the chain of its name in its parent. */
static void name_in(struct devtree_node *n)
{
    struct devtree_node **chain = name_chain(n->parent, n->name, (uint32_t)k_strlen(n->name));

    n->name_next = *chain;
    *chain = n;
    count_in(n, 1);
}

/** Take the entry `n` off the chain of its name. */
static void name_out(const struct devtree_node *n)
{
    struct devtree_node **at = name_chain(n->parent, n->name, (uint32_t)k_strlen(n->name));

    while (*at != n) {
        at = &(*at)->name_next;
    }
    *at = n->name_next;
    count_in(n, -1);
}

/** Take the entry `n` off the chain of its id. */
static void id_out(const struct devtree_node *n)
{
    struct devtree_node **at = &ids[(uint32_t)n->id % CHAINS];

    while (*at != n) {
        at = &(*at)->id_next;
    }
    *at = n->id_next;
}

/** Set the times of `n` that `which` chooses, 1 for access, 2 for
 * modification and 4 for change, to now. */
static void stamp(struct devtree_node *n, int which)
{
    int64_t s, ns;

    get_current_time(&s, &ns);
    if (which & 1) {
        n->atime = s;
        n->atime_ns = ns;
    }
    if (which & 2) {
        n->mtime = s;
        n->mtime_ns = ns;
    }
    if (which & 4) {
        n->ctime = s;
        n->ctime_ns = ns;
    }
}

/** Stamp the modification and change times of the directory `parent` when
 * it is one made here. */
static void stamp_dir(int parent)
{
    struct devtree_node *d = parent > 0 ? by_id(parent) : 0;

    if (d) {
        stamp(d, 6);
    }
}

/** Remove the entry `n`, and return it for the caller to free (`node_free`), or
 * NULL when something holds it, whose last `devtree_put` frees it. */
static struct devtree_node *drop(struct devtree_node *n)
{
    name_out(n);
    *(n->prev ? &n->prev->next : &nodes) = n->next;
    *(n->next ? &n->next->prev : &last) = n->prev;
    n->removed = 1;
    count--;
    if (n->holds > 0) {
        return 0;
    }
    id_out(n);
    return n;
}

/** Free the entry `n`, which is on no chain, or NULL, with its texts. */
static void node_free(struct devtree_node *n)
{
    if (n) {
        kfree(n->name);
        kfree(n->target);
    }
    kfree(n);
}

/** A copy of the `len` bytes at `s` from the heap, NUL-terminated, or NULL. */
static char *copy_text(const char *s, uint32_t len)
{
    char *c = kmalloc(len + 1);

    if (c) {
        k_memcpy(c, s, len);
        c[len] = '\0';
    }
    return c;
}

int devtree_child(int parent, const char *name, uint32_t len)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    struct devtree_node *n = find(parent, name, len);
    int id = n ? n->id : 0;

    spin_unlock_irqrestore(&nodes_lock, flags);
    return id;
}

/** `devtree_resolve`, under the lock. */
static int resolve(const char *rel, uint32_t len)
{
    const char *p = rel, *end = rel + len, *comp;
    struct devtree_node *n = 0;
    int parent = DEVTREE_ROOT, row;
    uint32_t clen;

    while (p < end) {
        while (p < end && *p == '/') {
            p++;
        }
        if (p == end) {
            break;
        }
        comp = p;
        while (p < end && *p != '/') {
            p++;
        }
        clen = (uint32_t)(p - comp);
        if (n && (n->mode & DT_IFMT) != DT_IFDIR) {
            return -ENOTDIR;
        }
        if (parent <= DEVTREE_ROOT && !n &&
            (row = synth_dev_dir_child(parent == DEVTREE_ROOT ? -1 : DEVTREE_ROW(0) - parent, comp,
                                       (int)clen)) >= 0) {
            parent = DEVTREE_ROW(row);
            continue;
        }
        n = find(parent, comp, clen);
        if (!n) {
            return -ENOENT;
        }
        parent = n->id;
    }
    return n ? n->id : -ENOENT;
}

int devtree_resolve(const char *rel, uint32_t len)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    int id = resolve(rel, len);

    spin_unlock_irqrestore(&nodes_lock, flags);
    return id;
}

int devtree_hold(int id)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    struct devtree_node *n = by_id_held(id);

    if (n) {
        n->holds++;
    }
    spin_unlock_irqrestore(&nodes_lock, flags);
    return n ? 0 : -ENOENT;
}

void devtree_put(int id)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    struct devtree_node *n = by_id_held(id);
    int gone = --n->holds == 0 && n->removed;

    if (gone) {
        id_out(n);
    }
    spin_unlock_irqrestore(&nodes_lock, flags);
    node_free(gone ? n : 0);
}

int devtree_is_dir(int id)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    struct devtree_node *n = by_id(id);
    int is = !n ? -ENOENT : (n->mode & DT_IFMT) == DT_IFDIR;

    spin_unlock_irqrestore(&nodes_lock, flags);
    return is;
}

/** `devtree_attr` of the entry `n`, under the lock. */
static void attr_of(const struct devtree_node *n, struct devtree_attr *a)
{
    k_memset(a, 0, sizeof(*a));
    a->mode = n->mode;
    a->uid = n->uid;
    a->gid = n->gid;
    a->ino = DEVTREE_INO_BASE + (uint32_t)n->id;
    a->nlink = n->removed ? 0 : n->target ? 1 : 2 + n->subdirs;
    a->size = n->target ? (uint32_t)k_strlen(n->target) : 0;
    a->atime = n->atime;
    a->mtime = n->mtime;
    a->ctime = n->ctime;
    a->atime_ns = n->atime_ns;
    a->mtime_ns = n->mtime_ns;
    a->ctime_ns = n->ctime_ns;
}

int devtree_attr(int id, struct devtree_attr *a)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    const struct devtree_node *n = by_id_held(id);

    if (n) {
        attr_of(n, a);
    }
    spin_unlock_irqrestore(&nodes_lock, flags);
    return n ? 0 : -ENOENT;
}

int devtree_readlink(int id, char *buf, uint32_t cap)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    const struct devtree_node *n = by_id_held(id);
    int len = !n ? -ENOENT : !n->target ? -EINVAL : (int)k_strlen(n->target);

    if (len > 0) {
        k_memcpy(buf, n->target, (uint32_t)len < cap ? (uint32_t)len : cap);
    }
    spin_unlock_irqrestore(&nodes_lock, flags);
    return len;
}

/** `devtree_path`, under the lock. */
static void path_of(int id, char *out, int cap)
{
    const struct devtree_node *chain[64];
    const struct devtree_node *n = by_id(id);
    const struct synth_dev_dir *row = 0;
    int depth = 0, pos = 0, i;
    const char *part;

    if (cap <= 0) {
        return;
    }
    while (n && depth < 64) {
        chain[depth++] = n;
        if (n->parent <= 0) {
            break;
        }
        n = by_id(n->parent);
    }
    if (!n || depth == 0 || n->parent > 0) {
        k_strncpy(out, "/", (size_t)cap);
        out[cap - 1] = '\0';
        return;
    }
    if (n->parent < 0) {
        row = synth_dev_dir_at(DEVTREE_ROW(0) - n->parent);
    }
    for (i = -2; i < depth; i++) {
        part = i == -2 ? "/dev" : i == -1 ? (row ? row->name : 0) : chain[depth - 1 - i]->name;
        if (!part) {
            continue;
        }
        if (i != -2 && pos < cap - 1) {
            out[pos++] = '/';
        }
        while (*part && pos < cap - 1) {
            out[pos++] = *part++;
        }
    }
    out[pos] = '\0';
}

void devtree_path(int id, char *out, int cap)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);

    path_of(id, out, cap);
    spin_unlock_irqrestore(&nodes_lock, flags);
}

int devtree_dirent(int parent, int from, char *name, uint32_t *ino, uint8_t *dtype)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    const struct devtree_node *was = from > 0 ? by_id(from - 1) : 0;
    const struct devtree_node *e = was ? was->next : nodes;
    int id = 0;

    while (e && (e->parent != parent || e->id < from)) {
        e = e->next;
    }
    if (e) {
        id = e->id;
        k_memcpy(name, e->name, k_strlen(e->name) + 1);
        *ino = DEVTREE_INO_BASE + (uint32_t)e->id;
        *dtype = (uint8_t)(((e->mode & DT_IFMT) >> 12) & 017);
    }
    spin_unlock_irqrestore(&nodes_lock, flags);
    return id;
}

/** Put the filled entry `n` last in the list, under the lock: its id, or
 * -errno as `devtree_make` with nothing changed. */
static int link_node(struct devtree_node *n)
{
    if (!parent_valid(n->parent)) {
        return -ENOENT;
    }
    if (count >= DEVTREE_MAX) {
        return -ENOSPC;
    }
    if (find(n->parent, n->name, (uint32_t)k_strlen(n->name))) {
        return -EEXIST;
    }
    n->id = next_id++;
    stamp(n, 7);
    n->prev = last;
    *(last ? &last->next : &nodes) = n;
    last = n;
    n->id_next = ids[(uint32_t)n->id % CHAINS];
    ids[(uint32_t)n->id % CHAINS] = n;
    name_in(n);
    count++;
    stamp_dir(n->parent);
    return n->id;
}

int devtree_make(int parent, const char *name, uint32_t mode, const char *target, uint32_t uid,
                 uint32_t gid)
{
    struct devtree_node *n;
    uint32_t len = (uint32_t)k_strlen(name), flags;
    uint32_t tlen = target ? (uint32_t)k_strlen(target) : 0;
    int id;

    if (len == 0 || (len == 1 && name[0] == '.') ||
        (len == 2 && name[0] == '.' && name[1] == '.')) {
        return -EINVAL;
    }
    if (len > 255 || tlen > 4095) {
        return -ENAMETOOLONG;
    }
    n = kzalloc(sizeof(*n));
    if (n) {
        n->name = copy_text(name, len);
        n->target = target ? copy_text(target, tlen) : 0;
    }
    if (!n || !n->name || (target && !n->target)) {
        node_free(n);
        return -ENOMEM;
    }
    n->parent = parent;
    n->mode = (target ? DT_IFLNK | 0777u : DT_IFDIR | (mode & 07777u));
    n->uid = uid;
    n->gid = gid;
    vfs_seq_begin_as(WALK_TABLES);
    flags = spin_lock_irqsave(&nodes_lock);
    id = link_node(n);
    spin_unlock_irqrestore(&nodes_lock, flags);
    vfs_seq_end_as(WALK_TABLES);
    if (id < 0) {
        node_free(n);
    }
    return id;
}

/** Whether `devtree_remove` may take the entry `n`, NULL for none: 0, or its
 * errno. */
static int remove_refusal(const struct devtree_node *n, int dir)
{
    int isdir = n && (n->mode & DT_IFMT) == DT_IFDIR;

    if (!n) {
        return -ENOENT;
    }
    if (dir != isdir) {
        return dir ? -ENOTDIR : -EISDIR;
    }
    return n->entries > 0 ? -ENOTEMPTY : 0;
}

int devtree_remove(int parent, const char *name, int dir)
{
    struct devtree_node *n;
    uint32_t flags;
    int rc;

    vfs_seq_begin_as(WALK_TABLES);
    flags = spin_lock_irqsave(&nodes_lock);
    n = find(parent, name, (uint32_t)k_strlen(name));
    rc = remove_refusal(n, dir);
    n = rc == 0 ? drop(n) : 0;
    if (rc == 0) {
        stamp_dir(parent);
    }
    spin_unlock_irqrestore(&nodes_lock, flags);
    vfs_seq_end_as(WALK_TABLES);
    node_free(n);
    return rc;
}

/** Whether the directory `id` is `to` or one of its ancestors. */
static int above(int id, int to)
{
    struct devtree_node *d;

    while (to > 0) {
        if (to == id) {
            return 1;
        }
        d = by_id(to);
        to = d ? d->parent : DEVTREE_ROOT;
    }
    return 0;
}

/**
 * What rename(2) answers for moving `src` into `to` over `dst`, either of
 * them NULL for none, before anything moves: 1 to go on, 0 for a source
 * that is its own destination, which moves nothing, or the negative errno
 * `devtree_rename` lists.
 */
static int rename_refusal(const struct devtree_node *src, int to, const struct devtree_node *dst,
                          int how)
{
    int isdir = src && (src->mode & DT_IFMT) == DT_IFDIR;

    if (!src || !parent_valid(to)) {
        return -ENOENT;
    }
    if ((how & DEVTREE_DIR) && !isdir) {
        return -ENOTDIR;
    }
    if (src == dst) {
        return 0;
    }
    if (isdir && above(src->id, to)) {
        return -EINVAL;
    }
    if (!dst) {
        return 1;
    }
    if (how & DEVTREE_NOREPLACE) {
        return -EEXIST;
    }
    if (isdir != ((dst->mode & DT_IFMT) == DT_IFDIR)) {
        return isdir ? -ENOTDIR : -EISDIR;
    }
    return dst->entries > 0 ? -ENOTEMPTY : 1;
}

int devtree_rename(int from, const char *oname, int to, const char *nname, int how)
{
    uint32_t nlen = (uint32_t)k_strlen(nname), flags;
    struct devtree_node *src, *dst, *gone = 0;
    char *name, *was;
    int rc;

    if (nlen > 255) {
        return -ENAMETOOLONG;
    }
    name = copy_text(nname, nlen);
    if (!name) {
        return -ENOMEM;
    }
    vfs_seq_begin_as(WALK_TABLES);
    flags = spin_lock_irqsave(&nodes_lock);
    src = find(from, oname, (uint32_t)k_strlen(oname));
    dst = find(to, nname, nlen);
    rc = rename_refusal(src, to, dst, how);
    if (rc == 1) {
        if (dst) {
            gone = drop(dst);
        }
        name_out(src);
        was = src->name;
        src->name = name;
        src->parent = to;
        name = was;
        name_in(src);
        stamp(src, 4);
        stamp_dir(from);
        stamp_dir(to);
    }
    spin_unlock_irqrestore(&nodes_lock, flags);
    vfs_seq_end_as(WALK_TABLES);
    kfree(name);
    node_free(gone);
    return rc == 1 ? 0 : rc;
}

int devtree_setattr(int id, const struct devtree_attr *was, uint32_t mode, uint32_t uid,
                    uint32_t gid)
{
    uint32_t flags = spin_lock_irqsave(&nodes_lock);
    struct devtree_node *n = by_id_held(id);
    int rc = !n                                                                 ? -ENOENT
             : n->mode != was->mode || n->uid != was->uid || n->gid != was->gid ? -EAGAIN
                                                                                : 0;

    if (rc == 0) {
        if (mode != (uint32_t)-1) {
            n->mode = (n->mode & DT_IFMT) | (mode & 07777u);
        }
        n->uid = uid != (uint32_t)-1 ? uid : n->uid;
        n->gid = gid != (uint32_t)-1 ? gid : n->gid;
        stamp(n, 4);
    }
    spin_unlock_irqrestore(&nodes_lock, flags);
    return rc;
}
