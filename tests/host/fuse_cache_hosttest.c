/**
 * fuse_cache_hosttest.c: what the kernel keeps over a FUSE daemon, the nodes
 * and names of rach2/sys/fs/fuse/inode.c and the pages of cache.c and
 * writeback.c, while the daemon's answers and other threads change it.
 *
 * host-deps: rach2/sys/fs/fuse/inode.c rach2/sys/fs/fuse/cache.c
 * host-deps: rach2/sys/fs/fuse/writeback.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/rcu_none.c tests/host/compat/kirq_none.c
 *
 * The daemon is a model behind `fuse_call`, `fuse_submit` and `fuse_finish`:
 * one file's bytes, and the entry the next LOOKUP answers with. A READ's
 * answer is taken when it is submitted, and what another thread does while the
 * request is out runs at its finish, before the answer is used, so that each
 * race is certain. A node is freed the moment its last hold goes, where the
 * address sanitizer sees any later use of it.
 *
 * A directory held by nothing but a name kept in it outlives neither its
 * removal nor an invalidation of that name.
 */
#include "fs/fuse/fusefs.h"
#include "lib/kerrno.h"
#include "lib/kstring.h"
#include "mm/kheap.h"
#include "mm/pressure.h"
#include "proc/percpu.h"

extern int dprintf(int fd, const char *format, ...);
extern int posix_memalign(void **p, unsigned long align, unsigned long size);
extern void free(void *p);

#define CHECK(c, detail)                                           \
    do {                                                           \
        if (!(c)) {                                                \
            dprintf(2, "fuse-cache-hosttest: fail: %s\n", detail); \
            failures++;                                            \
        }                                                          \
    } while (0)

#define SECOND 1000000000ll

/* The identities of the daemon's nodes. */
#define DIR_ID  2u
#define FILE_ID 3u

struct percpu cpu_table[NR_CPUS];
unsigned int host_cpu;

static int failures;
static int64_t now = SECOND;

/* The daemon: its file, the entry of the next LOOKUP, and the READs it has
 * answered. */
static char served[4 * FUSE_PAGE];
static uint64_t served_size;
static struct fuse_entry_out entry;
static int reads;

/* The shrinker of the pages, `fuse_cache_register`'s. */
static struct mem_shrinker *shrinker;

/* What another thread does while the next READ is out, or NULL. */
static void (*meanwhile)(void);

static struct fuse_fs fs;
static struct vfs_mount mnt;
static struct fuse_node *root;

/* A READ on its way: the answer as the daemon had it when it was asked. */
struct fuse_request {
    uint32_t len;
    char bytes[4 * FUSE_PAGE];
};

/* ---- The connection ---- */

/** The lock of one thread: nothing to take. */
void fuse_conn_enter(struct fuse_conn *fc)
{
    (void)fc;
}

/** Nothing to give back. */
void fuse_conn_leave(struct fuse_conn *fc)
{
    (void)fc;
}

/** Always free. */
int fuse_conn_enter_now(struct fuse_conn *fc)
{
    (void)fc;
    return 1;
}

/** Never held. */
int fuse_conn_pause(struct fuse_conn *fc)
{
    (void)fc;
    return 0;
}

/** Nothing to take again. */
void fuse_conn_resume(struct fuse_conn *fc, int depth)
{
    (void)fc;
    (void)depth;
}

/** The first user namespace. */
struct userns *fuse_conn_userns(const struct fuse_conn *fc)
{
    (void)fc;
    return NULL;
}

/** The minor version of Linux 6.18. */
uint32_t fuse_conn_minor(const struct fuse_conn *fc)
{
    (void)fc;
    return 45;
}

/** Four pages. */
uint32_t fuse_conn_max_write(const struct fuse_conn *fc)
{
    (void)fc;
    return 4 * FUSE_PAGE;
}

/** Four pages. */
uint32_t fuse_conn_max_io(const struct fuse_conn *fc)
{
    (void)fc;
    return 4 * FUSE_PAGE;
}

/** No readahead, so that each READ is one a row asked for. */
uint32_t fuse_conn_readahead(const struct fuse_conn *fc)
{
    (void)fc;
    return 0;
}

/** The writeback cache, and lookups side by side. */
uint32_t fuse_conn_flags(const struct fuse_conn *fc, int second)
{
    (void)fc;
    return second ? 0 : FUSE_WRITEBACK_CACHE | FUSE_PARALLEL_DIROPS;
}

/** INIT has ended. */
int fuse_conn_ready(struct fuse_conn *fc)
{
    (void)fc;
    return 0;
}

/** No row waits: a wait would never end in one thread. */
int fuse_conn_wait(struct fuse_conn *fc, struct wait_queue *wq, int (*cond)(void *argument),
                   void *argument, enum fuse_wait how, const char *name)
{
    (void)fc;
    (void)wq;
    (void)how;
    (void)name;
    CHECK(cond(argument), "a wait in one thread");
    return -EINTR;
}

/** The daemon's attributes of its file, or of a directory. */
static void served_attr(uint64_t id, struct fuse_attr *attr)
{
    k_memset(attr, 0, sizeof(*attr));
    attr->ino = id;
    attr->nlink = 1;
    attr->mode = id == FILE_ID ? FUSE_MODE_REG | 0644u : FUSE_MODE_DIR | 0755u;
    attr->size = id == FILE_ID ? served_size : 0;
}

/** Set the size of the daemon's file; what it gains reads as zeros. */
static void served_cut(uint64_t size)
{
    if (size < sizeof(served)) {
        k_memset(served + size, 0, sizeof(served) - (size_t)size);
    }
    served_size = size;
}

/** The daemon's answer to one request: the bytes put in `args->out`. */
int fuse_call(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args)
{
    const struct fuse_setattr_in *set = args->in;
    const struct fuse_io_in *io = args->in;
    struct fuse_attr_out attr;
    uint32_t taken[2] = {0, 0};

    (void)fc;
    switch (op) {
    case FUSE_LOOKUP:
        k_memcpy(args->out, &entry, sizeof(entry));
        return sizeof(entry);
    case FUSE_SETATTR:
        if (set->valid & FUSE_ATTR_SIZE) {
            served_cut(set->size);
        }
        /* fall through */
    case FUSE_GETATTR:
        k_memset(&attr, 0, sizeof(attr));
        served_attr(node, &attr.attr);
        k_memcpy(args->out, &attr, sizeof(attr));
        return sizeof(attr);
    case FUSE_WRITE:
        if (io->offset + args->data_len > sizeof(served)) {
            return -EFBIG;
        }
        if (args->fill) {
            args->fill(args->fill_argument, served + io->offset);
        } else {
            k_memcpy(served + io->offset, args->data, args->data_len);
        }
        if (io->offset + args->data_len > served_size) {
            served_size = io->offset + args->data_len;
        }
        taken[0] = args->data_len;
        k_memcpy(args->out, taken, sizeof(taken));
        return sizeof(taken);
    default:
        return 0;
    }
}

/** Queue a READ, whose answer is the file as it is now. */
int fuse_submit(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                struct fuse_request **request)
{
    const struct fuse_io_in *in = args->in;
    struct fuse_request *r = kzalloc(sizeof(*r));

    (void)fc;
    CHECK(op == FUSE_READ && node == FILE_ID, "a request other than a READ of the file");
    if (!r) {
        return -ENOMEM;
    }
    if (in->offset < served_size) {
        r->len =
            served_size - in->offset < in->size ? (uint32_t)(served_size - in->offset) : in->size;
        k_memcpy(r->bytes, served + in->offset, r->len);
    }
    reads++;
    *request = r;
    return 0;
}

/** Let another thread in, then give the answer of the READ `request`. */
int fuse_finish(struct fuse_conn *fc, struct fuse_request *request, const struct fuse_args *args)
{
    void (*other)(void) = meanwhile;
    int len = (int)request->len;

    (void)fc;
    meanwhile = NULL;
    if (other) {
        other();
    }
    if (args) {
        k_memcpy(args->out, request->bytes, request->len);
    }
    kfree(request);
    return len;
}

/** The daemon keeps no count of its nodes. */
int fuse_forget(struct fuse_conn *fc, uint64_t node, uint64_t count)
{
    (void)fc;
    (void)node;
    (void)count;
    return 0;
}

/** No row asks for the daemon's own pages. */
int fuse_send_as(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                 uint64_t unique)
{
    (void)fc;
    (void)op;
    (void)node;
    (void)args;
    (void)unique;
    return 0;
}

/* ---- The other files of the file system ---- */

/** Everyone may. */
int fuse_permission(struct fuse_fs *of)
{
    (void)of;
    return 0;
}

/** The flags as they are. */
uint32_t fuse_handle_flags(int flags)
{
    return (uint32_t)flags;
}

/** No row makes a file by CREATE. */
int fuse_made_keep(struct fuse_node *n, int flags, const struct fuse_open_out *out)
{
    (void)n;
    (void)flags;
    (void)out;
    return 0;
}

/** The same. */
void fuse_made_drop(struct fuse_node *n)
{
    (void)n;
}

/** The same. */
void fuse_release_unheld(struct fuse_fs *of, uint64_t id, uint64_t fh, uint32_t flags)
{
    (void)of;
    (void)id;
    (void)fh;
    (void)flags;
}

/** A write past the pages, which a row reaches only without memory. */
int32_t fuse_write_through(struct fuse_file *f, const void *buf, uint32_t count, uint64_t offset)
{
    (void)f;
    (void)buf;
    (void)offset;
    CHECK(0, "a write past the pages");
    return (int32_t)count;
}

/* ---- The kernel ---- */

/** A frame is a page of the host, filled as a real one is with what its last
 * user left. */
uintptr_t alloc_frame(void)
{
    void *p = NULL;

    if (posix_memalign(&p, FUSE_PAGE, FUSE_PAGE) != 0) {
        return 0;
    }
    k_memset(p, 0xa5, FUSE_PAGE);
    return (uintptr_t)p;
}

/** Give the frame back; no row holds one twice. */
void free_frame(uintptr_t phys)
{
    free((void *)phys);
}

/** No row reads into user memory. */
void frame_ref(uintptr_t phys)
{
    (void)phys;
}

/** A machine of 256 MiB. */
uint32_t frame_total_count(void)
{
    return 65536;
}

/** A frame is mapped where it is. */
void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    *flags = 0;
    return (void *)phys;
}

/** Nothing to unmap. */
void kunmap_cpu(void *va, uint32_t flags)
{
    (void)va;
    (void)flags;
}

/** Keep the shrinker of the pages, for a row to reclaim them. */
void mem_shrinker_register(struct mem_shrinker *s)
{
    shrinker = s;
}

/** Every buffer is the kernel's. */
int user_span_ok(uintptr_t addr, uint32_t len)
{
    (void)addr;
    (void)len;
    return 0;
}

/** Not reached, since no buffer is a user's. */
size_t copy_from_user_left(void *dst, const void __user *src, size_t n)
{
    (void)dst;
    (void)src;
    return n;
}

/** The same. */
size_t copy_to_user_left(void __user *dst, const void *src, size_t n)
{
    (void)dst;
    (void)src;
    return n;
}

/** The clock of the rows. */
int64_t rtc_monotonic_ns(void)
{
    return now;
}

/** The same clock as the time of day. */
void rtc_realtime(int64_t *sec, int64_t *nsec)
{
    *sec = now / SECOND;
    *nsec = now % SECOND;
}

/** No write-back fails here. */
void vfs_ino_err_set(struct vfs_mount *on, uint64_t ino, int err)
{
    (void)on;
    (void)ino;
    (void)err;
    CHECK(0, "a write-back that failed");
}

/** Nobody waits. */
void wq_wake_all(wait_queue_t *q)
{
    (void)q;
}

/** The first user namespace's numbers are the kernel's. */
uint32_t ns_uid_from_kernel(const struct userns *ns, uint32_t id)
{
    (void)ns;
    return id;
}

/** The same. */
uint32_t ns_gid_from_kernel(const struct userns *ns, uint32_t id)
{
    (void)ns;
    return id;
}

/** The same. */
int64_t ns_uid_to_kernel(const struct userns *ns, uint32_t id)
{
    (void)ns;
    return id;
}

/** The same. */
int64_t ns_gid_to_kernel(const struct userns *ns, uint32_t id)
{
    (void)ns;
    return id;
}

/* ---- The rows ---- */

/** Look `name` up in `dir`, which the daemon answers with the node `id` for
 * `seconds`, 0 for a name that is absent: the node, held, or NULL. */
static struct fuse_node *look_up(struct fuse_node *dir, const char *name, uint64_t id,
                                 uint32_t seconds)
{
    void *node = NULL;
    int rc;

    k_memset(&entry, 0, sizeof(entry));
    entry.nodeid = id;
    entry.entry_valid = seconds;
    if (id) {
        served_attr(id, &entry.attr);
    }
    rc = fuse_lookup(&mnt, dir, name, &node);
    CHECK(rc == (id ? 0 : -ENOENT), "a lookup's answer");
    return rc == 0 ? node : NULL;
}

/** Make the directory `name` whose one hold is that of a name kept in it as
 * absent for `seconds`. */
static void lone_directory(const char *name, uint32_t seconds)
{
    struct fuse_node *d = look_up(root, name, DIR_ID, 0);

    (void)look_up(d, "gone", 0, seconds);
    fuse_put(&mnt, d);
    CHECK(fuse_node_find(&fs, DIR_ID) == d && d->refs == 1, "a directory its kept name holds");
}

/** A directory held only by a name kept in it is removed: the removal uses it
 * after that name has gone, and gives its parent's hold back once. */
static void removed_directory(void)
{
    unsigned int before = root->refs;

    lone_directory("d", 60);
    CHECK(fuse_rmdir(&mnt, root, "d") == 0, "rmdir");
    CHECK(!fuse_node_find(&fs, DIR_ID), "the removed directory has gone");
    CHECK(root->refs == before, "the removed directory's hold of its parent, once");
}

/** The daemon invalidates a name whose time has passed and which alone holds
 * its directory, for INVAL_ENTRY and for DELETE. */
static void invalidated_name(void)
{
    unsigned int before = root->refs;
    struct {
        struct fuse_notify_inval_entry_out out;
        char name[8];
    } inval;
    struct {
        struct fuse_notify_delete_out out;
        char name[8];
    } gone;

    k_memset(&inval, 0, sizeof(inval));
    inval.out.parent = DIR_ID;
    inval.out.namelen = 4;
    k_strncpy((char *)(&inval.out + 1), "gone", sizeof(inval.name));
    lone_directory("d", 1);
    now += 2 * SECOND;
    CHECK(fuse_notify(&fs, FUSE_NOTIFY_INVAL_ENTRY, &inval, sizeof(inval)) == 0, "INVAL_ENTRY");
    CHECK(!fuse_node_find(&fs, DIR_ID), "the directory of an invalidated name has gone");

    k_memset(&gone, 0, sizeof(gone));
    gone.out.parent = DIR_ID;
    gone.out.namelen = 4;
    k_strncpy((char *)(&gone.out + 1), "gone", sizeof(gone.name));
    lone_directory("d", 1);
    now += 2 * SECOND;
    CHECK(fuse_notify(&fs, FUSE_NOTIFY_DELETE, &gone, sizeof(gone)) == 0, "DELETE");
    CHECK(!fuse_node_find(&fs, DIR_ID), "the directory of a deleted name has gone");
    CHECK(root->refs == before, "each directory's hold of its parent, once");
}

/** Run every row on one mount, and check at the end that nothing is left. */
int main(void)
{
    fs.conn = (struct fuse_conn *)&fs; /* never looked into */
    fs.max_read = 4 * FUSE_PAGE;
    fs.mnt = &mnt;
    root = fuse_root(&fs);
    fuse_cache_register();
    mnt.root = root;
    mnt.priv = &fs;

    removed_directory();
    invalidated_name();

    fuse_put(&mnt, root);
    CHECK(!fuse_node_find(&fs, FUSE_ROOT), "the root has gone");
    if (!failures) {
        dprintf(1, "fuse-cache-hosttest: ok\n");
    }
    return failures != 0;
}
