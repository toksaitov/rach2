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
#include "name.h"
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

/* A place a mount is put: what it is on, with no node for a name of a
 * synthetic directory, its path, and the same place within the file system
 * its parent shows, "" for that file system's root. */
struct spot {
    struct vfs_spot to;
    const char *path;
    const char *inner;
};

/** The root of what `m` shows as the front of a path in its file system. */
static const char *inner_root(const struct vfs_mount *m)
{
    return m->bind_of && m->bind_root[1] != '\0' ? m->bind_root : "";
}

/** Put the place of `at` on the mount `r`, which shows the same file system, in
 * `*on` and `*path`: 1, 0 when `r` does not show it, or
 * -ENOMEM. The path of a place on a mount of the tree that moves begins with
 * the place that mount is to have (`places_make`). */
static int spot_on(const struct spot *at, struct vfs_mount *r, struct vfs_spot *on,
                   const char **path)
{
    const char *front = inner_root(r), *rest = at->inner;
    const char *root = r->place_next ? r->place_next : r->covered_path;
    char *place;
    uint32_t n;

    while (*front && *front == *rest) {
        front++;
        rest++;
    }
    if (*front || (*rest && *rest != '/')) {
        return 0;
    }
    on->at.mnt = r;
    on->at.node = !*rest ? r->root : r->type->ops->lookup_rest ? NULL : at->to.at.node;
    on->on = at->to.on;
    n = root[1] == '\0' ? 0 : (uint32_t)k_strlen(root);
    place = kmalloc(n + 1);
    if (!place) {
        return -ENOMEM;
    }
    k_memcpy(place, root, n);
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
    struct vfs_mount *fresh; /* the tree attached, when it was detached, else NULL */
    struct vfs_mount *last;
    struct userns *owner; /* the caller's mount namespace's */
};

/**
 * Whether `r` is a mount of the detached tree that `sp` attaches, which
 * receives no copy of itself: such a tree, as open_tree(2) gives it, is a peer
 * of the mount it was copied from, which may be in the group of its new parent,
 * and Linux passes nothing on to a mount of a namespace without a process
 * (`need_secondary`, fs/pnode.c). A mount of a tree that moves within a
 * namespace receives its copy.
 */
static int of_fresh(const struct spread *sp, const struct vfs_mount *r)
{
    const struct vfs_mount *t;

    for (t = sp->fresh; t; t = t->tree_next) {
        if (t == r) {
            return 1;
        }
    }
    return 0;
}

/** Whether `r` was shared before the attachment under way, which has put the
 * mounts of its own tree in groups by now (`tree_share`). Linux marks those
 * shared once the copies are made (`attach_recursive_mnt`, fs/namespace.c), so
 * that a copy on one of them that only received is no shared one. */
static int was_shared(const struct vfs_mount *r)
{
    return r->group && r->mark != MARK_GROUP;
}

/** The place of `c` in the tree `src` when that tree is put at `path`. */
static const char *twin_place(const struct vfs_mount *src, const struct vfs_mount *c,
                              const char *path)
{
    const char *tail = c->covered_path + vfs_place_len(src);

    return vfs_text_join(path[1] == '\0' ? "" : path, tail);
}

/** Put in `to` what the copy of the mount `c` is on: the copy of its parent, at
 * the same node. */
static void twin_spot(const struct vfs_mount *c, struct vfs_spot *to)
{
    to->at.mnt = c->parent->twin;
    to->at.node = c->covered;
    to->on = c->on;
}

/**
 * Copy the tree `src` onto the mount `r` at the spread's place: peers of the
 * mounts of `src` or, with `slave`, mounts that receive from them, each in a
 * new group when `r` was shared (`was_shared`). `*made` has the copy, or NULL
 * when `r` does not show the place or is in a detached tree, which receives
 * nothing, as on Linux, until it has a place. A copy into a namespace of
 * another user namespace cannot be taken apart there (`locked`). 0, -ENOMEM,
 * or -ENOSPC for a namespace with too many mounts.
 */
static int tree_copy(struct spread *sp, struct vfs_mount *src, struct vfs_mount *r, int slave,
                     struct vfs_mount **made)
{
    const struct mntns *ns = mntns_of_id((uint32_t)vfs_mount_ns_id(r));
    struct vfs_mount *s, *n, *top = NULL, *end = NULL;
    const char *path = NULL;
    struct vfs_spot on, below;
    int rc = ns->detached ? 0 : spot_on(&sp->at, r, &on, &path);

    *made = NULL;
    if (rc <= 0) {
        return rc;
    }
    for (s = src; s; s = s->tree_next) {
        if (s == src) {
            n = vfs_mount_clone(s, &on, vfs_text_copy(path), ns->id);
        } else {
            twin_spot(s, &below);
            n = vfs_mount_clone(s, &below, twin_place(src, s, path), ns->id);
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
            if (was_shared(r) && group_new(n) != 0) {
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

/** Whether `r`, a mount in use in a group, is the first of it in the table that
 * may receive from the spread `sp`. */
static int group_first(const struct spread *sp, const struct vfs_mount *r)
{
    int i;

    for (i = 0; vfs_mount_at(i) != r; i++) {
        const struct vfs_mount *c = vfs_mount_at(i);

        if (in_use(c) && c->group == r->group && !of_fresh(sp, c)) {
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

        if (!in_use(r) || r->group != group || r == sp->at.to.at.mnt || of_fresh(sp, r)) {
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

        if (!in_use(r) || r->master != lv->group || of_fresh(sp, r)) {
            continue;
        }
        if (!was_shared(r)) {
            rc = tree_copy(sp, lv->from, r, 1, &made);
        } else if (group_first(sp, r)) {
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
    lv->group = sp->at.to.at.mnt->group;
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

/** Copy the tree `top`, gathered or just made, wherever what is mounted on
 * `to`, at the place `path`, belongs too, but with `fresh`, for a tree that was
 * detached, onto none of its own mounts. The copies are linked after `top`
 * through `trees`. 0, or the error of `tree_copy`. */
static int spread_from(struct vfs_mount *top, const struct vfs_spot *to, const char *path,
                       int fresh)
{
    const struct vfs_mount *parent = to->at.mnt;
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
    sp.at.to = *to;
    sp.at.path = path;
    sp.fresh = fresh ? top : NULL;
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
            (m->covered ? vfs_name_one(c->on, m->on)
                        : place_is(c->covered_path, m->covered_path))) {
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
    struct vfs_spot was, root;

    vfs_seq_begin();
    for (t = top; t; t = t->trees) {
        over = same_place(t);
        if (over) {
            root.at.mnt = t;
            root.at.node = t->root;
            root.on = t->top;
            vfs_mount_put_on(over, &root, &was);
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

/** Put in `to` what the mount `m` is on. */
static void spot_of(const struct vfs_mount *m, struct vfs_spot *to)
{
    to->at.mnt = m->parent;
    to->at.node = m->covered;
    to->on = m->on;
}

int vfs_tree_join(struct vfs_mount *top)
{
    struct vfs_spot to;
    int rc;

    spot_of(top, &to);
    rc = spread_from(top, &to, top->covered_path, 0);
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

int vfs_tree_bind(struct vfs_mount *top, struct vfs_mount *from, const char *full)
{
    uint32_t len = full[1] == '\0' ? 0 : (uint32_t)k_strlen(full);
    struct vfs_mount *c, *n, *last = top;
    struct vfs_spot to;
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
        if (!c->parent->twin || c == top || c->unbindable) {
            continue;
        }
        twin_spot(c, &to);
        n = vfs_mount_clone(c, &to, vfs_text_join(front, c->covered_path + len),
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

int vfs_tree_move(struct vfs_mount *m, const struct vfs_spot *to, const char *path,
                  struct vfs_spot *old, const char **was)
{
    const char *place = vfs_text_copy(m->covered_path);
    uint32_t id = (uint32_t)vfs_mount_ns_id(m);
    int rc, fresh = vfs_mount_detached(m);

    tree_gather(m, NULL, 0);
    rc = place ? places_make(m, path) : -ENOMEM;
    m->trees = NULL;
    vfs_seq_begin();
    if (rc == 0) {
        rc = tree_view(m, (uint32_t)vfs_mount_ns_id(to->at.mnt));
    }
    if (rc == 0) {
        rc = spread_from(m, to, path, fresh);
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
    vfs_mount_put_on(m, to, old);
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

/** Set the places that `pivot_places` made, or with a zero `take` let go of
 * them. */
static void pivot_places_end(int take)
{
    int i;

    for (i = 0; i < vfs_mount_slots(); i++) {
        struct vfs_mount *m = vfs_mount_at(i);

        if (m && m->place_next && take) {
            vfs_mount_place_set(m, m->place_next);
        } else if (m) {
            vfs_text_free(m->place_next);
        }
        if (m) {
            m->place_next = NULL;
        }
    }
}

/** Make in `place_next` the place of each mount in the tree of the old root
 * `old` for when `to`, a mount in it, is where `old` is and `old` is at `put`,
 * a place of the tree of `to` by then: whoever sees it, and one being made or
 * unmounted too. 0; or -ENAMETOOLONG for a place that would be too long, or
 * -ENOMEM, with none made. */
static int pivot_places(const struct vfs_mount *to, const struct vfs_mount *old, const char *put)
{
    int i, rc = 0;

    for (i = 0; i < vfs_mount_slots() && rc == 0; i++) {
        struct vfs_mount *m = vfs_mount_at(i);
        const struct vfs_mount *top;
        const char *front;
        uint32_t len;

        if (!m || !vfs_mount_within(m, old)) {
            continue;
        }
        top = vfs_mount_within(m, to) ? to : old;
        front = top == to ? old->covered_path : put;
        len = vfs_place_len(top);
        if (!place_in(m->covered_path, top->covered_path, len)) {
            continue;
        }
        if (k_strlen(front) + k_strlen(m->covered_path + len) >= VFS_COVERED_PATH_MAX) {
            rc = -ENAMETOOLONG;
        } else {
            m->place_next = twin_place(top, m, front);
            rc = m->place_next ? 0 : -ENOMEM;
        }
    }
    if (rc != 0) {
        pivot_places_end(0);
    }
    return rc;
}

int vfs_tree_pivot(struct vfs_mount *to, struct vfs_mount *old, const struct vfs_ref *at,
                   int nameless, const char *path, struct vfs_spot was[2])
{
    struct vfs_spot place;
    const char *put = vfs_text_join(old->covered_path[1] == '\0' ? "" : old->covered_path,
                                    path + vfs_place_len(to));
    int rc = put ? pivot_places(to, old, put) : -ENOMEM;

    vfs_text_free(put);
    if (rc != 0) {
        return rc;
    }
    vfs_seq_begin();
    if (old->locked) {
        to->locked = 1;
        old->locked = 0;
    }
    spot_of(old, &place);
    vfs_mount_put_on(to, &place, &was[0]); /* first: no ring of parents */
    place.at.mnt = at->mnt;
    place.at.node = nameless ? NULL : at->node;
    place.on = NULL;
    vfs_mount_put_on(old, &place, &was[1]);
    pivot_places_end(1);
    vfs_seq_end();
    return 0;
}

/** Put the front `to` in place of the front `from`, both places, of `path`, a
 * place in a path page: 0, -ENOENT for one that is not at or below `from`, or
 * -ENAMETOOLONG, with `path` as it was. */
static int front_moved(char *path, const char *from, const char *to)
{
    uint32_t fl = from[1] == '\0' ? 0 : (uint32_t)k_strlen(from);
    uint32_t tl = to[1] == '\0' ? 0 : (uint32_t)k_strlen(to), n;

    if (!place_in(path, from, fl)) {
        return -ENOENT;
    }
    n = path[fl] == '/' && path[fl + 1] == '\0' ? 0 : (uint32_t)k_strlen(path + fl);
    if (tl + n + 2 > VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    k_memmove(path + tl, path + fl, n);
    k_memcpy(path, to, tl);
    path[tl + n] = '\0';
    if (tl + n == 0) {
        k_memcpy(path, "/", 2);
    }
    return 0;
}

/** Whether the directory `node` of `mnt` is the one `at` names. */
static int dir_is(const struct vfs_mount *mnt, const void *node, const struct vfs_ref *at)
{
    return mnt == at->mnt && node == at->node;
}

/** The tree of `pv` that the mount `m` is in, the old root's before the new
 * one's, which it is in by now: its top, with the place that had into `*was`;
 * NULL for neither, and for a NULL `m`. */
static const struct vfs_mount *pivot_tree(const struct pivot_moved *pv, const struct vfs_mount *m,
                                          const char **was)
{
    int in_old = m && vfs_mount_within(m, pv->old.mnt);

    *was = in_old ? pv->old_was : pv->to_was;
    return in_old ? pv->old.mnt : m && vfs_mount_within(m, pv->to.mnt) ? pv->to.mnt : NULL;
}

/** The next process that `pivot_dirs` is to see: of those above the pid
 * `after`, the one of the least pid with its root or its working directory in a
 * tree of `pv`, of those that share a record of their directories the first; or
 * with `left` any whose root or working directory is still the old root. With a
 * reference to its record, or NULL. */
static process_t *pivot_next(const struct pivot_moved *pv, uint32_t after, int left)
{
    uint32_t flags = tasklist_read_lock();
    process_t *p, *best = NULL;
    struct vfs_ref cwd, root;
    const char *was;

    proc_for_each(p)
    {
        int due;

        if (p->state == PROC_UNUSED || p->state == PROC_ZOMBIE || p->pid <= after ||
            (best && p->pid >= best->pid) || proc_dir_of(p, 0, &cwd) != 0 ||
            proc_dir_of(p, 1, &root) != 0) {
            continue;
        }
        due = left ? dir_is(cwd.mnt, cwd.node, &pv->old) || dir_is(root.mnt, root.node, &pv->old)
                   : (!root.mnt && pv->machine) || pivot_tree(pv, cwd.mnt, &was) ||
                         pivot_tree(pv, root.mnt, &was);
        if (due && !cwd_counted(p)) {
            best = p;
        }
    }
    if (best) {
        proc_ref_get(best);
    }
    tasklist_read_unlock(flags);
    return best;
}

/** Make in `pv->text`, the path of a working directory as a process stored it,
 * the one it has now. `root_was` and `cwd_was` are the places that the trees
 * `root_top` and `cwd_top` had, in which the process's root and that directory
 * are, or NULL trees; `pv->root` is the root's path as it is now, `pv->made` a
 * page to work in. A path that does not fit, or that a rename has made old,
 * becomes that of the directory's tree. In a read section of RCU. */
static void pivot_text(const struct pivot_moved *pv, const struct vfs_mount *root_top,
                       const char *root_was, const struct vfs_mount *cwd_top, const char *cwd_was)
{
    const char *place = cwd_top ? rcu_dereference(const char, cwd_top->covered_path) : "/";
    char *text = pv->text, *made = pv->made;
    int rc = 0;

    if (text[0] == '/' && text[1] == '/') {
        k_memmove(text, text + 1, k_strlen(text));
    } else {
        k_strncpy(made, pv->root, VFS_PATH_MAX);
        if (root_top) {
            rc = front_moved(made, rcu_dereference(const char, root_top->covered_path), root_was);
        }
        rc = rc == 0 ? front_moved(text, "/", made) : rc;
    }
    if (rc == 0 && cwd_top) {
        rc = front_moved(text, cwd_was, place);
    }
    if (rc != 0) {
        k_strncpy(text, place, VFS_PATH_MAX);
    }
    place_from(pv->root, text, made);
}

/**
 * Give the process `p` in `fs`, its directories, which the caller holds
 * (`proc_fs_hold`), what it has after `pv`: the new root for a root or a
 * working directory that is the old root itself, as Linux's `chroot_fs_refs`
 * does (fs/fs_struct.c in 6.12), and for a working directory in one of the
 * trees the path it has from the process's root now. What is stored was read at
 * one count of the record: -EAGAIN when that has moved, for the caller to come
 * again; -ENOMEM; or 0. With no memory for the path, `bare` stores "/" for it,
 * since what shows it makes it from the directory anew. May sleep.
 */
static int pivot_dirs(process_t *p, struct fs_struct *fs, const struct pivot_moved *pv, int bare)
{
    struct vfs_dirs_new next = {NULL, NULL, NULL, NULL, NULL};
    uint32_t since = fs_dirs_read(fs, pv->text, NULL), flags;
    const struct vfs_mount *root_top, *cwd_top;
    const char *root_was, *cwd_was;
    int rooted, homed, stood, rc = root_text(p, pv->root);

    if (rc == -ENOMEM && !bare) {
        return rc;
    }
    rcu_read_lock();
    flags = spin_lock_irqsave(&fs->lock);
    stood = fs->dirs.moves == since;
    rooted = fs->root_mnt ? dir_is(fs->root_mnt, fs->root_node, &pv->old) : pv->machine;
    homed = dir_is(fs->cwd_mnt, fs->cwd_node, &pv->old);
    root_top = pivot_tree(pv, fs->root_mnt, &root_was);
    cwd_top = pivot_tree(pv, homed ? pv->to.mnt : fs->cwd_mnt, &cwd_was);
    spin_unlock_irqrestore(&fs->lock, flags);
    if (rooted) {
        root_top = pv->to.mnt;
        root_was = pv->old_was;
        k_strncpy(pv->root, rcu_dereference(const char, root_top->covered_path), VFS_PATH_MAX);
        rc = 0;
    }
    if (rc == 0 && homed) {
        place_from(pv->root, rcu_dereference(const char, cwd_top->covered_path), pv->made);
    } else if (stood && rc == 0) {
        pivot_text(pv, root_top, root_was, cwd_top, cwd_was);
    }
    rcu_read_unlock();
    if (!stood) {
        return -EAGAIN;
    }
    next.path = bare || (homed && rc != 0) ? "/" : rc == 0 ? pv->made : NULL;
    next.cwd = homed ? &pv->to : NULL;
    next.root = rooted ? &pv->to : NULL;
    next.since = &since;
    return vfs_dirs_store(fs, &next, NULL);
}

void vfs_pivot_dirs(const struct pivot_moved *pv)
{
    struct fs_struct *fs;
    uint32_t pid = 0;
    uint64_t since = 0;
    process_t *p;
    int rc, left, bare = 0;

    refusals_forget();
    for (left = 0; left < 2; left++) {
        while ((p = pivot_next(pv, left ? 0 : pid, left)) != NULL) {
            pid = p->pid;
            fs = proc_fs_hold(p);
            do {
                rc = fs ? pivot_dirs(p, fs, pv, bare) : 0;
                bare = rc == -ENOMEM && !refusal_wait_work(&since);
            } while (rc == -EAGAIN || rc == -ENOMEM);
            proc_fs_unhold(fs);
            proc_ref_put(p);
        }
    }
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
 * compared, with the entries of a file; a name of a synthetic directory, which
 * is no node, is compared as the place within the file system. */
static int same_spot(const struct vfs_mount *m, const struct vfs_mount *q)
{
    const char *a[2], *b[2];
    int i = 0, j = 0;

    if (m->covered && q->covered) {
        return m->covered == q->covered && vfs_name_one(m->on, q->on);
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
    struct vfs_spot to, was;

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
    spot_of(m, &to);
    vfs_mount_put_on(over, &to, &was);
    vfs_place_put(&was); /* the mount that goes holds its root and is not reaped yet */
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
    if (named) {
        marks_spread(0);
    }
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
    vfs_seq_end();
    return off;
}
