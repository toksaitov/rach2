/* The lifetime, attributes and names of nodes named by a FUSE daemon. */

#include "fusefs.h"

#include "../../io/inotify.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/rcu.h"
#include "../../lib/refcount.h"
#include "../../mm/kheap.h"
#include "../../proc/ns.h"
#include "../walkseq.h"

/* The most nodes a mount keeps for the failures they have to tell. */
#define FUSE_KEPT_MOST 256u

/** Return 1 when two terminated names match. */
static int same_name(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Whether `name` is "." or "..", which the cache of names never keeps. */
static int dot_name(const char *name)
{
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

/** The bucket of the mount's table of nodes that holds identity `id`. */
static struct fuse_node **node_bucket(struct fuse_fs *fs, uint64_t id)
{
    return &fs->nodes[((uint32_t)id ^ (uint32_t)(id >> 32)) & (FUSE_NODE_BUCKETS - 1u)];
}

struct fuse_node *fuse_node_find(struct fuse_fs *fs, uint64_t id)
{
    struct fuse_node *n;

    for (n = *node_bucket(fs, id); n && (n->id != id || n->stale); n = n->next) {
    }
    return n;
}

int fuse_node_permission(const struct fuse_node *n)
{
    return n->stale ? -EIO : fuse_permission(n->fs);
}

int fuse_room_make(struct fuse_room *room)
{
    if (!room->node) {
        room->node = kzalloc(sizeof(*room->node));
    }
    if (!room->forget) {
        room->forget = kzalloc(sizeof(*room->forget));
    }
    return room->node && room->forget ? 0 : -ENOMEM;
}

void fuse_room_free(struct fuse_room *room)
{
    kfree(room->node);
    kfree(room->forget);
    room->node = NULL;
    room->forget = NULL;
}

/** Add a node to the mount's table of held identities, in `room`, whose two
 * records are the node's from then on, and return it; or NULL when `room` has
 * no blank node. */
static struct fuse_node *node_new(struct fuse_fs *fs, uint64_t id, uint32_t type,
                                  struct fuse_room *room)
{
    struct fuse_node **bucket = node_bucket(fs, id);
    struct fuse_node *n = room->node;

    if (!n) {
        return NULL;
    }
    n->forget = room->forget;
    room->node = NULL;
    room->forget = NULL;
    n->fs = fs;
    n->id = id;
    n->type = type;
    n->ended_before = fs->ended_version;
    n->refs = 1;
    n->next = *bucket;
    n->link = bucket;
    if (n->next) {
        n->next->link = &n->next;
    }
    *bucket = n;
    return n;
}

struct fuse_node *fuse_root(struct fuse_fs *fs, uint32_t mode)
{
    struct fuse_room room = {NULL, NULL};
    struct fuse_node *n;

    if (fuse_room_make(&room) != 0) {
        fuse_room_free(&room);
        return NULL;
    }
    n = node_new(fs, FUSE_ROOT, FUSE_MODE_DIR, &room);
    n->attr.mode = FUSE_MODE_DIR | (mode & ~FUSE_MODE_TYPE);
    n->attr.ino = FUSE_ROOT;
    n->attr.nlink = 1;
    n->attr_known = 1;
    return n;
}

void fuse_hold(struct vfs_mount *mnt, void *node)
{
    struct fuse_node *n = node;

    (void)mnt;
    ref_get(&n->refs);
}

int fuse_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_get_live(&((struct fuse_node *)node)->refs);
}

int fuse_put_unless_last(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    return ref_put_unless_last(&((struct fuse_node *)node)->refs);
}

/** Free the node whose record is at `head`, once no walk can read it. */
static void node_free(struct rcu_head *head)
{
    kfree(head);
}

/** Count a change as the attributes of `n` go, if any was made here: an entry
 * asked for before this may be older than what the daemon has
 * (`entry_attrs`). The node's own last count does not tell that, since the
 * last bytes of a file may reach the daemon after it. */
static void attrs_end(const struct fuse_node *n)
{
    if (n->attr_version) {
        n->fs->ended_version = ++n->fs->attr_version;
    }
}

/** Free the records of names from `*at` on, none of a request still out. */
static void gone_free(struct fuse_gone **at)
{
    struct fuse_gone *g;

    while ((g = *at) != NULL) {
        *at = g->next;
        kfree(g);
    }
}

/** End the node `n`, whose last hold has gone, under the lock: its parent, or
 * the one it had, whose hold is the caller's from here, or NULL. The watches of
 * a file with no name left end, unless its number is another file's by now. */
static struct fuse_node *node_end(struct fuse_node *n)
{
    struct fuse_node *parent = n->parent ? n->parent : n->up;

    if (n->removed && !n->stale && n->fs->mnt) {
        inotify_gone(n->fs->mnt, n->attr.ino);
    }
    attrs_end(n);
    *n->link = n->next;
    if (n->next) {
        n->next->link = n->link;
    }
    fuse_made_drop(n);
    fuse_cache_free(n);
    gone_free(&n->gone);
    fuse_forget(n->fs->conn, n->forget, n->id, n->lookups);
    call_rcu(&n->rcu, node_free);
    return parent;
}

/** Give a hold of `n`, or of NULL, back under the lock, and end it if that was
 * the last, and so its parents. */
static void node_put(struct fuse_node *n)
{
    while (n && ref_put(&n->refs)) {
        n = node_end(n);
    }
}

/** Leave `n` as the daemon's next entry for it finds a new node: with no
 * attributes, no times to send and no pages. */
static void node_renew(struct fuse_node *n)
{
    fuse_made_drop(n);
    attrs_end(n);
    n->ended_before = n->fs->ended_version;
    n->attr_known = 0;
    n->attr_version = 0;
    n->times_dirty = 0;
    fuse_cache_free(n);
}

/** Take the first node at `at` off the list of the kept, with its hold. */
static struct fuse_node *kept_take(struct fuse_fs *fs, struct fuse_node **at)
{
    struct fuse_node *n = *at;

    *at = n->kept_next;
    n->kept_next = NULL;
    n->kept = 0;
    fs->kept_count--;
    return n;
}

/** Whether `n`, whose last hold the caller gives back under the lock, is kept
 * for the failure it has to tell (`fuse_put`): the hold is the list's then, and
 * the node longest on a full list ends. One with no name left is not, by the
 * removals seen here or by the count of links the daemon gave, nor one whose
 * identity is another file's. */
static int node_keep(struct fuse_node *n)
{
    struct fuse_fs *fs = n->fs;
    struct fuse_node **at = &fs->kept;

    if (n->kept || n->removed || n->stale || !n->attr.nlink || n->refs != 1 || !fuse_wb_untold(n)) {
        return 0;
    }
    node_renew(n);
    while (*at) {
        at = &(*at)->kept_next;
    }
    *at = n;
    n->kept = 1;
    if (++fs->kept_count > FUSE_KEPT_MOST) {
        node_put(kept_take(fs, &fs->kept));
    }
    return 1;
}

/** Take `n`, which the daemon has named again, off the list of the kept: its
 * hold is the caller's. */
static void node_unkeep(struct fuse_node *n)
{
    struct fuse_node **at = &n->fs->kept;

    while (*at != n) {
        at = &(*at)->kept_next;
    }
    (void)kept_take(n->fs, at);
}

/** Take `n` off the list of the kept, and give the list's hold back. */
static void kept_end(struct fuse_node *n)
{
    node_unkeep(n);
    node_put(n);
}

void fuse_name_gone(struct fuse_node *n)
{
    if (n->attr.nlink) {
        n->attr.nlink = n->type == FUSE_MODE_DIR ? 0 : n->attr.nlink - 1;
    }
    if (!n->attr.nlink) {
        n->removed = 1;
        if (n->kept) {
            kept_end(n);
        }
    }
}

/* The most names that a node remembers as taken here. A DELETE comes soon after
 * the change that it tells of, if at all. */
#define FUSE_GONE_MOST 16u

/** The link that holds the record of `name` in the directory `dir` among those
 * of `n`, or the link at their end. */
static struct fuse_gone **gone_slot(struct fuse_node *n, uint64_t dir, const char *name)
{
    struct fuse_gone **at = &n->gone;

    while (*at && ((*at)->dir != dir || !same_name((const char *)(*at + 1), name))) {
        at = &(*at)->next;
    }
    return at;
}

/** Remember that a request about to go to the daemon takes `name` in `dir`
 * from `n`: the record, for `gone_end`. NULL, and nothing is remembered, for
 * no node, for one whose names nobody counts, which any but a file of the
 * writeback cache is, and when the heap has no room, so that a DELETE counts.
 * */
static struct fuse_gone *gone_begin(struct fuse_node *n, const struct fuse_node *dir,
                                    const char *name)
{
    uint32_t len = (uint32_t)k_strlen(name) + 1u, i;
    struct fuse_gone **at, *g;

    if (!n || !fuse_wb_on(n) || !(g = kmalloc(sizeof(*g) + len))) {
        return NULL;
    }
    fuse_gone_back(n, dir->id, name);
    g->next = n->gone;
    g->dir = dir->id;
    g->out = 1;
    g->told = 0;
    k_memcpy((char *)(g + 1), name, len);
    n->gone = g;
    at = &g->next;
    for (i = 1; *at && i < FUSE_GONE_MOST; i++) {
        at = &(*at)->next;
    }
    gone_free(at);
    return g;
}

/** End the record `g` that `gone_begin` gave for `n`, or NULL, with the answer
 * `rc` of the request: whether the name is gone, by the request or, when that
 * failed, by the daemon itself, whose DELETE came meanwhile. The record stays
 * for a DELETE that has yet to come. */
static int gone_end(struct fuse_node *n, struct fuse_gone *g, int rc)
{
    struct fuse_gone **at = n ? &n->gone : NULL;
    int told = g && g->told;

    if (g) {
        g->out = 0;
    }
    if (told || (g && rc != 0)) {
        while (*at != g) {
            at = &(*at)->next;
        }
        *at = g->next;
        kfree(g);
    }
    return rc == 0 || told;
}

int fuse_gone_told(struct fuse_node *n, uint64_t dir, const char *name)
{
    struct fuse_gone *g = *gone_slot(n, dir, name);

    if (g && g->out) {
        g->told = 1;
    } else if (g) {
        fuse_gone_back(n, dir, name);
    }
    return g != NULL;
}

void fuse_gone_back(struct fuse_node *n, uint64_t dir, const char *name)
{
    struct fuse_gone **at = gone_slot(n, dir, name), *g = *at;

    if (g && !g->out) {
        *at = g->next;
        kfree(g);
    }
}

int fuse_dir_removed(const void *dir)
{
    const struct fuse_node *n = dir;

    return n->type == FUSE_MODE_DIR && *(const volatile int *)&n->removed;
}

void fuse_kept_drop(struct fuse_fs *fs)
{
    while (fs->kept) {
        node_put(kept_take(fs, &fs->kept));
    }
}

void fuse_put(struct vfs_mount *mnt, void *node)
{
    struct fuse_node *n = node;
    struct fuse_conn *fc;

    if (!n || fuse_put_unless_last(mnt, n)) {
        return;
    }
    fc = n->fs->conn;
    fuse_conn_enter(fc);
    if (!node_keep(n)) {
        node_put(n);
    }
    fuse_conn_leave(fc);
}

/** Update a held directory's path component, guarding against an invalid
 * daemon reply introducing a loop in the parent references. The walks are told
 * of a directory with another parent (`vfs_seq_dir_moved`), which a rename has
 * moved, or the daemon itself, as a LOOKUP that finds it elsewhere shows. Its
 * old name, which may be kept in the cache then, is dropped, one in the same
 * directory too, as Linux moves the one dentry of a directory
 * (`d_splice_alias`, fs/dcache.c in 6.18), since a walk that came by a name the
 * directory has left would climb a `..` to another directory than it came
 * from. */
static int set_parent(struct vfs_mount *mnt, struct fuse_node *node, struct fuse_node *parent,
                      const char *name)
{
    struct fuse_node *p, *old = node->parent;
    int moves = old && parent && old != parent;

    for (p = parent; p; p = p->parent ? p->parent : p->up) {
        if (p == node) {
            return -EIO;
        }
    }
    if (moves || (old && name && !same_name(node->name, name))) {
        fuse_name_drop(old, node->name);
    }
    if (parent) {
        fuse_hold(mnt, parent);
        k_strncpy(node->name, name, sizeof(node->name));
        old = old ? old : node->up;
        node->up = NULL;
    }
    node->parent = parent;
    if (moves) {
        vfs_seq_dir_moved();
    }
    fuse_put(mnt, old);
    return 0;
}

/** Take the held directory `n`, whose name a removal or a rename has taken, out
 * of the tree. Its `..` stays the directory it was in. */
static void dir_unplace(struct fuse_node *n)
{
    struct fuse_node *up = n->parent;

    if (up) {
        fuse_hold(NULL, up);
        set_parent(NULL, n, NULL, NULL);
        n->up = up;
    }
}

/** Whether the daemon's attributes have a type and numbers in range, for use in
 * the VFS. */
static int attr_valid(const struct fuse_attr *attr)
{
    uint32_t type = attr->mode & FUSE_MODE_TYPE;

    return (type == 0010000u || type == 0020000u || type == FUSE_MODE_DIR || type == 0060000u ||
            type == FUSE_MODE_REG || type == FUSE_MODE_LINK || type == 0140000u) &&
           attr->size <= 0x7fffffffffffffffull && attr->atime_nsec < 1000000000u &&
           attr->mtime_nsec < 1000000000u && attr->ctime_nsec < 1000000000u;
}

/** Set `n` apart from the file that has its identity by now, as Linux's
 * `fuse_make_bad` does: whoever holds it gets EIO for each use, since a request
 * would reach the other file, and a write-back fails so. A directory loses its
 * place and the names kept in it. Nothing kept for its failure alone stays. */
static void node_outdate(struct vfs_mount *mnt, struct fuse_node *n)
{
    if (n->kept) {
        kept_end(n);
        return;
    }
    fuse_hold(mnt, n);
    n->stale = 1;
    if (n->type == FUSE_MODE_DIR) {
        fuse_names_drop_dir(n);
        set_parent(mnt, n, NULL, NULL);
    }
    fuse_put(mnt, n);
}

/** Take the attributes of the entry `out` of `n`, of a request sent at
 * attribute count `version`: 0 or `fuse_attr_take`'s error. When the attributes
 * of a node changed here went between the request and the beginning of `n`,
 * that node may have been this file's, and the entry older than its last WRITE.
 * `n` then keeps the attributes it has, and when it has none, as a new node or
 * one kept for its failure, it is asked for them again before their first use,
 * since with the writeback cache the size is the kernel's from then on. A node
 * that was there before the request has had this file all along, and takes the
 * answer whatever else ended. Linux counts its evictions for this (`evict_ctr`
 * of struct fuse_conn). */
static int entry_attrs(struct fuse_node *n, const struct fuse_entry_out *out, uint64_t version)
{
    int old = version < n->ended_before;
    int rc;

    if (n->attr_known && old) {
        return 0;
    }
    rc = fuse_attr_take(n, &out->attr, out->attr_valid, out->attr_valid_nsec, version, NULL);
    if (old) {
        n->attr_known = 0;
    }
    return rc;
}

/** Convert a LOOKUP, creation or READDIRPLUS entry, of a request sent at
 * attribute count `version`, into one live node and wire hold, with the
 * node's attributes taken from it (`entry_attrs`). */
int fuse_take_entry(struct fuse_node *dir, const char *name, const struct fuse_entry_out *out,
                    uint64_t version, struct fuse_room *room, void **node)
{
    struct fuse_fs *fs = dir->fs;
    struct vfs_mount *mnt = fs->mnt;
    struct fuse_node *n;
    uint32_t type = out->attr.mode & FUSE_MODE_TYPE;
    int rc = 0;

    if (!out->nodeid) {
        return -ENOENT;
    }
    n = fuse_node_find(fs, out->nodeid);
    if (n && n->id != FUSE_ROOT && attr_valid(&out->attr) &&
        (n->type != type || n->generation != out->generation)) {
        node_outdate(mnt, n);
        n = NULL;
    }
    if (!attr_valid(&out->attr) || (n && n->type != type)) {
        rc = -EIO;
    } else if (!n && !(n = node_new(fs, out->nodeid, type, room))) {
        rc = -ENOMEM;
    } else {
        if (n->kept) {
            node_unkeep(n);
        } else if (n->lookups || n->id == FUSE_ROOT) {
            fuse_hold(mnt, n);
        }
        n->lookups++;
        n->removed = 0;
        n->generation = out->generation;
        rc = entry_attrs(n, out, version);
        if (rc == 0 && type == FUSE_MODE_DIR && n->id != FUSE_ROOT && !same_name(name, "..")) {
            rc = set_parent(mnt, n, dir, name);
        }
        if (rc == 0 && node) {
            *node = n;
        } else {
            fuse_put(mnt, n);
        }
        return rc;
    }
    fuse_forget(fs->conn, room->forget, out->nodeid, 1);
    room->forget = NULL;
    return rc;
}

/**
 * Send a name operation, whose input `args` gives, that returns a newly held
 * entry, and keep the name in the cache for as long as the daemon says; a
 * LOOKUP of a node 0 is the name's absence, kept so too, and -ENOENT. A reply
 * of a daemon before 7.9 ends early and leaves the rest of the entry 0. A name
 * operation other than LOOKUP has dropped the name before it is sent, so that
 * the change it counts lets the answer in. The room of the node and of its
 * FORGET comes before the request, so that no want of memory follows what the
 * daemon has made or counted: the call would run again and find a new file
 * there. In a removed directory (`fuse_dir_removed`) nothing is sent, and the
 * answer is -ENOENT.
 */
static int entry_call(struct vfs_mount *mnt, struct fuse_node *dir, uint32_t op,
                      const struct fuse_args *args, const char *name, void **node)
{
    struct fuse_entry_out out;
    struct fuse_args call = *args;
    struct fuse_room room = {NULL, NULL};
    struct fuse_conn *fc = dir->fs->conn;
    uint32_t epoch = dir->fs->names_epoch;
    uint64_t version = dir->fs->attr_version;
    void *n;
    int rc = fuse_node_permission(dir);

    if (rc == 0) {
        rc = dir->removed ? -ENOENT : fuse_conn_ready(fc);
    }
    if (rc != 0) {
        return rc;
    }
    if (fuse_room_make(&room) != 0) {
        fuse_room_free(&room);
        return -ENOMEM;
    }
    k_memset(&out, 0, sizeof(out));
    call.out = &out;
    call.min = fuse_conn_minor(fc) < 9 ? FUSE_COMPAT_ENTRY_SIZE : sizeof(out);
    call.max = call.min;
    rc = fuse_call(fc, op, dir->id, &call);
    if (op != FUSE_LOOKUP) {
        dir->attr_until = 0;
    }
    if (rc < 0) {
        fuse_room_free(&room);
        return rc;
    }
    if (!out.nodeid && op == FUSE_LOOKUP && !dot_name(name)) {
        fuse_name_keep(dir, name, NULL, fuse_expiry(out.entry_valid, out.entry_valid_nsec), epoch);
    }
    rc = fuse_take_entry(dir, name, &out, version, &room, &n);
    fuse_room_free(&room);
    if (rc < 0) {
        return op != FUSE_LOOKUP && rc == -ENOENT ? -EIO : rc;
    }
    if (!dot_name(name)) {
        fuse_name_keep(dir, name, n, fuse_expiry(out.entry_valid, out.entry_valid_nsec), epoch);
    }
    if (node) {
        *node = n;
    } else {
        fuse_put(mnt, n);
    }
    return 0;
}

/**
 * Look a name up in the cache of names, then with LOOKUP, which a daemon
 * without FUSE_PARALLEL_DIROPS gets one at a time in a directory. A miss
 * advises the next read of the directory to use READDIRPLUS, as Linux's
 * `fuse_advise_use_readdirplus` does.
 *
 * "." is the directory itself, and ".." its held parent, or the root for
 * the root, as Linux's walk takes the dentry's parent and never asks the
 * daemon: a daemon of the low-level API, such as an AppImage's runtime,
 * has no entry "..", and answers ENOENT. That of a directory removed while
 * held is the one it was in (`up`). Only one that has had no parent here asks
 * the daemon for "..".
 */
int fuse_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_node *n;
    struct fuse_args args = {0};
    int rc, locked;

    n = !dot_name(name)      ? NULL
        : name[1] == '\0'    ? d
        : d->parent          ? d->parent
        : d->id == FUSE_ROOT ? d
                             : d->up;
    if (n) {
        rc = fuse_node_permission(d);
        if (rc == 0) {
            fuse_hold(mnt, n);
            *node = n;
        }
        return rc;
    }
    if (!dot_name(name)) {
        rc = fuse_node_permission(d);
        if (rc != 0) {
            return rc;
        }
        rc = fuse_name_find(d, name, &n);
        if (rc > 0) {
            *node = n;
            return 0;
        }
        if (rc == 0) {
            return -ENOENT;
        }
    }
    locked = fuse_dir_lock(d);
    if (locked < 0) {
        return locked;
    }
    d->advise_plus = 1;
    args.in = name;
    args.len = (uint32_t)k_strlen(name) + 1;
    rc = entry_call(mnt, d, FUSE_LOOKUP, &args, name, node);
    fuse_dir_unlock(d, locked);
    return rc;
}

/** Convert the attribute reply to the VFS format, checking its type, size
 * and subsecond times. An unmapped ID stays outside the caller's identity. */
static int import_attr(struct fuse_node *n, const struct fuse_attr *attr, struct vfs_stat *st)
{
    struct userns *ns = fuse_conn_userns(n->fs->conn);

    if ((attr->mode & FUSE_MODE_TYPE) != n->type || !attr_valid(attr)) {
        return -EIO;
    }
    k_memset(st, 0, sizeof(*st));
    st->mode = attr->mode & 0177777u;
    st->nlink = attr->nlink;
    st->uid = (uint32_t)ns_uid_to_kernel(ns, attr->uid);
    st->gid = (uint32_t)ns_gid_to_kernel(ns, attr->gid);
    st->ino = attr->ino;
    st->size = attr->size;
    st->blocks = attr->blocks;
    st->blocks_known = 1;
    st->rdev = attr->rdev;
    st->atime_sec = (int64_t)attr->atime;
    st->mtime_sec = (int64_t)attr->mtime;
    st->ctime_sec = (int64_t)attr->ctime;
    st->atime_nsec = attr->atime_nsec;
    st->mtime_nsec = attr->mtime_nsec;
    st->ctime_nsec = attr->ctime_nsec;
    return 0;
}

/** Put `fresh` in the node, for readers without the lock whole in its mode and
 * owner (`fuse_walk_attrs`) and in its number (`fuse_known_ino`). */
static void attr_store(struct fuse_node *n, const struct vfs_stat *fresh)
{
    n->attr_seq++;
    k_barrier();
    n->attr = *fresh;
    k_barrier();
    n->attr_seq++;
}

void fuse_walk_attrs(void *node, struct vfs_stat *st)
{
    const struct fuse_node *n = node;
    const volatile struct vfs_stat *attr = &n->attr;
    uint32_t seq;

    do {
        seq = n->attr_seq;
        k_barrier();
        st->mode = (attr->mode & ~FUSE_MODE_TYPE) | n->type;
        st->uid = attr->uid;
        st->gid = attr->gid;
        k_barrier();
    } while ((seq & 1u) || seq != n->attr_seq);
    st->flags = 0;
    st->flags_known = 0;
}

int fuse_known_ino(const void *node, uint64_t *ino)
{
    const struct fuse_node *n = node;
    const volatile struct vfs_stat *attr = &n->attr;
    uint32_t seq;

    if (!*(const volatile int *)&n->attr_known) {
        return -1;
    }
    do {
        seq = n->attr_seq;
        k_barrier();
        *ino = attr->ino;
        k_barrier();
    } while ((seq & 1u) || seq != n->attr_seq);
    return 0;
}

int fuse_attr_take(struct fuse_node *n, const struct fuse_attr *attr, uint64_t sec, uint32_t nsec,
                   uint64_t version, struct vfs_stat *st)
{
    uint32_t flags = fuse_conn_flags(n->fs->conn, 0);
    struct vfs_stat fresh, old = n->attr;
    int known = n->attr_known;
    int rc = import_attr(n, attr, &fresh);

    if (rc != 0) {
        return rc;
    }
    if (known && fuse_wb_on(n)) {
        fresh.size = old.size;
        fresh.mtime_sec = old.mtime_sec;
        fresh.mtime_nsec = old.mtime_nsec;
        fresh.ctime_sec = old.ctime_sec;
        fresh.ctime_nsec = old.ctime_nsec;
    }
    if (st) {
        *st = fresh;
    }
    if (known && version < n->attr_version) {
        return 0;
    }
    if (n->removing) {
        fresh.nlink = n->attr.nlink;
    }
    attr_store(n, &fresh);
    n->attr_known = 1;
    n->attr_until = version < n->attr_version ? 0 : fuse_expiry(sec, nsec);
    if (known && n->type == FUSE_MODE_REG) {
        if (old.size != fresh.size) {
            fuse_cache_drop(n, fresh.size, 0);
            if (!(flags & FUSE_EXPLICIT_INVAL_DATA)) {
                fuse_cache_drop(n, 0, 0);
            }
        } else if ((flags & FUSE_AUTO_INVAL_DATA) &&
                   (old.mtime_sec != fresh.mtime_sec || old.mtime_nsec != fresh.mtime_nsec)) {
            fuse_cache_drop(n, 0, 0);
        }
    }
    return 0;
}

void fuse_attr_changed(struct fuse_node *n)
{
    n->attr_version = ++n->fs->attr_version;
    n->attr_until = 0;
}

void fuse_read_update_size(struct fuse_node *n, uint64_t size, uint64_t version)
{
    if (n->attr_version == version && size < n->attr.size) {
        n->attr_version = ++n->fs->attr_version;
        n->attr.size = size;
    }
}

/** Get or set attributes by the request `op` with the input and the wait
 * `asked` has, taking the reply's as `fuse_attr_take` does with `version`.
 * The old reply ends at the device number. */
static int attr_call(struct fuse_node *n, uint32_t op, const struct fuse_args *asked,
                     struct vfs_stat *st, uint64_t version)
{
    struct fuse_args args = *asked;
    struct fuse_attr_out out;
    struct fuse_conn *fc = n->fs->conn;
    int rc = fuse_conn_ready(fc);

    if (rc != 0) {
        return rc;
    }
    args.out = &out;
    args.min = fuse_conn_minor(fc) < 9 ? FUSE_COMPAT_ATTR_SIZE : sizeof(out);
    args.max = args.min;
    rc = fuse_call(fc, op, n->id, &args);
    return rc < 0 ? rc : fuse_attr_take(n, &out.attr, out.valid, out.valid_nsec, version, st);
}

int fuse_making(const struct fuse_node *n)
{
    return current_proc && n->made_by == current_proc->serial;
}

/** Ask for the attributes of `n` with GETATTR, which has no body before
 * minor 9. No signal but SIGKILL ends the wait of the open that has just made
 * the file, which would fail with the file there: the caller's next try with
 * O_EXCL would find it. It needs no memory (`spare`), since many who ask take a
 * failure for a file without the property they ask for, and hold the lock of
 * its directory, which is the mount's. */
static int attr_get(struct fuse_node *n, struct vfs_stat *st)
{
    struct fuse_args args = {0};
    uint64_t in[2] = {0, 0};
    int rc = fuse_conn_ready(n->fs->conn);

    if (rc != 0) {
        return rc;
    }
    args.in = in;
    args.len = fuse_conn_minor(n->fs->conn) < 9 ? 0 : sizeof(in);
    args.wait = fuse_making(n) ? FUSE_WAIT_KILL : FUSE_WAIT_SIGNAL;
    args.spare = 1;
    return attr_call(n, FUSE_GETATTR, &args, st, n->fs->attr_version);
}

/** Count the end of a change of `n` that began with `fuse_attr_changed`, at the
 * count `version`: a reply to a request that the daemon took before the change,
 * and that comes after it, does not replace the attributes, as Linux counts
 * each it takes (`fuse_change_attributes_common`). Unless `n` has `taken` those
 * of the change's own answer they are asked for, since a reply that came
 * meanwhile may be of before the change: after a failure, when the daemon may
 * have made the change all the same, and when another change was counted, which
 * keeps the answer out (`fuse_attr_take`). */
static void attr_change_end(struct fuse_node *n, uint64_t version, int taken)
{
    if (!taken || n->attr_version != version) {
        n->attr_until = 0;
    }
    n->attr_version = ++n->fs->attr_version;
}

/** Set the attributes of `n` that `in` names with SETATTR, waiting as `wait`
 * says, after `fuse_attr_changed`. */
static int attr_set(struct fuse_node *n, const struct fuse_setattr_in *in, struct vfs_stat *st,
                    enum fuse_wait wait)
{
    struct fuse_args args = {0};
    uint64_t version = n->attr_version;
    int rc;

    args.in = in;
    args.len = sizeof(*in);
    args.wait = wait;
    rc = attr_call(n, FUSE_SETATTR, &args, st, version);
    attr_change_end(n, version, rc == 0);
    return rc;
}

int fuse_attr_update(struct fuse_node *n)
{
    struct vfs_stat st;

    if (n->attr_known && fuse_fresh(n->attr_until)) {
        return 0;
    }
    return attr_get(n, &st);
}

/** The node's attributes: those kept while they are valid, as Linux's
 * `fuse_update_get_attr` gives them, or GETATTR's. */
int fuse_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct fuse_node *n = node ? node : mnt->root;
    int rc = fuse_node_permission(n);

    if (rc != 0) {
        return rc;
    }
    if (n->attr_known && fuse_fresh(n->attr_until)) {
        *st = n->attr;
        return 0;
    }
    return attr_get(n, st);
}

int fuse_ask_access(struct fuse_node *n, int want, int use_real)
{
    struct fuse_args args = {0};
    uint32_t in[2] = {0, 0};
    int rc;

    if (n->fs->no_access) {
        return 0;
    }
    in[0] = (uint32_t)want & 7u;
    args.in = in;
    args.len = sizeof(in);
    args.real = use_real;
    rc = fuse_call(n->fs->conn, FUSE_ACCESS, n->id, &args);
    if (rc == -ENOSYS) {
        n->fs->no_access = 1;
        rc = 0;
    }
    return rc;
}

/** Translate the selected VFS attributes to FUSE validity bits and IDs. */
static void export_attr(struct fuse_setattr_in *in, const struct vfs_stat *st, int what,
                        struct userns *ns)
{
    if (what & VFS_SET_MODE) {
        in->valid |= FUSE_ATTR_MODE;
        in->mode = st->mode;
    }
    if (what & VFS_SET_UID) {
        in->valid |= FUSE_ATTR_UID;
        in->uid = ns_uid_from_kernel(ns, st->uid);
    }
    if (what & VFS_SET_GID) {
        in->valid |= FUSE_ATTR_GID;
        in->gid = ns_gid_from_kernel(ns, st->gid);
    }
    if (what & VFS_SET_SIZE) {
        in->valid |= FUSE_ATTR_SIZE;
        in->size = st->size;
    }
    if (what & VFS_SET_ATIME) {
        in->valid |= FUSE_ATTR_ATIME;
        in->atime = (uint64_t)st->atime_sec;
        in->atime_nsec = (uint32_t)st->atime_nsec;
    }
    if (what & VFS_SET_MTIME) {
        in->valid |= FUSE_ATTR_MTIME;
        in->mtime = (uint64_t)st->mtime_sec;
        in->mtime_nsec = (uint32_t)st->mtime_nsec;
    }
    if (what & VFS_SET_CTIME) {
        in->valid |= FUSE_ATTR_CTIME;
        in->ctime = (uint64_t)st->ctime_sec;
        in->ctime_nsec = (uint32_t)st->ctime_nsec;
    }
}

/** Take what a SETATTR of the fields `what` of `st` set on a file of the
 * writeback cache, whose size and times the kernel keeps: its pages are cut
 * at a new size, dirty ones too, and the times are those asked, as Linux's
 * `fuse_do_setattr` takes them. */
static void wb_set(struct fuse_node *n, int what, const struct vfs_stat *st)
{
    if (what & VFS_SET_SIZE) {
        n->attr.size = st->size;
        fuse_cache_cut(n, st->size);
    }
    if (what & VFS_SET_MTIME) {
        n->attr.mtime_sec = st->mtime_sec;
        n->attr.mtime_nsec = st->mtime_nsec;
    }
    if (what & VFS_SET_CTIME) {
        n->attr.ctime_sec = st->ctime_sec;
        n->attr.ctime_nsec = st->ctime_nsec;
    }
}

/**
 * Set attributes with SETATTR, through the open handle `f` when it is not
 * NULL, and take the reply's. A change of a regular file's size drops its
 * pages, as Linux's `fuse_do_setattr` does. With the writeback cache, a
 * truncation holds the node's write-backs off until it ends, so that no
 * WRITE of a page past the new end follows it, and any other change writes
 * the dirty pages back first, so that their WRITEs do not undo it.
 */
int fuse_set_attrs(struct fuse_node *n, struct fuse_file *f, int what, const struct vfs_stat *st)
{
    struct fuse_setattr_in in;
    struct vfs_stat after;
    uint64_t size = n->attr.size;
    int wb = fuse_wb_on(n), rc = fuse_node_permission(n);

    if (rc != 0) {
        return rc;
    }
    if (what & VFS_SET_FLAGS) {
        return -EOPNOTSUPP;
    }
    if (wb && (what & VFS_SET_SIZE)) {
        fuse_wb_lock(n);
    } else if (wb) {
        (void)fuse_writeback(n, f, 0); /* a failure leaves no WRITE to come */
    }
    k_memset(&in, 0, sizeof(in));
    export_attr(&in, st, what, fuse_conn_userns(n->fs->conn));
    if (f) {
        in.valid |= FUSE_ATTR_FH;
        in.fh = f->fh;
    }
    fuse_attr_changed(n);
    rc = attr_set(n, &in, &after, FUSE_WAIT_SIGNAL);
    if (rc == 0 && wb) {
        wb_set(n, what, st);
    } else if (rc == 0 && n->type == FUSE_MODE_REG && after.size != size) {
        fuse_cache_drop(n, 0, 0);
    }
    if (wb && (what & VFS_SET_SIZE)) {
        fuse_wb_unlock(n);
    }
    return rc;
}

int fuse_times_send(struct fuse_node *n, struct fuse_file *f)
{
    struct fuse_setattr_in in;
    struct vfs_stat after;
    int what = VFS_SET_MTIME | (fuse_conn_minor(n->fs->conn) >= 23 ? VFS_SET_CTIME : 0);

    k_memset(&in, 0, sizeof(in));
    export_attr(&in, &n->attr, what, fuse_conn_userns(n->fs->conn));
    if (f) {
        in.valid |= FUSE_ATTR_FH;
        in.fh = f->fh;
    }
    fuse_attr_changed(n);
    return attr_set(n, &in, &after, FUSE_WAIT_WRITEBACK);
}

int fuse_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    return fuse_set_attrs(node ? node : mnt->root, NULL, what, st);
}

int fuse_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    const struct fuse_node *n = node;
    uint32_t at = cap;

    if (at < 2) {
        return -ENAMETOOLONG;
    }
    buf[--at] = '\0';
    for (; n && n != mnt->root; n = n->parent) {
        uint32_t len = (uint32_t)k_strlen(n->name);

        if (at <= len) {
            return -ENAMETOOLONG;
        }
        at -= len;
        k_memcpy(buf + at, n->name, len);
        buf[--at] = '/';
    }
    if (!n) {
        return -ENOENT;
    }
    if (at == cap - 1) {
        buf[--at] = '/';
    }
    k_memmove(buf, buf + at, cap - at);
    return 0;
}

/** The umask of the caller, which a creation sends the daemon. */
static uint32_t caller_umask(void)
{
    return current_proc && current_proc->fs ? current_proc->fs->umask & 0777u : 0u;
}

/** The mode a creation of `mode` on the connection `fc` gives the daemon.
 * The mount takes modes unmasked (`sb_posixacl`), so the kernel takes away
 * the bits of the caller's umask, as Linux's FUSE does, unless the daemon
 * took FUSE_DONT_MASK, which then has the mode as asked and applies the
 * umask that each creation also carries itself. */
static uint32_t masked(const struct fuse_conn *fc, uint32_t mode)
{
    return (fuse_conn_flags(fc, 0) & FUSE_DONT_MASK) ? mode : mode & ~caller_umask();
}

int fuse_mknod(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, uint32_t rdev,
               void **node)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_args args = {0};
    uint32_t in[4] = {0, 0, 0, 0};
    int rc = fuse_conn_ready(d->fs->conn);

    if (rc != 0) {
        return rc;
    }
    in[0] = masked(d->fs->conn, mode);
    in[1] = rdev;
    in[2] = caller_umask();
    args.in = in;
    args.len = fuse_conn_minor(d->fs->conn) < 12 ? 8u : sizeof(in);
    args.data = name;
    args.data_len = (uint32_t)k_strlen(name) + 1;
    fuse_name_drop(d, name);
    return entry_call(mnt, d, FUSE_MKNOD, &args, name, node);
}

/** Make and open a regular file with CREATE, or a file with no name with
 * TMPFILE for a NULL `name`, for an open with `flags`, which the request
 * carries, as Linux's does, so that a WRITE of the new file appends or goes
 * past the host's cache as the open asked. The daemon's handle stays on the
 * new node for that open (`fuse_made_keep`), and the name in the cache. The
 * room of the node, of the handle and of what gives them back comes before the
 * request (`entry_call`). 0 with the node held in `*node`, or a negative errno,
 * ENOSYS when the daemon has no such request. */
static int create_open(struct fuse_node *d, const char *name, uint32_t mode, int flags, void **node)
{
    struct fuse_args args = {0};
    struct fuse_create_in in;
    struct {
        struct fuse_entry_out entry;
        struct fuse_open_out open;
    } reply;
    uint32_t epoch;
    uint64_t version = d->fs->attr_version;
    struct fuse_room room = {NULL, NULL};
    struct fuse_file *f = fuse_file_new(1);
    void *made;
    int rc = fuse_room_make(&room);

    if (rc != 0 || !f || (name && d->removed)) {
        rc = rc != 0 || !f ? -ENOMEM : -ENOENT;
        goto out;
    }
    k_memset(&in, 0, sizeof(in));
    in.flags = fuse_handle_flags(flags) |
               (name ? FUSE_CREATE_NEW : FUSE_O_TMPFILE | ((uint32_t)flags & FUSE_O_EXCL));
    in.mode = masked(d->fs->conn, mode & 07777u) | FUSE_MODE_REG;
    in.umask = caller_umask();
    args.in = &in;
    args.len = sizeof(in);
    args.data = name ? name : "/";
    args.data_len = (uint32_t)k_strlen(args.data) + 1;
    args.out = &reply;
    args.min = sizeof(reply);
    args.max = sizeof(reply);
    if (name) {
        fuse_name_drop(d, name);
    }
    epoch = d->fs->names_epoch;
    rc = fuse_call(d->fs->conn, name ? FUSE_CREATE : FUSE_TMPFILE, d->id, &args);
    d->attr_until = 0;
    if (rc < 0) {
        goto out;
    }
    rc = fuse_take_entry(d, name ? name : "/", &reply.entry, version, &room, &made);
    if (rc < 0) {
        f->fh = reply.open.fh;
        f->flags = fuse_handle_flags(flags);
        fuse_release_unheld(d->fs, reply.entry.nodeid, f);
        f = NULL;
        rc = rc == -ENOENT ? -EIO : rc;
        goto out;
    }
    if (!name) {
        ((struct fuse_node *)made)->removed = 1; /* until a link gives it one */
    }
    fuse_made_keep(made, f, flags, &reply.open);
    f = NULL;
    if (name) {
        fuse_name_keep(d, name, made,
                       fuse_expiry(reply.entry.entry_valid, reply.entry.entry_valid_nsec), epoch);
    }
    *node = made;
out:
    fuse_room_free(&room);
    fuse_file_free(f);
    return rc;
}

/** Make a regular file with MKNOD, for mknod(2) and an overlay's copy, as
 * Linux's `fuse_create` does; an open comes by `fuse_create_open`. */
int fuse_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    return fuse_mknod(mnt, dir, name, (mode & 07777u) | FUSE_MODE_REG, 0, node);
}

/**
 * Make a regular file with CREATE, which opens it too, as Linux does when
 * an open makes a file; once the daemon has answered ENOSYS, or before
 * minor 12, with MKNOD, as Linux falls back in `fuse_create_open`, and the
 * open that follows sends OPEN, which no signal but SIGKILL ends
 * (`fuse_making`). O_TMPFILE is TMPFILE, as Linux's
 * `fuse_tmpfile`: EOPNOTSUPP once the daemon has answered ENOSYS. Whether a
 * link may name that file is the daemon's to judge, by O_EXCL.
 */
int fuse_create_open(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, int flags,
                     void **node)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_fs *fs = d->fs;
    int *none = name ? &fs->no_create : &fs->no_tmpfile;
    int rc = fuse_node_permission(d);

    if (rc == 0) {
        rc = fuse_conn_ready(fs->conn);
    }
    if (rc != 0) {
        return rc;
    }
    if (!*none && fuse_conn_minor(fs->conn) >= (name ? 12u : 37u)) {
        rc = create_open(d, name, mode, flags, node);
        if (rc != -ENOSYS) {
            return rc;
        }
        *none = 1;
    }
    rc = name ? fuse_create(mnt, dir, name, mode, node) : -EOPNOTSUPP;
    if (rc == 0 && current_proc) {
        ((struct fuse_node *)*node)->made_by = current_proc->serial;
    }
    return rc;
}

int fuse_mkdir(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_args args = {0};
    uint32_t in[2] = {0, 0};

    in[0] = masked(d->fs->conn, mode & 07777u);
    in[1] = caller_umask();
    args.in = in;
    args.len = sizeof(in);
    args.data = name;
    args.data_len = (uint32_t)k_strlen(name) + 1;
    fuse_name_drop(d, name);
    return entry_call(mnt, d, FUSE_MKDIR, &args, name, NULL);
}

int fuse_symlink(struct vfs_mount *mnt, void *dir, const char *name, const char *target)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_args args = {0};

    args.in = name;
    args.len = (uint32_t)k_strlen(name) + 1;
    args.data = target;
    args.data_len = (uint32_t)k_strlen(target) + 1;
    fuse_name_drop(d, name);
    return entry_call(mnt, d, FUSE_SYMLINK, &args, name, NULL);
}

/** Add a hard link. The linked node's count of links changes: it has the
 * answer's attributes, or is asked for them when the daemon gives the new name
 * a node of its own. */
int fuse_link(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct fuse_node *d = dir ? dir : mnt->root;
    struct fuse_node *n = node;
    struct fuse_args args = {0};
    uint64_t version;
    void *linked = NULL;
    int rc = fuse_node_permission(n);

    if (rc != 0) {
        return rc;
    }
    args.in = &n->id;
    args.len = sizeof(n->id);
    args.data = name;
    args.data_len = (uint32_t)k_strlen(name) + 1;
    fuse_name_drop(d, name);
    fuse_attr_changed(n);
    version = n->attr_version;
    rc = entry_call(mnt, d, FUSE_LINK, &args, name, &linked);
    attr_change_end(n, version, linked == n);
    if (rc == 0) {
        fuse_gone_back(n, d->id, name);
    }
    fuse_put(mnt, linked);
    return rc;
}

/** Read a link's target, from the node when the daemon took
 * FUSE_CACHE_SYMLINKS and it was read before, as Linux keeps it in the
 * link's page cache until the node's pages are invalidated. */
int fuse_readlink(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    struct fuse_node *n = node;
    struct fuse_args args = {0};
    int rc = fuse_node_permission(node);
    uint32_t len;
    int i;

    (void)mnt;
    if (rc != 0 || !cap) {
        return rc ? rc : -ENAMETOOLONG;
    }
    if (n->link_target) {
        len = (uint32_t)k_strlen(n->link_target);
        if (len >= cap) {
            len = cap - 1;
        }
        k_memcpy(buf, n->link_target, len);
        buf[len] = '\0';
        return (int)len;
    }
    args.out = buf;
    args.min = 1;
    args.max = cap - 1;
    rc = fuse_call(n->fs->conn, FUSE_READLINK, n->id, &args);
    if (rc >= 0) {
        for (i = 0; i < rc; i++) {
            if (!buf[i]) {
                return -EIO;
            }
        }
        buf[rc] = '\0';
        if ((fuse_conn_flags(n->fs->conn, 0) & FUSE_CACHE_SYMLINKS) && !n->link_target &&
            (n->link_target = kmalloc((uint32_t)rc + 1u)) != NULL) {
            k_memcpy(n->link_target, buf, (uint32_t)rc + 1u);
        }
    }
    return rc;
}

/** Whether the held directory `n` has the name `name` in `dir`. */
static int dir_at(const struct fuse_node *n, const struct fuse_node *dir, const char *name)
{
    return n->parent == dir && same_name(n->name, name);
}

/** Find a held directory other than `but`, or NULL, by its current parent and
 * name. */
static struct fuse_node *find_dir(struct fuse_node *dir, const char *name,
                                  const struct fuse_node *but)
{
    struct fuse_node *n;
    uint32_t i;

    for (i = 0; i < FUSE_NODE_BUCKETS; i++) {
        for (n = dir->fs->nodes[i]; n; n = n->next) {
            if (n != but && dir_at(n, dir, name)) {
                return n;
            }
        }
    }
    return NULL;
}

/** The node the cache of names has for `name` in `dir`, held, or NULL. */
static struct fuse_node *named(struct fuse_node *dir, const char *name)
{
    struct fuse_node *n;

    return fuse_name_find(dir, name, &n) > 0 ? n : NULL;
}

/** Whether the mount holds a file of the writeback cache, which a removal may
 * leave with no name. */
static int files_held(const struct fuse_fs *fs)
{
    const struct fuse_node *n;
    uint32_t i;

    if (!(fuse_conn_flags(fs->conn, 0) & FUSE_WRITEBACK_CACHE)) {
        return 0;
    }
    for (i = 0; i < FUSE_NODE_BUCKETS; i++) {
        for (n = fs->nodes[i]; n; n = n->next) {
            if (n->type == FUSE_MODE_REG) {
                return 1;
            }
        }
    }
    return 0;
}

/** `named`, and by a LOOKUP for a name the cache lacks while the mount holds a
 * file it may be of (`files_held`) or has a watch, so that a file removed while
 * it is open is known for one when it closes (`fuse_name_gone`). */
static struct fuse_node *named_or_asked(struct vfs_mount *mnt, struct fuse_node *dir,
                                        const char *name)
{
    struct fuse_node *n = named(dir, name);
    void *asked = NULL;

    if (!n && (files_held(dir->fs) || inotify_mount_watched(mnt)) &&
        fuse_lookup(mnt, dir, name, &asked) == 0) {
        n = asked;
    }
    return n;
}

/** Expire the attributes of `n`, which a change of names reached, and let
 * the hold `named` gave go. */
static void named_changed(struct vfs_mount *mnt, struct fuse_node *n)
{
    if (n) {
        fuse_attr_changed(n);
        fuse_put(mnt, n);
    }
}

/** Note that a request that takes a name of `n`, or of NULL, is out, or no
 * more. */
static void set_removing(struct fuse_node *n, int out)
{
    if (n) {
        n->removing = out;
    }
}

/** Remove one name and detach a directory's held path on success. The
 * name leaves the cache before the request and again after it, so that no
 * lookup answered meanwhile keeps it; the directory's and the removed
 * node's attributes expire, and the names kept in a removed directory go,
 * which may be all that held it. */
static int remove_name(struct vfs_mount *mnt, struct fuse_node *dir, const char *name, uint32_t op)
{
    struct fuse_args args = {0};
    struct fuse_node *n, *victim;
    struct fuse_gone *gone;
    int rc = fuse_node_permission(dir);

    if (rc != 0 || dir->removed) {
        return rc != 0 ? rc : -ENOENT;
    }
    victim = op == FUSE_RMDIR ? named(dir, name) : named_or_asked(mnt, dir, name);
    fuse_name_drop(dir, name);
    gone = gone_begin(victim, dir, name);
    set_removing(victim, 1);
    args.in = name;
    args.len = (uint32_t)k_strlen(name) + 1;
    rc = fuse_call(dir->fs->conn, op, dir->id, &args);
    set_removing(victim, 0);
    fuse_name_drop(dir, name);
    dir->attr_until = 0;
    if (rc == 0 && op == FUSE_RMDIR) {
        n = find_dir(dir, name, NULL);
        if (n) {
            fuse_hold(mnt, n);
            fuse_names_drop_dir(n);
            dir_unplace(n);
            if (n != victim) {
                fuse_name_gone(n);
            }
            fuse_put(mnt, n);
        }
    }
    if (gone_end(victim, gone, rc) && victim) {
        fuse_name_gone(victim);
    }
    named_changed(mnt, victim);
    return rc;
}

int fuse_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    return remove_name(mnt, dir ? dir : mnt->root, name, FUSE_UNLINK);
}

int fuse_rmdir(struct vfs_mount *mnt, void *dir, const char *name)
{
    return remove_name(mnt, dir ? dir : mnt->root, name, FUSE_RMDIR);
}

/** Update held directory paths after the daemon has committed a rename. `over`
 * is the directory, held, that the new name had before the request, or NULL: a
 * LOOKUP answered between the rename and here has given either directory its
 * new place already, where a search by name would take the one for the other.
 * The mount is not needed, since no hold of a node reads it. */
static void rename_paths(struct fuse_node *old, const char *from, struct fuse_node *newdir,
                         const char *to, struct fuse_node *over, uint32_t flags)
{
    struct fuse_node *moved = find_dir(old, from, over);

    if (over && !dir_at(over, newdir, to)) {
        over = NULL;
    }
    if (over && !(flags & VFS_RENAME_EXCHANGE)) {
        dir_unplace(over);
    }
    if (moved) {
        set_parent(NULL, moved, newdir, to);
    }
    if (over && (flags & VFS_RENAME_EXCHANGE)) {
        set_parent(NULL, over, old, from);
    }
}

/**
 * The directory that a rename of `from` in `dir` to `to` in `newdir` takes the
 * new name from, held, or NULL. A held one has one name here, that of the last
 * LOOKUP. A daemon that takes names without regard to case may so have given it
 * the new name when it is the one renamed. When no directory is known by the
 * old name that is looked up, which gives a directory of both names its place
 * there, and it is not one that is replaced.
 */
static struct fuse_node *rename_over(struct vfs_mount *mnt, struct fuse_node *dir, const char *from,
                                     struct fuse_node *newdir, const char *to)
{
    struct fuse_node *over = find_dir(newdir, to, NULL);
    void *moved = NULL;

    if (!over) {
        return NULL;
    }
    fuse_hold(mnt, over);
    if (!find_dir(dir, from, NULL) && fuse_lookup(mnt, dir, from, &moved) == 0) {
        fuse_put(mnt, moved);
    }
    if (moved == over) {
        fuse_put(mnt, over);
        return NULL;
    }
    return over;
}

/* The names that a rename takes from two files, for the DELETEs that may tell
 * of it: its own old one from the file renamed, and the new one from the file
 * that had it. */
struct rename_names {
    struct fuse_node *moved, *over; /* held, or NULL */
    struct fuse_gone *left, *lost;
    int counted; /* `over` has a link less at the end */
};

/** Note that the rename of `from` in `d` to `to` in `target`, with `flags`, is
 * about to go to the daemon. Two names of one file both stay. */
static void rename_begin(struct rename_names *r, const struct fuse_node *d, const char *from,
                         const struct fuse_node *target, const char *to, uint32_t flags)
{
    int apart = r->over != r->moved;

    r->left = apart ? gone_begin(r->moved, d, from) : NULL;
    r->lost = apart ? gone_begin(r->over, target, to) : NULL;
    r->counted = apart && r->over && !(flags & VFS_RENAME_EXCHANGE);
    set_removing(r->counted ? r->over : NULL, 1);
}

/** Count the names of the two files after the answer `rc`. A rename leaves the
 * file its count of links and gives it the new name, and an exchange gives the
 * other the old one. After a failure a name is gone only by the daemon's
 * DELETE. */
static void rename_end(struct rename_names *r, const struct fuse_node *d, const char *from,
                       const struct fuse_node *target, const char *to, int rc)
{
    int left = gone_end(r->moved, r->left, rc) && rc != 0;
    int lost = gone_end(r->over, r->lost, rc) && (rc != 0 || r->counted);

    set_removing(r->over, 0);
    if (rc == 0 && r->moved) {
        fuse_gone_back(r->moved, target->id, to);
    }
    if (rc == 0 && r->over && !r->counted) {
        fuse_gone_back(r->over, d->id, from);
    }
    if (left) {
        fuse_name_gone(r->moved);
    }
    if (lost) {
        fuse_name_gone(r->over);
    }
}

/** Rename with RENAME, or RENAME2 for flags. Both names leave the cache
 * before the request and after it, and the attributes of both directories
 * and of the two nodes the names named expire. A name renamed to itself is
 * looked up and no more, as Linux's `vfs_rename` returns for a source that is
 * its own target before the daemon hears of it: a directory would lose its
 * place as one that was replaced. */
int fuse_rename_flags(struct vfs_mount *mnt, void *old, const char *from, void *newdir,
                      const char *to, uint32_t flags)
{
    struct fuse_node *d = old ? old : mnt->root;
    struct fuse_node *target = newdir ? newdir : mnt->root;
    struct fuse_node *replaced;
    struct rename_names files;
    void *itself = NULL;
    char names[2 * (VFS_NAME_MAX + 1)];
    struct fuse_args args = {0};
    struct {
        uint64_t dir;
        uint32_t flags, padding;
    } in;
    uint32_t first = (uint32_t)k_strlen(from) + 1;
    uint32_t second = (uint32_t)k_strlen(to) + 1;
    int rc = fuse_node_permission(d);

    if (rc == 0) {
        rc = fuse_node_permission(target);
    }
    if (rc != 0 || d->removed || target->removed) {
        return rc != 0 ? rc : -ENOENT;
    }
    rc = fuse_conn_ready(d->fs->conn);
    if (rc != 0 || (flags && fuse_conn_minor(d->fs->conn) < 23)) {
        return rc ? rc : -EINVAL;
    }
    if (d == target && same_name(from, to)) {
        rc = fuse_lookup(mnt, d, from, &itself);
        fuse_put(mnt, itself);
        return rc;
    }
    in.dir = target->id;
    in.flags = flags;
    in.padding = 0;
    k_memcpy(names, from, first);
    k_memcpy(names + first, to, second);
    args.in = &in;
    args.len = flags ? sizeof(in) : sizeof(in.dir);
    args.data = names;
    args.data_len = first + second;
    files.over = named_or_asked(mnt, target, to);
    files.moved = named_or_asked(mnt, d, from);
    replaced = rename_over(mnt, d, from, target, to);
    fuse_name_drop(d, from);
    fuse_name_drop(target, to);
    rename_begin(&files, d, from, target, to, flags);
    rc = fuse_call(d->fs->conn, flags ? FUSE_RENAME2 : FUSE_RENAME, d->id, &args);
    fuse_name_drop(d, from);
    fuse_name_drop(target, to);
    d->attr_until = 0;
    target->attr_until = 0;
    if (rc == 0) {
        rename_paths(d, from, target, to, replaced, flags);
    }
    rename_end(&files, d, from, target, to, rc);
    if (replaced && replaced != files.over && !replaced->parent) {
        fuse_name_gone(replaced);
    }
    fuse_put(mnt, replaced);
    named_changed(mnt, files.moved);
    named_changed(mnt, files.over);
    return rc;
}

int fuse_rename(struct vfs_mount *mnt, void *old, const char *from, void *newdir, const char *to)
{
    return fuse_rename_flags(mnt, old, from, newdir, to, 0);
}
