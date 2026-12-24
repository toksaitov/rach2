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
#include "../proc/smp.h"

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
 * walk skips only the mount's place (`skip_place`).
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

int path_buf_set_cwd(char *buf, const struct vfs_ref *at, const char *cwd)
{
    int task = path_buf_set_dir(buf, at->mnt, at->node, cwd);
    int i;

    if (!task && at->mnt) {
        return 0;
    }
    for (i = 0; i < PATH_BUFS; i++) {
        if (current_proc->path_bufs[i] == buf) {
            current_proc->path_cwd |= 1u << i;
        }
    }
    return task;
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

    if (i < 0 || !path_buf_cwd_moved(path)) {
        return 0;
    }
    vfs_cwd_hold(NULL, &now);
    if (!now.mnt || !now.node || !p->path_mount[i]) {
        if (now.mnt) {
            vfs_desc_close(now.mnt, now.node, NULL);
        }
        return -1;
    }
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

/** What is left of the path `s` past the path `prefix`, neither with a slash
 * before it or after `prefix`; NULL for a path outside `prefix`. */
static const char *skip_prefix(const char *prefix, const char *s)
{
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
    return s;
}

/** What is left of `path` past the place of the held mount `mnt`, as the caller
 * names it from its root, or from the root of the mount table for a path marked
 * as outside that root by two slashes; NULL when `path` is not below that place
 * or the place not below the root. The mount's place is read in one read
 * section of RCU, since a move gives the mount another. May sleep. */
static const char *skip_place(const struct vfs_mount *mnt, const char *path)
{
    char *root = NULL;
    const char *place;
    struct vfs_ref ref;
    size_t len = 0;
    int rc = 0;

    if (current_proc->fs->root_mnt && !(path[0] == '/' && path[1] == '/')) {
        root = kmalloc(VFS_COVERED_PATH_MAX);
        rc = root ? vfs_root_take(&ref) : -ENOMEM;
        if (rc == 0) {
            rc = vfs_node_path_unlocked(ref.mnt, ref.node, root, VFS_COVERED_PATH_MAX);
            vfs_ref_release(&ref);
        }
    }
    rcu_read_lock();
    place = rcu_dereference(const char, mnt->covered_path);
    if (rc == 0 && root && root[1]) {
        while (root[len] && place[len] == root[len]) {
            len++;
        }
        if (root[len] || (place[len] && place[len] != '/')) {
            rc = -ENOENT;
        }
    }
    path = rc == 0 ? skip_prefix(place + len, path) : NULL;
    rcu_read_unlock();
    kfree(root);
    return path;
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
        const char *s = *path;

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
        s = skip_place(m, s);
        if (!s) {
            return NULL;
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

uint32_t fs_dirs_read(struct fs_struct *fs, char *path, struct vfs_ref *root)
{
    uint32_t flags = spin_lock_irqsave(&fs->lock);
    const char *cwd = fs_cwd(fs);
    uint32_t moves = fs->dirs.moves;

    if (path) {
        k_memcpy(path, cwd, k_strlen(cwd) + 1);
    }
    if (root) {
        root->mnt = fs->root_mnt;
        root->node = fs->root_node;
    }
    spin_unlock_irqrestore(&fs->lock, flags);
    return moves;
}

void proc_cwd_read(const struct process *p, char *out)
{
    (void)fs_dirs_read(p->fs, out, NULL);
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
    struct fs_struct *fs;
    uint32_t flags;
    int big = 0, rc;

    for (;;) {
        flags = task_lock(p);
        fs = p->fs;
        rc = -ENOENT;
        if (fs) {
            spin_lock(&fs->lock);
            out->mnt = root ? fs->root_mnt : fs->cwd_mnt;
            out->node = root ? fs->root_node : fs->cwd_node;
            rc = vfs_try_hold(out);
            spin_unlock(&fs->lock);
        }
        task_unlock(p, flags);
        if (rc != -EAGAIN) {
            break;
        }
        bkl_enter();
        big = 1;
    }
    if (big) {
        bkl_exit();
    }
    return rc;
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
