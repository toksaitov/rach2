/*
 * inode.c: the pstore file system, one directory holding a file for each
 * record ramoops found at boot, as Linux 6.12's fs/pstore/inode.c shows
 * them; removing a file erases its record.
 */
#include "pstore.h"

#include "../fs/synthfs.h"
#include "../fs/sysfs.h"
#include "../fs/vfs.h"
#include "../io/inotify.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/kstd.h"
#include "../lib/rcu.h"
#include "../lib/refcount.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../proc/mutex.h"
#include "../rtc.h"

/* The magic number statfs reports, Linux's PSTOREFS_MAGIC. */
#define PSTOREFS_MAGIC 0x6165676cu

#define PS_IFDIR 0040000u
#define PS_IFREG 0100000u

/*
 * A file, or the root directory. `refs` counts the list's own reference, and
 * the walks and the open descriptions that hold a file; one unlinked is off the
 * list without the list's, and its last put frees it a grace period later, for
 * a walk that found it and holds nothing (`ps_lookup_rcu`). The root lasts the
 * life of the kernel. `next`, `removed` and what a setattr or a truncation
 * changes are under `files_lock`; the rest stays as it was made.
 */
struct pstore_file {
    char name[48];
    int type;
    uint32_t id;
    char *buf;           /* the record, kmalloc'd */
    uint32_t size;       /* saved record length */
    uint64_t inode_size; /* stat size after truncation */
    uint64_t ino;
    int64_t time_s, time_ns;    /* mtime: the record's, else made_ */
    int64_t ctime_s, ctime_ns;  /* ctime: mtime's until a setattr sets it */
    int64_t made_s, made_ns;    /* atime: when the file was made, the first mount */
    uint32_t mode;              /* the permission bits: 0444, the root's 0750 */
    uint32_t uid, gid;          /* root's until a chown */
    volatile unsigned int refs; /* refcount.h */
    int removed;
    struct pstore_file *next;
    struct rcu_head rcu;
};

static struct pstore_file root;
static struct pstore_file *files; /* in the order they were found */
static uint64_t last_ino = 1;

/* The list and the attributes of its files and of the root, a leaf. */
static struct spinlock files_lock = SPINLOCK_INIT_NAMED("pstore_files");

/** Whether the strings `a` and `b` are the same. */
static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Append the decimal digits of `v` to `s` at `*at`, within `cap`. */
static void put_num(char *s, uint32_t cap, uint32_t *at, uint32_t v)
{
    char d[10];
    int n = 0;

    do {
        d[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n > 0 && *at + 1 < cap) {
        s[(*at)++] = d[--n];
    }
}

/** Append `t` to `s` at `*at`, within `cap`. */
static void put_str(char *s, uint32_t cap, uint32_t *at, const char *t)
{
    while (*t && *at + 1 < cap) {
        s[(*at)++] = *t++;
    }
}

int pstore_record_add(const struct pstore_record *r)
{
    struct pstore_file *f = kzalloc(sizeof(*f)), **link;
    uint32_t at = 0, flags;

    if (!f) {
        kfree(r->buf);
        return -ENOMEM;
    }
    put_str(f->name, sizeof(f->name), &at, r->type == PSTORE_TYPE_DMESG ? "dmesg" : "console");
    put_str(f->name, sizeof(f->name), &at, "-ramoops-");
    put_num(f->name, sizeof(f->name), &at, r->id);
    if (r->compressed) {
        put_str(f->name, sizeof(f->name), &at, ".enc.z");
    }
    f->name[at] = '\0';
    f->type = r->type;
    f->id = r->id;
    f->buf = r->buf;
    f->inode_size = f->size = r->size;
    f->time_s = f->ctime_s = r->sec;
    f->time_ns = f->ctime_ns = r->sec != 0 ? r->nsec : 0;
    f->mode = 0444u;
    f->refs = 1;
    flags = spin_lock_irqsave(&files_lock);
    f->ino = ++last_ino;
    for (link = &files; *link; link = &(*link)->next) {
    }
    *link = f;
    spin_unlock_irqrestore(&files_lock, flags);
    return 0;
}

/** The node `node` names, the root for NULL. */
static struct pstore_file *node_of(void *node)
{
    return node ? (struct pstore_file *)node : &root;
}

/** Free the file whose last reference went a grace period ago. */
static void file_free(struct rcu_head *head)
{
    struct pstore_file *f =
        (struct pstore_file *)(void *)((char *)head - offsetof(struct pstore_file, rcu));

    kfree(f->buf);
    kfree(f);
}

/** The file `name`, not held, or NULL, under `files_lock`. */
static struct pstore_file *file_named(const char *name)
{
    struct pstore_file *f;

    for (f = files; f && !same(f->name, name); f = f->next) {
    }
    return f;
}

/** The `lookup` of pstore: `.` and `..`, which are the root, or a file,
 * held; -ENOTDIR below a file, -ENOENT for a name not there. */
static int ps_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct pstore_file *f;
    uint32_t flags;

    (void)mnt;
    if (node_of(dir) != &root) {
        return -ENOTDIR;
    }
    if (same(name, ".") || same(name, "..")) {
        *node = &root;
        return 0;
    }
    flags = spin_lock_irqsave(&files_lock);
    f = file_named(name);
    if (f) {
        ref_get(&f->refs);
        *node = f;
    }
    spin_unlock_irqrestore(&files_lock, flags);
    return f ? 0 : -ENOENT;
}

/** The `lookup_rcu` of pstore, whose file the caller's read section keeps,
 * since its last reference frees it a grace period later (`ps_put`). */
static int ps_lookup_rcu(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct pstore_file *f;
    uint32_t flags;

    (void)mnt;
    if (node_of(dir) != &root) {
        return -ENOTDIR;
    }
    flags = spin_lock_irqsave(&files_lock);
    f = file_named(name);
    spin_unlock_irqrestore(&files_lock, flags);
    if (!f) {
        return -ENOENT;
    }
    *node = f;
    return 0;
}

/** The `hold` of pstore, whose root needs none. */
static void ps_hold(struct vfs_mount *mnt, void *node)
{
    struct pstore_file *f = node_of(node);

    (void)mnt;
    if (f != &root) {
        ref_get(&f->refs);
    }
}

/** The `hold_unless_gone` of pstore: a file whose last reference went is no
 * one's to take. */
static int ps_hold_unless_gone(struct vfs_mount *mnt, void *node)
{
    struct pstore_file *f = node_of(node);

    (void)mnt;
    return f == &root || ref_get_live(&f->refs);
}

/** The `put` of pstore: an unlinked file goes with its last hold, and its
 * watches. */
static void ps_put(struct vfs_mount *mnt, void *node)
{
    struct pstore_file *f = node_of(node);

    if (f != &root && ref_put(&f->refs)) {
        inotify_gone(mnt, f->ino);
        call_rcu(&f->rcu, file_free);
    }
}

/** The `put_unless_last` of pstore: `ps_put` gives the last back, without a
 * sleep. */
static int ps_put_unless_last(struct vfs_mount *mnt, void *node)
{
    ps_put(mnt, node);
    return 1;
}

/** The `getattr` of pstore: the root 0750 and each file 0444, root's, as
 * Linux's pstore_get_inode and pstore_mkfile make them (inode.c:360, 424);
 * a file's size is its record's, its atime the time it was made, and its
 * mtime and ctime the record's when ramoops wrote one, else the same. */
static int ps_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    struct pstore_file *f = node_of(node);
    uint32_t flags;

    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    flags = spin_lock_irqsave(&files_lock);
    st->mode = (f == &root ? PS_IFDIR : PS_IFREG) | f->mode;
    st->uid = f->uid;
    st->gid = f->gid;
    st->nlink = f == &root ? 2 : f->removed ? 0 : 1;
    st->size = f->inode_size;
    st->ino = f->ino;
    st->atime_sec = f->made_s;
    st->atime_nsec = f->made_ns;
    st->mtime_sec = f->time_s;
    st->mtime_nsec = f->time_ns;
    st->ctime_sec = f->ctime_s;
    st->ctime_nsec = f->ctime_ns;
    spin_unlock_irqrestore(&files_lock, flags);
    return 0;
}

/** The `walk_attrs` of pstore: the mode and the owner that one change left. */
static void ps_walk_attrs(void *node, struct vfs_stat *st)
{
    const struct pstore_file *f = node_of(node);
    uint32_t flags = spin_lock_irqsave(&files_lock);

    st->mode = (f == &root ? PS_IFDIR : PS_IFREG) | f->mode;
    st->uid = f->uid;
    st->gid = f->gid;
    st->flags = 0;
    st->flags_known = 0;
    spin_unlock_irqrestore(&files_lock, flags);
}

/**
 * The `setattr` of pstore, as Linux's simple_setattr, which pstore's inodes
 * take: the permission bits of `st->mode`, the owner, the group and the
 * access and modification times of a file or the root, as `what` selects,
 * and the change time set to the clock for every call, a VFS_SET_CTIME call
 * with nothing else among them. The caller has judged the permission. A
 * size or inode flags are -EINVAL and -EOPNOTSUPP, and change nothing; 0
 * otherwise.
 */
static int ps_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    struct pstore_file *f = node_of(node);
    uint32_t flags;

    (void)mnt;
    if (what & VFS_SET_FLAGS) {
        return -EOPNOTSUPP;
    }
    if (what & VFS_SET_SIZE) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&files_lock);
    if (what & VFS_SET_MODE) {
        f->mode = st->mode & 07777u;
    }
    if (what & VFS_SET_UID) {
        f->uid = st->uid;
    }
    if (what & VFS_SET_GID) {
        f->gid = st->gid;
    }
    if (what & VFS_SET_ATIME) {
        f->made_s = st->atime_sec;
        f->made_ns = st->atime_nsec;
    }
    if (what & VFS_SET_MTIME) {
        f->time_s = st->mtime_sec;
        f->time_ns = st->mtime_nsec;
    }
    rtc_coarse_realtime(&f->ctime_s, &f->ctime_ns);
    spin_unlock_irqrestore(&files_lock, flags);
    return 0;
}

/** Set the stat size of a record, keeping the saved bytes for reads. */
static int ps_truncate(struct vfs_mount *mnt, void *handle, uint64_t size, int stamp_times)
{
    struct pstore_file *f = node_of(handle);
    uint32_t flags;

    (void)mnt;
    if (f == &root) {
        return -EISDIR;
    }
    if (size > (sizeof(long) == 4 ? 0xFFFFFFFF000ULL : 0x7FFFFFFFFFFFFFFFULL)) {
        return -EFBIG;
    }
    flags = spin_lock_irqsave(&files_lock);
    f->inode_size = size;
    if (stamp_times) {
        rtc_coarse_realtime(&f->ctime_s, &f->ctime_ns);
        f->time_s = f->ctime_s;
        f->time_ns = f->ctime_ns;
    }
    spin_unlock_irqrestore(&files_lock, flags);
    return 0;
}

/** The `open` of pstore: the handle is the node. */
static int ps_open(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    (void)mnt;
    (void)flags;
    *handle = node_of(node);
    return 0;
}

/** The `release` of pstore, which keeps nothing per open. */
static void ps_release(struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    (void)handle;
}

/** The `read` of pstore: the record's bytes from `offset`, into a kernel
 * buffer; -EISDIR for the root. */
static int32_t ps_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count,
                       uint64_t offset)
{
    struct pstore_file *f = node_of(handle);

    (void)mnt;
    if (f == &root) {
        return -EISDIR;
    }
    if (offset >= f->size) {
        return 0;
    }
    if (count > f->size - offset) {
        count = f->size - (uint32_t)offset;
    }
    k_memcpy(buf, f->buf + offset, count);
    return (int32_t)count;
}

/** The `readdir` of pstore: 0 is ".", 1 is "..", and the files follow in
 * the order they were found, the cursor counting them. */
static int ps_readdir(struct vfs_mount *mnt, void *handle, uint32_t *cursor, struct vfs_dirent *ent)
{
    const struct pstore_file *f;
    uint32_t i, flags;

    (void)mnt;
    if (node_of(handle) != &root) {
        return -ENOTDIR;
    }
    k_memset(ent, 0, sizeof(*ent));
    if (*cursor < 2) {
        ent->name[0] = '.';
        ent->name[1] = *cursor == 1 ? '.' : '\0';
        ent->ino = root.ino;
        ent->is_dir = 1;
        ent->type = VFS_DT_DIR;
        (*cursor)++;
        return 1;
    }
    i = 2;
    flags = spin_lock_irqsave(&files_lock);
    for (f = files; f && i < *cursor; f = f->next) {
        i++;
    }
    if (f) {
        k_strncpy(ent->name, f->name, VFS_NAME_MAX);
        ent->ino = f->ino;
        ent->type = VFS_DT_REG;
        (*cursor)++;
    }
    spin_unlock_irqrestore(&files_lock, flags);
    return f != NULL;
}

/** The `unlink` of pstore: take the file off the list and erase its
 * record, as pstore_unlink (inode.c:182) with ramoops_pstore_erase. */
static int ps_unlink(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct pstore_file **link, *f;
    uint32_t flags;

    if (node_of(dir) != &root) {
        return -ENOTDIR;
    }
    flags = spin_lock_irqsave(&files_lock);
    f = file_named(name);
    if (f) {
        for (link = &files; *link != f; link = &(*link)->next) {
        }
        *link = f->next;
        f->removed = 1;
    }
    spin_unlock_irqrestore(&files_lock, flags);
    if (!f) {
        return -ENOENT;
    }
    ramoops_erase(f->type, f->id);
    ps_put(mnt, f);
    return 0;
}

/** The `statfs` of pstore, which has no blocks. */
static int ps_statfs(struct vfs_mount *mnt, struct vfs_statfs *st)
{
    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    st->magic = PSTOREFS_MAGIC;
    st->bsize = 4096;
    st->namelen = VFS_NAME_MAX;
    return 0;
}

/** The `path` of pstore, whose one directory is its root. */
static int ps_path(struct vfs_mount *mnt, void *node, char *buf, uint32_t cap)
{
    (void)mnt;
    if (node_of(node) != &root) {
        return -ENOTDIR;
    }
    if (cap < 2) {
        return -ENAMETOOLONG;
    }
    buf[0] = '/';
    buf[1] = '\0';
    return 0;
}

/* The kernel's one mount of pstore, which every visible one shows; made at the
 * first, under `pstore_making`, and never unmounted. */
static struct vfs_mount *pstore_base;
static struct mutex pstore_making = {0,
                                     -1,
                                     0,
                                     {0}
#ifdef RACH2_LOCKDEP
                                     ,
                                     LOCKDEP_MAP_STATIC("pstore_making")
#endif
};

#define PSTORE_DEFAULT_KMSG_BYTES 10240u
static uint32_t kmsg_bytes = PSTORE_DEFAULT_KMSG_BYTES;

int pstore_dump_enabled(void)
{
    return kmsg_bytes != 0;
}

/** Apply valid kmsg_bytes values in order, as Linux's parse_options does. */
static int ps_remount(struct vfs_mount *mnt, uint32_t flags, const char *options)
{
    const char key[] = "kmsg_bytes=";

    (void)mnt;
    (void)flags;
    while (options && *options) {
        const char *end = options;
        size_t i = 0;
        unsigned long value;

        while (*end && *end != ',') {
            end++;
        }
        while (key[i] && key[i] == options[i]) {
            i++;
        }
        if (!key[i] && options[i] >= '0' && options[i] <= '9' && end[-1] != '\n' &&
            k_strtoul(options + i, end - (options + i), &value) == 0 && value <= 0x7fffffffu) {
            kmsg_bytes = (uint32_t)value;
        }
        options = *end ? end + 1 : end;
    }
    return 0;
}

/** Print the shared dump threshold when it differs from its default. */
static void ps_options(const struct vfs_mount *mnt, vfs_option_emit emit, void *out)
{
    (void)mnt;
    if (kmsg_bytes != PSTORE_DEFAULT_KMSG_BYTES) {
        emit(out, "kmsg_bytes", kmsg_bytes, VFS_OPT_DEC);
    }
}

static const struct vfs_ops pstore_vops = {
    ps_lookup,
    0, /* lookup_rest */
    ps_hold,
    ps_put,
    ps_getattr,
    ps_setattr,
    ps_open,
    ps_release,
    ps_read,
    0, /* write */
    ps_truncate,
    0, /* fsync */
    ps_readdir,
    0, /* iterate */
    0, /* create */
    ps_unlink,
    0, /* mkdir */
    0, /* rmdir */
    0, /* rename */
    0, /* link */
    0, /* readlink */
    ps_statfs,
    0, /* sync */
    0, /* prepare_unmount */
    0, /* abort_unmount */
    0, /* unmount */
    ps_path,
    0, /* symlink */
    0, /* mknod */
    0, /* pin */
    0, /* unpin */
    ps_remount,
    0, /* fallocate */
    0, /* fdatasync */
    0, /* lock_node */
    0, /* unlock_node */
    0, /* shutdown */
    0, /* xattr */
    0, /* cachestat */
    ps_put_unless_last,
    0, /* readlink_cached */
    0, /* read_frames */
    0, /* handle_node */
    0, /* writeback */
    0, /* lock_write */
    0, /* unlock_write */
    0, /* rename_flags */
    0, /* tmpfile */
    0, /* uncache */
    0, /* phase */
    0, /* data_at */
    0, /* check_acl */
    ps_walk_attrs,
    0, /* unlink_absent */
    0, /* flush */
    0, /* map */
    0, /* umount_begin */
    0, /* open_cut */
    0, /* create_open */
    0, /* bmap */
    0, /* node_lock */
    ps_lookup_rcu,
    ps_hold_unless_gone,
    0, /* dir_removed */
    0, /* lookup_name */
    0, /* give */
    0, /* removal_takes */
    0, /* append */
    0, /* seek_extent */
    0, /* write_data */
    0, /* known_ino */
    0, /* write_range */
    0, /* data_error */
    0, /* by_number */
};

/** Give the root and each file the times of the first mount. Each file is made
 * now, as Linux's pstore_fill_super makes the files at mount (inode.c:436):
 * pstore_get_inode sets its three times to the clock (inode.c:223), and
 * pstore_mkfile then sets only the mtime and ctime of a timed record to the
 * record's (inode.c:380-382). ramoops finds the records before the clock is
 * read. */
static void files_made(void)
{
    struct pstore_file *f;
    uint32_t flags = spin_lock_irqsave(&files_lock);

    root.ino = 1;
    rtc_coarse_realtime(&root.time_s, &root.time_ns);
    root.made_s = root.ctime_s = root.time_s;
    root.made_ns = root.ctime_ns = root.time_ns;
    root.mode = 0750u;
    for (f = files; f; f = f->next) {
        f->made_s = root.time_s;
        f->made_ns = root.time_ns;
        if (f->time_s == 0) {
            f->time_s = f->ctime_s = root.time_s;
            f->time_ns = f->ctime_ns = root.time_ns;
        }
    }
    spin_unlock_irqrestore(&files_lock, flags);
}

/**
 * The constructor: every mount shows the one directory, as Linux's single
 * superblock does. Its dump threshold is shared across mounts. The first makes
 * the kernel's mount, and a later one remounts it with its flags and options.
 */
static int pstore_mount(struct vfs_mount *mnt, block_device_t *dev, uint32_t flags,
                        const char *options)
{
    struct vfs_mount *base;
    int rc = 0;

    (void)dev;
    mutex_lock(&pstore_making);
    base = pstore_base;
    if (!base) {
        base = vfs_kernel_mount(&vfs_pstore_type, &root, flags);
        if (base) {
            base->show_options = ps_options;
            ps_remount(base, flags, options);
            files_made();
            pstore_base = base;
        } else {
            rc = -ENOMEM;
        }
    } else {
        rc = vfs_remount(base, flags, options);
    }
    mutex_unlock(&pstore_making);
    if (rc != 0) {
        return rc;
    }
    vfs_mount_get(base);
    mnt->bind_of = base;
    mnt->bind_root = vfs_text_root;
    mnt->priv = 0;
    mnt->root = &root;
    return 0;
}

const struct vfs_type vfs_pstore_type = {
    "pstore", pstore_mount, &pstore_vops, 1, 0, 0, 0, VFS_DIRECT_NONE, 0, 0};

void pstore_start(void)
{
    int sys, fs;

    if (!ramoops_ready()) {
        return;
    }
    sys = sysfs_anchor(SYSFS_ROOT, 0);
    fs = sys > 0 ? sysfs_add_dir(sys, "fs") : sys;
    if (fs <= 0 || sysfs_add_dir(fs, "pstore") <= 0 ||
        vfs_mount_in_sys(&vfs_pstore_type, "/sys/fs/pstore", "pstore",
                         VFS_MS_NOSUID | VFS_MS_NODEV | VFS_MS_NOEXEC) != 0) {
        klog(KLOG_ERR, "pstore", "refused: /sys/fs/pstore could not be made");
    }
}
