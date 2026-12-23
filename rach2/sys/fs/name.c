/* A held name identifies one directory entry, not every link to an inode. */
#include "name.h"
#include "vfs.h"
#include "walkseq.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"

struct vfs_name {
    struct vfs_name *next;
    struct vfs_name *prev;
    struct vfs_ref parent;
    uint32_t refs;
    int deleted;
    char leaf[VFS_NAME_MAX + 1];
};

/* The lists of records, a power of two. */
#define NAME_LISTS 1024u

/*
 * Every open or mapped file has a record, tens of thousands on a desktop,
 * so a record is on the list of its directory's node, and a change of a name
 * searches the lists of its directories alone, as Linux's d_move and
 * d_delete touch only the dentries they are given.
 *
 * The lists' links and every record's `refs` are under `names_lock`, a
 * spinlock taken with interrupts off and held only while they change or
 * a list is searched, so that an open or the last close of an ext2 file
 * makes or ends its record without the big lock. A record's directory, leaf
 * and `deleted` change under the spinlock, as a rename on ext2 changes them
 * without the big lock, and are read under it (`name_read`); its mount stays.
 */
static struct vfs_name *names[NAME_LISTS];
static struct spinlock names_lock = SPINLOCK_INIT_NAMED("names");

/** The mutable base whose operations implement this mount's file system. */
static struct vfs_mount *name_base(struct vfs_mount *mnt)
{
    return mnt->bind_of ? mnt->bind_of : mnt;
}

/** The list of the records whose directory's node is `dir`. */
static struct vfs_name **name_list(const void *dir)
{
    uint32_t h = (uint32_t)((uintptr_t)dir >> 4) * 2654435761u;

    return &names[(h >> 16) & (NAME_LISTS - 1u)];
}

/** Put the record on its directory's list. Under `names_lock`. */
static void name_list_add(struct vfs_name *name)
{
    struct vfs_name **list = name_list(name->parent.node);

    name->prev = NULL;
    name->next = *list;
    if (*list) {
        (*list)->prev = name;
    }
    *list = name;
}

/** Take the record off its directory's list. Under `names_lock`. */
static void name_list_remove(struct vfs_name *name)
{
    if (name->prev) {
        name->prev->next = name->next;
    } else {
        *name_list(name->parent.node) = name->next;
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
 * one step under `names_lock`, which a change takes after its beginning to
 * update the records, so a change that begins later finds the record.
 */
static int name_new(const struct vfs_ref *parent, const char *leaf, struct walk_seen *seen,
                    int deleted, struct vfs_name **out)
{
    struct vfs_name *name = kzalloc(sizeof(*name));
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
    name->deleted = deleted;
    while (len < sizeof(name->leaf) - 1 && leaf[len]) {
        len++;
    }
    k_memcpy(name->leaf, leaf, len);
    flags = spin_lock_irqsave(&names_lock);
    moved = seen && !walk_seen_still(seen);
    if (!moved) {
        name_list_add(name);
    }
    spin_unlock_irqrestore(&names_lock, flags);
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
    uint32_t flags;

    if (name) {
        flags = spin_lock_irqsave(&names_lock);
        name->refs++;
        spin_unlock_irqrestore(&names_lock, flags);
    }
    return name;
}

/**
 * The last put takes the record off its list under the spinlock and then
 * closes its parent, which may sleep, with the lock let go. A record of a
 * type that sets `reads_unlocked`, whose parent's `put` takes the big lock
 * where it needs it, may end without the big lock; any other needs it.
 */
void vfs_name_put(struct vfs_name *name)
{
    uint32_t flags;

    if (!name) {
        return;
    }
    flags = spin_lock_irqsave(&names_lock);
    if (--name->refs != 0) {
        spin_unlock_irqrestore(&names_lock, flags);
        return;
    }
    name_list_remove(name);
    spin_unlock_irqrestore(&names_lock, flags);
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
 * which it returns, in one hold of `names_lock`, so that a rename meanwhile
 * gives the old pair or the new one. The directory is held for the caller,
 * which every type does without sleeping, before a rename can let it go.
 */
static int name_read(const struct vfs_name *name, struct vfs_ref *dir, char *leaf)
{
    uint32_t flags = spin_lock_irqsave(&names_lock);
    int deleted = name->deleted;

    *dir = name->parent;
    vfs_ref_hold(dir);
    if (leaf) {
        k_memcpy(leaf, name->leaf, k_strlen(name->leaf) + 1);
    }
    spin_unlock_irqrestore(&names_lock, flags);
    return deleted;
}

void vfs_name_dir(const struct vfs_name *name, struct vfs_ref *dir)
{
    (void)name_read(name, dir, NULL);
    vfs_desc_open(dir->mnt);
}

/** The attributes are read once `names_lock` is let go, since a type's
 * `getattr` may sleep. */
int vfs_name_entry(const struct vfs_name *name, const struct vfs_mount *mnt, uint64_t *dir_ino,
                   char *leaf)
{
    struct vfs_ref dir;
    struct vfs_stat st;
    int rc;

    if (name->parent.mnt != mnt) {
        return -1;
    }
    (void)name_read(name, &dir, leaf);
    rc = vfs_getattr(dir.mnt, dir.node, &st);
    vfs_ref_put(&dir);
    if (rc != 0) {
        return -1;
    }
    *dir_ino = st.ino;
    return 0;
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

/** Reconstruct one path with its parent held across every sleeping call.
 * Return the lookup or walk error, or 0 with the path and deleted flag. */
static int name_path_once(struct vfs_name *name, void *node, char *out, uint32_t cap, int *deleted)
{
    struct vfs_ref parent;
    char entry[VFS_NAME_MAX + 1];
    uint32_t n, leaf;
    int rc;

    *deleted = name_read(name, &parent, entry);
    rc = *deleted ? 0 : name_still_present(&parent, entry, node);
    if (rc == 0) {
        rc = vfs_node_path(parent.mnt, parent.node, out, cap);
        if (rc == -ENOENT && parent.mnt->bind_of) {
            rc = vfs_node_path(name_base(parent.mnt), parent.node, out, cap);
        }
    }
    vfs_ref_put(&parent);
    if (rc != 0) {
        return rc;
    }
    n = (uint32_t)k_strlen(out);
    leaf = (uint32_t)k_strlen(entry);
    if (n && out[n - 1] == '/') {
        n--;
    }
    if (n + 1 + leaf + 1 > cap) {
        return -ENAMETOOLONG;
    }
    out[n++] = '/';
    k_memcpy(out + n, entry, leaf + 1);
    return 0;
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
 * excludes changes on other types. On a file-locked type, a racing change
 * sends even a failed walk to one retry with the base mount's lock held. */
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
static int names_entry(const struct vfs_name *name, struct vfs_mount *mnt, void *dir,
                       const char *leaf)
{
    return !name->deleted && vfs_mount_base(name->parent.mnt) == vfs_mount_base(mnt) &&
           name->parent.node == dir && same_leaf(name->leaf, leaf);
}

/** The first record of the entry `leaf` in `dir` that is `after` it on the
 * list, or the first of all for NULL. Under `names_lock`. */
static struct vfs_name *name_find(struct vfs_name *after, struct vfs_mount *mnt, void *dir,
                                  const char *leaf)
{
    struct vfs_name *name = after ? after->next : *name_list(dir);

    while (name && !names_entry(name, mnt, dir, leaf)) {
        name = name->next;
    }
    return name;
}

void vfs_name_unlink(struct vfs_mount *mnt, void *dir, const char *leaf)
{
    struct vfs_name *name = NULL;
    uint32_t flags = spin_lock_irqsave(&names_lock);

    while ((name = name_find(name, mnt, dir, leaf)) != NULL) {
        name->deleted = 1;
    }
    spin_unlock_irqrestore(&names_lock, flags);
}

int vfs_name_same(struct vfs_mount *mnt, void *from, const char *old, void *to, const char *leaf)
{
    struct vfs_ref a, b;
    struct vfs_mount *base = name_base(mnt);
    uint32_t flags = spin_lock_irqsave(&names_lock);
    int same = 0, named = name_find(NULL, mnt, from, old) || name_find(NULL, mnt, to, leaf);

    spin_unlock_irqrestore(&names_lock, flags);
    if (!named || base->type->ops->lookup(base, from, old, &a.node) != 0) {
        return 0;
    }
    a.mnt = b.mnt = mnt;
    if (base->type->ops->lookup(base, to, leaf, &b.node) == 0) {
        same = same_node(mnt, a.node, b.node);
        vfs_ref_put(&b);
    }
    vfs_ref_put(&a);
    return same;
}

/** Take the records of the entry `leaf` in `dir` off their list, into a
 * chain by `next` that is returned. Under `names_lock`, which the caller
 * keeps until `names_give` has put them back on a list. */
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
 * caller a hold on its previous directory to put. Under `names_lock`. */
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

void vfs_name_rename(struct vfs_mount *mnt, void *from, const char *old, void *to, const char *leaf)
{
    struct vfs_name *name = NULL;
    uint32_t flags, moved;

    if (from == to && same_leaf(old, leaf)) {
        return;
    }
    flags = spin_lock_irqsave(&names_lock);
    while ((name = name_find(name, mnt, to, leaf)) != NULL) {
        name->deleted = 1;
    }
    moved = names_give(names_take(mnt, from, old), to, leaf);
    spin_unlock_irqrestore(&names_lock, flags);
    names_left(mnt, from, moved);
}

void vfs_name_exchange(struct vfs_mount *mnt, void *from, const char *old, void *to,
                       const char *leaf)
{
    struct vfs_name *first, *second;
    uint32_t flags = spin_lock_irqsave(&names_lock), out, back;

    first = names_take(mnt, from, old);
    second = names_take(mnt, to, leaf);
    out = names_give(first, to, leaf);
    back = names_give(second, from, old);
    spin_unlock_irqrestore(&names_lock, flags);
    names_left(mnt, from, out);
    names_left(mnt, to, back);
}

void vfs_name_repoint(struct vfs_mount *mnt, const void *from, void *to)
{
    struct vfs_name *name, *next;
    uint32_t flags = spin_lock_irqsave(&names_lock);

    for (name = *name_list(from); name; name = next) {
        next = name->next;
        if (name->parent.mnt == mnt && name->parent.node == from) {
            name_list_remove(name);
            name->parent.node = to;
            name_list_add(name);
        }
    }
    spin_unlock_irqrestore(&names_lock, flags);
}
