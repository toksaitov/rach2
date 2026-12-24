/*
 * pathbuf.c: the pages the system calls copy their paths into, and the
 * working directory's path. The contract is in pathbuf.h.
 */

#include "pathbuf.h"

#include "vfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../proc/process.h"

/* A path buffer is one page from `kalloc_pages`, which has no header. */
typedef char pathbuf_is_one_page[VFS_PATH_MAX == PAGE_SIZE ? 1 : -1];

int path_buf_ready(int n)
{
    const process_t *p = current_proc;
    int i;

    for (i = 0; p && i < PATH_BUFS; i++) {
        n -= p->path_bufs[i] && !(p->path_bufs_busy & (1u << i));
    }
    return n <= 0;
}

/**
 * A free page of the caller's set, or a new one added to it.
 *
 * The pages stay with the record once taken, so a process pays a frame for
 * the most paths one of its calls used at once and not for every call. The
 * deepest caller takes seven: an openat2's path, the path its walk reached,
 * the directory it starts in and that joined to the path, the target of a
 * link the resolver follows with the path it joins it to, and the path of
 * /dev, /proc or /sys the walk classifies (`synth_rest`). A call that
 * finds all `PATH_BUFS` in use has broken that count; it gets NULL, and
 * the kernel log a line.
 */
char *path_buf_get(void)
{
    process_t *p = current_proc;
    char *buf;
    int i;

    if (!p) {
        return kalloc_pages(1, NULL);
    }
    for (i = 0; i < PATH_BUFS; i++) {
        if (p->path_bufs[i] && !(p->path_bufs_busy & (1u << i))) {
            p->path_bufs_busy |= 1u << i;
            return p->path_bufs[i];
        }
    }
    for (i = 0; i < PATH_BUFS; i++) {
        if (!p->path_bufs[i]) {
            buf = kalloc_pages(1, NULL);
            if (!buf) {
                return NULL;
            }
            p->path_bufs[i] = buf;
            p->path_bufs_busy |= 1u << i;
            return buf;
        }
    }
    klog(KLOG_ERR, "path", "pid %d: all %d path pages in use", (int)p->pid, PATH_BUFS);
    return NULL;
}

/** Release the mount retained while a path page was in use. */
static void path_mount_put(process_t *p, int i)
{
    struct vfs_mount *mnt = p->path_mount[i];

    if (mnt) {
        p->path_mount[i] = NULL;
        p->path_cwd &= ~(1u << i);
        p->paths_on_mounts--;
        vfs_desc_close(mnt, p->path_node[i], NULL);
        p->path_node[i] = NULL;
        p->path_prefix[i] = 0;
    }
}

/* The answers of `path_start`. */
#define START_KEEP 1 /* the page keeps a mount and node */
#define START_TASK 2 /* the walk starts at the node, past the directory's path */

/**
 * What a path page keeps for the directory `node` of `mnt`, whose path is
 * `base`: START_KEEP with the node the walk starts at in `ref`, and
 * START_TASK as well when the walk starts at that node with `base` as the
 * prefix it skips; 0 when the page keeps nothing, for a directory with no
 * mount.
 *
 * Every directory a name is relative to is kept as its node, as Linux walks
 * from the descriptor's `f_path` or the working directory's `fs->pwd`
 * (fs/namei.c `path_init` in 6.12): a mount made since over the directory,
 * or over one above it, is not entered, and the walk does not depend on the
 * directory's path still leading there, nor on the caller's namespace seeing
 * its mount. A directory of /dev, /proc or /sys is kept so too, and its type
 * looks the rest up from the directory's own place in the mount
 * (`synth_lookup_at` in vfs.c). A mount of /proc passed with no node, the
 * anchor of a scoped walk, is kept as its root, with no prefix, so that the
 * walk skips only the mount's place (`mount_prefix`).
 */
static int path_start(struct vfs_mount *mnt, void *node, const char *base, struct vfs_ref *ref)
{
    ref->mnt = mnt;
    ref->node = node;
    if (mnt && node && base)
        return START_KEEP | START_TASK;
    ref->node = mnt ? mnt->root : NULL;
    return mnt && mnt->type == &vfs_procfs_type ? START_KEEP : 0;
}

int path_buf_set_dir(char *buf, struct vfs_mount *mnt, void *node, const char *base)
{
    process_t *p = current_proc;
    struct vfs_ref ref;
    int i, how, task, keep;

    if (!p)
        return 0;
    how = path_start(mnt, node, base, &ref);
    keep = (how & START_KEEP) != 0;
    task = (how & START_TASK) != 0;
    for (i = 0; i < PATH_BUFS; i++) {
        if (p->path_bufs[i] != buf)
            continue;
        p->path_cwd &= ~(1u << i);
        if (!p->path_mount[i] && !keep)
            return 0;
        if (keep) {
            vfs_ref_hold(&ref);
            vfs_desc_open(mnt);
        }
        path_mount_put(p, i);
        if (!keep)
            return 0;
        p->path_mount[i] = mnt;
        p->path_node[i] = ref.node;
        if (task) {
            while (*base == '/')
                base++;
            p->path_prefix[i] = (uint32_t)k_strlen(base) + 1;
        }
        p->paths_on_mounts++;
        return task;
    }
    return 0;
}

int path_buf_set_cwd(char *buf)
{
    struct fs_struct *fs = current_proc->fs;
    int task = path_buf_set_dir(buf, fs->cwd_mnt, fs->cwd_node, proc_cwd(current_proc));
    int i;

    if (!task && fs->cwd_mnt) {
        return 0;
    }
    for (i = 0; i < PATH_BUFS; i++) {
        if (current_proc->path_bufs[i] == buf) {
            current_proc->path_cwd |= 1u << i;
        }
    }
    return task;
}

int path_buf_take_cwd(char *buf, char *cwd)
{
    struct vfs_ref at;
    int i;

    if (vfs_cwd_take(cwd, &at) != 0) {
        return -1;
    }
    path_buf_set_dir(buf, at.mnt, at.node, cwd);
    vfs_cached_release(&at);
    for (i = 0; i < PATH_BUFS; i++) {
        if (current_proc->path_bufs[i] == buf) {
            current_proc->path_cwd |= 1u << i;
        }
    }
    return 0;
}

/** The slot of the caller's path page that `path` is, when the page keeps
 * the working directory as its start (`path_buf_set_cwd`); -1 otherwise. */
static int cwd_page(const process_t *p, const char *path)
{
    int i;

    for (i = 0; p && p->path_cwd && path && i < PATH_BUFS; i++) {
        if ((p->path_cwd & (1u << i)) && (path == p->path_bufs[i] || path == p->path_bufs[i] + 1)) {
            return i;
        }
    }
    return -1;
}

int path_buf_cwd_moved(const char *path)
{
    process_t *p = current_proc;
    int i = cwd_page(p, path);
    uint32_t flags;
    int moved;

    if (i < 0) {
        return 0;
    }
    flags = spin_lock_irqsave(&p->fs->lock);
    moved = p->fs->cwd_mnt != p->path_mount[i] || p->fs->cwd_node != p->path_node[i];
    spin_unlock_irqrestore(&p->fs->lock, flags);
    return moved;
}

int path_buf_cwd_retake(const char *path)
{
    process_t *p = current_proc;
    struct vfs_ref now, was;
    int i = cwd_page(p, path);
    uint32_t flags;

    if (i < 0 || !path_buf_cwd_moved(path)) {
        return 0;
    }
    flags = spin_lock_irqsave(&p->fs->lock);
    now.mnt = p->fs->cwd_mnt;
    now.node = p->fs->cwd_node;
    spin_unlock_irqrestore(&p->fs->lock, flags);
    if (!now.mnt || !now.node || !p->path_mount[i]) {
        return -1;
    }
    vfs_ref_hold(&now);
    vfs_desc_open(now.mnt);
    was.mnt = p->path_mount[i];
    was.node = p->path_node[i];
    p->path_mount[i] = now.mnt;
    p->path_node[i] = now.node;
    vfs_desc_close(was.mnt, was.node, NULL);
    return 0;
}

int path_bufs_hold(const struct vfs_mount *mnt, const void *node)
{
    uint32_t flags = tasklist_read_lock();
    const process_t *pr;
    int i, held = 0;

    proc_for_each(pr)
    {
        for (i = 0; pr->paths_on_mounts && i < PATH_BUFS && !held; i++) {
            held = pr->path_mount[i] && pr->path_node[i] == node &&
                   vfs_mount_base(pr->path_mount[i]) == vfs_mount_base(mnt);
        }
        if (held) {
            break;
        }
    }
    tasklist_read_unlock(flags);
    return held;
}

void path_buf_set_mount(char *buf, struct vfs_mount *mnt)
{
    path_buf_set_dir(buf, mnt, NULL, NULL);
}

/** Locate a held mount in the caller's root, or in the whole mount table
 * for a directory marked as outside that root. Return its visible prefix. */
static const char *mount_prefix(const process_t *p, const struct vfs_mount *mnt, const char *path)
{
    char *root;
    struct vfs_ref ref;
    const char *place;
    size_t len = 0;
    int rc;

    if (!p->fs->root_mnt || (path[0] == '/' && path[1] == '/')) {
        return mnt->covered_path;
    }
    ref.mnt = p->fs->root_mnt;
    ref.node = p->fs->root_node;
    if (vfs_enter(ref.mnt) != 0) {
        return NULL;
    }
    vfs_ref_hold(&ref);
    root = kmalloc(VFS_COVERED_PATH_MAX);
    rc = root ? vfs_node_path(ref.mnt, ref.node, root, VFS_COVERED_PATH_MAX) : -ENOMEM;
    vfs_ref_release(&ref);
    place = mnt->covered_path;
    if (rc == 0 && (root[0] != '/' || root[1])) {
        while (root[len] && place[len] == root[len]) {
            len++;
        }
        if (root[len] || (place[len] && place[len] != '/')) {
            rc = -ENOENT;
        }
    }
    kfree(root);
    return rc == 0 ? place + len : NULL;
}

struct vfs_mount *path_buf_mount(const char **path, void **node)
{
    process_t *p = current_proc;
    int i;

    if (!p || !p->paths_on_mounts || !*path) {
        return NULL;
    }
    for (i = 0; i < PATH_BUFS; i++) {
        struct vfs_mount *m = p->path_mount[i];
        const char *s = *path, *prefix;

        if (!m || (s != p->path_bufs[i] && s != p->path_bufs[i] + 1)) {
            continue;
        }
        if (p->path_prefix[i]) {
            uint32_t len = p->path_prefix[i] - 1;
            while (*s == '/')
                s++;
            if (k_strlen(s) < len || (len && s[len] && s[len] != '/'))
                return NULL;
            s += len;
            while (*s == '/')
                s++;
            *path = s;
            *node = p->path_node[i];
            return m;
        }
        prefix = mount_prefix(p, m, s);
        if (!prefix) {
            return NULL;
        }
        while (*prefix == '/') {
            prefix++;
        }
        while (*s == '/') {
            s++;
        }
        if (*prefix) {
            while (*prefix && *prefix == *s) {
                prefix++;
                s++;
            }
            if (*prefix || (*s && *s != '/')) {
                return NULL;
            }
        }
        while (*s == '/') {
            s++;
        }
        *path = s;
        *node = m->root;
        return m;
    }
    return NULL;
}

int path_buf_start(const char *path, struct vfs_ref *start, const char **rest)
{
    process_t *p = current_proc;
    int i;

    if (!p || !p->paths_on_mounts || !path) {
        return 0;
    }
    for (i = 0; i < PATH_BUFS; i++) {
        const char *s = path;
        uint32_t len;

        if (!p->path_mount[i] || (s != p->path_bufs[i] && s != p->path_bufs[i] + 1)) {
            continue;
        }
        if (!p->path_prefix[i]) {
            return -1;
        }
        len = p->path_prefix[i] - 1;
        while (*s == '/')
            s++;
        if (k_strlen(s) < len || (len && s[len] && s[len] != '/'))
            return -1;
        s += len;
        while (*s == '/')
            s++;
        start->mnt = p->path_mount[i];
        start->node = p->path_node[i];
        *rest = s;
        return 1;
    }
    return 0;
}

void path_buf_put(char *buf)
{
    process_t *p = current_proc;
    int i;

    if (!buf) {
        return;
    }
    if (p) {
        for (i = 0; i < PATH_BUFS; i++) {
            if (p->path_bufs[i] == buf) {
                path_mount_put(p, i);
                p->path_cwd &= ~(1u << i);
                p->path_bufs_busy &= ~(1u << i);
                return;
            }
        }
    }
    kfree_pages(buf, 1);
}

const char *fs_cwd(const struct fs_struct *fs)
{
    return fs->cwd_long ? fs->cwd_long : fs->cwd;
}

const char *proc_cwd(const struct process *p)
{
    return fs_cwd(p->fs);
}

void proc_cwd_read(const struct process *p, char *out)
{
    uint32_t flags = spin_lock_irqsave(&p->fs->lock);
    const char *cwd = proc_cwd(p);

    k_memcpy(out, cwd, k_strlen(cwd) + 1);
    spin_unlock_irqrestore(&p->fs->lock, flags);
}

int proc_dir_of(const struct process *p, int root, struct vfs_ref *out)
{
    uint32_t flags = task_lock(p);
    struct fs_struct *fs = p->fs;

    if (fs) {
        spin_lock(&fs->lock);
        out->mnt = root ? fs->root_mnt : fs->cwd_mnt;
        out->node = root ? fs->root_node : fs->cwd_node;
        spin_unlock(&fs->lock);
    }
    task_unlock(p, flags);
    return fs ? 0 : -ENOENT;
}

int proc_root_name_of(const struct process *p, char *buf, uint32_t cap)
{
    uint32_t flags = task_lock(p);
    struct fs_struct *fs = p->fs;
    int rc = -ENOENT;

    if (fs) {
        spin_lock(&fs->lock);
        if (fs->root_name && k_strlen(fs->root_name) < cap) {
            k_memcpy(buf, fs->root_name, k_strlen(fs->root_name) + 1);
            rc = 0;
        }
        spin_unlock(&fs->lock);
    }
    task_unlock(p, flags);
    return rc;
}

int proc_dir_hold(const struct process *p, int root, struct vfs_ref *out)
{
    uint32_t flags = task_lock(p);
    struct fs_struct *fs = p->fs;

    if (fs) {
        spin_lock(&fs->lock);
        out->mnt = root ? fs->root_mnt : fs->cwd_mnt;
        out->node = root ? fs->root_node : fs->cwd_node;
        if (out->mnt) {
            vfs_ref_hold(out);
            vfs_desc_open(out->mnt);
        }
        spin_unlock(&fs->lock);
    }
    task_unlock(p, flags);
    return fs ? 0 : -ENOENT;
}

int proc_dir_held(const struct vfs_mount *mnt, const void *node, int root)
{
    uint32_t flags = tasklist_read_lock();
    const process_t *p;
    struct vfs_ref at;
    int held = 0;

    proc_for_each(p)
    {
        held = proc_dir_of(p, root, &at) == 0 && at.mnt && at.node == node &&
               vfs_mount_base(at.mnt) == vfs_mount_base(mnt);
        if (held) {
            break;
        }
    }
    tasklist_read_unlock(flags);
    return held;
}

int proc_cwd_of(const struct process *p, char *buf, int cap)
{
    uint32_t flags = task_lock(p);
    struct fs_struct *fs = p->fs;
    const char *cwd;
    int n = fs ? 0 : -ENOENT;

    if (fs) {
        spin_lock(&fs->lock);
        cwd = fs->cwd_long ? fs->cwd_long : fs->cwd;
        while (n < cap && cwd[n]) {
            buf[n] = cwd[n];
            n++;
        }
        spin_unlock(&fs->lock);
    }
    task_unlock(p, flags);
    return n;
}

int proc_umask_of(const struct process *p)
{
    uint32_t flags = task_lock(p);
    int mask = p->fs ? (int)p->fs->umask : -1;

    task_unlock(p, flags);
    return mask;
}

/**
 * Store the working directory's path: in the record when it fits `cwd`,
 * which almost every path does, and in a string from the heap when it is
 * longer. The new copy is made before the old one is freed, so `path` may
 * point at either, and the switch is made under the `fs_struct`'s lock, so
 * that `proc_cwd_read` reads one path or the other whole.
 */
int fs_cwd_set(struct fs_struct *fs, const char *path)
{
    uint32_t len = (uint32_t)k_strlen(path);
    char *heap = NULL, *old;
    uint32_t flags;

    if (len + 1 > VFS_PATH_MAX) {
        return -ENAMETOOLONG;
    }
    if (len + 1 > sizeof(fs->cwd)) {
        heap = kmalloc(len + 1);
        if (!heap) {
            return -ENOMEM;
        }
        k_memcpy(heap, path, len + 1);
    }
    flags = spin_lock_irqsave(&fs->lock);
    if (!heap) {
        k_memmove(fs->cwd, path, len + 1);
    }
    old = fs->cwd_long;
    fs->cwd_long = heap;
    spin_unlock_irqrestore(&fs->lock, flags);
    kfree(old);
    return 0;
}

int proc_cwd_set(struct process *p, const char *path)
{
    return fs_cwd_set(p->fs, path);
}

void path_bufs_free(struct process *p)
{
    int i;

    for (i = 0; i < PATH_BUFS; i++) {
        if (p->path_bufs[i]) {
            path_mount_put(p, i);
            kfree_pages(p->path_bufs[i], 1);
            p->path_bufs[i] = NULL;
        }
    }
    p->path_bufs_busy = 0;
}
