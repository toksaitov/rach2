/* fusectl lists daemon connections and permits their owners to abort them. */

#include "control.h"
#include "fusefs.h"

#include "../synthfs.h"
#include "../sysfs.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/refcount.h"
#include "../../lib/spinlock.h"
#include "../../mm/kheap.h"

#define FUSECTL_MAGIC 0x65735543u

enum control_kind { CTL_DIR, CTL_WAITING, CTL_ABORT, CTL_BACKGROUND, CTL_CONGESTION, CTL_COUNT };

static const struct {
    const char *name;
    uint32_t mode;
} controls[] = {{"", 0040500u},
                {"waiting", 0100400u},
                {"abort", 0100200u},
                {"max_background", 0100600u},
                {"congestion_threshold", 0100600u}};

struct fuse_ctl_node {
    struct fuse_ctl *ctl; /* NULL for the file system root */
    unsigned int kind;
};

struct fuse_ctl {
    struct fuse_ctl *next;
    struct fuse_ctl **link;
    struct fuse_conn *fc;
    uint32_t id, uid, gid;
    volatile unsigned int refs;
    char name[12];
    struct fuse_ctl_node nodes[CTL_COUNT];
};

static struct fuse_ctl_node control_root;

/* The list of the records, newest first, their `next` and `link`, and
 * `next_id` are under `list_lock`, under which nothing is taken. A record on
 * the list has a reference for it. */
static struct spinlock list_lock = SPINLOCK_INIT_NAMED("fuse_connections");
static struct fuse_ctl *first_ctl;
static uint32_t next_id = 0x10000u;

/** Write a 32-bit decimal number and optional newline to a local buffer. */
static uint32_t text_number(char *buf, uint32_t value, int newline)
{
    char reverse[10];
    uint32_t n = 0, j = 0;

    do {
        reverse[n++] = (char)('0' + value % 10u);
        value /= 10u;
    } while (value);
    while (n) {
        buf[j++] = reverse[--n];
    }
    if (newline) {
        buf[j++] = '\n';
    }
    buf[j] = '\0';
    return j;
}

int fuse_control_add(struct vfs_mount *mnt, struct fuse_fs *fs)
{
    struct fuse_ctl *ctl = kzalloc(sizeof(*ctl));
    unsigned int i;
    uint32_t flags;

    if (!ctl) {
        return -ENOMEM;
    }
    ctl->refs = 1;
    ctl->fc = fs->conn;
    ctl->uid = fs->uid;
    ctl->gid = fs->gid;
    for (i = 0; i < CTL_COUNT; i++) {
        ctl->nodes[i].ctl = ctl;
        ctl->nodes[i].kind = i;
    }
    flags = spin_lock_irqsave(&list_lock);
    if (next_id > 0xfffffu) {
        spin_unlock_irqrestore(&list_lock, flags);
        kfree(ctl);
        return -ENOSPC;
    }
    ctl->id = next_id++;
    text_number(ctl->name, ctl->id, 0);
    fuse_conn_get(ctl->fc);
    ctl->next = first_ctl;
    ctl->link = &first_ctl;
    if (first_ctl) {
        first_ctl->link = &ctl->next;
    }
    first_ctl = ctl;
    spin_unlock_irqrestore(&list_lock, flags);
    if (!mnt->source_dev) {
        mnt->source_dev = (ctl->id & 0xffu) | ((ctl->id & ~0xffu) << 12);
    }
    fs->ctl = ctl;
    return 0;
}

/** Drop a control directory or an open file's reference. */
static void control_put(struct fuse_ctl *ctl)
{
    if (ctl && ref_put(&ctl->refs)) {
        fuse_conn_put(ctl->fc);
        kfree(ctl);
    }
}

void fuse_control_remove(struct fuse_ctl *ctl)
{
    uint32_t flags;

    if (ctl) {
        flags = spin_lock_irqsave(&list_lock);
        *ctl->link = ctl->next;
        if (ctl->next) {
            ctl->next->link = ctl->link;
        }
        ctl->link = NULL;
        spin_unlock_irqrestore(&list_lock, flags);
        control_put(ctl);
    }
}

/** Hold the connection's control record for a VFS node. */
static void ctl_hold(struct vfs_mount *mnt, void *node)
{
    struct fuse_ctl_node *n = node;

    (void)mnt;
    if (n->ctl) {
        ref_get(&n->ctl->refs);
    }
}

/** Release a VFS node, with the root kept in static memory. */
static void ctl_put(struct vfs_mount *mnt, void *node)
{
    struct fuse_ctl_node *n = node;

    (void)mnt;
    control_put(n->ctl);
}

/** Return whether the two path components have the same bytes. */
static int name_equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Find one connection at the root or a file below its directory. */
static int ctl_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **out)
{
    struct fuse_ctl_node *d = dir ? dir : &control_root;
    struct fuse_ctl *ctl = d->ctl;
    unsigned int i;
    uint32_t flags;

    if (d->kind != CTL_DIR) {
        return -ENOTDIR;
    }
    if (name_equal(name, "..")) {
        *out = &control_root;
        return 0;
    }
    if (ctl) {
        if (ctl->link) {
            for (i = 1; i < CTL_COUNT; i++) {
                if (name_equal(name, controls[i].name)) {
                    *out = &ctl->nodes[i];
                    ctl_hold(mnt, *out);
                    return 0;
                }
            }
        }
    } else {
        flags = spin_lock_irqsave(&list_lock);
        for (ctl = first_ctl; ctl && !name_equal(name, ctl->name); ctl = ctl->next) {
        }
        if (ctl) {
            *out = &ctl->nodes[CTL_DIR];
            ctl_hold(mnt, *out);
        }
        spin_unlock_irqrestore(&list_lock, flags);
        return ctl ? 0 : -ENOENT;
    }
    return -ENOENT;
}

/** The control inode number is unique among a mount's currently held nodes. */
static uint64_t ctl_ino(const struct fuse_ctl_node *n)
{
    return n->ctl ? (uint64_t)n->ctl->id * CTL_COUNT + n->kind : 1;
}

/** Report file ownership and the permissions of its control operation. */
static int ctl_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    const struct fuse_ctl_node *n = node ? node : &control_root;

    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    st->ino = ctl_ino(n);
    st->mode = n->ctl ? controls[n->kind].mode : 0040555u;
    st->nlink = n->kind == CTL_DIR ? 2 : 1;
    if (n->ctl) {
        st->uid = n->ctl->uid;
        st->gid = n->ctl->gid;
    }
    return 0;
}

/** Fill a dirent for the connection directory or a file below it. */
static int ctl_dirent(struct vfs_dirent *ent, const char *name, const struct fuse_ctl_node *n)
{
    k_strncpy(ent->name, name, sizeof(ent->name));
    ent->ino = ctl_ino(n);
    ent->is_dir = n->kind == CTL_DIR;
    ent->type = ent->is_dir ? VFS_DT_DIR : VFS_DT_REG;
    return 1;
}

/** Use connection IDs as root listing cookies, so a removal skips no peer. */
static int ctl_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor,
                       struct vfs_dirent *ent)
{
    const struct fuse_ctl_node *n = handle;
    const struct fuse_ctl *ctl;
    uint32_t i, flags;
    int rc = 0;

    (void)mnt;
    if (n->kind != CTL_DIR) {
        return -ENOTDIR;
    }
    if (*cursor < 2) {
        i = (*cursor)++;
        return ctl_dirent(ent, i ? ".." : ".", i ? &control_root : n);
    }
    if (n->ctl) {
        i = *cursor - 1;
        if (!n->ctl->link || i >= CTL_COUNT) {
            return 0;
        }
        (*cursor)++;
        return ctl_dirent(ent, controls[i].name, &n->ctl->nodes[i]);
    }
    flags = spin_lock_irqsave(&list_lock);
    for (ctl = first_ctl; ctl && *cursor != 2 && ctl->id >= *cursor; ctl = ctl->next) {
    }
    if (ctl) {
        *cursor = ctl->id;
        rc = ctl_dirent(ent, ctl->name, &ctl->nodes[CTL_DIR]);
    }
    spin_unlock_irqrestore(&list_lock, flags);
    return rc;
}

/** Read the live request count or the chosen queue limit with an offset. */
static int32_t ctl_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                        uint64_t offset)
{
    const struct fuse_ctl_node *n = handle;
    uint32_t len, value;
    char text[12];

    (void)mnt;
    if (!n->ctl || n->kind == CTL_DIR || n->kind == CTL_ABORT) {
        return -EINVAL;
    }
    if (!n->ctl->link) {
        return 0;
    }
    value = n->kind == CTL_WAITING ? fuse_conn_waiting(n->ctl->fc)
                                   : fuse_conn_limit(n->ctl->fc, n->kind == CTL_CONGESTION);
    len = text_number(text, value, 1);
    if (offset >= len) {
        return 0;
    }
    if (count > len - (uint32_t)offset) {
        count = len - (uint32_t)offset;
    }
    k_memcpy(buf, text + (uint32_t)offset, count);
    return (int32_t)count;
}

/** Parse a positive queue limit with an optional trailing newline. */
static int ctl_number(const char *text, uint32_t len)
{
    uint32_t i, value = 0;

    if (len && text[len - 1] == '\n') {
        len--;
    }
    if (!len || len > 5) {
        return -EINVAL;
    }
    for (i = 0; i < len; i++) {
        uint32_t digit = (uint32_t)(text[i] - '0');

        if (digit > 9) {
            return -EINVAL;
        }
        value = 10u * value + digit;
    }
    return value ? (int)value : -EINVAL;
}

/** Abort on any nonempty write, or set a limit with one complete record. */
static int32_t ctl_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                         uint64_t offset)
{
    struct fuse_ctl_node *n = handle;
    int value, rc;

    (void)mnt;
    if (!n->ctl || !n->ctl->link) {
        return -ENOENT;
    }
    if (n->kind == CTL_ABORT) {
        if (count) {
            fuse_conn_abort(n->ctl->fc);
        }
        return (int32_t)count;
    }
    if (offset || (n->kind != CTL_BACKGROUND && n->kind != CTL_CONGESTION)) {
        return -EINVAL;
    }
    value = ctl_number(buf, count);
    if (value < 0) {
        return value;
    }
    rc = fuse_conn_set_limit(n->ctl->fc, n->kind == CTL_CONGESTION, (uint32_t)value);
    return rc ? rc : (int32_t)count;
}

/** Give the VFS a stable root for the connection registry. */
static int ctl_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags, const char *opts)
{
    (void)dev;
    (void)flags;
    if (opts && *opts) {
        return -EINVAL;
    }
    mnt->root = &control_root;
    mnt->flags |= VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC;
    return 0;
}

/** Report fusectl's file-system magic and zero storage blocks. */
static int ctl_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    st->magic = FUSECTL_MAGIC;
    st->bsize = 4096;
    st->namelen = VFS_NAME_MAX;
    return 0;
}

int fuse_control_register(void)
{
    static struct vfs_ops ops;
    static const struct vfs_type type = {"fusectl", ctl_mount,       &ops, 1, 1, 0, 0, 0, 0,
                                         0,         VFS_DIRECT_NONE, 0,    0, 0};
    int sys = sysfs_anchor(SYSFS_ROOT, 0);
    int fs = sys > 0 ? sysfs_node_child(sys, "fs", 2) : sys;
    int fuse;

    if (fs == 0) {
        fs = sysfs_add_dir(sys, "fs");
    }
    if (fs < 0) {
        return fs;
    }
    fuse = sysfs_add_dir(fs, "fuse");
    if (fuse < 0) {
        return fuse;
    }
    if (sysfs_add_dir(fuse, "connections") < 0) {
        sysfs_remove(fuse);
        return -ENOMEM;
    }
    ops.lookup = ctl_lookup;
    ops.hold = ctl_hold;
    ops.put = ctl_put;
    ops.getattr = ctl_getattr;
    ops.read = ctl_read;
    ops.write = ctl_write;
    ops.readdir = ctl_readdir;
    ops.statfs = ctl_statfs;
    return vfs_register_type(&type);
}
