/*
 * vfs_prop.c: the propagation of mounts, and the trees of mounts that a
 * bind copies, a move carries and an unmount takes away.
 *
 * A shared mount is in a peer group, whose id is its `group`: a mount or an
 * unmount on one of the group happens at the same place on all. A mount
 * whose `master` is a group receives what happens on that group and sends
 * nothing back; it may be in a group of its own, to which it passes on what
 * it receives. A mount in neither is private. A copy of a mount, by a bind,
 * a new mount namespace or propagation, starts in the groups of its
 * original, so the mounts of a group all have the same master. These are the
 * rules of Linux's fs/pnode.c and Documentation/filesystems/sharedsubtree.rst
 * in 6.12, where a group is a ring of its mounts; here a mount has the
 * group's number, and the table is searched for the others.
 *
 * Everything here runs under the tree lock (`vfs_tree_lock`), unless its
 * contract says that it takes it. The fields `tree_next`, `trees`, `twin`,
 * `place_next` and `mark` of a record belong to the change under way, which
 * sets each before it reads it and holds the lock from the one to the other.
 */

#include "vfs_tree.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../proc/ns.h"
#include "../proc/process.h"
#include "../proc/refusal.h"
#include "pathbuf.h"
#include "walkseq.h"

/* The ids of the groups that have a mount; 0 stands for no group. */
static struct idset groups = {1u, NULL, 1};

/* The values of a record's `mark`, 0 between changes. */
#define MARK_GOES  1 /* an unmount takes it away */
#define MARK_ASKED 2 /* it is at the place of one that goes, and may go too */
#define MARK_GROUP 3 /* the attachment under way put it in a group */

/* The most mounts a namespace may have, as Linux's fs.mount-max limits them:
 * a shared tree bound into itself doubles with each bind. */
#define NS_MOUNTS_MAX 100000u

/** Whether the place `at` is the one that the first `len` bytes of `dir`
 * name, or below it. */
static int place_in(const char *at, const char *dir, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (at[i] != dir[i]) {
            return 0;
        }
    }
    return at[len] == '/' || at[len] == '\0';
}

/** Whether the places `a` and `b` are the same. */
static int place_is(const char *a, const char *b)
{
    uint32_t n = (uint32_t)k_strlen(b);

    return place_in(a, b, n) && a[n] == '\0';
}

/** Put `m` in a new group of its own. 0 or -ENOMEM. */
static int group_new(struct vfs_mount *m)
{
    uint32_t id = idset_first_free(&groups);

    if (idset_add(&groups, id) != 0) {
        return -ENOMEM;
    }
    m->group = id;
    return 0;
}

void vfs_mount_leave(struct vfs_mount *m, int slave)
{
    uint32_t group = m->group;
    int i, others = 0;

    for (i = 0; group && i < vfs_mount_slots(); i++) {
        const struct vfs_mount *c = vfs_mount_at(i);

        others |= c && c != m && c->group == group;
    }
    if (others && slave) {
        m->master = group;
    }
    for (i = 0; group && !others && i < vfs_mount_slots(); i++) {
        struct vfs_mount *c = vfs_mount_at(i);

        if (c && c->master == group) {
            c->master = m->master;
        }
    }
    if (group && !others) {
        idset_del(&groups, group);
    }
    m->group = 0;
    if (!slave) {
        m->master = 0;
    }
}

/** Whether `m` is a mount that a path can meet: active, and in some
 * namespace's view. */
static int in_use(const struct vfs_mount *m)
{
    return m && m->state == VFS_ACTIVE && !vfs_mount_unseen(m) && m != vfs_memfd_mount();
}

/** Link the mount `top`, and the mounts below it that the namespace which
 * sees it sees, through `tree_next`, each after the one it is on. Of the
 * mounts on `top` itself, with `dir`, only those at the place the first
 * `len` bytes of `dir` name or below it, and what is on them, as Linux's
 * `copy_tree` takes only the children of the source under its dentry: a
 * bind of one directory then reads none of the other mounts on its mount. */
static void tree_gather(struct vfs_mount *top, const char *dir, uint32_t len)
{
    uint32_t id = (uint32_t)vfs_mount_ns_id(top);
    struct vfs_mount *at, *c, *last = top;

    top->tree_next = NULL;
    for (at = top; at; at = at->tree_next) {
        for (c = at->children; c; c = c->sibling) {
            if (c != top && in_use(c) && idset_has(&c->ns_seen, id) &&
                (at != top || !dir || place_in(c->covered_path, dir, len))) {
                c->tree_next = NULL;
                last->tree_next = c;
                last = c;
            }
        }
    }
}

void vfs_tree_list(struct vfs_mount *top, int rec)
{
    tree_gather(top, NULL, 0);
    if (!rec) {
        top->tree_next = NULL;
    }
}

/** Take the mounts of the tree `top` that `tree_share` put in groups out of
 * them, or with `keep` leave them there and forget which they were. */
static void tree_shared(struct vfs_mount *top, int keep)
{
    struct vfs_mount *m;

    for (m = top; m; m = m->tree_next) {
        if (m->mark == MARK_GROUP && !keep) {
            idset_del(&groups, m->group);
            m->group = 0;
        }
        m->mark = 0;
    }
}

/** Put each mount of the tree `top` that is in no group in one of its own,
 * marked until `tree_shared`. 0, or -ENOMEM with nothing changed. */
static int tree_share(struct vfs_mount *top)
{
    struct vfs_mount *m;

    for (m = top; m; m = m->tree_next) {
        m->mark = 0;
    }
    for (m = top; m; m = m->tree_next) {
        if (!m->group) {
            if (group_new(m) != 0) {
                tree_shared(top, 0);
                return -ENOMEM;
            }
            m->mark = MARK_GROUP;
        }
    }
    return 0;
}

int vfs_mount_propagation(struct vfs_mount *m, uint32_t type, int rec)
{
    int rc;

    vfs_tree_lock();
    rc = vfs_mount_seen(m) ? vfs_tree_propagation(m, type, rec) : -EINVAL;
    vfs_tree_unlock();
    return rc;
}

int vfs_tree_propagation(struct vfs_mount *m, uint32_t type, int rec)
{
    struct vfs_mount *t;

    vfs_tree_list(m, rec);
    if (type == VFS_MS_SHARED && tree_share(m) != 0) {
        return -ENOMEM;
    }
    tree_shared(m, 1);
    for (t = m; t; t = t->tree_next) {
        if (type == VFS_MS_SHARED) {
            t->unbindable = 0;
            continue;
        }
        vfs_mount_leave(t, type == VFS_MS_SLAVE);
        if (type != VFS_MS_SLAVE) {
            t->unbindable = type == VFS_MS_UNBINDABLE;
        }
    }
    mntns_touch((uint32_t)vfs_mount_ns_id(m));
    return 0;
}

int vfs_tree_unbindable(const struct vfs_mount *m)
{
    uint32_t id = (uint32_t)vfs_mount_ns_id(m);
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *c = vfs_mount_at(i);

        if (in_use(c) && c->unbindable && idset_has(&c->ns_seen, id) && vfs_mount_within(c, m)) {
            return 1;
        }
    }
    return 0;
}

/** The group the group `id` receives from, 0 for none: its mounts all have
 * the same master. */
static uint32_t group_master(uint32_t id)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *c = vfs_mount_at(i);

        if (c && c->group == id) {
            return c->master;
        }
    }
    return 0;
}

/** Whether what happens on the group `id` happens on `m` too. */
static int receives(const struct vfs_mount *m, uint32_t id)
{
    uint32_t up = m->master;

    if (m->group == id) {
        return 1;
    }
    while (up && up != id) {
        up = group_master(up);
    }
    return up != 0;
}

/** Whether the group `id` has a mount the namespace of id `ns` sees at or
 * below `root`. */
static int group_seen(uint32_t id, uint32_t ns, const struct vfs_mount *root)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *c = vfs_mount_at(i);

        if (in_use(c) && c->group == id && idset_has(&c->ns_seen, ns) &&
            vfs_mount_within(c, root)) {
            return 1;
        }
    }
    return 0;
}

uint32_t vfs_mount_sender(const struct vfs_mount *m, uint32_t ns, const struct vfs_mount *root)
{
    uint32_t up = m->master;

    while (up && !group_seen(up, ns, root)) {
        up = group_master(up);
    }
    return up;
}

/* Attaching. */

/* A place a mount is put: the node `covered` of `parent`, NULL for a name
 * of a synthetic directory, its path, and the same place within the file
 * system `parent` shows, "" for that file system's root. */
struct spot {
    struct vfs_mount *parent;
    void *covered;
    const char *path;
    const char *inner;
};

/** The root of what `m` shows as the front of a path in its file system. */
static const char *inner_root(const struct vfs_mount *m)
{
    return m->bind_of && m->bind_root[1] != '\0' ? m->bind_root : "";
}

/** Put the place of `at` on the mount `r`, which shows the same file
 * system, in `*covered` and `*path`: 1, 0 when `r` does not show it, or
 * -ENOMEM. */
static int spot_on(const struct spot *at, struct vfs_mount *r, void **covered, const char **path)
{
    const char *front = inner_root(r), *rest = at->inner;
    char *place;
    uint32_t n;

    while (*front && *front == *rest) {
        front++;
        rest++;
    }
    if (*front || (*rest && *rest != '/')) {
        return 0;
    }
    *covered = !*rest ? r->root : r->type->ops->lookup_rest ? NULL : at->covered;
    n = vfs_place_len(r);
    place = kmalloc(n + 1);
    if (!place) {
        return -ENOMEM;
    }
    k_memcpy(place, r->covered_path, n);
    place[n] = '\0';
    *path = vfs_text_join(place, rest);
    kfree(place);
    return *path ? 1 : -ENOMEM;
}

/** Whether the namespace that sees `m` has more mounts than it may, those
 * being made among them. */
static int ns_full(const struct vfs_mount *m)
{
    uint32_t id = (uint32_t)vfs_mount_ns_id(m), n = 0;
    int i;

    if ((uint32_t)vfs_mount_slots() <= NS_MOUNTS_MAX) {
        return 0;
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *c = vfs_mount_at(i);

        n += c && idset_has(&c->ns_seen, id);
    }
    return n > NS_MOUNTS_MAX;
}

/* The trees an attachment makes. `last` ends the list, linked through
 * `trees` from the tree attached. */
struct spread {
    struct spot at;
    struct vfs_mount *top; /* the tree attached, linked through `tree_next` */
    struct vfs_mount *last;
    struct userns *owner; /* the caller's mount namespace's */
};

/**
 * Whether `r` is a mount of the tree `top` that a spread attaches, which
 * receives no copy of itself: a tree moved from a detached one, as
 * open_tree(2) gives it, is a peer of the mount it was copied from, which
 * may be in the group of its new parent. Linux leaves such a tree out of
 * the spread, being in no namespace until it is attached (`IS_MNT_NEW`).
 */
static int of_tree(const struct vfs_mount *top, const struct vfs_mount *r)
{
    const struct vfs_mount *t;

    for (t = top; t; t = t->tree_next) {
        if (t == r) {
            return 1;
        }
    }
    return 0;
}

/** The place of `c` in the tree `src` when that tree is put at `path`. */
static const char *twin_place(const struct vfs_mount *src, const struct vfs_mount *c,
                              const char *path)
{
    const char *tail = c->covered_path + vfs_place_len(src);

    return vfs_text_join(path[1] == '\0' ? "" : path, tail);
}

/**
 * Copy the tree `src` onto the mount `r` at the spread's place: peers of the
 * mounts of `src` or, with `slave`, mounts that receive from them, each in a
 * new group when `r` is shared. `*made` has the copy, or NULL when `r` does
 * not show the place or is in a detached tree, which receives nothing, as
 * on Linux, until it has a place. A copy into a namespace of another user
 * namespace cannot be taken apart there (`locked`). 0, -ENOMEM, or -ENOSPC
 * for a namespace with too many mounts.
 */
static int tree_copy(struct spread *sp, struct vfs_mount *src, struct vfs_mount *r, int slave,
                     struct vfs_mount **made)
{
    const struct mntns *ns = mntns_of_id((uint32_t)vfs_mount_ns_id(r));
    struct vfs_mount *s, *n, *top = NULL, *end = NULL;
    const char *path = NULL;
    void *covered = NULL;
    int rc = ns->detached ? 0 : spot_on(&sp->at, r, &covered, &path);

    *made = NULL;
    if (rc <= 0) {
        return rc;
    }
    for (s = src; s; s = s->tree_next) {
        if (s == src) {
            n = vfs_mount_clone(s, r, covered, vfs_text_copy(path), ns->id);
        } else {
            n = vfs_mount_clone(s, s->parent->twin, s->covered, twin_place(src, s, path), ns->id);
        }
        s->twin = n;
        if (!n) {
            break;
        }
        n->tree_next = NULL;
        if (top) {
            end->tree_next = n;
            n->locked = n->locked || mntns_owner(ns) != sp->owner;
        } else {
            top = n;
            n->locked = 0;
            n->trees = NULL;
            sp->last->trees = n;
            sp->last = n;
        }
        end = n;
        if (slave) {
            n->master = s->group;
            n->group = 0;
            if (r->group && group_new(n) != 0) {
                break;
            }
        }
    }
    vfs_text_free(path);
    *made = top;
    return s ? -ENOMEM : ns_full(r) ? -ENOSPC : 0;
}

/* A group whose receivers are still to be given copies, and the tree they
 * receive: the one on a mount of the group, or where none shows the place
 * the one the group was to receive. */
struct level {
    struct level *next;
    uint32_t group;
    struct vfs_mount *from;
};

/** Whether `r`, a mount in use in a group, is the first of it in the
 * table. */
static int group_first(const struct vfs_mount *r)
{
    int i;

    for (i = 0; vfs_mount_at(i) != r; i++) {
        if (in_use(vfs_mount_at(i)) && vfs_mount_at(i)->group == r->group) {
            return 0;
        }
    }
    return 1;
}

/** Give the peers of one group copies of `from`: with `slave`, the first
 * receives from it and the others are that copy's peers; without, they are
 * peers of `from` itself, and the spread's own mount is left out. `*first`
 * has the tree that those who receive from the group are to copy. */
static int level_peers(struct spread *sp, uint32_t group, struct vfs_mount *from, int slave,
                       struct vfs_mount **first)
{
    int i, rc = 0, n = vfs_mount_slots();

    *first = from;
    for (i = 0; rc == 0 && i < n; i++) {
        struct vfs_mount *r = vfs_mount_at(i), *made;

        if (!in_use(r) || r->group != group || r == sp->at.parent || of_tree(sp->top, r)) {
            continue;
        }
        rc = tree_copy(sp, *first, r, slave && *first == from, &made);
        if (slave && made && *first == from) {
            *first = made;
        }
    }
    return rc;
}

/** Give each mount that receives from the group of `lv` a copy, and put the
 * groups among them on the list, `*tail` being its end. */
static int level_slaves(struct spread *sp, struct level *lv, struct level **tail)
{
    int i, rc = 0, n = vfs_mount_slots();

    for (i = 0; rc == 0 && i < n; i++) {
        struct vfs_mount *r = vfs_mount_at(i), *made;
        struct level *next;

        if (!in_use(r) || r->master != lv->group || of_tree(sp->top, r)) {
            continue;
        }
        if (!r->group) {
            rc = tree_copy(sp, lv->from, r, 1, &made);
        } else if (group_first(r)) {
            next = kzalloc(sizeof(*next));
            if (!next) {
                return -ENOMEM;
            }
            next->group = r->group;
            (*tail)->next = next;
            *tail = next;
            rc = level_peers(sp, r->group, lv->from, 1, &next->from);
        }
    }
    return rc;
}

/**
 * Copy the tree `top`, whose mounts are all in groups, to every mount that
 * receives from the spread's parent: that mount's peers, then the mounts
 * that receive from its group, group by group, so that each copy is made
 * from the one it is to receive from. 0, or the error of `tree_copy` with
 * some made.
 */
static int tree_spread(struct spread *sp, struct vfs_mount *top)
{
    struct level *lv = kzalloc(sizeof(*lv)), *tail = lv, *next;
    int rc;

    if (!lv) {
        return -ENOMEM;
    }
    lv->group = sp->at.parent->group;
    rc = level_peers(sp, lv->group, top, 0, &lv->from);
    for (; lv; lv = next) {
        if (rc == 0) {
            rc = level_slaves(sp, lv, &tail);
        }
        next = lv->next;
        kfree(lv);
    }
    return rc;
}

/** Copy the tree `top`, gathered or just made, wherever what is mounted at
 * the place `path` of `parent` belongs too. The copies are linked after
 * `top` through `trees`. 0, or the error of `tree_copy`. */
static int spread_from(struct vfs_mount *top, struct vfs_mount *parent, void *covered,
                       const char *path)
{
    struct spread sp;
    int rc;

    top->trees = NULL;
    if (ns_full(top)) {
        return -ENOSPC;
    }
    if (!parent || !parent->group) {
        return 0;
    }
    if (tree_share(top) != 0) {
        return -ENOMEM;
    }
    sp.at.parent = parent;
    sp.at.covered = covered;
    sp.at.path = path;
    sp.top = top;
    sp.at.inner = vfs_text_join(inner_root(parent), path + vfs_place_len(parent));
    sp.last = top;
    sp.owner = mntns_owner(proc_mntns(current_proc));
    if (!sp.at.inner) {
        return -ENOMEM;
    }
    if (sp.at.inner[1] == '\0') {
        vfs_text_free(sp.at.inner);
        sp.at.inner = vfs_text_none;
    }
    rc = tree_spread(&sp, top);
    vfs_text_free(sp.at.inner);
    return rc;
}

/** The mount other than `m` at the place of `m` on its parent, or NULL:
 * on the chain of that place in the hash, or for a nameless one among the
 * mounts on the parent. */
static struct vfs_mount *same_place(const struct vfs_mount *m)
{
    struct vfs_mount *c = !m->parent   ? NULL
                          : m->covered ? vfs_mount_chain(m->parent, m->covered)
                                       : m->parent->children;

    for (; c; c = m->covered ? c->hash_next : c->sibling) {
        if (c != m && c->parent == m->parent && c->covered == m->covered && in_use(c) &&
            (m->covered || place_is(c->covered_path, m->covered_path))) {
            return c;
        }
    }
    return NULL;
}

/** Make the trees from `top` on, linked through `trees`, active. A mount
 * already at the place a tree takes goes on top of that tree, as on Linux,
 * so that what was seen there still is. */
static void trees_publish(struct vfs_mount *top)
{
    struct vfs_mount *t, *m, *over;
    struct vfs_ref was;

    vfs_seq_begin();
    for (t = top; t; t = t->trees) {
        over = same_place(t);
        if (over) {
            vfs_mount_put_on(over, t, t->root, &was);
            vfs_place_put(&was); /* `t` has another hold on each */
        }
        for (m = t; m; m = m->tree_next) {
            m->state = VFS_ACTIVE;
            m->mark = 0;
        }
        mntns_touch((uint32_t)vfs_mount_ns_id(t));
    }
    vfs_seq_end();
}

void vfs_tree_drop(struct vfs_mount *top)
{
    struct vfs_mount *t, *m;

    for (t = top; t; t = t->trees) {
        for (m = t; m; m = m->tree_next) {
            vfs_mount_unsee(m);
            m->state = VFS_ACTIVE;
            m->mark = 0;
        }
    }
}

int vfs_tree_join(struct vfs_mount *top)
{
    int rc = spread_from(top, top->parent, top->covered, top->covered_path);

    if (rc != 0) {
        vfs_tree_drop(top);
        return rc;
    }
    trees_publish(top);
    return 0;
}

int vfs_tree_attach(struct vfs_mount *top)
{
    int rc;

    vfs_tree_lock();
    if (top->parent && vfs_mount_unseen(top->parent)) {
        vfs_tree_drop(top);
        rc = -EINVAL;
    } else {
        rc = vfs_tree_join(top);
    }
    vfs_tree_unlock();
    if (rc != 0) {
        vfs_reap_detached();
    }
    return rc;
}

int vfs_tree_bind(struct vfs_mount *top, struct vfs_mount *from, const char *full,
                  const struct vfs_mount *skip, int all)
{
    uint32_t len = full[1] == '\0' ? 0 : (uint32_t)k_strlen(full);
    struct vfs_mount *c, *n, *last = top;
    char *front;
    int rc = 0;

    front = kmalloc(vfs_place_len(top) + 1);
    if (!front) {
        return -ENOMEM;
    }
    k_memcpy(front, top->covered_path, vfs_place_len(top));
    front[vfs_place_len(top)] = '\0';
    tree_gather(from, full, len);
    from->twin = top;
    for (c = from->tree_next; c && rc == 0; c = c->tree_next) {
        c->twin = NULL;
        if (!c->parent->twin || c == top || c == skip || (c->unbindable && !all)) {
            continue;
        }
        n = vfs_mount_clone(c, c->parent->twin, c->covered,
                            vfs_text_join(front, c->covered_path + len),
                            (uint32_t)vfs_mount_ns_id(top));
        c->twin = n;
        if (n) {
            n->tree_next = NULL;
            last->tree_next = n;
            last = n;
        } else {
            rc = -ENOMEM;
        }
    }
    kfree(front);
    return rc;
}

/* Moving. */

/** Put the text of the place `at` as the process with the root `root`, a
 * place's path, names it in `out`, a path page: from its root, or with two
 * slashes from the root of the mount table for a place outside it. */
static void place_from(const char *root, const char *at, char *out)
{
    uint32_t n = root[1] == '\0' ? 0 : (uint32_t)k_strlen(root);

    if (place_in(at, root, n)) {
        k_strncpy(out, at[n] ? at + n : "/", VFS_PATH_MAX);
    } else {
        out[0] = '/';
        k_strncpy(out + 1, at, VFS_PATH_MAX - 1);
    }
}

/** Whether a thread of a lower pid shares the working directory of `p`. The
 * caller holds the list lock. */
static int cwd_counted(const process_t *p)
{
    const process_t *q;

    proc_for_each(q)
    {
        if (q->fs == p->fs && q->pid < p->pid && q->state != PROC_UNUSED &&
            q->state != PROC_ZOMBIE) {
            return 1;
        }
    }
    return 0;
}

/** The process of the least pid above `after` whose working directory is in
 * the tree `top` and whose root is not, with a reference to its record, or
 * NULL; of those that share one, the first. */
static process_t *cwd_next(const struct vfs_mount *top, uint32_t after)
{
    uint32_t flags = tasklist_read_lock();
    process_t *p, *best = NULL;
    struct vfs_ref cwd, root;

    proc_for_each(p)
    {
        if (p->state != PROC_UNUSED && p->state != PROC_ZOMBIE && p->pid > after &&
            (!best || p->pid < best->pid) && proc_dir_of(p, 0, &cwd) == 0 && cwd.mnt &&
            vfs_mount_within(cwd.mnt, top) && proc_dir_of(p, 1, &root) == 0 &&
            !(root.mnt && vfs_mount_within(root.mnt, top)) && !cwd_counted(p)) {
            best = p;
        }
    }
    if (best) {
        proc_ref_get(best);
    }
    tasklist_read_unlock(flags);
    return best;
}

/* What `cwd_follow` moves the working directories by: the tree and the place it
 * was at, and three path pages. */
struct tree_moved {
    struct vfs_mount *top;
    const char *was;
    char *text, *from, *to;
};

/** The path of the root of `p` from the root of the mount table into `out`, a
 * path page, "/" for one that no chroot gave: 0, or an errno when it cannot be
 * had. May sleep. */
static int root_text(const process_t *p, char *out)
{
    struct vfs_ref at;
    int rc = proc_dir_hold(p, 1, &at);

    k_strncpy(out, "/", VFS_PATH_MAX);
    if (rc == 0 && at.mnt) {
        rc = vfs_enter_held(at.mnt);
        if (rc == 0) {
            rc = vfs_node_path(at.mnt, at.node, out, VFS_PATH_MAX);
            vfs_leave(at.mnt);
        }
        vfs_desc_close(at.mnt, at.node, NULL);
    }
    return rc;
}

/**
 * Change the path of the working directory of `p` in `fs`, its directories,
 * which the caller holds (`proc_fs_hold`), when the directory lies in the moved
 * tree, as a working directory that moves is named by its new path on Linux:
 * the places the tree was at and is at now, as `p` names them (`place_from`),
 * change places at the front of it. A path that would not fit becomes that of
 * the tree. The process, or one that moves its directories, may change them
 * meanwhile, so all is read after the record's count and stored only while that
 * stands: -EAGAIN when it did not, for the caller to come again; -ENOMEM; or
 * what the store answers, or 0 with nothing to change. May sleep.
 */
static int cwd_follow(process_t *p, struct fs_struct *fs, const struct tree_moved *m)
{
    struct vfs_dirs_new next = {NULL, NULL, NULL, NULL, NULL};
    uint32_t since = fs_dirs_read(fs, m->text, NULL), from, to;
    process_t *still;
    char *cwd = m->text;
    int rc = root_text(p, m->text);

    if (rc != 0) {
        return rc == -ENOMEM ? rc : 0;
    }
    still = cwd_next(m->top, p->pid - 1);
    proc_ref_put(still);
    if (still != p) {
        return 0;
    }
    place_from(m->text, m->was, m->from);
    rcu_read_lock();
    place_from(m->text, rcu_dereference(const char, m->top->covered_path), m->to);
    rcu_read_unlock();
    if (fs_dirs_read(fs, cwd, NULL) != since) {
        return -EAGAIN;
    }
    from = m->from[1] == '\0' ? 0 : (uint32_t)k_strlen(m->from);
    to = m->to[1] == '\0' ? 0 : (uint32_t)k_strlen(m->to);
    if (!place_in(cwd, m->from, from)) {
        return 0;
    }
    if (cwd[from] != '\0' && to + k_strlen(cwd + from) + 1 <= VFS_PATH_MAX) {
        k_strncpy(m->to + to, cwd + from, VFS_PATH_MAX - to);
    }
    next.path = m->to;
    next.since = &since;
    return vfs_dirs_store(fs, &next, NULL);
}

/** `cwd_follow` for every process with its working directory in the tree `top`,
 * moved from `was`. A process whose root is in the tree too, or whose root's
 * path cannot be had, keeps its path. The mount has moved, so what is refused
 * memory waits for reclaim and is done again (`refusal_wait_work`). With no
 * lock held. May sleep. */
static void cwds_follow(struct vfs_mount *top, const char *was)
{
    struct tree_moved m;
    struct fs_struct *fs;
    uint32_t pid = 0;
    uint64_t since = 0;
    process_t *p;
    int rc;

    m.top = top;
    m.was = was;
    m.text = m.from = m.to = NULL;
    refusals_forget();
    do {
        m.text = m.text ? m.text : path_buf_get();
        m.from = m.from ? m.from : path_buf_get();
        m.to = m.to ? m.to : path_buf_get();
    } while (!(m.text && m.from && m.to) && refusal_wait_work(&since));
    while (m.text && m.from && m.to && (p = cwd_next(top, pid)) != NULL) {
        pid = p->pid;
        fs = proc_fs_hold(p);
        do {
            rc = fs ? cwd_follow(p, fs, &m) : 0;
        } while (rc == -EAGAIN || (rc == -ENOMEM && refusal_wait_work(&since)));
        proc_fs_unhold(fs);
        proc_ref_put(p);
    }
    path_buf_put(m.to);
    path_buf_put(m.from);
    path_buf_put(m.text);
}

/** Have the namespace of id `id` see the tree `top`, gathered, in place of
 * the one that does. 0, or -ENOMEM with nothing changed. */
static int tree_view(struct vfs_mount *top, uint32_t id)
{
    uint32_t was = (uint32_t)vfs_mount_ns_id(top);
    struct vfs_mount *t, *u;

    for (t = top; t; t = t->tree_next) {
        if (vfs_mount_view_move(t, id) != 0) {
            for (u = top; u != t; u = u->tree_next) {
                (void)vfs_mount_view_move(u, was);
            }
            return -ENOMEM;
        }
    }
    return 0;
}

/** Let go of the places `places_make` made for the tree `top`. */
static void places_drop(struct vfs_mount *top)
{
    struct vfs_mount *t;

    for (t = top; t; t = t->tree_next) {
        vfs_text_free(t->place_next);
        t->place_next = NULL;
    }
}

/** Make in `place_next` the place of each mount of the tree `top`, gathered,
 * for when that tree is at `path`. 0, or -ENOMEM with none made. */
static int places_make(struct vfs_mount *top, const char *path)
{
    struct vfs_mount *t;
    int rc = 0;

    for (t = top; t; t = t->tree_next) {
        t->place_next = t == top ? vfs_text_copy(path) : twin_place(top, t, path);
        rc = t->place_next ? rc : -ENOMEM;
    }
    if (rc != 0) {
        places_drop(top);
    }
    return rc;
}

/** Give each mount of the tree `top` the place `places_make` made for it. */
static void places_take(struct vfs_mount *top)
{
    struct vfs_mount *t;

    for (t = top; t; t = t->tree_next) {
        vfs_mount_place_set(t, t->place_next);
        t->place_next = NULL;
    }
}

int vfs_tree_move(struct vfs_mount *m, struct vfs_mount *parent, void *covered, const char *path,
                  struct vfs_ref *old, const char **was)
{
    const char *place = vfs_text_copy(m->covered_path);
    uint32_t id = (uint32_t)vfs_mount_ns_id(m);
    int rc;

    tree_gather(m, NULL, 0);
    rc = place ? places_make(m, path) : -ENOMEM;
    m->trees = NULL;
    vfs_seq_begin();
    if (rc == 0) {
        rc = tree_view(m, (uint32_t)vfs_mount_ns_id(parent));
    }
    if (rc == 0) {
        rc = spread_from(m, parent, covered, path);
    }
    if (rc != 0) {
        (void)tree_view(m, id);
        vfs_seq_end();
        places_drop(m);
        vfs_text_free(place);
        if (m->trees) {
            vfs_tree_drop(m->trees);
        }
        tree_shared(m, 0);
        return rc;
    }
    vfs_mount_put_on(m, parent, covered, old);
    places_take(m);
    trees_publish(m);
    vfs_seq_end();
    *was = place;
    return 0;
}

void vfs_tree_moved(struct vfs_mount *m, const char *was)
{
    cwds_follow(m, was);
    vfs_text_free(was);
}

/* Unmounting. */

/** How many of the references on `m` are no users': those of its picks
 * (`vfs_fs_pick`), of the mounts on it and of its binds. They change under the
 * tree lock alone, which the caller has, while a user may come at any time. A
 * bind is never the base of another, so only a base's binds are searched for in
 * the table. */
static uint32_t mount_others(const struct vfs_mount *m)
{
    uint32_t n = m->picks;
    const struct vfs_mount *c;
    int i;

    for (c = m->children; c; c = c->sibling) {
        n += (uint32_t)(c != m && c->on_parent);
    }
    for (i = 0; !m->bind_of && i < vfs_mount_slots(); i++) {
        c = vfs_mount_at(i);
        if (c && c != m) {
            n += (uint32_t)(c->bind_of == m);
        }
    }
    return n;
}

uint32_t vfs_mount_users(const struct vfs_mount *m)
{
    return vfs_mount_refs(m) - mount_others(m);
}

/** Whether the mount `c` is over the root of the mount it is on. */
static int over_root(const struct vfs_mount *c)
{
    return c->covered && c->covered == c->parent->root;
}

/** Whether a mount in some view is on `m`. With `over`, one over the root
 * of `m` is no such mount, and `*over` has it, or NULL. */
static int has_mounts(const struct vfs_mount *m, struct vfs_mount **over)
{
    struct vfs_mount *c;
    int n = 0;

    if (over) {
        *over = NULL;
    }
    for (c = m->children; c; c = c->sibling) {
        if (vfs_mount_unseen(c)) {
            continue;
        }
        if (over && over_root(c)) {
            *over = c;
        } else {
            n = 1;
        }
    }
    return n;
}

/** Whether the mount `q` on `r` is at the place that `m` is at on its own
 * parent, which shows the same file system as `r`. Two nodes of it are
 * compared; a name of a synthetic directory, which is no node, is compared
 * as the place within the file system. */
static int same_spot(const struct vfs_mount *m, const struct vfs_mount *q)
{
    const char *a[2], *b[2];
    int i = 0, j = 0;

    if (m->covered && q->covered) {
        return m->covered == q->covered;
    }
    a[0] = inner_root(m->parent);
    a[1] = m->covered_path + vfs_place_len(m->parent);
    b[0] = inner_root(q->parent);
    b[1] = q->covered_path + vfs_place_len(q->parent);
    for (;;) {
        while (i < 2 && *a[i] == '\0') {
            i++;
        }
        while (j < 2 && *b[j] == '\0') {
            j++;
        }
        if (i == 2 || j == 2) {
            return i == j;
        }
        if (*a[i]++ != *b[j]++) {
            return 0;
        }
    }
}

/** The next mount from index `*i` on at the place of `m` on a mount that
 * receives from the parent of `m`, `*i` moved past it; NULL at the end. */
static struct vfs_mount *spot_next(const struct vfs_mount *m, int *i)
{
    while (m->parent && m->parent->group && *i < vfs_mount_slots()) {
        struct vfs_mount *q = vfs_mount_at((*i)++);

        if (in_use(q) && q != m && q->parent && q->parent != m->parent && in_use(q->parent) &&
            vfs_mount_base(q->parent) == vfs_mount_base(m->parent) &&
            receives(q->parent, m->parent->group) && same_spot(m, q)) {
            return q;
        }
    }
    return NULL;
}

/** Ask each mount that is at the place of a marked one on a mount that receives
 * from its parent. */
static void marks_ask(void)
{
    int i, j;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);
        struct vfs_mount *q;

        j = 0;
        while (m && m->mark == MARK_GOES && (q = spot_next(m, &j)) != NULL) {
            if (!q->mark) {
                q->mark = MARK_ASKED;
            }
        }
    }
}

/** Have an asked mount stay when a mount that stays would lose its place with
 * it, as Linux's `trim_one` and `trim_ancestors` do (fs/pnode.c): one over the
 * root of a mount that goes takes that mount's place, so in the row of mounts
 * down from one that stays, each asked one stays but where the next is over its
 * root. */
static void marks_trim(void)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *c = vfs_mount_at(i);
        struct vfs_mount *p;

        if (!c || c->mark || vfs_mount_unseen(c)) {
            continue;
        }
        for (p = c->parent; p && p->mark == MARK_ASKED; c = p, p = p->parent) {
            if (!over_root(c)) {
                p->mark = 0;
            }
        }
    }
}

/** Whether the asked mount `q` goes: a locked one goes only with the one it is
 * on, whose place it hides, so of a row of asked mounts those go that are on or
 * above one that is not locked, and all of them when the row is on a mount that
 * goes, as in Linux's `handle_locked` (fs/pnode.c). */
static int asked_goes(const struct vfs_mount *q)
{
    while (q->mark == MARK_ASKED && q->locked) {
        q = q->parent;
    }
    return q->mark != 0;
}

/** Mark the mounts that go with the marked ones, those at the same places on
 * the mounts that receive from their parents. With `named` the one marked is
 * the mount that an unmount names, and no lock keeps a copy of that one. The
 * marks are good until `marks_clear`. */
static void marks_spread(int named)
{
    int i;

    marks_ask();
    marks_trim();
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *q = vfs_mount_at(i);

        if (q && q->mark == MARK_ASKED && (named || asked_goes(q))) {
            q->mark = MARK_GOES;
        }
    }
}

/** Take every mark back. */
static void marks_clear(void)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m) {
            m->mark = 0;
        }
    }
}

/** Mark the copies that an unmount of `m` takes along, and `m`, until
 * `marks_clear`: 1, or 0 with nothing marked when the unmount is passed on to
 * no other mount. */
static int copies_mark(struct vfs_mount *m)
{
    if (!m->parent || !m->parent->group) {
        return 0;
    }
    m->mark = MARK_GOES;
    marks_spread(1);
    return 1;
}

int vfs_umount_busy(struct vfs_mount *m, int spread)
{
    int i, busy = vfs_mount_users(m) > 0 || has_mounts(m, NULL);

    if (busy || !spread || !copies_mark(m)) {
        return busy;
    }
    for (i = 0; i < vfs_mount_slots() && !busy; i++) {
        const struct vfs_mount *q = vfs_mount_at(i);

        busy = q && q != m && q->mark == MARK_GOES && vfs_mount_users(q) > 0;
    }
    marks_clear();
    return busy;
}

/** A copy that stays may be used by anyone. Each that goes is shut by a full
 * barrier before its operations are counted, as `vfs_enter` counts one before
 * it reads `shut`. */
struct vfs_mount *vfs_copies_shut(struct vfs_mount *m)
{
    struct vfs_mount *on = NULL;
    int i;

    if (!copies_mark(m)) {
        return NULL;
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *q = vfs_mount_at(i);

        if (q && q != m && q->mark == MARK_GOES) {
            arch_atomic_xchg(&q->shut, 1);
            on = on || vfs_mount_visits(q) == 0 ? on : q;
        }
    }
    marks_clear();
    return on;
}

void vfs_copies_open(void)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *q = vfs_mount_at(i);

        if (q && q->shut) {
            arch_atomic_xchg(&q->shut, 0);
        }
    }
}

void vfs_umount_mark(struct vfs_mount *m)
{
    m->mark = MARK_GOES;
}

/** Put the mount `over`, which covers the root of `m` and stays when `m` goes,
 * at the place of `m`, or in a row of mounts over each other's roots that go at
 * the place of the lowest, as Linux's `reparent` does (fs/pnode.c): that place
 * is the one `over` had (`marks_trim`). The mounts below `over` take their
 * places from the new one, since a nameless one is entered by its path below
 * its parent's: /proc of the root that bubblewrap leaves over its first bind
 * when it lets go of the old root. With no memory for the paths, all keep the
 * ones they had until the unmount holds no lock and can wait for reclaim
 * (`vfs_places_put`). */
static void topper_stays(struct vfs_mount *over, struct vfs_mount *m)
{
    struct vfs_ref was;

    while (m->parent && m->parent->mark == MARK_GOES) {
        m = m->parent;
    }
    tree_gather(over, NULL, 0);
    if (places_make(over, m->covered_path) == 0) {
        places_take(over);
    } else {
        over->place_owed = 1;
        vfs_places_owed = 1;
    }
    vfs_mount_put_on(over, m->parent, m->covered, &was);
    vfs_place_put(&was); /* the mount that goes holds its root and is not reaped yet */
}

/** Whether some namespace sees a mount that shows the file system of
 * `base`. */
static int volume_seen(const struct vfs_mount *base)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        const struct vfs_mount *m = vfs_mount_at(i);

        if (m && vfs_mount_base(m) == base && !vfs_mount_unseen(m)) {
            return 1;
        }
    }
    return 0;
}

void vfs_hidden_loosen(void)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m && !m->loose && m->parent && vfs_mount_unseen(m) && vfs_mount_unseen(m->parent) &&
            !volume_seen(vfs_mount_base(m->parent))) {
            m->loose = 1;
        }
    }
}

/** Whether the mount `m`, marked as going, comes off the one it is on
 * (`vfs_umount_take`): not from one that goes too when it is locked to it, or
 * with `joined`, when all that goes stays together. The unmount that has
 * begun on a mount takes it off at its end. */
static int goes_off(const struct vfs_mount *m, int joined)
{
    return m->state == VFS_ACTIVE && m->parent && m->on_parent &&
           !((m->locked || joined) && m->parent->mark == MARK_GOES);
}

struct vfs_mount *vfs_umount_take(const struct vfs_mount *named)
{
    struct vfs_mount *over, *q, *off = NULL;
    int i = 0;

    while (named && (q = spot_next(named, &i)) != NULL) {
        q->locked = 0;
    }
    marks_spread(0);
    vfs_seq_begin();
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (!m || m->mark != MARK_GOES) {
            continue;
        }
        (void)has_mounts(m, &over);
        if (over && over->mark != MARK_GOES) {
            topper_stays(over, m);
        }
    }
    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m && m->mark == MARK_GOES) {
            vfs_mount_unsee(m);
            m->loose = 1;
            off = goes_off(m, !named) ? vfs_mount_off(m, off) : off;
        }
    }
    marks_clear();
    vfs_hidden_loosen();
    vfs_seq_end();
    return off;
}
