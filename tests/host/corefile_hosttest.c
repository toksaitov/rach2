/**
 * corefile_hosttest.c: the core file `fs_core_file` writes, its descriptor
 * and its limit, a write that brings its buffer in again under the file's
 * write lock, an append of a vector to a type that finds the file's end, the
 * sync that ends a write, and an fsync of a raw disk node.
 *
 * host-deps: tests/host/compat/vfs_name_none.c tests/host/compat/devtree_none.c
 * host-deps: tests/host/compat/filecap_none.c
 * host-deps: tests/host/compat/overlay_none.c
 * host-deps: rach2/sys/fs/fd.c rach2/sys/lib/kstring.c
 * host-deps: tests/host/compat/fown_none.c
 * host-deps: rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/atomic_host.c rach2/sys/fs/fsize.c
 * host-deps: tests/host/compat/walkseq_host.c tests/host/compat/swap_none.c
 * host-deps: tests/host/compat/tasklist_none.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 *
 * `syscall_fs.c` is included whole, its unused exports private so that the
 * compiler removes them and what only they reach. The notes and the bytes of
 * the file come from a model of `core_notes` and `core_write`.
 * coredump_hosttest.c checks `core_write` itself, and `core_notes` cannot
 * run here: it reads each thread's registers at the 32-bit address of its
 * kernel stack, where a 64-bit host has nothing. The model writes what the
 * dump of a process whose last page was never touched writes: a header, a
 * hole to the next page, a page, and a hole of a page at the end; it counts
 * the bytes toward the limit as `core_write` does. The file is on a model
 * mounted type whose one directory is the working directory; the open makes
 * "core" there, and its writes are kept in memory.
 *
 * The writes of the dump can sleep, and while one does, a process that
 * shares the descriptor table can run. The model runs that process at the
 * start of `core_write`: it writes through the core file's descriptor and
 * duplicates it, and both must find no descriptor, since the end of the dump
 * frees what the descriptor holds. With a limit of the bytes the dump writes
 * before the zero at its end, the zero must not be written, the file must end
 * with the last page written and the call must answer EFBIG; with one byte
 * more, the zero is written at the file's last byte. A file that takes no more
 * must make a record, ten at most in five seconds, and the limit none. On a
 * mount with `sync` one fdatasync must follow the last byte. A step of the dump
 * that is refused memory must be asked again once `core_ask_again` has waited,
 * and the file must then be whole; a wait that ends in vain ends the dump with
 * ENOMEM. The rest of a short write must follow it.
 *
 * The refault rows write 32 bytes through `file_lock` and
 * `file_write_locked` as on a type that sets `file_locked`, whose file has
 * a write lock and a node lock (`vfs_write_lock`, `vfs_node_lock`), which
 * the model counts. The model type copies only while the buffer is
 * resident, as ext2 does under a lock it cannot let go: it stops at a page
 * the row made absent, and a row may also have a call stop as if its page
 * were absent at its look and back by the caller's (`type_caps`). Every
 * row requires the full count. At the first fault another process may
 * append, overwrite or truncate the file (`competitor`); it takes the
 * file's write lock, so it runs when the buffer is brought in only if that
 * lock is free, and otherwise when the writer gives it back. Neither
 * write's bytes may interleave, and a truncation must come wholly before or
 * after the write.
 *
 * `--sync-only` runs the rows of a write's sync and the raw disk node's fsync
 * alone.
 */
#include "isr.h"
#include "lib/kuser.h"
#include "fs/fd.h"
#include "fs/vfs.h"
#include "fs/krffs.h"
#include "network/socket/socket.h"
static void fd_release_backing(fd_entry_t *e);
static void fd_holds_release(void);
static long sys_ftruncate(isr_params_t *params);
static long ksys_ftruncate(int fd, long long length);
static long ksys_truncate(const char __user *upath, long long length);
static int32_t fd_ring_rw(struct fd_entry *e, uintptr_t addr, uint32_t count, int64_t pos,
                          int write, int vector);
static int32_t fd_ring_sync(struct fd_entry *e, int data);
static long ksys_pread64(int fd, char __user *buf, size_t count, long long pos);
static long ksys_pwrite64(int fd, const char __user *buf, size_t count, long long pos);
static long ksys_fadvise64(int fd, long long offset, long long len, uint32_t advice);
static long ksys_readahead(int fd, uint64_t offset, uint64_t count);
static long ksys_fallocate(int fd, uint32_t mode, uint64_t offset, uint64_t len);
static long sys_write(isr_params_t *params);
static long sys_writev(isr_params_t *params);
static int canonicalize_abs(char *path);
static int copy_path_cwd(char *pathbuf, uint32_t size, const char __user *upath, int *end);
static int32_t resolve_named(const char *name, int walk, int dir, struct vfs_ref *ref);
static int cred_privileged(void);
static int32_t cred_access_ref(const struct vfs_ref *r, int want, int use_real);
static long sys_pivot_root(isr_params_t *params);
static long sys_faccessat2(isr_params_t *params);
static long sys_splice(isr_params_t *params);
static long sys_tee(isr_params_t *params);
static long sys_vmsplice(isr_params_t *params);
static long sys_sendfile(isr_params_t *params);
static long sys_sendfile32(isr_params_t *params);
static long sys_copy_file_range(isr_params_t *params);
static long sys_mount(isr_params_t *params);
static long sys_umount2(isr_params_t *params);
static long sys_open(isr_params_t *params);
static long sys_openat(isr_params_t *params);
static long sys_openat2(isr_params_t *params);
static long sys_close(isr_params_t *params);
static long sys_fsync(isr_params_t *params);
static long sys_fdatasync(isr_params_t *params);
static long sys_sync(isr_params_t *params);
static long sys_syncfs(isr_params_t *params);
static int pc_sync_wait(void);
static long sys_lseek(isr_params_t *params);
static int sock_is_query(const struct socket *sock);
static long sys_read(isr_params_t *params);
static long sys_pread64(isr_params_t *params);
static long sys_pwrite64(isr_params_t *params);
static long sys_preadv(isr_params_t *params);
static long sys_pwritev(isr_params_t *params);
struct kernel_iovec;
static int32_t readv_dgram(fd_entry_t *entry, const struct kernel_iovec *iov, int iovcnt,
                           net_addr_t *src_ip, uint16_t *src_port, int peek, int32_t *whole);
static long sys_readv(isr_params_t *params);
static long sys_dup(isr_params_t *params);
static long sys_dup2(isr_params_t *params);
static long sys_chdir(isr_params_t *params);
static long sys_fchdir(isr_params_t *params);
static long sys_chroot(isr_params_t *params);
static long sys_getcwd(isr_params_t *params);
static long sys_readlink(isr_params_t *params);
static long sys_readlinkat(isr_params_t *params);
static long sys_stat64(isr_params_t *params);
static long sys_lstat64(isr_params_t *params);
struct user_statfs;
static long ksys_statfs(const char __user *upath, struct user_statfs __user *out);
static long ksys_fstatfs(int fd, struct user_statfs __user *out);
static long sys_statfs(isr_params_t *params);
static long sys_fstatfs(isr_params_t *params);
static long sys_statfs64(isr_params_t *params);
static long sys_fstatfs64(isr_params_t *params);
static int ksys_ustat_counts(uint32_t dev, uint64_t *bfree, uint64_t *ffree);
static long sys_ustat(isr_params_t *params);
static long sys_sysfs(isr_params_t *params);
static long sys_fstat64(isr_params_t *params);
static long sys_fstatat64(isr_params_t *params);
static long sys_access(isr_params_t *params);
static long sys_faccessat(isr_params_t *params);
static long sys_chmod(isr_params_t *params);
static long sys_fchmodat(isr_params_t *params);
static long sys_fchmodat2(isr_params_t *params);
static long sys_fchmod(isr_params_t *params);
static long sys_chown(isr_params_t *params);
static long sys_lchown(isr_params_t *params);
static long sys_fchownat(isr_params_t *params);
static long sys_fchown(isr_params_t *params);
static long sys_truncate(isr_params_t *params);
static long sys_symlink(isr_params_t *params);
static long sys_symlinkat(isr_params_t *params);
static long sys_link(isr_params_t *params);
static long sys_linkat(isr_params_t *params);
static long sys__llseek(isr_params_t *params);
static long sys_fcntl64(isr_params_t *params);
static long sys_stat(isr_params_t *params);
static long sys_lstat(isr_params_t *params);
static long sys_creat(isr_params_t *params);
static long sys_unlink(isr_params_t *params);
static long sys_mkdir(isr_params_t *params);
static long sys_mkdirat(isr_params_t *params);
static long sys_rmdir(isr_params_t *params);
static long sys_unlinkat(isr_params_t *params);
static long sys_rename(isr_params_t *params);
static long sys_renameat(isr_params_t *params);
static long sys_renameat2(isr_params_t *params);
static void get_current_time(int64_t *seconds, int64_t *nanoseconds);
static long sys_utimensat(isr_params_t *params);
static long sys_utimensat_time64(isr_params_t *params);
static long ksys_getdents32(int fd, uintptr_t buf, uint32_t count, int old);
static long ksys_sync_file_range(int fd, int64_t off, int64_t len, uint32_t flags);
static long sys_sync_file_range(isr_params_t *params);
static long sys_preadv2(isr_params_t *params);
static long sys_pwritev2(isr_params_t *params);
static long sys_getdents64(isr_params_t *params);
static long sys_dup3(isr_params_t *params);
static long sys_statx(isr_params_t *params);
static long sys_memfd_create(isr_params_t *params);
static long sys_memfd_secret(isr_params_t *params);
static long sys_cachestat(isr_params_t *params);
static long sys_flock(isr_params_t *params);
static long sys_close_range(isr_params_t *params);
static long sys_mknod(isr_params_t *params);
static long sys_mknodat(isr_params_t *params);
static long sys_name_to_handle_at(isr_params_t *params);
static long sys_open_by_handle_at(isr_params_t *params);
static int32_t fd_stat_ids(struct fd_entry *copy, uint32_t *mnt_id, uint64_t *ino);
static int32_t fs_socket_bind(const char *path, uint32_t mode, struct vfs_ref *ref, uint64_t *id);
static void fs_socket_unbind(struct vfs_ref *ref);
static int32_t fs_socket_lookup(const char *path, struct vfs_ref *ref, uint64_t *id);
static int32_t fs_read_at(fd_entry_t *e, void *buf, uint32_t count, uint64_t off);
/* The overlay's of compat/overlay_none.c has no file behind any. */
#define overlay_behind model_behind
#include "syscall_fs.c"
#undef overlay_behind
#include "fs_caps_first.h"

/** No row advises a read: nothing to queue. */
void filecache_willneed(struct open_file *ofd, uint64_t offset, uint64_t len)
{
    (void)ofd;
    (void)offset;
    (void)len;
}

/** No row advises a drop: nothing to drop. */
void filecache_dontneed(struct open_file *ofd, uint64_t offset, uint64_t len)
{
    (void)ofd;
    (void)offset;
    (void)len;
}

extern int printf(const char *format, ...);
extern void *calloc(unsigned long count, unsigned long size);
extern void free(void *ptr);

/* The model dump: a header, a hole to the next page, a page the process
 * has, and a page it never touched, a hole at the file's end. */
#define MODEL_HEADER 96u
#define MODEL_LENGTH (3u * PAGE_SIZE)
#define MODEL_BYTES  (MODEL_HEADER + PAGE_SIZE)

/* The dumping process and the process that shares its descriptor table,
 * each the only thread of its process. */
static struct cred self_cred;
static process_t self = {.cred = &self_cred}, sharer = {.cred = &self_cred};
/* A hold map as wide as the model's table grows: the kernel's record with
 * room for its words after it. */
struct held_room {
    struct fd_hold_map map;
    unsigned int more[FD_TABLE_LIMIT / 32 - 1];
};

/* The hold maps of the two. */
static struct held_room self_held, sharer_held;
static struct tgroup group, sharer_group;
static struct fs_struct dirs;
static fd_table_t files;
struct percpu cpu_table[NR_CPUS] = {{.current = &self}};
process_t *proc_list = &self;
static int failures;

/* The model mounted type: its working directory, the file "core" once the
 * open has made it, and the file's bytes. */
static const struct vfs_ops model_ops;
static const struct vfs_type model_type = {"model", 0, &model_ops, 0};
static struct vfs_mount mount;
static int cwd_node, core_node;
static int core_made, opens, releases, ns_depth;
static uint8_t file[MODEL_LENGTH];
static uint32_t file_len, file_written;
/* The most bytes the model gives the file, as a full disk or a type's largest
 * size does. */
static uint32_t file_room = MODEL_LENGTH;
/* What the next dump is refused memory for: its `path_refused`-th path buffer
 * from here, 0 for none, and its next creations and writes; and how many waits
 * of the dump find memory. */
static int path_refused, creates_refused, writes_refused, core_turns;

/* What the process sharing the table does while the dump waits, and what
 * its calls answered. */
static void (*meanwhile)(void);
static int32_t sharer_write, sharer_dup;
static int sharer_writes;
/* The model of a type that sets `file_locked`, for the refault rows: nonzero
 * while a row's mount is one, and the takes of the file's write lock. */
static int model_file_locked, write_depth;
/* The refault row's buffer, and the offset of its first byte not resident,
 * NO_ABSENT for none; a fault brings the rest in. */
#define NO_ABSENT 0xFFFFFFFFu
static const char *row_buf;
static uint32_t absent_at;
/* The most bytes each of the type's next writes moves, as if the page after
 * them was absent at its look and brought in by another thread before the
 * caller's; `caps_left` of them remain, from `caps_next`. */
static uint32_t type_caps[4];
static int caps_next, caps_left;
/* What another process does to the file at the first fault, which takes
 * the file's write lock and so waits while the writer holds it; how often it
 * ran; and how often the buffer was brought in. */
static void (*competitor)(void);
static int competitor_runs, prefaults;

/* The records the kernel made, and the uptime in ticks, which a row sets. */
static int records;
static uint64_t ticks;

/** Count a record. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
    records++;
}

/** The uptime the row set. */
uint64_t tick_count(void)
{
    return ticks;
}

/** Record every failed invariant. */
static void check(int ok, const char *what)
{
    if (!ok) {
        printf("corefile-hosttest: fail: %s\n", what);
        failures++;
    }
}

/** The descriptor whose description is the core file's, or -1. */
static int core_fd(void)
{
    int fd;

    for (fd = 0; fd < files.cap; fd++) {
        if (fd_slot(&files, fd)->ofd && fd_slot(&files, fd)->ofd->vnode == &core_node) {
            return fd;
        }
    }
    return -1;
}

/** The notes of the model dump, from the heap as `core_notes` gives them. */
uint8_t *core_notes(int signo, uint32_t *size)
{
    uint8_t *notes = kzalloc(20);

    check(signo == SIGABRT, "the notes are built for the signal that ends the process");
    *size = 20;
    return notes;
}

/**
 * Write the model dump through `write`: first the row's `meanwhile`, which
 * runs once, as another process runs while a write sleeps; then the header,
 * the pages and the holes, the bytes counted toward `limit` as `core_write`
 * counts them. Returns 0, -EFBIG when a part with bytes passes the limit, or
 * the error of `write`.
 */
int32_t core_write(core_write_fn write, void *ctx, const uint8_t *notes, uint32_t notes_size,
                   uint64_t limit)
{
    static const uint8_t header[MODEL_HEADER] = {0x7F, 'E', 'L', 'F'};
    static uint8_t page[PAGE_SIZE];
    const uint8_t *parts[4];
    uint32_t lens[4];
    uint64_t done = 0;
    int32_t rc;
    int i;

    check(notes && notes_size == 20, "the dump writes the notes it was given");
    if (meanwhile) {
        void (*run)(void) = meanwhile;

        meanwhile = 0;
        run();
    }
    k_memset(page, 0x5A, sizeof(page));
    parts[0] = header;
    lens[0] = MODEL_HEADER;
    parts[1] = NULL;
    lens[1] = PAGE_SIZE - MODEL_HEADER;
    parts[2] = page;
    lens[2] = PAGE_SIZE;
    parts[3] = NULL;
    lens[3] = PAGE_SIZE;
    for (i = 0; i < 4; i++) {
        if (parts[i] && lens[i] > limit - done) {
            return -EFBIG;
        }
        rc = write(ctx, parts[i], lens[i]);
        if (rc != 0) {
            return rc;
        }
        if (parts[i]) {
            done += lens[i];
        }
    }
    return 0;
}

/** The kernel's zeroed allocation, from the host's heap. */
void *kzalloc(size_t size)
{
    return calloc(1, size);
}

/** The kernel's allocation, zeroed here too. */
void *kmalloc(size_t size)
{
    return kzalloc(size);
}

/** Free a block from `kzalloc`. */
void kfree(void *p)
{
    free(p);
}

/** A path buffer of `VFS_PATH_MAX` bytes from the heap, or NULL for the one
 * the row refuses. */
char *path_buf_get(void)
{
    if (path_refused > 0 && --path_refused == 0) {
        return NULL;
    }
    return calloc(1, VFS_PATH_MAX);
}

/** The wait of a dump that was refused memory: `core_turns` find some. */
int core_ask_again(uint64_t *since)
{
    (void)since;
    return core_turns > 0 && core_turns-- > 0;
}

/** The model has no separate proc mount. */
void path_buf_set_mount(char *buf, struct vfs_mount *mnt)
{
    (void)buf;
    (void)mnt;
}

/** Record the held process directory as the walk's starting point. */
int path_buf_set_dir(char *buf, struct vfs_mount *mnt, void *node, const char *base)
{
    struct vfs_ref ref = {mnt, node};
    (void)buf;
    (void)base;
    return mnt && vfs_proc_dir_owner(&ref) != NULL;
}

/** No row has a path too long for its page. */
int path_buf_set_alone(char *buf)
{
    (void)buf;
    return 0;
}

int path_buf_alone(const char *path)
{
    (void)path;
    return 0;
}

/** No path of the model is a page with a held start. */
int path_buf_start(const char *path, struct vfs_ref *start, const char **rest)
{
    (void)path;
    (void)start;
    (void)rest;
    return 0;
}

/** The model has no directory of a process to name. */
int procfs_readlink_dir(int pid, int root, char *buf, int cap)
{
    (void)pid;
    (void)root;
    (void)buf;
    (void)cap;
    return -ENOENT;
}

/** Free a buffer from `path_buf_get`. */
void path_buf_put(char *buf)
{
    free(buf);
}

/** Every process's working directory is the model type's one directory. */
void proc_cwd_read(const struct process *p, char *out)
{
    (void)p;
    k_strncpy(out, "/", VFS_PATH_MAX);
}

/** The working directory's start, which no model mount covers. */
int path_buf_set_cwd(char *buf, const struct vfs_ref *at, const char *cwd)
{
    return path_buf_set_dir(buf, at->mnt, at->node, cwd);
}

/** The working directory's pair and path, held as vfs.c holds them. */
void vfs_cwd_hold(char *text, struct vfs_ref *at)
{
    at->mnt = current_proc->fs->cwd_mnt;
    at->node = current_proc->fs->cwd_node;
    if (at->mnt) {
        vfs_ref_hold(at);
        vfs_desc_open(at->mnt);
    }
    if (text) {
        proc_cwd_read(current_proc, text);
    }
}

/** The model mount is the root mount. Its type is not KRFFS's, so its nodes
 * take the paths of a mounted type. */
struct vfs_mount *vfs_root_mount(void)
{
    return &mount;
}

/* KRFFS's type, which no mount of the model has. */
const struct vfs_type vfs_krffs_type = {"krffs", 0, &model_ops, 0};
/* The other types whose locks are found by node (`mnt_files_by_node`),
 * which no mount of the model has either. */
const struct vfs_type vfs_krffs_volume_type = {"krffs", 0, 0, 0};
const struct vfs_type vfs_vfat_type = {"vfat", 0, 0, 0};
const struct vfs_type vfs_exfat_type = {"exfat", 0, 0, 0};

/** Resolve "core" in the working directory: the directory, with "core" in
 * `leaf`, for a walk to the parent, and the file once the open has made it,
 * -ENOENT before. */
int vfs_resolve(const struct vfs_ref *start, const char *path, int flags, struct vfs_ref *out,
                char *leaf, uint32_t leafcap)
{
    (void)start;
    check(ns_depth == 0, "a walk starts with no namespace lock held");
    check(__builtin_strcmp(path, "/core") == 0 || __builtin_strcmp(path, "core") == 0,
          "the dump names the file core in the working directory");
    out->mnt = &mount;
    if (flags & VFS_WALK_PARENT) {
        k_strncpy(leaf, "core", leafcap);
        out->node = &cwd_node;
        return 0;
    }
    if (!core_made) {
        return -ENOENT;
    }
    out->node = &core_node;
    return 0;
}

/** The walk with its path recorded, which the model does not record. */
int vfs_resolve_real(const char *path, int flags, struct vfs_ref *out, char *real)
{
    if (real) {
        real[0] = '\0';
    }
    return vfs_resolve(0, path, flags, out, 0, 0);
}

/** This resolver model has no captured entry; its original walk is unchanged.
 */
int vfs_resolve_entry(const char *path, int flags, struct vfs_ref *out, char *real,
                      struct vfs_name **entry, struct vfs_stat *dir)
{
    if (dir) {
        k_memset(dir, 0, sizeof(*dir));
    }
    if (entry) {
        *entry = NULL;
    }
    return vfs_resolve_real(path, flags, out, real);
}

/** Count a hold of the namespace lock, which no walk may start under. */
void vfs_ns_lock(struct vfs_mount *mnt)
{
    (void)mnt;
    ns_depth++;
}

/** Let go of a hold of the namespace lock that `vfs_ns_lock` counted. */
void vfs_ns_unlock(struct vfs_mount *mnt)
{
    (void)mnt;
    check(ns_depth > 0, "the namespace lock is taken before it is given back");
    ns_depth--;
}

/** No row takes a second reference; a call fails the row. */
void vfs_ref_hold(const struct vfs_ref *r)
{
    (void)r;
    check(0, "unexpected reference hold");
}

/** The model has no counted node holds separate from its walk. */
void vfs_ref_put(struct vfs_ref *ref)
{
    (void)ref;
}

/** Let go of a reference, which the model does not count. */
void vfs_ref_release(struct vfs_ref *ref)
{
    (void)ref;
}

/** No cached walk of the model finishes: each misses, and the open takes the
 * full walk, which the rows follow. */
int vfs_walk_begin(struct walk_seen *seen)
{
    (void)seen;
    return 0;
}

/** See `vfs_walk_begin`. */
int walk_seen_above_still(const struct walk_seen *s)
{
    (void)s;
    return 1;
}

/** No path of the model starts from a descriptor, so none names just that. */
int vfs_path_names_start(const char *path)
{
    (void)path;
    return 0;
}

/** See `vfs_walk_begin`. */
int vfs_resolve_cached(const struct vfs_ref *start, struct walk_seen *seen, const char *path,
                       int flags, struct vfs_ref *out, struct vfs_name **entry)
{
    (void)start;
    (void)seen;
    (void)path;
    (void)flags;
    (void)out;
    (void)entry;
    return VFS_CACHED_MISS;
}

/** See `vfs_walk_begin`. */
int vfs_resolve_cached_scoped(const struct vfs_scope *scope, struct walk_seen *seen,
                              const char *path, int flags, struct vfs_ref *out,
                              struct vfs_scoped *end)
{
    (void)scope;
    (void)seen;
    (void)path;
    (void)flags;
    (void)out;
    (void)end;
    return VFS_CACHED_MISS;
}

/** The working directory has no pair to walk from. */
int vfs_cwd_take(char *text, struct vfs_ref *start)
{
    text[0] = '/';
    text[1] = '\0';
    start->mnt = NULL;
    start->node = NULL;
    return -1;
}

/** Nothing was taken. */
void vfs_cached_release(struct vfs_ref *ref)
{
    ref->mnt = NULL;
    ref->node = NULL;
}

/** No program serves the model's file system. */
int vfs_served(const struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/** No name cache has the core file. */
int vfs_dir_name(struct vfs_mount *mnt, void *node, struct vfs_name **out)
{
    (void)mnt;
    (void)node;
    *out = NULL;
    return -1;
}

/** See `vfs_dir_name`. */
struct vfs_mount *inotify_desc_file(struct open_file *ofd, uint64_t *ino)
{
    (void)ofd;
    (void)ino;
    return NULL;
}

/** No directory of the model loses its name. */
int vfs_dir_removed(const struct vfs_mount *mnt, const void *dir)
{
    (void)mnt;
    (void)dir;
    return 0;
}

/** No node of the model is in /dev, /proc or /sys: NULL. */
const struct vpath *vfs_synth_vpath(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    return NULL;
}

/** No node of the model is a process directory. */
const struct synth_owner *vfs_proc_dir_owner(const struct vfs_ref *ref)
{
    (void)ref;
    return NULL;
}

/** Nor a file in one. */
const struct synth_owner *vfs_proc_file_owner(const struct vfs_ref *ref)
{
    (void)ref;
    return NULL;
}

/** Nothing is mounted on a node of the model: NULL. */
int vfs_leaf_mount(struct vfs_mount *mnt, void *node, const char *name)
{
    (void)mnt;
    (void)node;
    (void)name;
    return 0;
}

/** Nor does another namespace have a mount on one, so no node is held. */
int vfs_leaf_mount_held(struct vfs_mount *mnt, void *node, const char *name, void **held)
{
    *held = NULL;
    return vfs_leaf_mount(mnt, node, name);
}

/** Nothing was held, so there is nothing to let go of. */
void vfs_covered_gone(struct vfs_mount *mnt, void *held, int gone)
{
    (void)mnt;
    (void)held;
    (void)gone;
}

/** No name enters a nameless mount. */
int vfs_leaf_named(struct vfs_mount *mnt, const void *node, const char *name)
{
    (void)mnt;
    (void)node;
    (void)name;
    return 0;
}

/** The working directory by its pair: none here, so the caller walks its
 * path. */
int vfs_resolve_cwd(struct vfs_ref *ref)
{
    (void)ref;
    return 1;
}

/** No walk races another. */
int walk_seen_raced(struct walk_seen *s)
{
    (void)s;
    return 0;
}

/** The attributes of the working directory, anyone's to write, and of the
 * file, root's, with the length written so far. */
int vfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    st->mode = node == &cwd_node ? 040777u : 0100600u;
    st->ino = node == &cwd_node ? 1u : 2u;
    st->size = file_len;
    return 0;
}

/** The attributes `vfs_getattr` gives, as on a mount no program serves. */
int vfs_kept_attrs(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    return vfs_getattr(mnt, node, st);
}

/** The same for a check of an access. */
int vfs_check_attrs(struct vfs_mount *mnt, void *node, int want, struct vfs_stat *st)
{
    (void)want;
    return vfs_getattr(mnt, node, st);
}

/** No program serves the model's file system, so none judges access to it. */
int vfs_server_judges(const struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/** The mode's judgement alone, since no row's mount keeps POSIX ACLs. */
int vfs_may_access(struct vfs_mount *mnt, void *node, const struct vfs_stat *st, int want,
                   int use_real)
{
    (void)mnt;
    (void)node;
    return inode_may_access(st->uid, st->gid, st->mode, (uint32_t)want, use_real) ? 0 : -EACCES;
}

/** Take every change of attributes: 0. */
int vfs_setattr(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    (void)mnt;
    (void)node;
    (void)what;
    (void)st;
    return 0;
}

/** The change that tells inotify nothing, as `vfs_setattr` here tells it. */
int vfs_setattr_untold(struct vfs_mount *mnt, void *node, int what, const struct vfs_stat *st)
{
    return vfs_setattr(mnt, node, what, st);
}

/** The model's open cuts nothing, so the truncation always follows it. */
int vfs_open_cut(const struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    (void)handle;
    return 0;
}

/** The model's type has no flush, so a close sends nothing before release. */
int vfs_flush(struct vfs_mount *mnt, void *handle, const void *owner)
{
    (void)mnt;
    (void)handle;
    (void)owner;
    return 0;
}

/** The model has no extended attributes; keep the VFS default answers. */
int vfs_xattr(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    (void)mnt;
    (void)node;
    return arg->op == VFS_XATTR_LIST ? 0 : -EOPNOTSUPP;
}

/** The same without inotify, which hears of nothing here. */
int vfs_xattr_untold(struct vfs_mount *mnt, void *node, struct vfs_xattr *arg)
{
    return vfs_xattr(mnt, node, arg);
}

/** No session has given a file to another volume. */
int vfs_removal_waits(struct vfs_mount *mnt, void *dir, void *node, const char *name)
{
    (void)mnt;
    (void)dir;
    (void)node;
    (void)name;
    return 0;
}

/** Fail the row: no removal here waits for another volume. */
int vfs_given_write(const struct vfs_mount *mnt)
{
    (void)mnt;
    check(0, "no removal waits for another volume");
    return 0;
}

/** No core file is there before the dump makes one: -ENOENT. */
int vfs_unlink_name(struct vfs_mount *mnt, void *dir, const char *name, int missing,
                    struct vfs_ref *child)
{
    (void)child;
    (void)missing;
    (void)mnt;
    (void)dir;
    (void)name;
    return -ENOENT;
}

/** Fail the row: nothing here makes a file but by an open. */
int vfs_create(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, void **node)
{
    (void)mnt;
    (void)dir;
    (void)name;
    (void)mode;
    (void)node;
    check(0, "unexpected create");
    return -EROFS;
}

/** Make "core", which must be of mode 0600 in the working directory, unless the
 * row refuses it memory. */
int vfs_create_open(struct vfs_mount *mnt, void *dir, const char *name, uint32_t mode, int flags,
                    void **node)
{
    (void)mnt;
    (void)flags;
    check(dir == &cwd_node && __builtin_strcmp(name, "core") == 0 && mode == 0600u,
          "the dump makes core, of mode 0600, in the working directory");
    if (creates_refused > 0) {
        creates_refused--;
        return -ENOMEM;
    }
    core_made = 1;
    *node = &core_node;
    return 0;
}

/** Open `node`, whose handle is the node itself, and count the open. */
int vfs_open_node(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    (void)mnt;
    (void)flags;
    opens++;
    *handle = node;
    return 0;
}

/** The model type counts no open descriptions. */
void vfs_desc_open(struct vfs_mount *mnt)
{
    (void)mnt;
}

/** Start a description's cursors into the write-back errors at none,
 * which no row reports. */
void vfs_wb_err_sample(struct vfs_mount *mnt, uint32_t *file, uint32_t *fs)
{
    (void)mnt;
    *file = 0;
    *fs = 0;
}

/** Start a description's cursor into its file's sequence at none. */
uint32_t vfs_ino_err_sample(struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    (void)ino;
    return 0;
}

static int file_lost; /* the error the file's own sequence holds, told once */

/** The report of the file's own sequence, which takes the mark of a refusal off
 * the call when it tells an error. */
int vfs_ino_err_check(struct vfs_mount *mnt, uint64_t ino, uint32_t *seen)
{
    int lost = file_lost;

    (void)mnt;
    (void)ino;
    (void)seen;
    file_lost = 0;
    if (lost != 0) {
        current_proc->call_refused = 0;
    }
    return lost;
}

/** The same for a file whose number its driver changes, which no file here
 * has. */
int vfs_node_err_check(struct vfs_mount *mnt, void *node, uint64_t ino, uint32_t *seen)
{
    (void)node;
    return vfs_ino_err_check(mnt, ino, seen);
}

/** No write of the model type waits for a disk. */
int vfs_write_waits(const struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/** The model type counts no calls in progress. */
void vfs_leave(struct vfs_mount *mnt)
{
    (void)mnt;
}

/** Not reached: no description here has a detached tree of mounts. */
void vfs_tree_closed(struct mntns *ns)
{
    (void)ns;
}

/* No row mounts, so what `mount_privileged` asks is never reached. */
struct mntns init_mntns;

/** Return the fixture's initial mount namespace for every process. */
struct mntns *proc_mntns(const process_t *p)
{
    (void)p;
    return &init_mntns;
}

/** Deny namespace owner privilege in the fixture. */
int ns_owner_privileged(const process_t *p, const struct ns_common *c)
{
    (void)p;
    (void)c;
    return 0;
}

/** Count the last close of the file's description. */
void vfs_desc_close(struct vfs_mount *mnt, void *node, void *handle)
{
    (void)mnt;
    check(node == &core_node && handle == &core_node, "the description closed is the file's");
    releases++;
}

/* The end the type finds for an append, or 0 for a type that finds none, and
 * the appends of a byte or more that it was asked for. */
static uint64_t append_end;
static int append_calls;

/** Take every element of a vector at `append_end`, or refuse it as a type that
 * finds no end does. */
int32_t vfs_append(struct vfs_mount *mnt, void *handle, const struct kernel_iovec *iov, int count,
                   uint64_t *end)
{
    int32_t taken = 0;
    int i;

    (void)mnt;
    (void)handle;
    if (append_end == 0) {
        return -EOPNOTSUPP;
    }
    for (i = 0; i < count; i++) {
        taken += (int32_t)iov[i].iov_len;
    }
    append_calls += count > 0;
    append_end += (uint64_t)taken;
    *end = count > 0 ? append_end : *end;
    return taken;
}

/** Keep the dump's bytes at their place in `file`, and count a write of the
 * process that shares the table without keeping it. Returns `count`, -EFBIG
 * past the end of `file`, or -ENOMEM for a write the row refuses memory. */
int32_t vfs_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                  uint64_t offset)
{
    (void)mnt;
    check(handle == &core_node, "a write goes to the file's open handle");
    if (current_proc == &sharer) {
        sharer_writes++;
        return (int32_t)count;
    }
    if (writes_refused > 0) {
        writes_refused--;
        return -ENOMEM;
    }
    if (offset + count > file_room) {
        return -EFBIG;
    }
    if (row_buf && absent_at != NO_ABSENT && (const char *)buf <= row_buf + absent_at &&
        row_buf + absent_at < (const char *)buf + count) {
        count = (uint32_t)(row_buf + absent_at - (const char *)buf);
    }
    if (caps_left > 0) {
        if (count > type_caps[caps_next]) {
            count = type_caps[caps_next];
        }
        caps_next++;
        caps_left--;
    }
    k_memcpy(file + offset, buf, count);
    if (offset + count > file_len) {
        file_len = (uint32_t)(offset + count);
    }
    file_written += count;
    return (int32_t)count;
}

/** A user buffer of the model passes the range check. */
int user_buffer_ok(uintptr_t addr, size_t len, int write)
{
    (void)addr;
    (void)len;
    (void)write;
    return 1;
}

/** A user range of the model lies in user memory. */
int user_access_ok(uintptr_t addr, size_t len)
{
    (void)addr;
    (void)len;
    return 1;
}

/** Nothing: no row writes to the console, whose writes yield here. */
void sched_service_point(void)
{}

/** A user range of the model ends in user space. */
int user_span_ok(uintptr_t addr, size_t len)
{
    (void)addr;
    (void)len;
    return 1;
}

/** No PCI function of /sys exists, so none has a BAR. */
uint64_t sysfs_pci_bar_size(int key, int bar)
{
    (void)key;
    (void)bar;
    return 0;
}

/** The bytes of the `n` at `addr` before a refault row's absent byte; every
 * other buffer is present. */
static size_t row_there(uintptr_t addr, size_t n)
{
    uintptr_t gone = (uintptr_t)row_buf + absent_at;

    if (!row_buf || absent_at == NO_ABSENT || addr + n <= gone) {
        return n;
    }
    return addr < gone ? gone - addr : 0;
}

/** Copy up to a refault row's absent byte: the bytes left. */
size_t copy_from_buffer(void *dst, const void *src, size_t n, int fault)
{
    size_t there = row_there((uintptr_t)src, n);

    check(!fault, "a copy under the file's node lock faults nothing in");
    k_memcpy(dst, src, there);
    return n - there;
}

/** Run the row's other process once, as it runs when it has the file's
 * write lock and node lock. */
static void competitor_run(void)
{
    void (*run)(void) = competitor;

    check(write_depth == 0 && ns_depth == 0,
          "another process changes the file only with its locks");
    competitor = 0;
    competitor_runs++;
    run();
}

/** Bring the rest of a refault row's buffer in, with the file's node lock
 * let go; the row's other process gets in now when the write lock is free. */
int vm_prefault_range(uintptr_t addr, uintptr_t len, int write)
{
    (void)addr;
    (void)len;
    (void)write;
    if (row_buf) {
        check(ns_depth == 0, "a buffer is brought in with the file's node lock let go");
        absent_at = NO_ABSENT;
        prefaults++;
        if (competitor && write_depth == 0) {
            competitor_run();
        }
    }
    return 1;
}

/** `vm_prefault_range`, whose pages are all there here. */
int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
{
    return vm_prefault_range(addr, len, write);
}

/** A refault row's mount locks each file; no other row's does. */
int vfs_file_locked(const struct vfs_mount *mnt)
{
    (void)mnt;
    return model_file_locked;
}

/** The node lock, which the model counts as the namespace lock. */
void vfs_node_lock(const struct vfs_ref *ref)
{
    vfs_ns_lock(ref->mnt);
}

/** `vfs_node_lock` on a model with no served file system: always taken. */
int vfs_node_lock_killable(const struct vfs_ref *ref)
{
    vfs_node_lock(ref);
    return 0;
}

/** Give back a take of `vfs_node_lock`. */
void vfs_node_unlock(const struct vfs_ref *ref)
{
    vfs_ns_unlock(ref->mnt);
}

/** Take the file's write lock, which the model counts. */
void vfs_write_lock(const struct vfs_ref *ref)
{
    (void)ref;
    check(ns_depth == 0, "the write lock comes before the node lock");
    write_depth++;
}

/** Give back a take of the write lock; once it is free, the row's other
 * process, which waited for it, runs. */
void vfs_write_unlock(const struct vfs_ref *ref)
{
    (void)ref;
    check(write_depth > 0, "the write lock is taken before it is given back");
    write_depth--;
    if (write_depth == 0 && ns_depth == 0 && competitor) {
        competitor_run();
    }
}

/** No row locks a child, renames or covers: nothing is taken. */
int vfs_child_lock(const struct vfs_ref *dir, const char *name, struct vfs_ref *child)
{
    (void)name;
    child->mnt = dir->mnt;
    child->node = 0;
    return 0;
}

/** Nothing: `vfs_child_lock` took nothing. */
void vfs_child_unlock(struct vfs_ref *child)
{
    child->node = 0;
}

/** The namespace lock, as for a type without `file_locked`. */
int vfs_rename_lock(const struct vfs_ref *opar, const char *oleaf, const struct vfs_ref *npar,
                    const char *nleaf, struct vfs_rename_hold *h)
{
    (void)oleaf;
    (void)npar;
    (void)nleaf;
    h->renaming = 0;
    h->dir[0] = *opar;
    h->dir[1].mnt = 0;
    h->dir[1].node = 0;
    h->child[0] = h->dir[1];
    h->child[1] = h->dir[1];
    vfs_ns_lock(opar->mnt);
    return 0;
}

/** Give back what `vfs_rename_lock` took. */
void vfs_rename_unlock(struct vfs_rename_hold *h)
{
    vfs_ns_unlock(h->dir[0].mnt);
}

/** The namespace lock of the cover's mount. */
int vfs_cover_lock(const struct vfs_ref *tref)
{
    vfs_ns_lock(tref->mnt);
    return 0;
}

/** No row copies from a user buffer: -1. */
int copy_from_user(void *dst, const void __user *src, size_t n)
{
    (void)dst;
    (void)src;
    (void)n;
    return -1;
}

/** No row copies to a user buffer: -1. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    (void)dst;
    (void)src;
    (void)n;
    return -1;
}

/** No row's file backs a loop device: 0. */
int loop_backs(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    return 0;
}

/** No row's file is locked: 0. */
int lock_any(void)
{
    return 0;
}

/** No row's file has a lock to drop. */
void lock_close(const struct lock_key *key)
{
    (void)key;
}

/** No row's description has a lock to drop. */
void lock_ofd_gone(const struct open_file *ofd)
{
    (void)ofd;
}

/* The protections of /proc/sys/fs, at the values rach2/sys/fs/vfs.c gives
 * them, which the open of the core file meets. */
int vfs_protected_hardlinks = 1;
int vfs_protected_symlinks = 1;
int vfs_protected_fifos = 1;
int vfs_protected_regular = 2;

/** A pid as the caller's namespace sees it, which no row reads: the open of
 * a /proc directory names one, and the core file is no such open. */
uint32_t pid_seen(uint32_t kid)
{
    return kid;
}

/** Make `wq` empty. */
void wait_queue_init(wait_queue_t *wq)
{
    wq->head = NULL;
}

/** No row has a waiter on any queue. */
int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 0;
}

/** No row has a waiter to wake. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** No row puts a file in an epoll set, so a last close has no
 * registration to take. */
void epoll_release_file(struct open_file *ofd)
{
    (void)ofd;
}

/** No row gives a description O_ASYNC, so a last close has no record to
 * take. */
void fasync_release(struct open_file *ofd)
{
    (void)ofd;
}

/** Nor does a write have an owner to tell of room. */
int32_t fasync_wrote(struct fd_entry *e, int32_t rc, uint32_t asked)
{
    (void)e;
    (void)asked;
    return rc;
}

/** No row waits for a description; a call fails the row. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    check(0, "unexpected description wait");
    return 0;
}

/* The state of the display and the console, which no row reaches. */
volatile uint32_t fb_owner_pid;
struct tty console_tty;

/** No description of the model's console is hung up. */
int fd_tty_hung(fd_entry_t *e)
{
    (void)e;
    return 0;
}

/** No row opens the framebuffer: -EBUSY. */
int32_t fb_take(struct fd_entry *e)
{
    (void)e;
    return -EBUSY;
}

/* The framebuffer's operations, which no row reaches. */
const struct file_ops fb_file_ops;

/** No mouse: 0. */
bool mouse_is_available(void)
{
    return 0;
}

/** No mouse: 0. */
int input_mouse_present(void)
{
    return 0;
}

/** No row reads the mouse. */
void mouse_clear_packets(void)
{}

/** The device policy lets every row's device through. */
int devfs_check(int block, uint32_t major, uint32_t minor, unsigned access)
{
    (void)block;
    (void)major;
    (void)minor;
    (void)access;
    return 0;
}

/** No row opens a ptmx by its entry, so no entry's directory is asked. */
void vfs_name_dir(const struct vfs_name *name, struct vfs_ref *dir)
{
    (void)name;
    (void)dir;
}

/** No row opens a removed directory by its descriptor: -1. */
int vfs_name_entry(struct vfs_name *name, const struct vfs_mount *mnt, uint64_t *dir_ino,
                   char *leaf)
{
    (void)name;
    (void)mnt;
    (void)dir_ino;
    (void)leaf;
    return -1;
}

/** No row opens a /dev name: -ENOENT. */
int devfs_open(const char *name, int flags)
{
    (void)name;
    (void)flags;
    return -ENOENT;
}

/** No row looks up a /dev name: -ENOENT. */
int devfs_stat(const char *name, uint32_t *mode, uint32_t *rdev, uint32_t *ino)
{
    (void)name;
    (void)mode;
    (void)rdev;
    (void)ino;
    return -ENOENT;
}

/** No row names a device: -ENOENT. */
int devfs_owner(const char *name, uint32_t *uid, uint32_t *gid)
{
    (void)name;
    (void)uid;
    (void)gid;
    return -ENOENT;
}

/** No row changes a device: -ENOENT. */
int32_t devfs_setattr(const char *name, uint32_t ouid, uint32_t ogid, uint32_t mode, uint32_t uid,
                      uint32_t gid)
{
    (void)name;
    (void)ouid;
    (void)ogid;
    (void)mode;
    (void)uid;
    (void)gid;
    return -ENOENT;
}

/** The name of a device descriptor, which no row has: the empty name. */
const char *devfs_fd_name(const struct fd_entry *e)
{
    (void)e;
    return "";
}

/** The type of a device descriptor, which no row has: 0. */
uint32_t devfs_fd_mode(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** The number of a device descriptor, which no row has: 0. */
uint32_t devfs_rdev(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No row's descriptor is a device's: an inode of 0. */
uint32_t devfs_fd_ino(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No row's descriptor is a device's: root's. */
void devfs_fd_owner(struct fd_entry *e, uint32_t *uid, uint32_t *gid)
{
    (void)e;
    *uid = *gid = 0;
}

/** No row's descriptor is a raw device: 0. */
int devfs_fd_is_raw(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No row's descriptor is the kernel log: 0. */
int devfs_fd_log_size(struct fd_entry *e, uint32_t *size)
{
    (void)e;
    (void)size;
    return 0;
}

/** No row's descriptor is a device whose transfers move the offset: 0. */
int devfs_fd_moves_offset(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No row's descriptor is /dev/mem: 0. */
int devfs_fd_is_mem(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No row's descriptor is a device that seeks to 0: 0. */
int devfs_lseek_zero(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No row opens a /proc/PID/mem: 0. */
int procfs_is_mem(const struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No pseudo-terminal: NULL. */
struct pts_node *pts_node_at(int index)
{
    (void)index;
    return NULL;
}

/** No pseudo-terminal: 0. */
int pts_node_read(int index, struct pts_node *out)
{
    (void)index;
    (void)out;
    return 0;
}

/** No instance of devpts to let go. */
void pts_drop(int id)
{
    (void)id;
}

/** No pseudo-terminal. */
void pts_numbers_of(int index, struct pts_numbers *out)
{
    (void)index;
    (void)out;
}

/** The device of /dev, the only devpts there is. */
uint32_t pts_dev(int id)
{
    (void)id;
    return DEVFS_FSID;
}

/** No pseudo-terminal: -1. */
int pts_nth(int pts, int n)
{
    (void)pts;
    (void)n;
    return -1;
}

/** No pseudo-terminal: -ENXIO. */
int pty_open_master(int pts, int flags)
{
    (void)pts;
    (void)flags;
    return -ENXIO;
}

/** No devpts is mounted: 0. */
int vfs_pts_beside(const struct vfs_ref *dir)
{
    (void)dir;
    return 0;
}

/** No pseudo-terminal: -ENXIO. */
int pty_open_slave(int index, int flags, int want)
{
    (void)index;
    (void)flags;
    (void)want;
    return -ENXIO;
}

/** The boot time, in seconds of the epoch: 0. */
int64_t rtc_boot_epoch(void)
{
    return 0;
}

/** No row's descriptor is a socket. */
int32_t socket_writev(struct fd_entry *entry, const struct kernel_iovec *iov, int count)
{
    (void)entry;
    (void)iov;
    (void)count;
    return -EOPNOTSUPP;
}

/** No row's descriptor is a socket. */
void socket_ref(struct socket *sock)
{
    (void)sock;
}

/** No row's descriptor is a socket. */
void socket_unref(struct socket *sock)
{
    (void)sock;
}

/** No row's descriptor is a socket. */
void socket_close(struct socket *sock)
{
    (void)sock;
}

/** No process of a row is in the background: 0. */
int tty_is_background(struct tty *t, int sid, int pgid, uint64_t serial)
{
    (void)t;
    (void)sid;
    (void)pgid;
    (void)serial;
    return 0;
}

/** No process of a row is in the background, so none is stopped: 0. */
int tty_job_check(struct tty *t, int signo)
{
    (void)t;
    (void)signo;
    return 0;
}

/** No row signals a process group. */
void tty_signal_group(int pgid, uint64_t serial, int signo)
{
    (void)pgid;
    (void)serial;
    (void)signo;
}

/** Take every byte written to the console: `count`. */
int32_t tty_write_user(struct tty *t, const char __user *buf, uint32_t count, int nonblock,
                       const uint32_t *opened)
{
    (void)t;
    (void)buf;
    (void)nonblock;
    (void)opened;
    return (int32_t)count;
}

/** The console's write lock is always free: 0. */
int tty_write_lock(struct tty *t, int nonblock, const uint32_t *opened)
{
    (void)t;
    (void)nonblock;
    (void)opened;
    return 0;
}

/** Release the console's write lock: nothing to do. */
void tty_write_unlock(struct tty *t)
{
    (void)t;
}

/** The caller's root: the root of the table, which no row changes. */
int procfs_root_path(char *out)
{
    out[0] = '/';
    out[1] = '\0';
    return 0;
}

/** No row opens a /proc file: -ENOENT. */
int procfs_open(const struct vpath *vp, int flags)
{
    (void)vp;
    (void)flags;
    return -ENOENT;
}

/** No alternate proc mount exists in the model. */
int procfs_dir_name(const struct vfs_mount *mnt, char *path, int cap)
{
    (void)mnt;
    (void)path;
    (void)cap;
    return -ENOENT;
}

/** No row names a /proc process: -1. */
int procfs_dir_relative(const struct synth_dir *sd, const struct vfs_mount *mnt, char *buf, int cap)
{
    (void)sd;
    (void)mnt;
    (void)buf;
    (void)cap;
    return -ENOENT;
}

/** Use the kernel number in the model's PID namespace. */
uint32_t procfs_pid_number(uint32_t kid, uint32_t pidns_ino)
{
    (void)pidns_ino;
    return kid;
}

/** Provide the process lookup of the model. */
int procfs_resolve_pid(int pid, uint32_t pidns_ino)
{
    (void)pidns_ino;
    (void)pid;
    return -1;
}

/** No row reads /proc: 0. */
int procfs_may_read(int pid)
{
    (void)pid;
    return 0;
}

/** No row reads /proc: 0. */
int procfs_may_read_as(int pid, int use_real)
{
    (void)pid;
    (void)use_real;
    return 0;
}

/** No mount of proc hides a process: 0. */
int procfs_hides(const struct synth_view *v, int pid, uint32_t least, int use_real)
{
    (void)v;
    (void)pid;
    (void)least;
    (void)use_real;
    return 0;
}

/** No model descriptor has a proc link inode. */
uint32_t procfs_fd_link_ino(const struct vpath *vp, int id)
{
    (void)vp;
    (void)id;
    return 0;
}

/** No row's descriptor is of /proc: -ENOENT. */
int procfs_fd_link_mode(int pid, int fd, uint32_t *mode)
{
    (void)pid;
    (void)fd;
    (void)mode;
    return -ENOENT;
}

/** No row's descriptor is of /proc, so a chown has no kept owner to set. */
void procfs_owner_chown(const struct vpath *vp, const struct synth_owner *held, uint32_t uid,
                        uint32_t gid)
{
    (void)vp;
    (void)held;
    (void)uid;
    (void)gid;
}

/** No kind is a system-wide file of /proc here, so the opens and stats
 * that ask fall through to ENOENT. */
uint32_t procfs_ino_global(int kind)
{
    (void)kind;
    return 0;
}

/** No row names a /proc process: -1. */
int procfs_resolve_id(const struct vpath *vp)
{
    (void)vp;
    return -1;
}

/** The link count of a /proc task directory, which no row asks for: 0. */
uint32_t procfs_task_links(int pid)
{
    (void)pid;
    return 0;
}

/** No row follows a /proc/PID/fd link: -ENOENT. */
int procfs_fd_hold(int pid, int fd, int use_real, struct fd_entry *out)
{
    (void)pid;
    (void)fd;
    (void)use_real;
    (void)out;
    return -ENOENT;
}

/** No row reads a /proc/PID/fd link: -ENOENT. */
int procfs_readlink_fd(int pid, int fd, char *buf, int cap)
{
    (void)pid;
    (void)fd;
    (void)buf;
    (void)cap;
    return -ENOENT;
}

/** No row's path is under /dev, /proc or /sys: every one is VNODE_KRFFS. */
int synth_classify(const char *path, struct vpath *vp)
{
    (void)path;
    vp->kind = VNODE_KRFFS;
    return vp->kind;
}

/** No row reaches a directory of /dev's table: none is present. */
int devfs_subdir_present(int row)
{
    (void)row;
    return 0;
}

/** No row reaches /dev's table of directories: it has no rows. */
const struct synth_dev_dir *synth_dev_dir_at(int n)
{
    (void)n;
    return NULL;
}

/** No row names a directory of /dev's table: -1. */
int synth_dev_dir_find(const char *name, int len)
{
    (void)name;
    (void)len;
    return -1;
}

/** No row has a descriptor on a directory of /dev, /proc or /sys: "/". */
void synth_dir_path(int kind, int pid, int tid, char *out, int cap)
{
    (void)kind;
    (void)pid;
    (void)tid;
    if (cap > 1) {
        out[0] = '/';
        out[1] = '\0';
    }
}

/** No row reads a /proc/PID/exe link: -ENOENT. */
int procfs_readlink_exe(int pid, char *buf, int cap)
{
    (void)pid;
    (void)buf;
    (void)cap;
    return -ENOENT;
}

/** The inode number of a /proc/PID directory, which no row reads: 0. */
uint32_t procfs_ino_node(const struct vpath *vp, int id)
{
    (void)vp;
    (void)id;
    return 0;
}

/** The owner of a node of a process under /proc, which no row reads:
 * -ENOENT. */
int procfs_pid_owner(int pid, uint32_t mode, uint32_t *uid, uint32_t *gid)
{
    (void)pid;
    (void)mode;
    (void)uid;
    (void)gid;
    return -ENOENT;
}

/* The descriptor, process and mount lookups of fstat and of a descriptor's
 * path, which no row reaches: GCC keeps their callers, so a link needs
 * them. */

/** The core writer's descriptors are ordinary files, never dma-bufs. */
int is_dma_buf_file(const fd_entry_t *e)
{
    (void)e;
    return 0;
}

/** The model queues hold no notification. */
void mq_flush(const fd_entry_t *entry)
{
    (void)entry;
}

/** No queue descriptor is present in the model. */
int mq_fd_ref(const struct fd_entry *e, struct vfs_ref *r)
{
    (void)e;
    (void)r;
    return 0;
}

/** No row looks up a process: NULL. */
process_t *get_process(uint32_t pid)
{
    (void)pid;
    return NULL;
}

/** `get_process` with a reference, which the model does not count. */
process_t *get_process_ref(uint32_t pid)
{
    return get_process(pid);
}

/** No row puts another leader in the place of a record. */
int proc_pid_gone(const process_t *t)
{
    return !t || t->state == PROC_UNUSED;
}

/** The model's records stay for a whole row. */
void proc_ref_put(process_t *p)
{
    (void)p;
}

/** No row reads a /proc/PID/oom file: -ENOENT. */
int procfs_oom_owner(int pid, uint32_t *uid, uint32_t *gid)
{
    (void)pid;
    (void)uid;
    (void)gid;
    return -ENOENT;
}

/** No descriptor is open in a model proc fd directory. */
int procfs_fd_count(int pid)
{
    (void)pid;
    return 0;
}

/** The host model has a single PID namespace. */
int procfs_dir_coords(const struct synth_dir *sd, int *pid, int *tid)
{
    *pid = sd->pid;
    *tid = sd->tid;
    return 0;
}

/** No row holds a descriptor in the caller's own proc fd directory. */
int procfs_same_group(int pid)
{
    (void)pid;
    return 0;
}

/** Return the model inode's retained kernel PID. */
int procfs_held_pid(const struct synth_owner *own)
{
    return own->kept ? own->node[2] : -1;
}

/** No watch is on a file of a process, so its number is as it stands. */
int procfs_watch_ino(const struct vpath *vp, const struct synth_owner *own, uint64_t *ino)
{
    (void)vp;
    (void)own;
    (void)ino;
    return 0;
}

/** No model descriptor is open on fdinfo. */
int procfs_fdinfo_access(const struct fd_entry *e, int use_real)
{
    (void)e;
    (void)use_real;
    return 0;
}

/** The model has no proc descriptor directories. */
int procfs_fd_dir_access(int kind, int pid, int want, int use_real)
{
    (void)kind;
    (void)pid;
    (void)want;
    (void)use_real;
    return -ENOENT;
}

/** No row's descriptor is a /proc file, so a lookup has no owner to set. */
int procfs_lookup_owner(const struct vpath *vp)
{
    (void)vp;
    return 0;
}

/** No row's descriptor is of /proc, so an open keeps no owner. */
void procfs_owner_keep(struct synth_owner *o, const struct vpath *vp)
{
    (void)o;
    (void)vp;
}

/** Copy the inode of a second description in the model. */
void procfs_owner_copy(struct synth_owner *to, const struct synth_owner *from)
{
    *to = *from;
}

/** No row's descriptor is of /proc, so a close has no kept owner to drop. */
void procfs_owner_drop(struct synth_owner *o)
{
    (void)o;
}

/** No row's descriptor is a /proc file: -1. */
int procfs_fd_owner(struct fd_entry *e, uint32_t *uid, uint32_t *gid)
{
    (void)e;
    (void)uid;
    (void)gid;
    return -1;
}

/** No row's descriptor is a /proc file: 0. */
int procfs_fd_writable(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No row's descriptor is a /proc file: 0. */
uint32_t procfs_fd_ino(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No row's descriptor is a pseudo-terminal: -1. */
int pty_slave_index(struct fd_entry *e)
{
    (void)e;
    return -1;
}

/** No row's descriptor is a Unix socket: 0. */
uint32_t unix_inode(const fd_entry_t *e)
{
    (void)e;
    return 0;
}

/** No mount table to walk: 0 slots. */
int vfs_mount_slots(void)
{
    return 0;
}

/** No mount table to walk: NULL. */
struct vfs_mount *vfs_mount_at(int idx)
{
    (void)idx;
    return NULL;
}

/** The slot of `m` in the mount table, which has none here: -1. */
int vfs_mount_index(const struct vfs_mount *m)
{
    (void)m;
    return -1;
}

/** The device a stat reports for mount `i`, which no row reads: 0. */
uint32_t procfs_mount_dev(int i, const struct vfs_mount *m)
{
    (void)i;
    (void)m;
    return 0;
}

/** The inode number of /proc, which no row reads: 0. */
uint32_t procfs_ino_dir(void)
{
    return 0;
}

/** The inode number of /proc/self, which no row reads: 0. */
uint32_t procfs_ino_self(void)
{
    return 0;
}

/** The inode number of /proc/thread-self, which no row reads: 0. */
uint32_t procfs_ino_thread_self(void)
{
    return 0;
}

/** No message interrupt is present in the core-file model: 0. */
int procfs_irq_exists(int vector)
{
    (void)vector;
    return 0;
}

/** The inode number of an interrupt affinity file, which no row reads: 0. */
uint32_t procfs_ino_irq(int vector, int attr)
{
    (void)vector;
    (void)attr;
    return 0;
}

/** The mode of a /proc/asound file, which no row stats. */
int asound_mode(int file)
{
    (void)file;
    return 0444;
}

/** The inode number of /proc/cmdline, which no row reads: 0. */
uint32_t procfs_ino_cmdline(void)
{
    return 0;
}

/** The inode number of /proc/net, which no row reads: 0. */
uint32_t procfs_ino_netdir(void)
{
    return 0;
}

/** The inode number of /proc/net/dev, which no row reads: 0. */
uint32_t procfs_ino_netdev(void)
{
    return 0;
}

/** The inode number of /proc/disk, which no row reads: 0. */
uint32_t procfs_ino_disk(void)
{
    return 0;
}

/** The inode number of /proc/uptime, which no row reads: 0. */
uint32_t procfs_ino_uptime(void)
{
    return 0;
}

/** The inode number of /proc/stat, which no row reads: 0. */
uint32_t procfs_ino_statsys(void)
{
    return 0;
}

/** The inode number of /proc/meminfo, which no row reads: 0. */
uint32_t procfs_ino_meminfo(void)
{
    return 0;
}

/* inotify, which no row watches, and the calls of the path walk of
 * inotify_add_watch, which no row makes. */
int inotify_watches;

/** No row's description is watched. */
void inotify_desc(struct open_file *ofd, uint32_t mask)
{
    (void)ofd;
    (void)mask;
}

/** No row's description is watched. */
void inotify_desc_dir(struct open_file *ofd, uint32_t mask)
{
    (void)ofd;
    (void)mask;
}

/** Report no event: nothing is watched. */
void inotify_desc_change(struct open_file *ofd, uint32_t mask)
{
    (void)ofd;
    (void)mask;
}

/** No row's file system is watched. */
int inotify_mount_watched(const struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/** No row's description has an event a watch wants. */
int inotify_desc_wanted(struct open_file *ofd, uint32_t mask)
{
    (void)ofd;
    (void)mask;
    return 0;
}

/** No row's descriptor is an inotify instance: 0. */
int inotify_is(int fd)
{
    (void)fd;
    return 0;
}

/** No row's file is watched. */
void inotify_file(struct vfs_mount *mnt, uint64_t ino, uint32_t mask)
{
    (void)mnt;
    (void)ino;
    (void)mask;
}

/** No row's file is watched. */
void inotify_node(struct vfs_mount *mnt, void *node, uint32_t mask)
{
    (void)mnt;
    (void)node;
    (void)mask;
}

/** No file changes its number: 0. */
uint32_t inotify_renumbers(void)
{
    return 0;
}

/** No row's directory is watched. */
void inotify_child(struct vfs_mount *mnt, uint64_t dir_ino, const char *name, uint32_t mask,
                   uint32_t cookie)
{
    (void)mnt;
    (void)dir_ino;
    (void)name;
    (void)mask;
    (void)cookie;
}

/** No row adds a watch: -EINVAL. */
int32_t inotify_watch(int fd, struct vfs_mount *mnt, uint64_t ino, int isdir, uint32_t mask,
                      uint32_t seen)
{
    (void)fd;
    (void)mnt;
    (void)ino;
    (void)isdir;
    (void)mask;
    (void)seen;
    return -EINVAL;
}

/** No row copies a path from user memory: -EFAULT. */
int strncpy_from_user(char *dst, const char __user *src, uint32_t n)
{
    (void)dst;
    (void)src;
    (void)n;
    return -EFAULT;
}

/** No row's path walk enters a mount: -EIO. */
int vfs_enter(struct vfs_mount *mnt)
{
    (void)mnt;
    return -EIO;
}

/** Nor does a call that holds the mount: -EIO. */
int vfs_enter_held(struct vfs_mount *mnt)
{
    (void)mnt;
    return -EIO;
}

/** No row's process has a root of its own to take: -EBUSY. */
int vfs_root_take(struct vfs_ref *r)
{
    (void)r;
    return -EBUSY;
}

/** No row asks a node's path: -ENOENT. */
int vfs_node_path(struct vfs_mount *mnt, void *node, char *out, uint32_t cap)
{
    (void)mnt;
    (void)node;
    (void)out;
    (void)cap;
    return -ENOENT;
}

/** No caller of the model asks for a path with a namespace lock held. */
int vfs_ns_held_by_caller(void)
{
    return 0;
}

/** The model never owes a place. */
void vfs_places_look(void)
{}

/** The inode number of /proc/cpuinfo, which no row reads: 0. */
uint32_t procfs_ino_cpuinfo(void)
{
    return 0;
}

/** The inode number of /proc/loadavg, which no row reads: 0. */
uint32_t procfs_ino_loadavg(void)
{
    return 0;
}

/** The inode number of /proc/diskstats, which no row reads: 0. */
uint32_t procfs_ino_diskstats(void)
{
    return 0;
}

/** The inode number of /proc/version, which no row reads: 0. */
uint32_t procfs_ino_version(void)
{
    return 0;
}

/** The inode number of /proc/partitions, which no row reads: 0. */
uint32_t procfs_ino_partitions(void)
{
    return 0;
}

/** The inode number of /proc/vmstat, which no row reads: 0. */
uint32_t procfs_ino_vmstat(void)
{
    return 0;
}

/** The inode number of /proc/slabinfo, which no row reads: 0. */
uint32_t procfs_ino_slabinfo(void)
{
    return 0;
}

/** The inode number of /proc/swaps, which no row reads: 0. */
uint32_t procfs_ino_swaps(void)
{
    return 0;
}

/** The inode number of a /proc/pressure file, which no row reads: 0. */
uint32_t procfs_ino_pressure(int res)
{
    (void)res;
    return 0;
}

/** The inode number of /proc/locks, which no row reads: 0. */
uint32_t procfs_ino_locks(void)
{
    return 0;
}

/** The inode number of /proc/net/stat, which no row reads: 0. */
uint32_t procfs_ino_netstatdir(void)
{
    return 0;
}

/** The inode number of /proc/sysvipc, which no row reads: 0. */
uint32_t procfs_ino_sysvipcdir(void)
{
    return 0;
}

/** The inode numbers of /proc/acpi and its call, which no row reads: 0. */
uint32_t procfs_ino_acpidir(void)
{
    return 0;
}

uint32_t procfs_ino_acpicall(void)
{
    return 0;
}

/** The inode numbers of /proc/fs and its lockwait, which no row reads: 0. */
uint32_t procfs_ino_fsdir(void)
{
    return 0;
}

uint32_t procfs_ino_lockwait(void)
{
    return 0;
}

/** The inode numbers of /proc/asound's and /proc/bus's files, which no
 * row reads: 0. */
uint32_t procfs_ino_asound(int file, int card)
{
    (void)file;
    (void)card;
    return 0;
}

uint32_t procfs_ino_bus(int file, int dir)
{
    (void)file;
    (void)dir;
    return 0;
}

/** The inode number of a /proc/sysvipc file, which no row reads: 0. */
uint32_t procfs_ino_sysvipc(int origin)
{
    (void)origin;
    return 0;
}

/** No /sys file is writable: 0. */
int synth_sys_writable(int entry)
{
    (void)entry;
    return 0;
}

/** Each /proc/sys file is read-only: 0444. */
unsigned synth_sys_mode(int entry)
{
    (void)entry;
    return 0444;
}

/** No row remounts: -EINVAL. */
int vfs_remount(struct vfs_mount *m, uint32_t flags, const char *options)
{
    (void)m;
    (void)flags;
    (void)options;
    return -EINVAL;
}

/** The inode number of a /proc/sys file, which no row reads: 0. */
uint32_t procfs_ino_sys(int entry)
{
    (void)entry;
    return 0;
}

/** A write to a file a shared mapping has, which no row makes. */
void filemap_disk_written(const struct vfs_mount *mnt, uint64_t ino, uint64_t off, const void *buf,
                          uint32_t len)
{
    (void)mnt;
    (void)ino;
    (void)off;
    (void)buf;
    (void)len;
}

/** No row's file has a shared mapping: 0. */
int filemap_disk_mapped(const struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    (void)ino;
    return 0;
}

/** No file has pages to write before `fallocate` changes it, which no row
 * calls. */
int filemap_write_file(const struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    (void)ino;
    return 0;
}

/** As `filemap_write_file`: none has pages past a new end. */
void filemap_file_truncated(const struct vfs_mount *mnt, uint64_t ino, uint64_t size)
{
    (void)mnt;
    (void)ino;
    (void)size;
}

/** As `filemap_write_file`: none has a last page to zero. */
void filemap_file_grows(struct vfs_mount *mnt, void *node, uint64_t to)
{
    (void)mnt;
    (void)node;
    (void)to;
}

/** As `filemap_write_file`: none has pages to zero. */
void filemap_file_zeroed(const struct vfs_mount *mnt, uint64_t ino, uint64_t off, uint64_t len)
{
    (void)mnt;
    (void)ino;
    (void)off;
    (void)len;
}

/** No file has pages to write back. */
int filemap_sync_file(const struct open_file *ofd)
{
    (void)ofd;
    return 0;
}

/* The syncs asked of the model file, what they answer, how many of them are
 * refused memory first, and how many turns of reclaim a refused one may have.
 */
static int file_fsyncs, file_fdatasyncs, file_sync_answer, file_sync_refusals, reclaim_turns;
static uint32_t file_synced; /* `file_written` at the last fdatasync */

/** The next answer of a sync, whose refusal marks the call. */
static int sync_answered(void)
{
    if (file_sync_refusals == 0) {
        return file_sync_answer;
    }
    file_sync_refusals--;
    current_proc->call_refused = 1;
    return -ENOMEM;
}

/** The wait of a refused call: `reclaim_turns` find something. */
int mem_call_wait(uint64_t *since)
{
    (void)since;
    return reclaim_turns > 0 && reclaim_turns-- > 0;
}

/** No file that an open here has made is refused memory. */
int mem_work_wait(uint64_t *since)
{
    (void)since;
    return 0;
}

/** Count an fsync of the model file. */
int vfs_fsync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    (void)mnt;
    (void)handle;
    (void)seen;
    file_fsyncs++;
    return sync_answered();
}

/** Count an fdatasync of the model file. */
int vfs_fdatasync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    (void)mnt;
    (void)handle;
    (void)seen;
    file_fdatasyncs++;
    file_synced = file_written;
    return sync_answered();
}

/** The cache drop of an O_DIRECT write, which no row opens. */
void vfs_uncache(struct vfs_mount *mnt, void *handle, uint64_t offset, uint64_t len)
{
    (void)mnt;
    (void)handle;
    (void)offset;
    (void)len;
}

/** Whether the window has a disk behind it: 0, so that a sync passes it by. */
int pc_backed(void)
{
    return 0;
}

/** The disk-backed window's sync, which no row reaches: 0. */
int pc_sync(void)
{
    return 0;
}

/** The release count `pc_sync_wait` reads before each pass: 0. */
uint32_t pc_releases(void)
{
    return 0;
}

/** The sleep of `pc_sync_wait` while a slot is busy, which none is here. */
void pc_wait_release(uint32_t seen)
{
    (void)seen;
}

/* The syncs asked of a raw disk node, and what they answer. */
static int node_syncs, node_answer;

/** Count a sync of the raw disk node `e` is open on. */
int devfs_fd_sync(struct fd_entry *e)
{
    check(e->type == FD_TYPE_DEVICE, "a device's descriptor alone is synced as one");
    node_syncs++;
    return node_answer;
}

/** The truncation of an open with O_TRUNC, which no row asks for: -EROFS. */
int vfs_truncate(struct vfs_mount *mnt, void *at, uint64_t size, int stamp_times)
{
    (void)stamp_times;
    (void)mnt;
    (void)at;
    (void)size;
    return -EROFS;
}

/** fallocate, which no row asks for: -EOPNOTSUPP. */
int vfs_fallocate(struct vfs_mount *mnt, void *handle, uint32_t mode, uint64_t offset, uint64_t len)
{
    (void)mnt;
    (void)handle;
    (void)mode;
    (void)offset;
    (void)len;
    return -EOPNOTSUPP;
}

/** Open a FIFO again through its descriptor's link, which no row does:
 * -ENXIO. */
int32_t fifo_attach(struct fd_entry *e, const void *mnt, uint64_t ino, int flags)
{
    (void)e;
    (void)mnt;
    (void)ino;
    (void)flags;
    return -ENXIO;
}

/** No row's descriptor is an end of a pipe that pipe(2) made: 0. */
int pipe_anonymous(const struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** Open a pipe again through its descriptor's link, which no row does:
 * -ENXIO. */
int32_t pipe_reopen(struct fd_entry *e, pipe_t *p, int flags)
{
    (void)e;
    (void)p;
    (void)flags;
    return -ENXIO;
}

/** No row holds an object that no file system has with O_PATH: NULL. */
struct path_object *path_object_of(const struct fd_entry *e)
{
    (void)e;
    return NULL;
}

/** No row opens such an object. */
struct path_object *path_object_make(const struct path_object_attrs *attrs, uint32_t magic,
                                     const char *text, struct pipe *pipe)
{
    (void)attrs;
    (void)magic;
    (void)text;
    (void)pipe;
    check(0, "unexpected O_PATH open of an object");
    return NULL;
}

/** No row opens such an object. */
int32_t path_object_open(struct path_object *o, int cloexec)
{
    (void)o;
    (void)cloexec;
    return -ENXIO;
}

/** No row names a device: NULL. */
int devfs_name_of(int block, uint32_t rdev, char name[DEVFS_NODE_NAME_MAX])
{
    (void)block;
    (void)rdev;
    (void)name;
    return 0;
}

/** No row opens a device by its number: -ENXIO. */
int devfs_open_number(int block, uint32_t rdev, int flags)
{
    (void)block;
    (void)rdev;
    (void)flags;
    return -ENXIO;
}

/** The inode number of /proc/mounts, which no row reads: 0. */
uint32_t procfs_ino_mounts(void)
{
    return 0;
}

/** The inode number of /proc/usb, which no row reads: 0. */
uint32_t procfs_ino_usb(void)
{
    return 0;
}

/** The inode number of /proc/audio, which no row reads: 0. */
uint32_t procfs_ino_audio(void)
{
    return 0;
}

/** The inode number of /proc/loop, which no row reads: 0. */
uint32_t procfs_ino_loop(void)
{
    return 0;
}

/** The inode number of /proc/interrupts, which no row reads: 0. */
uint32_t procfs_ino_interrupts(void)
{
    return 0;
}

/** The inode number of /proc/console, which no row reads: 0. */
uint32_t procfs_ino_console(void)
{
    return 0;
}

/** The inode number of /proc/devices, which no row reads: 0. */
uint32_t procfs_ino_devices(void)
{
    return 0;
}

/** The inode number of /proc/filesystems, which no row reads: 0. */
uint32_t procfs_ino_filesystems(void)
{
    return 0;
}

/** The inode number of /proc/net/route, which no row reads: 0. */
uint32_t procfs_ino_netroute(void)
{
    return 0;
}

/** The inode number of /proc/net/arp, which no row reads: 0. */
uint32_t procfs_ino_netarp(void)
{
    return 0;
}

/** The inode number of /proc/net/tcp, which no row reads: 0. */
uint32_t procfs_ino_nettcp(void)
{
    return 0;
}

/** The inode number of a /proc/net file, which no row reads: 0. */
uint32_t procfs_ino_net(int origin)
{
    (void)origin;
    return 0;
}

/** The inode number of a /sys file, which no row reads: 0. */
uint32_t sysfs_ino(int node, int key, int file)
{
    (void)node;
    (void)key;
    (void)file;
    return 0;
}

/** No /sys attribute is writable: 0. */
int sysfs_attr_writable(int node, int attr)
{
    (void)node;
    (void)attr;
    return 0;
}

/** No /sys device exists: 0. */
int sysfs_device_exists(int node, int key)
{
    (void)node;
    (void)key;
    return 0;
}

/** Every mount's id is 1, as the first slot's. */
uint32_t procfs_mount_id(const struct vfs_mount *m)
{
    (void)m;
    return 1;
}

/** No synthetic file system is mounted: 0. */
uint32_t procfs_synth_mount_id(uint64_t dev, const struct vfs_mount *hint)
{
    (void)dev;
    (void)hint;
    return 0;
}

/** Every attribute of a fixed /sys directory is there. */
int sysfs_attr_present(int node, int attr)
{
    (void)node;
    (void)attr;
    return 1;
}

/** No PCI function's attribute is there: no row has a PCI device. */
int sysfs_pci_attr_present(int key, int attr)
{
    (void)key;
    (void)attr;
    return 0;
}

/** No attribute of /sys is private. */
int sysfs_attr_private(int node, int attr)
{
    (void)node;
    (void)attr;
    return 0;
}

/** The mode stat(2) gives a fixed attribute, as synthfs.c's. */
uint32_t sysfs_attr_mode(int node, int attr)
{
    return sysfs_attr_writable(node, attr) ? 0644u : sysfs_attr_private(node, attr) ? 0400u : 0444u;
}

/** No row's mount is debugfs. */
const struct vfs_type vfs_procfs_type = {.name = "proc"};
const struct vfs_type vfs_mqueue_type = {.name = "mqueue"};
const struct vfs_type vfs_devfs_type = {.name = "devfs"};
const struct vfs_type vfs_devpts_type = {.name = "devpts"};
const struct vfs_type vfs_nsfs_type = {.name = "nsfs"};

/** Nothing: no row's mount is nsfs, so no namespace is held. */
void ns_get(struct ns_common *c)
{
    (void)c;
}

/** Nothing, as ns_get. */
void ns_put(struct ns_common *c)
{
    (void)c;
}

/** No row's descriptor names a namespace: NULL. */
struct ns_common *nsfs_ns(const struct fd_entry *e)
{
    (void)e;
    return NULL;
}

/** NULL: no row has a file of a namespace. */
struct ns_common *nsfs_node_ns(void *node)
{
    (void)node;
    return NULL;
}

/** -ENOENT: no row opens a namespace. */
int32_t nsfs_open(struct ns_common *c, uint32_t oflag)
{
    (void)c;
    (void)oflag;
    return -ENOENT;
}
const struct file_ops mq_ops = {0};
const struct vfs_type vfs_debugfs_type = {"debugfs", 0, 0, 1};

/** Fail the row: no row opens a file of debugfs. */
int32_t debugfs_bind(void *node, fd_entry_t *e, int flags)
{
    (void)node;
    (void)e;
    (void)flags;
    check(0, "unexpected open of a debugfs file");
    return -EIO;
}

/** Fail the row: no row stats a driver's entry of /sys. */
uint32_t sysfs_node_mode(int handle)
{
    (void)handle;
    check(0, "unexpected stat of a /sys file");
    return 0;
}

/** Every row's caller is native: no call comes through the i386 entry. */
int in_compat_syscall(void)
{
    return 0;
}

/** No /sys device exists: -1. */
int sysfs_device_key(int node, int n)
{
    (void)node;
    (void)n;
    return -1;
}

/** No row's descriptor is a /sys file: 0. */
int procfs_fd_is_sys(struct fd_entry *e)
{
    (void)e;
    return 0;
}

/** No /sys path: an empty string in `out`. */
void synth_sys_path(int node, int key, char *out, int cap)
{
    (void)node;
    (void)key;
    if (cap > 0) {
        out[0] = '\0';
    }
}

/** A fresh table the two processes share, with the file system's counts and
 * the file at zero, and the dumping process the one that runs. */
static void row_begin(void)
{
    check(fd_table_init(&files) == 0, "initialize the descriptor table");
    files.refs = 2;
    self.fds = &files;
    sharer.fds = &files;
    core_made = opens = releases = ns_depth = 0;
    file_len = file_written = 0;
    k_memset(file, 0, sizeof(file));
    sharer_write = sharer_dup = 0;
    sharer_writes = 0;
    meanwhile = 0;
    model_file_locked = write_depth = 0;
    row_buf = NULL;
    absent_at = NO_ABSENT;
    caps_next = caps_left = 0;
    competitor = 0;
    competitor_runs = prefaults = 0;
    current_proc = &self;
}

/** Free what the row left in the table, and require the file's description
 * closed as often as it was opened and no namespace lock held. */
static void row_end(void)
{
    int fd;

    for (fd = 0; fd < files.cap; fd++) {
        if (fd_slot(&files, fd)->type != FD_TYPE_NONE || fd_slot(&files, fd)->ofd) {
            fd_free(&files, fd);
        }
    }
    check(opens == releases && ns_depth == 0,
          "the file's description is closed and no namespace lock is held");
    fd_table_free(&files);
    k_memset(&self_held, 0, sizeof(self_held));
    self_held.map.words = FD_TABLE_LIMIT / 32;
    self.fd_holding = 0;
    k_memset(&sharer_held, 0, sizeof(sharer_held));
    sharer_held.map.words = FD_TABLE_LIMIT / 32;
    sharer.fd_holding = 0;
}

/** The process that shares the table writes one byte through the core file's
 * descriptor and duplicates it, each a call that ends before the dump goes
 * on. */
static void sharer_uses_core(void)
{
    isr_params_t params;
    int fd = core_fd();

    check(fd >= 0, "the dump's descriptor is in the shared table while it waits");
    current_proc = &sharer;
    k_memset(&params, 0, sizeof(params));
    params.ebx = (uint32_t)fd;
    params.edx = 1;
    sharer_write = sys_write(&params);
    fd_holds_release();
    sharer_dup = sys_dup(&params);
    fd_holds_release();
    current_proc = &self;
}

/**
 * A process that shares the descriptor table finds no descriptor where the
 * core file's is while the dump waits for the other threads: a write through
 * it and a dup of it answer EBADF, and nothing it writes reaches the file.
 * The dump then writes the whole file and frees its descriptor.
 */
static void sharer_finds_no_descriptor(void)
{
    row_begin();
    meanwhile = sharer_uses_core;
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == 0, "the dump writes its file");
    check(!meanwhile, "the process that shares the table ran while the dump waited");
    check(sharer_write == -EBADF && sharer_writes == 0,
          "a write through the core file's descriptor by another process finds none");
    check(sharer_dup == -EBADF,
          "a dup of the core file's descriptor by another process finds none");
    check(file_len == MODEL_LENGTH && __builtin_memcmp(file, "\177ELF", 4) == 0,
          "the file has the dump's bytes and its whole length");
    check(core_fd() < 0, "the dump frees its descriptor");
    row_end();
}

/**
 * The zero that gives a file ending in a hole its length counts toward the
 * limit: with a limit of the bytes the dump writes before it, it is not
 * written, the file ends with the last page written and the call answers
 * EFBIG; with one byte more it is written, at the file's last byte.
 */
static void trailing_zero_limit(void)
{
    row_begin();
    check(fs_core_file(SIGABRT, MODEL_BYTES) == -EFBIG,
          "a limit of the bytes before the zero at the end answers EFBIG");
    check(file_written == MODEL_BYTES && file_len == 2u * PAGE_SIZE, "and the zero is not written");
    row_end();
    row_begin();
    check(fs_core_file(SIGABRT, MODEL_BYTES + 1u) == 0 && file_written == MODEL_BYTES + 1u &&
              file_len == MODEL_LENGTH && file[MODEL_LENGTH - 1u] == 0,
          "one byte more writes the zero at the file's last byte");
    row_end();
}

/**
 * A file that takes no more of the dump makes one record and answers the
 * write's error, a refused zero at the file's end too, and a dump the limit
 * cuts makes none, nor does a whole one. Of thirty such dumps at one moment ten
 * make a record, and one five seconds later makes one again.
 */
static void core_cut_rows(void)
{
    int i;

    ticks = 100u * TICK_HZ;
    records = 0;
    row_begin();
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == 0 && records == 0, "a whole core makes no record");
    row_end();
    row_begin();
    check(fs_core_file(SIGABRT, MODEL_HEADER) == -EFBIG && records == 0,
          "a core the limit cut makes no record");
    row_end();
    file_room = PAGE_SIZE;
    row_begin();
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == -EFBIG && records == 1,
          "a core whose file takes no more makes one record");
    row_end();
    file_room = 2u * PAGE_SIZE;
    row_begin();
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == -EFBIG && records == 2,
          "and so does one whose file does not take the zero at its end");
    row_end();
    for (i = 0; i < 28; i++) {
        row_begin();
        check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == -EFBIG, "each of thirty cut cores says so");
        row_end();
    }
    check(records == 10, "thirty cut cores at one moment make ten records");
    ticks += 5u * TICK_HZ;
    row_begin();
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == -EFBIG && records == 11,
          "five seconds later a cut core makes one again");
    row_end();
    file_room = MODEL_LENGTH;
}

/** Whether a dump of at most `limit` bytes on a mount with `flags`, whose
 * syncs answer `answer`, ends with `want` after `syncs` fdatasyncs, the last
 * with every byte of the file written. */
static int core_ends(uint32_t flags, int answer, unsigned long limit, int want, int syncs)
{
    int rc;

    row_begin();
    mount.flags = flags;
    file_sync_answer = answer;
    file_fsyncs = file_fdatasyncs = 0;
    file_synced = 0;
    rc = fs_core_file(SIGABRT, limit);
    mount.flags = 0;
    file_sync_answer = 0;
    row_end();
    return rc == want && file_fsyncs == 0 && file_fdatasyncs == syncs &&
           (syncs == 0 || (file_written != 0 && file_synced == file_written));
}

/** On a mount with `sync` the core file is synced once its last byte is
 * written, also when the limit cut it short, and a sync that fails is the
 * dump's answer. On another mount it is not synced. */
static void core_synced_rows(void)
{
    check(core_ends(0, 0, 0xFFFFFFFFu, 0, 0), "a core file on a mount without sync is not synced");
    check(core_ends(VFS_MS_SYNCHRONOUS, 0, 0xFFFFFFFFu, 0, 1),
          "one on a mount with sync is synced after its last byte");
    check(core_ends(VFS_MS_SYNCHRONOUS, 0, MODEL_BYTES, -EFBIG, 1),
          "and so is one the limit cut short, which answers EFBIG");
    check(core_ends(VFS_MS_SYNCHRONOUS, -EIO, 0xFFFFFFFFu, -EIO, 1),
          "a sync that fails is the dump's answer");
    file_sync_refusals = core_turns = 2;
    check(core_ends(VFS_MS_SYNCHRONOUS, 0, 0xFFFFFFFFu, 0, 3) && core_turns == 0,
          "one refused memory is asked again once the dump has waited");
    file_sync_refusals = 1;
    check(core_ends(VFS_MS_SYNCHRONOUS, 0, 0xFFFFFFFFu, -ENOMEM, 1),
          "and a wait that ends in vain is ENOMEM");
    current_proc->call_refused = 0;
}

/** Whether the file has the dump's header and page at their places and its
 * whole length. */
static int core_whole(void)
{
    return file_len == MODEL_LENGTH && __builtin_memcmp(file, "\177ELF", 4) == 0 &&
           file[PAGE_SIZE] == 0x5A && file[2u * PAGE_SIZE - 1u] == 0x5A;
}

/** A dump refused memory for a path buffer, whichever it is, for the file's
 * creation or for a write waits and asks for that step again, and the file is
 * whole. One whose wait ends in vain is ENOMEM, with one record when the file
 * was there, and leaves no descriptor. */
static void core_refused_rows(void)
{
    int n, asked = 0;

    for (n = 1; n < 16; n++) {
        row_begin();
        path_refused = n;
        core_turns = 1;
        check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == 0 && core_whole(),
              "a dump refused a path buffer writes its whole file");
        row_end();
        if (path_refused > 0) {
            break;
        }
        check(core_turns == 0, "once it has waited");
        asked++;
    }
    path_refused = 0;
    check(asked >= 2, "a dump takes a buffer for its name and one for the working directory");
    row_begin();
    creates_refused = core_turns = 2;
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == 0 && core_whole() && core_turns == 0,
          "one whose creation is refused twice waits twice");
    row_end();
    row_begin();
    writes_refused = core_turns = 3;
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == 0 && core_whole() && core_turns == 0,
          "one whose write is refused three times waits three times");
    row_end();
    ticks += 5u * TICK_HZ;
    records = 0;
    row_begin();
    writes_refused = 3;
    core_turns = 2;
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == -ENOMEM && records == 1 && core_fd() < 0,
          "a write whose wait ends in vain is ENOMEM and makes one record");
    row_end();
    row_begin();
    creates_refused = 1;
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == -ENOMEM && records == 1 && core_fd() < 0,
          "and so is a creation, which makes none");
    row_end();
}

/** The rest of a short write follows it at its place, and a write that takes
 * nothing is ENOSPC. */
static void core_short_rows(void)
{
    row_begin();
    type_caps[0] = 10;
    type_caps[1] = PAGE_SIZE;
    type_caps[2] = 1000;
    caps_left = 3;
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == 0 && core_whole() &&
              file_written == MODEL_BYTES + 1u,
          "a dump whose writes are cut short writes the rest");
    row_end();
    row_begin();
    type_caps[0] = MODEL_HEADER;
    type_caps[1] = 100;
    type_caps[2] = 0;
    caps_left = 3;
    check(fs_core_file(SIGABRT, 0xFFFFFFFFu) == -ENOSPC && file_len == PAGE_SIZE + 100u,
          "a write that takes nothing ends the dump with ENOSPC");
    row_end();
}

/** Another process's append of 16 bytes of 'B' at the file's end. */
static void competing_append(void)
{
    k_memset(file + file_len, 'B', 16);
    file_len += 16;
}

/** Another process's write of 32 bytes of 'B' at the file's start. */
static void competing_overwrite(void)
{
    k_memset(file, 'B', 32);
    if (file_len < 32) {
        file_len = 32;
    }
}

/** Another process's truncation of the file to nothing. */
static void competing_truncate(void)
{
    k_memset(file, 0, sizeof(file));
    file_len = 0;
}

/** Whether the `len` bytes of the file from `from` are all `c`: 1 or 0. */
static int file_is(uint32_t from, uint32_t len, int c)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        if (file[from + i] != (uint8_t)c) {
            return 0;
        }
    }
    return 1;
}

/** An append of two elements goes whole to a type that finds the file's end,
 * so that no other writer comes between them, and the offset follows it at -1
 * alone. */
static void append_vector_row(void)
{
    static char buf[12];
    struct kernel_iovec parts[2];
    struct file_write_state state;
    struct open_file ofd;
    fd_entry_t entry;

    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&entry, 0, sizeof(entry));
    k_memset(&state, 0, sizeof(state));
    ofd.vmnt = &mount;
    ofd.vnode = &core_node;
    ofd.fhandle = &core_node;
    entry.ofd = &ofd;
    parts[0].iov_base = (uintptr_t)buf;
    parts[0].iov_len = 5;
    parts[1].iov_base = (uintptr_t)buf + 5;
    parts[1].iov_len = 7;
    state.append = 1;
    state.lo = ~(uint64_t)0;
    append_end = 100;
    append_calls = 0;
    check(iov_file_elements(&entry, parts, 2, -1, &state) == 12 && append_calls == 1,
          "a vector is one append of the type");
    check(ofd.offset == 112 && state.lo == 100 && state.hi == 112,
          "the offset and the range written follow it");
    check(iov_file_elements(&entry, parts, 2, 3, &state) == 12 && append_calls == 2 &&
              ofd.offset == 112 && state.hi == 124,
          "and with a position the offset stays");
    append_end = 0;
}

/**
 * Write 32 bytes of 'A' as write(2) does on a type that sets `file_locked`,
 * through `file_lock` and `file_write_locked`: at the file's end with
 * `append`, and else at its start, as pwrite64 writes. The buffer is not
 * resident from its byte `absent` on, NO_ABSENT for none. Returns the
 * write's result.
 */
static int32_t refault_write(uint32_t absent, int append)
{
    static char buf[32];
    struct open_file ofd;
    fd_entry_t entry;
    struct file_write_state state;
    unsigned long was = self.rlim[RLIM_FSIZE].cur;
    uint64_t at = 0;
    int32_t n;

    k_memset(buf, 'A', sizeof(buf));
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&entry, 0, sizeof(entry));
    ofd.vmnt = &mount;
    ofd.vnode = &core_node;
    ofd.fhandle = &core_node;
    ofd.status_flags = append ? OFD_APPEND : 0;
    entry.ofd = &ofd;
    model_file_locked = 1;
    row_buf = buf;
    absent_at = absent;
    self.rlim[RLIM_FSIZE].cur = RLIM_INFINITY;
    state.own = file_lock(&ofd, &state.file);
    check(state.own && write_depth == 1 && ns_depth == 1,
          "a write takes the file's write lock and then its node lock");
    state.append = append;
    n = file_write_locked(&entry, (const char __user *)buf, sizeof(buf), append ? NULL : &at,
                          &state);
    check(write_depth == 1 && ns_depth == 1, "and holds both when the write ends");
    file_unlock(&state.file, state.own);
    check(write_depth == 0 && ns_depth == 0, "and gives both back");
    self.rlim[RLIM_FSIZE].cur = was;
    row_buf = NULL;
    model_file_locked = 0;
    return n;
}

/**
 * A write that meets a page of its buffer absent brings it in and goes on
 * to the full count, after bytes moved and before, and as often as the
 * type stops at a page that another thread has brought in by then. The file's
 * write lock stays held across the fault, so another process's append,
 * overwrite or truncation, which takes it, comes wholly after the write.
 */
static void refault_rows(void)
{
    row_begin();
    check(refault_write(8, 0) == 32 && prefaults == 1,
          "a write that faults after 8 bytes brings the rest in and writes all 32");
    check(file_len == 32 && file_is(0, 32, 'A'), "and the file has every byte");
    row_end();
    row_begin();
    type_caps[0] = 0;
    caps_left = 1;
    check(refault_write(NO_ABSENT, 0) == 32 && prefaults == 1,
          "a write whose type stopped at a page another thread brought in goes on");
    check(file_len == 32 && file_is(0, 32, 'A'), "and writes every byte");
    row_end();
    row_begin();
    type_caps[0] = type_caps[1] = 0;
    caps_left = 2;
    check(refault_write(NO_ABSENT, 0) == 32 && file_len == 32 && file_is(0, 32, 'A'),
          "the same race twice before any byte moved still writes all 32");
    row_end();
    row_begin();
    type_caps[0] = 8;
    type_caps[1] = type_caps[2] = 0;
    caps_left = 3;
    check(refault_write(NO_ABSENT, 0) == 32 && file_len == 32 && file_is(0, 32, 'A'),
          "and so does it twice after 8 bytes moved");
    row_end();
    row_begin();
    competitor = competing_append;
    check(refault_write(8, 1) == 32 && competitor_runs == 1,
          "an append that faults after 8 bytes writes all 32 while another append waits");
    check(file_len == 48 && file_is(0, 32, 'A') && file_is(32, 16, 'B'),
          "and the other append lands wholly after it");
    row_end();
    row_begin();
    competitor = competing_overwrite;
    check(refault_write(8, 0) == 32 && competitor_runs == 1,
          "a write that faults after 8 bytes writes all 32 while another write waits");
    check(file_len == 32 && file_is(0, 32, 'B'), "and the other write lands wholly after it");
    row_end();
    row_begin();
    competitor = competing_truncate;
    check(refault_write(8, 0) == 32 && competitor_runs == 1,
          "a write that faults after 8 bytes writes all 32 while a truncation waits");
    check(file_len == 0, "and the truncation comes wholly after it");
    row_end();
}

/** A mount is its own base here: no row makes a bind mount. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m;
}

/** The walk of a call on attributes, which no row makes: a miss. */
int vfs_resolve_attrs(const struct vfs_ref *start, struct walk_seen *seen, const char *path,
                      int flags, struct vfs_ref *out)
{
    (void)start;
    (void)seen;
    (void)path;
    (void)flags;
    (void)out;
    return VFS_CACHED_MISS;
}

/** sysfs's type, which no row mounts: what `attr_read_only` compares. */
const struct vfs_type vfs_sysfs_type = {"sysfs"};

/** vfs.c's: a bind's own flags, or a base's with its own read-only flag. */
uint32_t vfs_mount_flags(const struct vfs_mount *m)
{
    if (m->bind_of) {
        return m->flags;
    }
    return (m->flags & ~VFS_MS_RDONLY) | (m->mnt_rdonly ? VFS_MS_RDONLY : 0);
}

/** vfs.c's: the base's VFS_MS_RDONLY, the file system's state. */
int vfs_sb_rdonly(const struct vfs_mount *m)
{
    return (vfs_mount_base(m)->flags & VFS_MS_RDONLY) != 0;
}

/** vfs.c's: the mount's own flag or its file system's. */
int vfs_mount_rdonly(const struct vfs_mount *m)
{
    return (vfs_mount_flags(m) & VFS_MS_RDONLY) || vfs_sb_rdonly(m);
}

/** The SIGXFSZ of a row past RLIMIT_FSIZE, which no row reads. */
void signal_post_thread(process_t *t, int signo, const struct k_siginfo *info)
{
    (void)t;
    (void)signo;
    (void)info;
}

/* What `model_behind` finds behind a file of the model mount. */
static struct fd_entry *behind;

/** The overlay's side of a write's end: `behind`, for the model mount alone. */
struct fd_entry *model_behind(const struct vfs_mount *mnt, void *handle)
{
    (void)handle;
    return mnt == &mount ? behind : NULL;
}

/** No file of the model passes through to another. */
int fuse_backing_behind(const struct vfs_mount **mnt, void **handle)
{
    (void)mnt;
    (void)handle;
    return 0;
}

/** Whether the end of a write of 8 bytes, on a mount with `flags` through a
 * description with `status`, answers `want` after `fsyncs` and `fdatasyncs`. */
static int write_ends(uint32_t flags, uint32_t status, long want, int fsyncs, int fdatasyncs)
{
    static struct open_file ofd;
    struct file_write_state state;
    fd_entry_t e;
    long rc;

    k_memset(&e, 0, sizeof(e));
    k_memset(&state, 0, sizeof(state));
    e.type = FD_TYPE_FILE;
    e.ofd = &ofd;
    ofd.vmnt = &mount;
    ofd.status_flags = status;
    mount.flags = flags;
    file_fsyncs = file_fdatasyncs = 0;
    rc = write_synced(&e, 8, &state);
    mount.flags = 0;
    return rc == want && file_fsyncs == fsyncs && file_fdatasyncs == fdatasyncs;
}

/** A write on a mount with `sync` ends with one fdatasync of its file, and
 * answers its failure; one with `dirsync` alone, or neither, ends with none. A
 * write on an overlay asks the mount of the file behind it too. */
static void write_synced_rows(void)
{
    static struct vfs_mount upper;
    static struct open_file real;
    static struct fd_entry entry;

    check(write_ends(0, 0, 8, 0, 0), "a write on a mount without sync asks for no sync");
    check(write_ends(VFS_MS_DIRSYNC, 0, 8, 0, 0), "nor does one on a mount with dirsync");
    check(write_ends(VFS_MS_SYNCHRONOUS, 0, 8, 0, 1),
          "a write on a mount with sync ends with one fdatasync");
    check(write_ends(VFS_MS_SYNCHRONOUS, OFD_SYNC, 8, 1, 0),
          "and with one fsync through a description with O_SYNC");
    check(write_ends(0, OFD_DSYNC, 8, 0, 1), "O_DSYNC alone asks for one fdatasync");
    k_memset(&upper, 0, sizeof(upper));
    real.vmnt = &upper;
    entry.ofd = &real;
    behind = &entry;
    check(write_ends(0, 0, 8, 0, 0), "a write on an overlay asks for no sync");
    upper.flags = VFS_MS_SYNCHRONOUS;
    check(write_ends(0, 0, 8, 0, 1),
          "one whose upper layer is on a mount with sync ends with one fdatasync");
    behind = NULL;
    file_sync_answer = -EIO;
    check(write_ends(VFS_MS_SYNCHRONOUS, 0, -EIO, 0, 1),
          "a sync that fails is the answer of the write on a mount with sync");
    file_sync_answer = 0;
    file_sync_refusals = 2;
    reclaim_turns = 5;
    check(write_ends(0, OFD_SYNC, 8, 3, 0) && current_proc->call_refused == 0 && reclaim_turns == 3,
          "a sync refused memory is asked again alone, and the write answers its count");
    file_sync_refusals = 3;
    reclaim_turns = 2;
    check(write_ends(0, OFD_DSYNC, -ENOMEM, 0, 3) && current_proc->call_refused == 0,
          "a wait that ends in vain is ENOMEM, and the write is not run again");
    file_sync_refusals = 1;
    reclaim_turns = 1;
    file_lost = -EIO;
    check(write_ends(0, OFD_SYNC, -EIO, 1, 0) && file_lost == 0,
          "a sync refused memory that has taken a lost write's error tells that");
    file_sync_refusals = reclaim_turns = 0;
}

/** fsync and fdatasync of a raw disk node have the disk flush its cache, once
 * each, and answer its failure. */
static void node_synced(void)
{
    static struct open_file ofd;
    fd_entry_t e;

    k_memset(&e, 0, sizeof(e));
    e.type = FD_TYPE_DEVICE;
    e.ofd = &ofd;
    node_syncs = node_answer = 0;
    check(sync_entry(&e, vfs_fsync) == 0 && node_syncs == 1, "an fsync of a disk node flushes it");
    node_answer = -EIO;
    check(sync_entry(&e, vfs_fdatasync) == -EIO && node_syncs == 2,
          "and an fdatasync, which answers a flush that failed");
}

/**
 * Set up the dumping process and the process that shares its table, and run the
 * rows; 0 when every check passed, 1 otherwise.
 */
int main(int argc, char **argv)
{
    if (argc == 2 && __builtin_strcmp(argv[1], "--sync-only") == 0) {
        write_synced_rows();
        node_synced();
        printf("corefile-hosttest: a write's sync and a disk node's fsync: %s\n",
               failures ? "fail" : "pass");
        return failures != 0;
    }
    self.pid = self.tgid = 3;
    self_held.map.words = FD_TABLE_LIMIT / 32;
    sharer_held.map.words = FD_TABLE_LIMIT / 32;
    self.fd_held = &self_held.map;
    sharer.fd_held = &sharer_held.map;
    self.tg = &group;
    self.fs = &dirs;
    self.state = PROC_RUNNING;
    self.rlim[RLIM_NOFILE].cur = FD_TABLE_LIMIT;
    group.leader = &self;
    group.live = 1;
    dirs.umask = 022;
    sharer.pid = sharer.tgid = 4;
    sharer.tg = &sharer_group;
    sharer.fs = &dirs;
    sharer.state = PROC_READY;
    sharer.rlim[RLIM_NOFILE].cur = FD_TABLE_LIMIT;
    sharer_group.leader = &sharer;
    sharer_group.live = 1;
    self.next = &sharer;
    mount.type = &model_type;
    sharer_finds_no_descriptor();
    trailing_zero_limit();
    core_cut_rows();
    core_refused_rows();
    core_short_rows();
    core_synced_rows();
    refault_rows();
    append_vector_row();
    write_synced_rows();
    node_synced();
    if (!failures) {
        printf("corefile-hosttest: result: pass: the core file's descriptor, its trailing "
               "zero under the limit, its waits for memory, its short writes, its sync on a mount "
               "with sync, a write's refault under the file's write lock, the "
               "sync that ends a write, and a disk node's fsync\n");
    }
    return failures != 0;
}
