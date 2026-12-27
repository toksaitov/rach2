/* A held name identifies one directory entry, not every link to an inode. */
#include "name.h"
#include "vfs.h"
#include "walkseq.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../lib/rcu.h"
#include "../mm/kheap.h"

struct vfs_name {
    struct vfs_name *next;
    struct vfs_name *prev;
    struct vfs_ref parent;
    uint32_t refs;
    int mounted; /* it is a mount's (`vfs_name_for_mount`) and in a struct mount_name */
    int deleted;
    uint32_t dir_fold; /* `vfs_ino_fold` of `dir_ino`, 0 while that is not known */
    uint64_t dir_ino;  /* the inode number of `parent` */
    char leaf[VFS_NAME_MAX + 1];
};

/* A mount's record, freed a grace period after its last put. */
struct mount_name {
    struct rcu_head rcu; /* first, so that the callback's head is the block */
    struct vfs_name name;
};

/* The lists of records, a power of two. */
#define NAME_LISTS 1024u

/*
 * Every open or mapped file has a record, tens of thousands on a desktop,
 * so a record is on the list of its directory's node, and a change of a name
 * searches the lists of its directories alone, as Linux's d_move and
 * d_delete touch only the dentries they are given.
 *
 * A list's links and the `refs` of the records on it are under its lock, a
 * spinlock taken with interrupts off and held only while they change or the
 * list is searched, so that opens and last closes in different directories do
 * not wait for each other. A record's directory, with its number, its leaf and
 * `deleted` change under the locks of the list it leaves and the one it goes
 * to, and are read under its list's (`name_lock`, `name_read`), but for
 * `dir_fold` and `deleted`, a word each, which are read without; its mount
 * stays.
 */
struct name_list {
    struct spinlock lock;
    struct vfs_name *first;
};

static struct name_list lists[NAME_LISTS];

/** The mutable base whose operations implement this mount's file system. */
static struct vfs_mount *name_base(struct vfs_mount *mnt)
{
    return mnt->bind_of ? mnt->bind_of : mnt;
}

void vfs_names_init(void)
{
    uint32_t i;

    for (i = 0; i < NAME_LISTS; i++) {
        spin_lock_init(&lists[i].lock, "names");
    }
}

/** The list of the records whose directory's node is `dir`. */
static struct name_list *name_list(const void *dir)
{
    uint32_t h = (uint32_t)((uintptr_t)dir >> 4) * 2654435761u;

    return &lists[(h >> 16) & (NAME_LISTS - 1u)];
}

/** Take the lock of the list `name` is on, which a rename may change until it
 * is held: the list, with the interrupt state for `spin_unlock_irqrestore` in
 * `*flags`. The caller holds the record. */
static struct name_list *name_lock(const struct vfs_name *name, uint32_t *flags)
{
    for (;;) {
        void *dir = *(void *const volatile *)&name->parent.node;
        struct name_list *list = name_list(dir);

        *flags = spin_lock_irqsave(&list->lock);
        if (name->parent.node == dir) {
            return list;
        }
        spin_unlock_irqrestore(&list->lock, *flags);
    }
}

/** Take the locks of the lists of the directories `a` and `b`, by address,
 * or the one lock when they share a list. The interrupt state. */
static uint32_t dirs_lock(const void *a, const void *b)
{
    struct name_list *x = name_list(a), *y = name_list(b);
    uint32_t flags = spin_lock_irqsave(x < y ? &x->lock : &y->lock);

    if (x != y) {
        spin_lock_nested(x < y ? &y->lock : &x->lock, 1);
    }
    return flags;
}

/** Give back what `dirs_lock` took. */
static void dirs_unlock(const void *a, const void *b, uint32_t flags)
{
    struct name_list *x = name_list(a), *y = name_list(b);

    if (x != y) {
        spin_unlock(x < y ? &y->lock : &x->lock);
    }
    spin_unlock_irqrestore(x < y ? &x->lock : &y->lock, flags);
}

/** Put the record on its directory's list, whose lock is held. */
static void name_list_add(struct vfs_name *name)
{
    struct name_list *list = name_list(name->parent.node);

    name->prev = NULL;
    name->next = list->first;
    if (list->first) {
        list->first->prev = name;
    }
    list->first = name;
}

/** Take the record off its directory's list, whose lock is held. */
static void name_list_remove(struct vfs_name *name)
{
    if (name->prev) {
        name->prev->next = name->next;
    } else {
        name_list(name->parent.node)->first = name->next;
    }
    if (name->next) {
        name->next->prev = name->prev;
    }
}

/**
 * A record of `leaf` in `parent`, held once, on its list, and `deleted`
 * from the start when that is set: 0 with it in `*out`; -ENOMEM; or, with
 * `seen` not NULL, -EAGAIN when something that walk has read has changed
 * since (`walk_seen_still`), with nothing kept. The check and the insert are
 * one step under the list's lock, which a change takes after its beginning to
 * update the records, so a change that begins later finds the record.
 */
static int name_new(const struct vfs_ref *parent, const char *leaf, struct walk_seen *seen,
                    int deleted, struct vfs_name **out)
{
    struct vfs_name *name = kmalloc(sizeof(*name));
    struct name_list *list = name_list(parent->node);
    size_t len = 0;
    uint32_t flags;
    int moved;

    *out = NULL;
    if (!name) {
        return -ENOMEM;
    }
    name->parent = *parent;
    vfs_ref_hold(parent);
    vfs_desc_open(parent->mnt);
    name->refs = 1;
    name->mounted = 0;
    name->deleted = deleted;
    name->dir_fold = 0;
    while (len < sizeof(name->leaf) - 1 && leaf[len]) {
        len++;
    }
    k_memcpy(name->leaf, leaf, len);
    name->leaf[len] = '\0';
    flags = spin_lock_irqsave(&list->lock);
    moved = seen && !walk_seen_still(seen);
    if (!moved) {
        name_list_add(name);
    }
    spin_unlock_irqrestore(&list->lock, flags);
    if (moved) {
        vfs_desc_close(name->parent.mnt, name->parent.node, NULL);
        kfree(name);
        return -EAGAIN;
    }
    *out = name;
    return 0;
}

int vfs_name_capture(const struct vfs_ref *parent, const char *leaf, struct vfs_name **out)
{
    *out = NULL;
    if (!parent->mnt->type->ops->hold || !parent->mnt->type->ops->put) {
        return 0;
    }
    return name_new(parent, leaf, NULL, 0, out);
}

int vfs_name_capture_at(const struct vfs_ref *parent, const char *leaf, struct walk_seen *seen,
                        struct vfs_name **out)
{
    *out = NULL;
    if (!parent->mnt->type->ops->hold || !parent->mnt->type->ops->put) {
        return 0;
    }
    return name_new(parent, leaf, seen, 0, out);
}

int vfs_name_capture_deleted(const struct vfs_ref *parent, const char *leaf, struct vfs_name **out)
{
    *out = NULL;
    if (!parent->mnt->type->ops->hold || !parent->mnt->type->ops->put) {
        return 0;
    }
    return name_new(parent, leaf, NULL, 1, out);
}

void vfs_name_change_begin(void)
{
    vfs_seq_begin();
}

void vfs_name_change_end(void)
{
    vfs_seq_end();
}

struct vfs_name *vfs_name_ref(struct vfs_name *name)
{
    struct name_list *list;
    uint32_t flags;

    if (name) {
        list = name_lock(name, &flags);
        name->refs++;
        spin_unlock_irqrestore(&list->lock, flags);
    }
    return name;
}

/** Free a mount's record, a grace period after its last put. */
static void mount_name_free(struct rcu_head *head)
{
    kfree(head);
}

/** The directory's hold is taken under the list's lock, as `name_read` takes
 * it, and the new record goes on the same list in the same hold, so that no
 * change of the name falls between. */
int vfs_name_for_mount(const struct vfs_name *entry, struct vfs_name **out)
{
    struct mount_name *m = kmalloc(sizeof(*m));
    struct name_list *list;
    uint32_t flags;

    *out = NULL;
    if (!m) {
        return -ENOMEM;
    }
    list = name_lock(entry, &flags);
    m->name = *entry;
    m->name.parent.mnt = name_base(entry->parent.mnt);
    m->name.refs = 1;
    m->name.mounted = 1;
    vfs_ref_hold(&m->name.parent);
    name_list_add(&m->name);
    spin_unlock_irqrestore(&list->lock, flags);
    *out = &m->name;
    return 0;
}

/**
 * The last put takes the record off its list under the spinlock and then closes
 * its parent, which may sleep, with the lock let go.
 */
void vfs_name_put(struct vfs_name *name)
{
    struct name_list *list;
    uint32_t flags;

    if (!name) {
        return;
    }
    list = name_lock(name, &flags);
    if (--name->refs != 0) {
        spin_unlock_irqrestore(&list->lock, flags);
        return;
    }
    name_list_remove(name);
    spin_unlock_irqrestore(&list->lock, flags);
    if (name->mounted) {
        struct mount_name *m =
            (struct mount_name *)(void *)((char *)name - offsetof(struct mount_name, name));
        struct vfs_ref dir = name->parent;

        call_rcu(&m->rcu, mount_name_free);
        vfs_ref_put(&dir);
        return;
    }
    vfs_desc_close(name->parent.mnt, name->parent.node, NULL);
    kfree(name);
}

int vfs_name_deleted(const struct vfs_name *name)
{
    return *(const volatile int *)&name->deleted;
}

/**
 * Read the directory of `name` into `dir`, its leaf into `leaf`, of
 * VFS_NAME_MAX + 1 bytes, unless that is NULL, and whether it is deleted,
 * which it returns, in one hold of its list's lock, so that a rename meanwhile
 * gives the old pair or the new one. The directory is held for the caller,
 * which every type does without sleeping, before a rename can let it go.
 */
static int name_read(const struct vfs_name *name, struct vfs_ref *dir, char *leaf)
{
    uint32_t flags;
    struct name_list *list = name_lock(name, &flags);
    int deleted = name->deleted;

    *dir = name->parent;
    vfs_ref_hold(dir);
    if (leaf) {
        k_memcpy(leaf, name->leaf, k_strlen(name->leaf) + 1);
    }
    spin_unlock_irqrestore(&list->lock, flags);
    return deleted;
}

void vfs_name_dir(const struct vfs_name *name, struct vfs_ref *dir)
{
    (void)name_read(name, dir, NULL);
    vfs_desc_open(dir->mnt);
}

uint32_t vfs_ino_fold(uint64_t ino)
{
    uint32_t fold = (uint32_t)ino ^ (uint32_t)(ino >> 32);

    return fold ? fold : 1u;
}

int vfs_name_dir_fold(const struct vfs_name *name, const struct vfs_mount *mnt, uint32_t *fold)
{
    *fold = *(const volatile uint32_t *)&name->dir_fold;
    return name->parent.mnt == mnt;
}

/** The number is asked for once the list's lock is let go, since that may
 * sleep, with the directory held, and kept unless a rename has taken the record
 * to another directory meanwhile. */
int vfs_name_entry(struct vfs_name *name, const struct vfs_mount *mnt, uint64_t *dir_ino,
                   char *leaf)
{
    struct name_list *list;
    struct vfs_ref dir;
    uint32_t flags;
    int known, rc;

    if (name->parent.mnt != mnt) {
        return -1;
    }
    list = name_lock(name, &flags);
    known = name->dir_fold != 0;
    *dir_ino = name->dir_ino;
    k_memcpy(leaf, name->leaf, k_strlen(name->leaf) + 1);
    if (!known) {
        dir = name->parent;
        vfs_ref_hold(&dir);
    }
    spin_unlock_irqrestore(&list->lock, flags);
    if (known) {
        return 0;
    }
    rc = vfs_node_ino(dir.mnt, dir.node, dir_ino);
    if (rc == 0) {
        list = name_lock(name, &flags);
        if (name->parent.node == dir.node) {
            name->dir_ino = *dir_ino;
            name->dir_fold = vfs_ino_fold(*dir_ino);
        }
        spin_unlock_irqrestore(&list->lock, flags);
    }
    vfs_ref_put(&dir);
    return rc == 0 ? 0 : -1;
}

/** Whether two held nodes of the same file system are the same inode. */
static int same_node(struct vfs_mount *mnt, void *a, void *b)
{
    struct vfs_stat x, y;

    return a == b ||
           (vfs_getattr(mnt, a, &x) == 0 && vfs_getattr(mnt, b, &y) == 0 && x.ino == y.ino);
}

/** Verify the entry of a held parent without accepting a different link. */
static int name_still_present(const struct vfs_ref *parent, const char *leaf, void *node)
{
    struct vfs_ref found;
    struct vfs_mount *mnt = parent->mnt;
    int rc;

    found.mnt = mnt;
    rc = mnt->type->ops->lookup(name_base(mnt), parent->node, leaf, &found.node);
    if (rc != 0) {
        return rc;
    }
    rc = same_node(mnt, node, found.node) ? 0 : -ENOENT;
    vfs_ref_put(&found);
    return rc;
}

/** Put a slash and the name `leaf` after the path of its directory in `out`,
 * of `cap` bytes: 0, or -ENAMETOOLONG. */
static int leaf_after(char *out, const char *leaf, uint32_t cap)
{
    uint32_t n = (uint32_t)k_strlen(out), len = (uint32_t)k_strlen(leaf);

    if (n && out[n - 1] == '/') {
        n--;
    }
    if (n + 1 + len + 1 > cap) {
        return -ENAMETOOLONG;
    }
    out[n++] = '/';
    k_memcpy(out + n, leaf, len + 1);
    return 0;
}

int vfs_name_place(const struct vfs_name *name, struct vfs_mount *mnt, char *out, uint32_t cap)
{
    char leaf[VFS_NAME_MAX + 1];
    struct vfs_ref dir;
    int rc;

    (void)name_read(name, &dir, leaf);
    rc = vfs_node_path(mnt, dir.node, out, cap);
    vfs_ref_put(&dir);
    return rc != 0 ? rc : leaf_after(out, leaf, cap);
}

/** Reconstruct one path with its parent held across every sleeping call.
 * Return the lookup or walk error, or 0 with the path and deleted flag. A
 * program that serves the file system is not asked whether the entry is still
 * there, since it may never answer: the record is taken as it is, as Linux's
 * d_path takes a dentry. A parent that has left the tree its bind shows has the
 * path it has within the file system, and the answer is VFS_NAME_OUTSIDE. */
static int name_path_once(struct vfs_name *name, void *node, char *out, uint32_t cap, int *deleted)
{
    struct vfs_ref parent;
    char entry[VFS_NAME_MAX + 1];
    int outside = 0, rc;

    *deleted = name_read(name, &parent, entry);
    rc = *deleted || vfs_served(parent.mnt) ? 0 : name_still_present(&parent, entry, node);
    if (rc == 0) {
        rc = vfs_node_path(parent.mnt, parent.node, out, cap);
        if (rc == -ENOENT && parent.mnt->bind_of) {
            rc = vfs_node_path(name_base(parent.mnt), parent.node, out, cap);
            outside = rc == 0;
        }
    }
    vfs_ref_put(&parent);
    rc = rc == 0 ? leaf_after(out, entry, cap) : rc;
    return rc == 0 && outside ? VFS_NAME_OUTSIDE : rc;
}

/** Share the base mount's lock before taking any inode lock the reverse
 * walk may need. Other types change names under the namespace lock. */
void vfs_name_lock_changes(struct vfs_mount *mnt)
{
    struct vfs_mount *base = name_base(mnt);

    if (base->type->file_locked) {
        down_read(&base->name_walk);
    }
}

/** End a change admitted by vfs_name_lock_changes. */
void vfs_name_unlock_changes(struct vfs_mount *mnt)
{
    struct vfs_mount *base = name_base(mnt);

    if (base->type->file_locked) {
        up_read(&base->name_walk);
    }
}

/** Read the whole path at one walk sequence. The caller's namespace lock
 * excludes changes on other types, but for a file system that a program serves,
 * whose record and whose directories' names are each read as they stand. On a
 * file-locked type, a racing change sends even a failed walk to one retry with
 * the base mount's lock held. */
int vfs_name_path(struct vfs_name *name, void *node, char *out, uint32_t cap, int *deleted)
{
    struct vfs_mount *base = name_base(name->parent.mnt);
    uint64_t seq;
    int rc;

    if (!base->type->file_locked) {
        return name_path_once(name, node, out, cap, deleted);
    }
    if (vfs_seq_read(&seq)) {
        rc = name_path_once(name, node, out, cap, deleted);
        if (vfs_seq_still(seq)) {
            return rc;
        }
    }
    down_write(&base->name_walk);
    rc = name_path_once(name, node, out, cap, deleted);
    up_write(&base->name_walk);
    return rc;
}

/** Exact leaf equality, including the terminating byte. */
static int same_leaf(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Match an entry through its underlying file system, including binds. */
static int names_entry(const struct vfs_name *name, const struct vfs_mount *mnt, const void *dir,
                       const char *leaf)
{
    return !name->deleted && vfs_mount_base(name->parent.mnt) == vfs_mount_base(mnt) &&
           name->parent.node == dir && same_leaf(name->leaf, leaf);
}

int vfs_name_is(const struct vfs_name *name, const struct vfs_ref *dir, const char *leaf)
{
    uint32_t flags;
    struct name_list *list = name_lock(name, &flags);
    int is = names_entry(name, dir->mnt, dir->node, leaf);

    spin_unlock_irqrestore(&list->lock, flags);
    return is;
}

/** The first record of the entry `leaf` in `dir` that is `after` it on the
 * list, or the first of all for NULL. The list's lock is held. */
static struct vfs_name *name_find(struct vfs_name *after, const struct vfs_mount *mnt,
                                  const void *dir, const char *leaf)
{
    struct vfs_name *name = after ? after->next : name_list(dir)->first;

    while (name && !names_entry(name, mnt, dir, leaf)) {
        name = name->next;
    }
    return name;
}

int vfs_name_mounted(const struct vfs_mount *mnt, const void *dir, const char *leaf)
{
    struct name_list *list = name_list(dir);
    struct vfs_name *name = NULL;
    uint32_t flags = spin_lock_irqsave(&list->lock);

    while ((name = name_find(name, mnt, dir, leaf)) != NULL && !name->mounted) {
    }
    spin_unlock_irqrestore(&list->lock, flags);
    return name != NULL;
}

/** One record more of an entry that goes or is replaced, which it tells `name`:
 * 1 for a user of the file, 0 for a mount's. */
static int name_gone(struct vfs_name *name)
{
    name->deleted = 1;
    return !name->mounted;
}

int vfs_name_unlink(struct vfs_mount *mnt, void *dir, const char *leaf)
{
    struct name_list *list = name_list(dir);
    struct vfs_name *name = NULL;
    uint32_t flags = spin_lock_irqsave(&list->lock);
    int users = 0;

    while ((name = name_find(name, mnt, dir, leaf)) != NULL) {
        users += name_gone(name);
    }
    spin_unlock_irqrestore(&list->lock, flags);
    return users;
}

/** A removed record keeps its directory and leaf, since a rename moves none
 * but those that still name an entry (`names_entry`), so they are read without
 * the list's lock. */
int vfs_name_alike(const struct vfs_name *a, const struct vfs_name *b)
{
    if (!vfs_name_deleted(a) || !vfs_name_deleted(b)) {
        return 0;
    }
    return a == b || (vfs_mount_base(a->parent.mnt) == vfs_mount_base(b->parent.mnt) &&
                      a->parent.node == b->parent.node && same_leaf(a->leaf, b->leaf));
}

/** Two records that name one entry are on one list, whose lock keeps both as
 * they are; one on another list names another. */
int vfs_name_one(const struct vfs_name *a, const struct vfs_name *b)
{
    struct name_list *list;
    uint32_t flags;
    int one;

    if (!a || !b || a == b) {
        return 1;
    }
    list = name_lock(a, &flags);
    one = *(void *const volatile *)&b->parent.node == a->parent.node && !a->deleted &&
          names_entry(b, a->parent.mnt, a->parent.node, a->leaf);
    spin_unlock_irqrestore(&list->lock, flags);
    return one || vfs_name_alike(a, b);
}

int vfs_name_same(struct vfs_mount *mnt, void *from, const char *old, void *to, const char *leaf)
{
    struct vfs_ref a, b;
    struct vfs_mount *base = name_base(mnt);
    uint32_t flags = dirs_lock(from, to);
    int rc, named = name_find(NULL, mnt, from, old) || name_find(NULL, mnt, to, leaf);

    dirs_unlock(from, to, flags);
    rc = named ? base->type->ops->lookup(base, from, old, &a.node) : -ENOENT;
    if (rc != 0) {
        return rc == -ENOMEM ? rc : 0;
    }
    a.mnt = b.mnt = mnt;
    rc = base->type->ops->lookup(base, to, leaf, &b.node);
    if (rc == 0) {
        rc = same_node(mnt, a.node, b.node);
        vfs_ref_put(&b);
    } else {
        rc = rc == -ENOMEM ? rc : 0;
    }
    vfs_ref_put(&a);
    return rc;
}

/** Take the records of the entry `leaf` in `dir` off their list, into a
 * chain by `next` that is returned. The lock of `dir`'s list is held, and the
 * caller keeps it until `names_give` has put them back on a list. */
static struct vfs_name *names_take(struct vfs_mount *mnt, void *dir, const char *leaf)
{
    struct vfs_name *name, *next, *taken = NULL;

    for (name = name_find(NULL, mnt, dir, leaf); name; name = next) {
        next = name_find(name, mnt, dir, leaf);
        name_list_remove(name);
        name->next = taken;
        taken = name;
    }
    return taken;
}

/** Give each record of the chain `name` the name `leaf` in `dir`, with a
 * hold on `dir`, which every type takes without sleeping, and put it on
 * that directory's list. The number of them, each of which leaves the
 * caller a hold on its previous directory to put. The locks of the lists of
 * both directories are held. */
static uint32_t names_give(struct vfs_name *name, void *dir, const char *leaf)
{
    size_t len = 0;
    uint32_t count = 0;
    struct vfs_name *next;

    while (len < sizeof(name->leaf) - 1 && leaf[len]) {
        len++;
    }
    for (; name; name = next, count++) {
        next = name->next;
        if (name->parent.node != dir) {
            name->dir_fold = 0;
        }
        name->parent.node = dir;
        vfs_ref_hold(&name->parent);
        k_memcpy(name->leaf, leaf, len);
        name->leaf[len] = '\0';
        name_list_add(name);
    }
    return count;
}

/** Put `count` holds on the directory `dir`, for the records that left it. */
static void names_left(struct vfs_mount *mnt, void *dir, uint32_t count)
{
    struct vfs_ref parent;

    for (; count; count--) {
        parent.mnt = mnt;
        parent.node = dir;
        vfs_ref_put(&parent);
    }
}

int vfs_name_rename(struct vfs_mount *mnt, void *from, const char *old, void *to, const char *leaf)
{
    struct vfs_name *name = NULL;
    uint32_t flags, moved;
    int users = 0;

    if (from == to && same_leaf(old, leaf)) {
        return 0;
    }
    flags = dirs_lock(from, to);
    while ((name = name_find(name, mnt, to, leaf)) != NULL) {
        users += name_gone(name);
    }
    moved = names_give(names_take(mnt, from, old), to, leaf);
    dirs_unlock(from, to, flags);
    names_left(mnt, from, moved);
    return users;
}

void vfs_name_exchange(struct vfs_mount *mnt, void *from, const char *old, void *to,
                       const char *leaf)
{
    struct vfs_name *first, *second;
    uint32_t flags = dirs_lock(from, to), out, back;

    first = names_take(mnt, from, old);
    second = names_take(mnt, to, leaf);
    out = names_give(first, to, leaf);
    back = names_give(second, from, old);
    dirs_unlock(from, to, flags);
    names_left(mnt, from, out);
    names_left(mnt, to, back);
}
