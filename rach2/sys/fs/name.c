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
    uint64_t dir_ino; /* the parent's inode number (`parent_ino`), or 0 */
    uint32_t refs;
    int deleted;
    char leaf[VFS_NAME_MAX + 1];
};

/*
 * The list's links and every record's `refs` are under `names_lock`, a
 * spinlock taken with interrupts off and held only while they change or
 * the list is searched, so that an open or the last close of an ext2 file
 * makes or ends its record without the big lock. A record's parent, leaf
 * and `deleted` change under the big lock alone, while the record is held,
 * and are read under it; the walks that change them hold the spinlock or a
 * reference to each record they reach.
 */
static struct vfs_name *names;
static struct spinlock names_lock = SPINLOCK_INIT_NAMED("names");

/** The mutable base whose operations implement this mount's file system. */
static struct vfs_mount *name_base(struct vfs_mount *mnt)
{
    return mnt->bind_of ? mnt->bind_of : mnt;
}

/** The inode number of the held directory `parent` on a type whose
 * `getattr` reads only the node (`name_cache`), and so neither sleeps nor
 * needs the big lock; 0 on any other. */
static uint64_t parent_ino(const struct vfs_ref *parent)
{
    struct vfs_stat st;

    return parent->mnt->type->name_cache && vfs_getattr(parent->mnt, parent->node, &st) == 0
               ? st.ino
               : 0;
}

/**
 * A record of `leaf` in `parent`, held once, on the list, and `deleted`
 * from the start when that is set: 0 with it in `*out`; -ENOMEM; or, with
 * `checked`, -EAGAIN when a change began since `seq` was read
 * (`vfs_seq_read`), with nothing kept. The check and the insert are one
 * step under `names_lock`, which a change takes after its beginning to
 * update the records, so a change that begins later finds the record.
 */
static int name_new(const struct vfs_ref *parent, const char *leaf, int checked, uint64_t seq,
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
    name->dir_ino = parent_ino(parent);
    vfs_ref_hold(parent);
    vfs_desc_open(parent->mnt);
    name->refs = 1;
    name->deleted = deleted;
    while (len < sizeof(name->leaf) - 1 && leaf[len]) {
        len++;
    }
    k_memcpy(name->leaf, leaf, len);
    flags = spin_lock_irqsave(&names_lock);
    moved = checked && !vfs_seq_still(seq);
    if (!moved) {
        name->prev = NULL;
        name->next = names;
        if (names) {
            names->prev = name;
        }
        names = name;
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
    return name_new(parent, leaf, 0, 0, 0, out);
}

int vfs_name_capture_at(const struct vfs_ref *parent, const char *leaf, uint64_t seq,
                        struct vfs_name **out)
{
    *out = NULL;
    if (!parent->mnt->type->ops->hold || !parent->mnt->type->ops->put) {
        return 0;
    }
    return name_new(parent, leaf, 1, seq, 0, out);
}

int vfs_name_capture_deleted(const struct vfs_ref *parent, const char *leaf, struct vfs_name **out)
{
    *out = NULL;
    if (!parent->mnt->type->ops->hold || !parent->mnt->type->ops->put) {
        return 0;
    }
    return name_new(parent, leaf, 0, 0, 1, out);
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
 * The last put takes the record off the list under the spinlock and then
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
    if (name->prev) {
        name->prev->next = name->next;
    } else {
        names = name->next;
    }
    if (name->next) {
        name->next->prev = name->prev;
    }
    spin_unlock_irqrestore(&names_lock, flags);
    vfs_desc_close(name->parent.mnt, name->parent.node, NULL);
    kfree(name);
}

int vfs_name_deleted(const struct vfs_name *name)
{
    return name->deleted;
}

/** The type whose files are opened without the big lock, ext2, has inode
 * numbers of 32 bits, so that i686, which reads the number in two halves,
 * reads it whole there; any other type's callers hold the big lock. */
uint64_t vfs_name_dir_ino(const struct vfs_name *name)
{
    return *(volatile const uint64_t *)&name->dir_ino;
}

/** The number found is kept, unless the name moved while `getattr` slept,
 * so that a FUSE server is asked once and not at every event. */
uint64_t vfs_name_entry(struct vfs_name *name, char *leaf)
{
    struct vfs_ref dir;
    struct vfs_stat st;
    uint64_t ino = name->dir_ino;

    k_memcpy(leaf, name->leaf, sizeof(name->leaf));
    if (ino == 0) {
        vfs_name_dir(name, &dir);
        ino = vfs_getattr(dir.mnt, dir.node, &st) == 0 ? st.ino : 0;
        if (name->parent.node == dir.node) {
            name->dir_ino = ino;
        }
        vfs_desc_close(dir.mnt, dir.node, NULL);
    }
    return ino;
}

void vfs_name_dir(const struct vfs_name *name, struct vfs_ref *dir)
{
    *dir = name->parent;
    vfs_ref_hold(dir);
    vfs_desc_open(dir->mnt);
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
    struct vfs_ref parent = name->parent;
    char entry[VFS_NAME_MAX + 1];
    uint32_t n, leaf;
    int rc;

    vfs_ref_hold(&parent);
    k_memcpy(entry, name->leaf, sizeof(entry));
    *deleted = name->deleted;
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

void vfs_name_unlink(struct vfs_mount *mnt, void *dir, const char *leaf)
{
    struct vfs_name *name;
    uint32_t flags = spin_lock_irqsave(&names_lock);

    for (name = names; name; name = name->next) {
        if (names_entry(name, mnt, dir, leaf)) {
            name->deleted = 1;
        }
    }
    spin_unlock_irqrestore(&names_lock, flags);
}

int vfs_name_same(struct vfs_mount *mnt, void *from, const char *old, void *to, const char *leaf)
{
    struct vfs_ref a, b;
    struct vfs_mount *base = name_base(mnt);
    struct vfs_name *name;
    uint32_t flags = spin_lock_irqsave(&names_lock);
    int same = 0;

    for (name = names; name; name = name->next) {
        if (names_entry(name, mnt, from, old) || names_entry(name, mnt, to, leaf)) {
            break;
        }
    }
    spin_unlock_irqrestore(&names_lock, flags);
    if (!name || base->type->ops->lookup(base, from, old, &a.node) != 0) {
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

/** The record after `name`, or the list's first for NULL, held; NULL at the
 * end. */
static struct vfs_name *name_next(struct vfs_name *name)
{
    uint32_t flags = spin_lock_irqsave(&names_lock);
    struct vfs_name *next = name ? name->next : names;

    if (next) {
        next->refs++;
    }
    spin_unlock_irqrestore(&names_lock, flags);
    return next;
}

/** Give the record `name` the name `leaf` in directory `to` before the
 * previous parent's put, which may sleep. The big lock covers both fields. */
static void name_move(struct vfs_name *name, void *to, const char *leaf)
{
    struct vfs_ref parent = name->parent;

    name->parent.node = to;
    vfs_ref_hold(&name->parent);
    name->dir_ino = parent_ino(&name->parent);
    k_strncpy(name->leaf, leaf, sizeof(name->leaf));
    name->leaf[sizeof(name->leaf) - 1] = '\0';
    vfs_ref_put(&parent);
}

void vfs_name_rename(struct vfs_mount *mnt, void *from, const char *old, void *to, const char *leaf)
{
    struct vfs_name *name = name_next(NULL), *next;

    while (name) {
        if (names_entry(name, mnt, from, old)) {
            name_move(name, to, leaf);
        } else if (names_entry(name, mnt, to, leaf)) {
            name->deleted = 1;
        }
        next = name_next(name);
        vfs_name_put(name);
        name = next;
    }
}

void vfs_name_exchange(struct vfs_mount *mnt, void *from, const char *old, void *to,
                       const char *leaf)
{
    struct vfs_name *name = name_next(NULL), *next;
    char was[VFS_NAME_MAX + 1];

    k_strncpy(was, old, sizeof(was));
    was[sizeof(was) - 1] = '\0';
    while (name) {
        if (names_entry(name, mnt, from, was)) {
            name_move(name, to, leaf);
        } else if (names_entry(name, mnt, to, leaf)) {
            name_move(name, from, was);
        }
        next = name_next(name);
        vfs_name_put(name);
        name = next;
    }
}

void vfs_name_repoint(struct vfs_mount *mnt, const void *from, void *to)
{
    struct vfs_name *name;
    uint32_t flags = spin_lock_irqsave(&names_lock);

    for (name = names; name; name = name->next) {
        if (name->parent.mnt == mnt && name->parent.node == from) {
            name->parent.node = to;
        }
    }
    spin_unlock_irqrestore(&names_lock, flags);
}
