/**
 * fuse_cache_hosttest.c: what the kernel keeps over a FUSE daemon, the nodes
 * and names of rach2/sys/fs/fuse/inode.c, the pages of cache.c and writeback.c
 * and the unmount of mount.c, while the daemon's answers and other threads
 * change it.
 *
 * host-deps: rach2/sys/fs/fuse/inode.c rach2/sys/fs/fuse/cache.c
 * host-deps: rach2/sys/fs/fuse/writeback.c rach2/sys/fs/fuse/mount.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/rcu_none.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/inotify_count.c
 *
 * The daemon is a model behind `fuse_call`, `fuse_submit` and `fuse_finish`:
 * one file's bytes, and the entry the next LOOKUP answers with. A READ's
 * answer is taken when it is submitted, and what another thread does while the
 * request is out runs at its finish, before the answer is used, so that each
 * race is certain. A node is freed the moment its last hold goes, where the
 * address sanitizer sees any later use of it.
 *
 * A directory held by nothing but a name kept in it outlives neither its
 * removal nor an invalidation of that name. One that is removed while it is
 * held keeps the directory it was in for its "..", which no answer of the
 * daemon can then put below it, and is empty and takes no name, with nothing
 * asked. The walks are told of a directory that has another parent, by a
 * rename, an exchange or a LOOKUP that finds it where the daemon has moved it,
 * one answered before the rename has returned too. A write of part of a page
 * that is not kept takes the page's other bytes from a READ, and reads again
 * when the page has changed meanwhile: cut by a truncation, written and sent by
 * another writer, or invalidated by the daemon. A change of another page costs
 * no second READ. A write-back the daemon refuses is told once by the fsync of
 * each open handle, whatever inode number the daemon gives meanwhile, by that
 * of the next open when none has told it, also once nothing else holds the
 * file, and by the close. A file with no name left is not kept for that: one
 * removed while it was open, by the last of its names, by the daemon or never
 * named. Nor does one whose identity the daemon gives to another file keep that
 * file out, or one whose RELEASE is still out at the unmount stay behind. When
 * the daemon does so with a file or a directory still in use, the entry has a
 * node of its own, and each use of the old one is EIO and asks the daemon
 * nothing. A LOOKUP that the last close of its file overtakes leaves the file
 * no older size, nor one that another LOOKUP overtakes too any older
 * attributes, and no GETATTR that the daemon took before a chmod or a link
 * brings back those of before, nor does one answered while the chmod or the
 * link is out, whatever else is counted meanwhile. No signal ends the GETATTR
 * of an open that has just made its file, by CREATE or by MKNOD. A read past
 * the last page that an index names keeps none of those bytes as pages of the
 * file's start.
 */
#include "fs/fuse/control.h"
#include "fs/fuse/device.h"
#include "fs/fuse/fusefs.h"
#include "fs/vfs_tree.h"
#include "lib/kerrno.h"
#include "lib/kstring.h"
#include "mm/kheap.h"
#include "mm/pressure.h"
#include "proc/ns.h"
#include "proc/percpu.h"
#include "proc/process.h"

extern int dprintf(int fd, const char *format, ...);
extern int posix_memalign(void **p, unsigned long align, unsigned long size);
extern void free(void *p);
extern long kheap_host_blocks;  /* the blocks of the heap in use */
extern long kheap_host_fail_in; /* the request that fails, counted down */
extern int host_watched;        /* the counts of compat/inotify_count.c */
extern unsigned int host_watch_ends;
extern uint64_t host_watch_ended;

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
#define TWO_ID  4u
#define SUB_ID  5u

struct percpu cpu_table[NR_CPUS];
unsigned int host_cpu;

static int failures;
static int64_t now = SECOND;

/* The daemon: its file, the entry of the next LOOKUP, and the READs and the
 * renames it has answered. */
static char served[4 * FUSE_PAGE];
static uint64_t served_size;
static uint64_t served_from; /* where in the file `served` begins, a hole before it */
static struct fuse_entry_out entry;
static int reads, renames;

/* What the daemon answers a WRITE with in place of taking it, or 0; the inode
 * number it gives its file; and the failures recorded for syncfs. */
static int refusal;
static uint64_t file_ino = FILE_ID;
static int sb_errors;

/* The links it counts of its file, the file's mode, and the generation it gives
 * a node. */
static uint32_t links = 1, mode = 0644;
static uint64_t generation;

/* The references to the file's identity that FORGET gave back, and the requests
 * for it that `fuse_call` has answered. */
static uint64_t forgotten;
static int asked;

/* What the daemon answers an UNLINK with, 0 or an error. */
static int no_removal;

/* The attributes of the file that a GETATTR just before the last SETATTR or
 * LINK got, and the count of changes when it was sent. */
static struct fuse_attr early;
static uint64_t early_version;

/* Whether a signal ends the wait for the next SETATTR, which the daemon carries
 * out, and those for a GETATTR; and whether the daemon has no CREATE. */
static int set_cut, signalled, no_create;

/* The shrinker of the pages, `fuse_cache_register`'s. */
static struct mem_shrinker *shrinker;

/* What another thread does while the next READ or WRITE is out, or once the
 * daemon has carried out the next rename, SETATTR or LINK and before that has
 * returned, or NULL. */
static void (*meanwhile)(void);

/* What another thread does once the daemon has answered the next LOOKUP, and
 * before the answer is used, or NULL. */
static void (*overtaking)(void);

/* The node of a RELEASE that the daemon has yet to answer, held, or NULL. */
static struct fuse_node *releasing;

static struct fuse_fs fs;
static struct vfs_mount mnt;
static struct fuse_node *root, *file;
static struct fuse_file writer;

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
    attr->ino = id == FILE_ID ? file_ino : id;
    attr->nlink = id == FILE_ID ? links : 1;
    attr->mode = id == FILE_ID ? FUSE_MODE_REG | mode : FUSE_MODE_DIR | 0755u;
    attr->size = id == FILE_ID ? served_from + served_size : 0;
}

/** Set the size of the daemon's file; what it gains reads as zeros. */
static void served_cut(uint64_t size)
{
    if (size < sizeof(served)) {
        k_memset(served + size, 0, sizeof(served) - (size_t)size);
    }
    served_size = size;
}

/** Let the other thread of the row in, once. */
static void let_in(void)
{
    void (*other)(void) = meanwhile;

    meanwhile = NULL;
    if (other) {
        other();
    }
}

/** Answer another thread's GETATTR of the file, before what comes next. */
static void ask_early(void)
{
    served_attr(FILE_ID, &early);
    early_version = fs.attr_version;
}

/** Use the answer of that GETATTR, good for a minute, only now. */
static void use_early(void)
{
    CHECK(fuse_attr_take(file, &early, 60, 0, early_version, NULL) == 0, "a GETATTR's answer");
}

/* The requests that made a file. */
static int creations;

/** The daemon's answer to one request: the bytes put in `args->out`. */
int fuse_call(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args)
{
    const struct fuse_setattr_in *set = args->in;
    const struct fuse_io_in *io = args->in;
    void (*other)(void) = overtaking;
    struct fuse_attr_out attr;
    uint32_t taken[2] = {0, 0};

    (void)fc;
    asked += node == FILE_ID;
    switch (op) {
    case FUSE_LOOKUP:
        k_memcpy(args->out, &entry, sizeof(entry));
        overtaking = NULL;
        if (other) {
            other();
        }
        return sizeof(entry);
    case FUSE_LINK:
        ask_early();
        links++;
        served_attr(FILE_ID, &entry.attr);
        k_memcpy(args->out, &entry, sizeof(entry));
        let_in();
        return sizeof(entry);
    case FUSE_MKNOD:
        creations++;
        k_memcpy(args->out, &entry, sizeof(entry));
        return sizeof(entry);
    case FUSE_CREATE:
        if (no_create) {
            return -ENOSYS;
        }
        /* fall through */
    case FUSE_TMPFILE:
        creations++;
        k_memset(args->out, 0, args->max);
        k_memcpy(args->out, &entry, sizeof(entry));
        return (int)args->max;
    case FUSE_SETATTR:
        ask_early();
        if (set->valid & FUSE_ATTR_SIZE) {
            served_cut(set->size);
        }
        if (set->valid & FUSE_ATTR_MODE) {
            mode = set->mode & 07777u;
        }
        if (set_cut) {
            set_cut = 0;
            use_early();
            return -EINTR;
        }
        /* fall through */
    case FUSE_GETATTR:
        if (op == FUSE_GETATTR && signalled && args->wait == FUSE_WAIT_SIGNAL) {
            return -EINTR;
        }
        k_memset(&attr, 0, sizeof(attr));
        served_attr(node, &attr.attr);
        k_memcpy(args->out, &attr, sizeof(attr));
        if (op == FUSE_SETATTR) {
            let_in();
        }
        return sizeof(attr);
    case FUSE_WRITE:
        if (refusal) {
            return refusal;
        }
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
        let_in();
        return sizeof(taken);
    case FUSE_UNLINK:
        let_in();
        return no_removal;
    case FUSE_RENAME:
    case FUSE_RENAME2:
        renames++;
        let_in();
        return 0;
    default:
        return 0;
    }
}

/** Queue a READ, whose answer is the file as it is now, or the DESTROY of an
 * unmount. */
int fuse_submit(struct fuse_conn *fc, uint32_t op, uint64_t node, const struct fuse_args *args,
                struct fuse_request **request)
{
    const struct fuse_io_in *in = args->in;
    struct fuse_request *r = kzalloc(sizeof(*r));
    uint64_t at = in ? in->offset - served_from : 0;

    (void)fc;
    if (op == FUSE_DESTROY) {
        CHECK(args->ahead != NULL, "a DESTROY whose memory came with the mount");
        kfree(r);
        *request = args->ahead;
        return 0;
    }
    CHECK(op == FUSE_READ && node == FILE_ID, "a request other than a READ of the file");
    if (!r) {
        return -ENOMEM;
    }
    if (at < served_size) {
        r->len = served_size - at < in->size ? (uint32_t)(served_size - at) : in->size;
        k_memcpy(r->bytes, served + at, r->len);
    }
    reads++;
    *request = r;
    return 0;
}

/** Let another thread in, then give the answer of the READ `request`. */
int fuse_finish(struct fuse_conn *fc, struct fuse_request *request, const struct fuse_args *args)
{
    int len = (int)request->len;

    (void)fc;
    let_in();
    if (args) {
        k_memcpy(args->out, request->bytes, request->len);
    }
    kfree(request);
    return len;
}

/** The daemon counts what comes back of its file, by a record that every node
 * has had since it began. */
void fuse_forget(struct fuse_conn *fc, struct fuse_forget *f, uint64_t node, uint64_t count)
{
    (void)fc;
    CHECK(f != NULL, "a FORGET whose memory came with the node");
    kfree(f);
    forgotten += node == FILE_ID ? count : 0;
}

/** A request had before it is sent. */
struct fuse_request *fuse_request_ahead(uint32_t len)
{
    (void)len;
    return kzalloc(sizeof(struct fuse_request));
}

/** One that was not sent. */
void fuse_request_drop(struct fuse_request *r)
{
    kfree(r);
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

/** INIT is sent. */
int fuse_conn_start(struct fuse_conn *fc)
{
    (void)fc;
    return 0;
}

/** The connection's end ends the RELEASE still out, and with it the hold of its
 * node. */
void fuse_conn_abort(struct fuse_conn *fc)
{
    (void)fc;
    fuse_put(NULL, releasing);
    releasing = NULL;
}

/** Not counted. */
void fuse_conn_get(struct fuse_conn *fc)
{
    (void)fc;
}

/** The same. */
void fuse_conn_put(struct fuse_conn *fc)
{
    (void)fc;
}

/** The rows give the notifications themselves. */
void fuse_conn_set_notify(struct fuse_conn *fc, fuse_notify_fn fn, void *argument)
{
    (void)fc;
    (void)fn;
    (void)argument;
}

/* ---- The other files of the file system ---- */

/** No row opens the device. */
struct fuse_conn *fuse_device_conn(int fd)
{
    (void)fd;
    return NULL;
}

/** No connection is shown. */
int fuse_control_add(struct vfs_mount *of, struct fuse_fs *with)
{
    (void)of;
    (void)with;
    return 0;
}

/** The same. */
void fuse_control_remove(struct fuse_ctl *ctl)
{
    (void)ctl;
}

/** The rows call the bodies of the operations. */
void fuse_ops_fill(struct vfs_ops *ops)
{
    (void)ops;
}

/** No row asks. */
int fuse_may_access(struct vfs_mount *of, void *node, int want, int use_real)
{
    (void)of;
    (void)node;
    (void)want;
    (void)use_real;
    return 0;
}

/** The flags as they are. */
uint32_t fuse_handle_flags(int flags)
{
    return (uint32_t)flags;
}

/** Keep the handle `f` for the open of the thread that makes the file, if a row
 * has one run. */
void fuse_made_keep(struct fuse_node *n, struct fuse_file *f, int flags,
                    const struct fuse_open_out *out)
{
    (void)flags;
    (void)out;
    if (current_proc) {
        n->made = f;
        n->made_by = current_proc->serial;
    } else {
        kfree(f);
    }
}

/** Let the handle go. */
void fuse_made_drop(struct fuse_node *n)
{
    kfree(n->made);
    n->made = NULL;
}

/** No handle is released so. */
void fuse_release_unheld(struct fuse_fs *of, uint64_t id, struct fuse_file *f)
{
    (void)of;
    (void)id;
    kfree(f);
}

/** A handle, whose release no row sends. */
struct fuse_file *fuse_file_new(int release)
{
    (void)release;
    return kzalloc(sizeof(struct fuse_file));
}

/** Its end. */
void fuse_file_free(struct fuse_file *f)
{
    kfree(f);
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

/** Count a failure recorded for syncfs. */
void vfs_sb_err_set(struct vfs_mount *on, int rc)
{
    CHECK(on == &mnt && rc == refusal, "the write-back's failure on its mount");
    sb_errors++;
}

/* The directories the mount told the walks of. */
static unsigned int dir_moves;

/** Count a directory that has another parent now. */
void vfs_seq_dir_moved(void)
{
    dir_moves++;
}

/** Nobody waits. */
void wq_wake_all(wait_queue_t *q)
{
    (void)q;
}

/** The same. */
void wait_queue_init(wait_queue_t *q)
{
    (void)q;
}

/** Nobody mounts by name. */
int vfs_register_type(const struct vfs_type *type)
{
    (void)type;
    return 0;
}

/** Nor with a subtype. */
const char *vfs_text_copy(const char *text)
{
    (void)text;
    return NULL;
}

/** The same. */
void vfs_text_free(const char *text)
{
    (void)text;
}

/** No process calls. */
int proc_is_kthread(const process_t *p)
{
    (void)p;
    return 0;
}

/** The same. */
struct userns *proc_userns(const process_t *p)
{
    (void)p;
    return NULL;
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

/** Whether the `len` bytes at `p` are all `c`. */
static int all(const char *p, char c, uint32_t len)
{
    while (len && *p == c) {
        p++;
        len--;
    }
    return len == 0;
}

/** Have the daemon answer the next LOOKUPs with the node `id`, or with none for
 * 0, for `seconds`. */
static void serve_entry(uint64_t id, uint32_t seconds)
{
    k_memset(&entry, 0, sizeof(entry));
    entry.nodeid = id;
    entry.generation = generation;
    entry.entry_valid = seconds;
    if (id) {
        served_attr(id, &entry.attr);
    }
}

/** Look `name` up in `dir`, which the daemon answers with the node `id` for
 * `seconds`, 0 for a name that is absent: the node, held, or NULL. */
static struct fuse_node *look_up(struct fuse_node *dir, const char *name, uint64_t id,
                                 uint32_t seconds)
{
    void *node = NULL;
    int rc;

    serve_entry(id, seconds);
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

/** Whether the `..` of `d` is `parent`. */
static int parent_is(struct fuse_node *d, struct fuse_node *parent)
{
    void *up = NULL;
    int rc = fuse_lookup(&mnt, d, "..", &up);

    if (rc == 0) {
        fuse_put(&mnt, up);
    }
    return rc == 0 && up == parent;
}

/** A directory moves from the root to another and back, by a rename, by an
 * exchange with a directory this side knows while it does not know the one that
 * takes its place, and by the daemon itself: the walks are told each time, and
 * not of a rename or a LOOKUP that leaves the parent. One renamed to its own
 * name, or to the same in another case, keeps its place. */
static void moved_directory(void)
{
    unsigned int before = root->refs;
    struct fuse_node *to = look_up(root, "to", TWO_ID, 0);
    struct fuse_node *sub = look_up(root, "sub", SUB_ID, 0);

    dir_moves = 0;
    fuse_put(&mnt, look_up(root, "sub", SUB_ID, 0));
    CHECK(fuse_rename(&mnt, root, "sub", root, "new") == 0, "a rename in one directory");
    CHECK(dir_moves == 0 && parent_is(sub, root), "a directory that stays");
    renames = 0;
    CHECK(fuse_rename(&mnt, root, "new", root, "new") == 0, "a rename to the same name");
    CHECK(dir_moves == 0 && parent_is(sub, root), "a directory renamed to its own name");
    CHECK(renames == 0, "the daemon hears nothing of that");
    serve_entry(0, 0);
    CHECK(fuse_rename(&mnt, root, "none", root, "none") == -ENOENT && renames == 0,
          "a name that is not there renamed to itself");
    fuse_put(&mnt, look_up(root, "NEW", SUB_ID, 0));
    CHECK(fuse_rename(&mnt, root, "new", root, "NEW") == 0, "a rename of the case alone");
    CHECK(dir_moves == 0 && parent_is(sub, root), "a directory the daemon knows by both names");
    fuse_put(&mnt, look_up(root, "new", SUB_ID, 0));
    CHECK(fuse_rename(&mnt, root, "new", to, "sub") == 0, "a rename to another directory");
    CHECK(dir_moves == 1 && parent_is(sub, to), "a directory a rename moves");
    serve_entry(DIR_ID, 0);
    CHECK(fuse_rename_flags(&mnt, root, "unknown", to, "sub", VFS_RENAME_EXCHANGE) == 0,
          "an exchange");
    CHECK(dir_moves == 2 && parent_is(sub, root), "a directory an exchange moves");
    fuse_put(&mnt, look_up(to, "sub", SUB_ID, 0));
    CHECK(dir_moves == 3 && parent_is(sub, to), "a directory the daemon has moved");
    fuse_put(&mnt, sub);
    fuse_put(&mnt, to);
    CHECK(root->refs == before, "each hold of a parent, once");
}

/** A directory removed while it is held keeps its `..`, which it holds, and a
 * lookup, a creation, a removal and a rename in it are ENOENT, though the
 * daemon would answer each. That `..` is found below a directory that was in
 * the removed one by no LOOKUP. */
static void removed_and_held(void)
{
    unsigned int before = root->refs, made = creations;
    struct fuse_node *to = look_up(root, "to", TWO_ID, 0);
    struct fuse_node *sub = look_up(to, "sub", SUB_ID, 0);
    struct fuse_node *in = look_up(sub, "in", DIR_ID, 0);
    void *found = NULL;

    CHECK(!fuse_dir_removed(sub) && fuse_rmdir(&mnt, to, "sub") == 0, "a removal of a held one");
    CHECK(fuse_dir_removed(sub) && parent_is(sub, to), "a removed directory's parent");
    serve_entry(DIR_ID, 0);
    CHECK(fuse_lookup(&mnt, sub, "in", &found) == -ENOENT, "a lookup in a removed directory");
    CHECK(fuse_mkdir(&mnt, sub, "x", 0755) == -ENOENT && creations == made,
          "a directory made in a removed one");
    CHECK(fuse_rmdir(&mnt, sub, "in") == -ENOENT, "a removal in a removed directory");
    renames = 0;
    CHECK(fuse_rename(&mnt, sub, "in", root, "out") == -ENOENT &&
              fuse_rename(&mnt, root, "to", sub, "to") == -ENOENT && renames == 0,
          "a rename from and to a removed directory");
    serve_entry(TWO_ID, 0);
    CHECK(fuse_lookup(&mnt, in, "up", &found) == -EIO, "a directory below itself");
    fuse_put(&mnt, in);
    fuse_put(&mnt, to);
    CHECK(fuse_node_find(&fs, TWO_ID) == to, "the parent a removed directory holds");
    fuse_put(&mnt, sub);
    CHECK(!fuse_node_find(&fs, TWO_ID) && root->refs == before, "and gives back once");
}

/* The directory a rename of `met_directory` moves "sub" to, and the one it
 * moves it from. */
static struct fuse_node *met_to, *met_from;

/** Another thread finds the renamed directory at its new place. */
static void meet_moved(void)
{
    fuse_put(&mnt, look_up(met_to, "sub", SUB_ID, 0));
}

/** Another thread finds both directories of an exchange at their new places. */
static void meet_both(void)
{
    fuse_put(&mnt, look_up(met_from, "sub", DIR_ID, 0));
    meet_moved();
}

/** Rename "sub" of `from` to "sub" of `to`, with `flags`, while another thread
 * does `other` once the daemon has renamed it: the rename's answer. */
static int rename_met(struct fuse_node *from, struct fuse_node *to, uint32_t flags,
                      void (*other)(void))
{
    met_from = from;
    met_to = to;
    meanwhile = other;
    return fuse_rename_flags(&mnt, from, "sub", to, "sub", flags);
}

/** A LOOKUP answered after the daemon has renamed a directory, and before the
 * rename has returned, finds it at its new place: it stays there, two exchanged
 * ones keep each other's, and one that was replaced has the last it had for its
 * `..` alone. */
static void met_directory(void)
{
    unsigned int before = root->refs;
    struct fuse_node *to = look_up(root, "to", TWO_ID, 0);
    struct fuse_node *sub = look_up(root, "sub", SUB_ID, 0);
    struct fuse_node *other;

    CHECK(rename_met(root, to, 0, meet_moved) == 0 && sub->parent == to,
          "a renamed directory found before the rename returned");
    other = look_up(root, "sub", DIR_ID, 0);
    CHECK(rename_met(to, root, VFS_RENAME_EXCHANGE, meet_both) == 0 && sub->parent == root &&
              other->parent == to,
          "exchanged directories found before the exchange returned");
    CHECK(rename_met(root, to, 0, meet_moved) == 0 && sub->parent == to && !other->parent &&
              parent_is(other, to),
          "a directory replaced by one found before the rename returned");
    fuse_put(&mnt, other);
    fuse_put(&mnt, sub);
    fuse_put(&mnt, to);
    CHECK(root->refs == before, "each hold of a parent, once, after the renames met");
}

/** The daemon moves a directory by itself, and a LOOKUP finds it where it went:
 * the names kept for it in the old directory, whose time is not over, no longer
 * stand, the one it had before a rename there among them, and the daemon is
 * asked. */
static void left_name(void)
{
    struct fuse_node *to = look_up(root, "to", TWO_ID, 0);
    struct fuse_node *sub = look_up(root, "sub", SUB_ID, 60);

    fuse_put(&mnt, look_up(root, "new", SUB_ID, 60));
    fuse_put(&mnt, look_up(to, "sub", SUB_ID, 60));
    CHECK(!look_up(root, "new", 0, 0), "a name the daemon's directory has left");
    CHECK(!look_up(root, "sub", 0, 0), "the name it had there before that one");
    fuse_put(&mnt, sub);
    fuse_put(&mnt, to);
    fuse_names_drop(&fs);
}

/** Begin a row of a write: the daemon's file is `pages` pages of 'a', open
 * for writing here with none of them kept. */
static void begin(uint32_t pages)
{
    served_cut(0);
    k_memset(served, 'a', pages * FUSE_PAGE);
    served_size = pages * FUSE_PAGE;
    file = look_up(root, "f", FILE_ID, 0);
    k_memset(&writer, 0, sizeof(writer));
    writer.node = file;
    writer.flags = 2; /* O_RDWR */
    fuse_wb_open(&writer);
    reads = 0;
}

/** End the row: send what is dirty and let the file go. */
static void end(void)
{
    CHECK(!meanwhile, "a READ the other thread met");
    CHECK(fuse_writeback(file, &writer, 1) == 0, "the write-back");
    fuse_wb_release(&writer);
    fuse_put(&mnt, file);
    fuse_kept_drop(&fs);
    CHECK(!fuse_node_find(&fs, FILE_ID), "the file has gone");
}

/** Another thread cuts the file to nothing. */
static void cut_all(void)
{
    struct vfs_stat st;

    k_memset(&st, 0, sizeof(st));
    CHECK(fuse_set_attrs(file, NULL, VFS_SET_SIZE, &st) == 0, "the truncation");
}

/** Another thread cuts the file inside the page being read. */
static void cut_inside(void)
{
    struct vfs_stat st;

    k_memset(&st, 0, sizeof(st));
    st.size = 50;
    CHECK(fuse_set_attrs(file, NULL, VFS_SET_SIZE, &st) == 0, "the truncation");
}

/** Another writer fills the first page and sends it, and reclaim drops it. */
static void write_and_drop(void)
{
    static char page[FUSE_PAGE];

    k_memset(page, 'b', sizeof(page));
    CHECK(fuse_wb_write(&writer, page, sizeof(page), 0) == (int32_t)sizeof(page), "its write");
    CHECK(fuse_writeback(file, &writer, 0) == 0, "its write-back");
    CHECK(shrinker->shrink(shrinker, 1, 1) == 1, "the reclaim of its page");
}

/** The same of the second page. */
static void write_beside(void)
{
    static char page[FUSE_PAGE];

    k_memset(page, 'b', sizeof(page));
    CHECK(fuse_wb_write(&writer, page, sizeof(page), FUSE_PAGE) == (int32_t)sizeof(page),
          "a write beside");
}

/** The daemon's file changes by itself, and the daemon says so. */
static void invalidate(void)
{
    struct fuse_notify_inval_inode_out out;

    k_memset(served, 'c', FUSE_PAGE);
    k_memset(&out, 0, sizeof(out));
    out.ino = FILE_ID;
    CHECK(fuse_notify(&fs, FUSE_NOTIFY_INVAL_INODE, &out, sizeof(out)) == 0, "INVAL_INODE");
}

/* A write of "xyz" at byte 100 of the first page, and what it leaves. */
struct part {
    const char *detail;
    void (*other)(void); /* what runs beside the READ of the page */
    char low;            /* the bytes up to 50 after it */
    char high;           /* those from there to the write */
    char after;          /* those behind it */
    uint32_t size;       /* the file's */
    int asked;           /* the READs of the page */
};

static const struct part parts[] = {
    {"a write alone", NULL, 'a', 'a', 'a', 2 * FUSE_PAGE, 1},
    {"a write beside another page's", write_beside, 'a', 'a', 'a', 2 * FUSE_PAGE, 1},
    {"a write beside a truncation to nothing", cut_all, 0, 0, 0, 103, 1},
    {"a write beside a truncation in its page", cut_inside, 'a', 0, 0, 103, 2},
    {"two writers of one page", write_and_drop, 'b', 'b', 'b', 2 * FUSE_PAGE, 2},
    {"a write beside an invalidation", invalidate, 'c', 'c', 'c', 2 * FUSE_PAGE, 2},
};

/** Do the write `row`, and check the page's bytes here and, once they are
 * sent and the page is dropped, at the daemon. */
static void write_part(const struct part *row)
{
    static char got[FUSE_PAGE];
    uint32_t len = row->size < FUSE_PAGE ? row->size : FUSE_PAGE;
    int k;

    begin(2);
    meanwhile = row->other;
    CHECK(fuse_wb_write(&writer, "xyz", 3, 100) == 3, row->detail);
    CHECK(reads == row->asked, row->detail);
    for (k = 0; k < 2; k++) {
        k_memset(got, 0x5a, sizeof(got));
        CHECK(fuse_cache_read(&writer, got, FUSE_PAGE, 0, 0) == (int32_t)len, row->detail);
        CHECK(all(got, row->low, 50) && all(got + 50, row->high, 50), row->detail);
        CHECK(got[100] == 'x' && got[101] == 'y' && got[102] == 'z', row->detail);
        CHECK(all(got + 103, row->after, len - 103), row->detail);
        CHECK(fuse_writeback(file, &writer, 1) == 0 && served_size == row->size, row->detail);
        fuse_cache_drop(file, 0, 0);
    }
    end();
}

/** Write a page that the daemon refuses with `err`. */
static void refused_write(int err)
{
    static const char page[FUSE_PAGE];

    CHECK(fuse_wb_write(&writer, page, sizeof(page), 0) == (int32_t)sizeof(page),
          "a write kept in its page");
    refusal = err;
}

/** Write-backs the daemon refuses, one that an fsync makes and one that comes
 * before any, with another inode number given to the file between: the fsync of
 * each handle tells each failure once, an open after that has none to tell, an
 * open before it has, and the close tells what no fsync has. */
static void refused_write_back(void)
{
    struct fuse_file other, later;
    struct vfs_stat st;

    begin(1);
    k_memset(&other, 0, sizeof(other));
    other.node = file;
    later = other;
    fuse_wb_open(&other);
    sb_errors = 0;
    refused_write(-ENOSPC);
    CHECK(fuse_wb_sync(&writer) == -ENOSPC && fuse_wb_sync(&writer) == 0,
          "the fsync that makes it tells a failure once");
    CHECK(fuse_wb_sync(&other) == -ENOSPC && fuse_wb_sync(&other) == 0,
          "and so does that of another handle");
    CHECK(sb_errors == 1 && fuse_wb_report(file) == 0, "syncfs has it, and the close no more");
    fuse_wb_open(&later);
    CHECK(fuse_wb_sync(&later) == 0, "a later open has nothing to tell");
    file_ino = 77;
    fuse_attr_changed(file);
    CHECK(fuse_getattr(&mnt, file, &st) == 0 && st.ino == 77, "the daemon gives another number");
    refused_write(-EIO);
    CHECK(fuse_writeback(file, NULL, 0) == -EIO, "a write-back that no fsync makes");
    fuse_wb_open(&later);
    CHECK(fuse_wb_sync(&later) == -EIO && fuse_wb_sync(&later) == 0,
          "an open before any fsync has it to tell");
    CHECK(fuse_wb_sync(&other) == -EIO && fuse_wb_sync(&writer) == -EIO,
          "and so has each handle of before");
    refused_write(-EIO);
    (void)fuse_writeback(file, NULL, 0);
    CHECK(fuse_wb_report(file) == -EIO && fuse_wb_report(file) == 0,
          "the close tells what no fsync has, once");
    refused_write(-EIO);
    CHECK(fuse_wb_settle(&writer) == -EIO && fuse_wb_settle(&writer) == 0,
          "a direct transfer tells the failure of its write-back once");
    refused_write(-EIO);
    (void)fuse_writeback(file, NULL, 0);
    CHECK(fuse_wb_settle(&writer) == -EIO && fuse_wb_report(file) == 0,
          "and that of one before it, and the close no more");
    CHECK(fuse_wb_sync(&writer) == -EIO, "which an fsync still tells");
    refusal = 0;
    file_ino = FILE_ID;
    end();
}

/** Have the daemon refuse a write-back of the file, whose name it gives for
 * `seconds`, tell the failure by the close, and let the last hold go. */
static void refused_and_closed(uint32_t seconds)
{
    begin(0);
    fuse_put(&mnt, look_up(root, "f", FILE_ID, seconds));
    refused_write(-EIO);
    CHECK(fuse_writeback(file, &writer, 1) == -EIO && fuse_wb_report(file) == -EIO,
          "the close tells the failure");
    refusal = 0;
    fuse_wb_release(&writer);
    CHECK(file->attr.size == FUSE_PAGE, "the size a write gave");
    fuse_put(&mnt, file);
}

/** Open the file again: the open has the failure to tell, once, and the size
 * is the daemon's, which took none of the bytes. */
static void told_again(const struct fuse_node *before)
{
    struct fuse_file later;

    file = look_up(root, "f", FILE_ID, 0);
    CHECK(file == before && file->attr.size == 0 && !file->pages,
          "the file again, as the daemon has it");
    k_memset(&later, 0, sizeof(later));
    later.node = file;
    fuse_wb_open(&later);
    CHECK(fuse_wb_sync(&later) == -EIO && fuse_wb_sync(&later) == 0,
          "a later open has the failure to tell");
    fuse_put(&mnt, file);
    now += 2 * SECOND;
    CHECK(!look_up(root, "f", 0, 0) && !fuse_node_find(&fs, FILE_ID) && !fs.kept,
          "and the file goes with the last hold");
}

/** A failure that a close alone has told stays for a later open when the time
 * of the file's name is up, and when the name has none. A file that is removed
 * meanwhile goes, though its name is not kept, and so does the one longest here
 * once 256 others wait. */
static void refused_then_expired(void)
{
    struct fuse_node *n;
    uint64_t id;

    refused_and_closed(1);
    now += 2 * SECOND;
    told_again(file);
    refused_and_closed(0);
    CHECK(fs.kept == file && fs.kept_count == 1, "a node that only its failure holds");
    told_again(file);

    refused_and_closed(0);
    serve_entry(FILE_ID, 0);
    CHECK(fuse_unlink(&mnt, root, "f") == 0 && !fuse_node_find(&fs, FILE_ID) && !fs.kept,
          "a removed file is not kept");

    refused_and_closed(0);
    for (id = 1000; id < 1256; id++) {
        n = look_up(root, "g", id, 0);
        n->wb_fails = 1;
        fuse_put(&mnt, n);
    }
    CHECK(!fuse_node_find(&fs, FILE_ID) && fs.kept_count == 256 && fs.kept->id == 1000,
          "the first of 257 goes");
    fuse_kept_drop(&fs);
    CHECK(!fs.kept && !fs.kept_count && !fuse_node_find(&fs, 1255), "and the rest at the unmount");
}

/** Let the last hold of the file go after a write-back that the daemon refuses
 * and that no fsync tells. */
static void refused_at_last(void)
{
    refused_write(-ENOSPC);
    CHECK(fuse_writeback(file, &writer, 1) == -ENOSPC, "a write-back at the close");
    refusal = 0;
    fuse_wb_release(&writer);
    fuse_put(&mnt, file);
}

/** Tell of the removal of the file's name `name`, of one letter, as the daemon
 * does. */
static void deleted(const char *name)
{
    struct {
        struct fuse_notify_delete_out out;
        char name[8];
    } gone;

    k_memset(&gone, 0, sizeof(gone));
    gone.out.parent = FUSE_ROOT;
    gone.out.child = FILE_ID;
    gone.out.namelen = 1;
    k_strncpy((char *)(&gone.out + 1), name, sizeof(gone.name));
    CHECK(fuse_notify(&fs, FUSE_NOTIFY_DELETE, &gone, sizeof(gone)) == 0, "DELETE");
}

/** Tell of the removal of "f". */
static void deleted_there(void)
{
    deleted("f");
}

/** Take the attributes of the file while its count of links is one less than
 * before, as a GETATTR gets them that the daemon answers between the removal
 * of a name and the answer to the UNLINK. */
static void counted_meanwhile(void)
{
    struct vfs_stat st;

    links = 1;
    file->attr_until = 0;
    CHECK(fuse_getattr(&mnt, file, &st) == 0 && st.nlink == 1, "a GETATTR while the UNLINK is out");
}

/** Whether nothing of the file is left here, so that the daemon has had its
 * FORGET and may free it. */
static int file_gone(void)
{
    return !fuse_node_find(&fs, FILE_ID) && !fs.kept && !fs.kept_count;
}

/** A file with no name left goes with its last hold, though its failure has
 * been told by a close alone: one removed, or replaced by a rename, while it is
 * open and its name is not kept; one whose two names, both kept, are removed;
 * one made with none; one that the daemon says is removed, while it is open and
 * after; and one that the daemon counts no link of. With one of its two names
 * left it stays. */
static void refused_with_no_name(void)
{
    struct vfs_stat st;
    void *made = NULL;

    begin(0);
    serve_entry(FILE_ID, 0);
    CHECK(fuse_unlink(&mnt, root, "f") == 0, "the removal of an open file");
    refused_at_last();
    CHECK(file_gone(), "a file removed while it was open is not kept");

    begin(0);
    serve_entry(FILE_ID, 0);
    CHECK(fuse_rename(&mnt, root, "f", root, "g") == 0, "a rename to a name of the same file");
    refused_at_last();
    CHECK(fs.kept == file, "takes no name from it");
    fuse_kept_drop(&fs);

    begin(0);
    serve_entry(TWO_ID, 60);
    entry.attr.mode = FUSE_MODE_REG | 0644u;
    CHECK(fuse_lookup(&mnt, root, "g", &made) == 0, "another file");
    fuse_put(&mnt, made);
    serve_entry(FILE_ID, 0);
    CHECK(fuse_rename(&mnt, root, "g", root, "f") == 0, "whose rename to the first's name");
    refused_at_last();
    CHECK(file_gone(), "leaves that one none");
    made = NULL;

    links = 2;
    begin(0);
    fuse_put(&mnt, look_up(root, "f", FILE_ID, 60));
    fuse_put(&mnt, look_up(root, "g", FILE_ID, 60));
    CHECK(fuse_unlink(&mnt, root, "f") == 0, "the removal of one name of two");
    refused_at_last();
    fuse_names_drop(&fs);
    CHECK(fs.kept == file && fs.kept_count == 1, "leaves a file that is kept");
    begin(0);
    fuse_put(&mnt, look_up(root, "f", FILE_ID, 60));
    fuse_put(&mnt, look_up(root, "g", FILE_ID, 60));
    CHECK(fuse_unlink(&mnt, root, "f") == 0 && fuse_unlink(&mnt, root, "g") == 0,
          "the removal of both");
    refused_at_last();
    CHECK(file_gone(), "leaves one that is not");
    links = 1;

    served_cut(0);
    serve_entry(FILE_ID, 0);
    CHECK(fuse_create_open(&mnt, root, NULL, 0600, 2, &made) == 0, "a file made with no name");
    file = made;
    writer.node = file;
    fuse_wb_open(&writer);
    refused_at_last();
    CHECK(file_gone(), "is not kept");

    begin(0);
    deleted_there();
    refused_at_last();
    CHECK(file_gone(), "nor is one the daemon removed while it was open");
    refused_and_closed(0);
    CHECK(fs.kept == file, "a file kept for its failure");
    deleted_there();
    CHECK(file_gone(), "goes when the daemon removes it");

    begin(0);
    links = 0;
    fuse_attr_changed(file);
    CHECK(fuse_getattr(&mnt, file, &st) == 0 && st.nlink == 0, "the daemon counts no link");
    refused_at_last();
    CHECK(file_gone(), "so the file is not kept");
    links = 1;
}

/** Begin with a file open that has the names "f" and "g", each good for
 * `seconds`. */
static void two_names(uint32_t seconds)
{
    links = 2;
    begin(0);
    fuse_put(&mnt, look_up(root, "f", FILE_ID, seconds));
    fuse_put(&mnt, look_up(root, "g", FILE_ID, seconds));
}

/** Remove "f", one of the file's two names. */
static void one_removed(void)
{
    CHECK(fuse_unlink(&mnt, root, "f") == 0 && file->attr.nlink == 1, "the removal of one name");
    links = 1;
}

/** Let the last hold of the file go with a failure to tell, and check that the
 * file is kept for it, or with `left` 0 that it is not, and end the row. */
static void name_left(int left, const char *name)
{
    refused_at_last();
    fuse_names_drop(&fs);
    CHECK(left ? fs.kept == file && fs.kept_count == 1 : file_gone(), name);
    fuse_kept_drop(&fs);
    links = 1;
}

/** A name that goes counts once, whatever tells of it: the attributes taken
 * while the UNLINK is out, or the daemon's DELETE, which comes while the
 * request is out, after it, or after the file's last close. So a file with a
 * name left is kept for its failure. A name that comes back counts again. */
static void one_name_left(void)
{
    uint32_t seconds;

    two_names(60);
    meanwhile = counted_meanwhile;
    one_removed();
    name_left(1, "one name of two, removed beside a GETATTR, leaves one");

    for (seconds = 0; seconds <= 60; seconds += 60) {
        two_names(seconds);
        serve_entry(FILE_ID, seconds);
        meanwhile = deleted_there;
        one_removed();
        name_left(1, "one removed while the daemon tells of it leaves one");
        two_names(seconds);
        serve_entry(FILE_ID, seconds);
        one_removed();
        deleted_there();
        name_left(1, "and so does one that it tells of later");
    }
    two_names(60);
    one_removed();
    refused_at_last();
    fuse_names_drop(&fs);
    deleted_there();
    CHECK(fs.kept == file, "or that it tells of once the file is closed");
    deleted("g");
    CHECK(file_gone(), "but the last name takes the file");
    links = 1;

    begin(0);
    fuse_put(&mnt, look_up(root, "f", FILE_ID, 60));
    serve_entry(0, 60);
    CHECK(fuse_rename(&mnt, root, "f", root, "h") == 0, "a rename to a name that is free");
    deleted_there();
    name_left(1, "whose old name the daemon says is gone leaves the new one");

    begin(0);
    fuse_put(&mnt, look_up(root, "f", FILE_ID, 60));
    no_removal = -ENOENT;
    meanwhile = deleted_there;
    CHECK(fuse_unlink(&mnt, root, "f") == -ENOENT, "a removal the daemon has forestalled");
    no_removal = 0;
    name_left(0, "leaves no name");

    two_names(60);
    one_removed();
    serve_entry(FILE_ID, 60);
    CHECK(fuse_link(&mnt, root, "f", file) == 0 && file->attr.nlink == 2, "and the name again");
    links = 1;
    deleted_there();
    CHECK(file->attr.nlink == 1, "whose removal by the daemon counts");
    links = 0;
    deleted("g");
    name_left(0, "as does that of the last name");

    two_names(60);
    counted_meanwhile();
    deleted_there();
    CHECK(file->attr.nlink == 1, "a DELETE told after its removal was counted");
    name_left(1, "leaves the name that stands");
}

/** The daemon gives the identity of a file kept for its failure to another
 * file, by another generation, and to one of another type: each is found, and
 * has no failure to tell. A notification of the kept one finds no node. */
static void refused_then_replaced(void)
{
    struct fuse_notify_inval_inode_out out;
    void *found = NULL;

    refused_and_closed(0);
    k_memset(&out, 0, sizeof(out));
    out.ino = FILE_ID;
    CHECK(fuse_notify(&fs, FUSE_NOTIFY_INVAL_INODE, &out, sizeof(out)) == -ENOENT,
          "a node that only its failure holds has nothing to invalidate");
    generation = 7;
    file = look_up(root, "f", FILE_ID, 0);
    CHECK(file && file->generation == 7 && !file->wb_fails && !fs.kept,
          "a file of another generation");
    fuse_put(&mnt, file);
    generation = 0;
    refused_and_closed(0);
    serve_entry(FILE_ID, 0);
    entry.attr.mode = FUSE_MODE_LINK | 0777u;
    CHECK(fuse_lookup(&mnt, root, "f", &found) == 0 && !fs.kept, "a file of another type");
    fuse_put(&mnt, found);
    CHECK(file_gone(), "and each goes with its last hold");
}

/** The daemon gives the identity of a file still open here, with bytes to send
 * and its name kept, to another file: each has a node, the new one is used and
 * hears the daemon's notifications, and every use of the old one is EIO and
 * reaches the daemon with nothing, where its bytes would go to the other file.
 * An entry with attributes out of range changes nothing. */
static void replaced_in_use(void)
{
    struct fuse_node *old, *later;
    struct vfs_stat st;
    void *found = NULL;

    begin(1);
    old = file;
    fuse_put(&mnt, look_up(root, "f", FILE_ID, 60));
    CHECK(fuse_wb_write(&writer, "xyz", 3, 0) == 3, "a write to a file");
    forgotten = 0;
    generation = 7;
    serve_entry(FILE_ID, 0);
    entry.attr.mtime_nsec = 1000000000u;
    CHECK(fuse_lookup(&mnt, root, "g", &found) == -EIO && !old->stale && forgotten == 1,
          "an entry out of range leaves the file its identity");
    later = look_up(root, "g", FILE_ID, 0);
    CHECK(later && later != old && later->generation == 7 && !later->dirty_count,
          "another file of its identity has a node of its own");
    CHECK(fuse_getattr(&mnt, later, &st) == 0 && fuse_node_find(&fs, FILE_ID) == later,
          "which answers");
    file = later;
    invalidate();
    file = old;
    CHECK(!fuse_fresh(later->attr_until) && old->dirty_count == 1, "and hears the daemon");

    asked = 0;
    refusal = -EIO; /* the failure syncfs hears of, though no WRITE meets it */
    CHECK(fuse_getattr(&mnt, old, &st) == -EIO, "a stat of the old one");
    k_memset(&st, 0, sizeof(st));
    CHECK(fuse_set_attrs(old, NULL, VFS_SET_SIZE, &st) == -EIO, "its truncation");
    CHECK(fuse_link(&mnt, root, "h", old) == -EIO, "a link to it");
    CHECK(fuse_writeback(old, &writer, 1) == -EIO && !old->dirty_count, "its write-back");
    CHECK(fuse_wb_report(old) == -EIO, "which its close tells");
    CHECK(fuse_wb_write(&writer, "xyz", 3, 0) == 3, "a write that was under way");
    fuse_wb_release(&writer);
    refusal = 0;
    CHECK(!asked && all(served, 'c', FUSE_PAGE), "the daemon hears nothing of it");

    found = look_up(root, "f", FILE_ID, 0);
    CHECK(found == later, "its name, though its time is not over, is asked for again");
    fuse_put(&mnt, found);
    forgotten = 0;
    fuse_put(&mnt, old);
    CHECK(forgotten == 2 && !fs.kept, "it goes with its last hold, and what the daemon counts");
    fuse_put(&mnt, later);
    CHECK(forgotten == 4 && file_gone(), "and so does the other");
    generation = 0;
}

/** The same of a directory, with a name kept in it, that is a file by now: it
 * has no place left, gives its parent's hold back once, and has no names. */
static void replaced_directory(void)
{
    unsigned int before = root->refs;
    struct fuse_node *d = look_up(root, "d", DIR_ID, 60), *n;
    char path[16];
    void *found = NULL;

    (void)look_up(d, "gone", 0, 60);
    CHECK(fuse_path(&mnt, d, path, sizeof(path)) == 0, "a directory's path");
    serve_entry(DIR_ID, 0);
    entry.attr.mode = FUSE_MODE_REG | 0644u;
    CHECK(fuse_lookup(&mnt, root, "f", &found) == 0 && found != d, "a file of its identity");
    CHECK(fuse_path(&mnt, d, path, sizeof(path)) == -ENOENT, "leaves it no path");
    CHECK(fuse_lookup(&mnt, d, "gone", (void **)&n) == -EIO &&
              fuse_lookup(&mnt, d, "..", (void **)&n) == -EIO,
          "nor names");
    CHECK(fuse_unlink(&mnt, d, "gone") == -EIO && fuse_mkdir(&mnt, d, "new", 0700) == -EIO &&
              fuse_rename(&mnt, root, "f", d, "f") == -EIO,
          "nor takes any");
    fuse_put(&mnt, d);
    fuse_put(&mnt, found);
    fuse_names_drop(&fs);
    CHECK(root->refs == before && !fuse_node_find(&fs, DIR_ID), "and it goes with its last hold");
}

/** The watches of a file end with its last hold once its last name is removed,
 * though the name was not kept: at the close, not at the UNLINK, and not when a
 * second name is left. */
static void watches_end(void)
{
    host_watched = 1;
    host_watch_ends = 0;
    begin(0);
    serve_entry(FILE_ID, 0);
    CHECK(fuse_unlink(&mnt, root, "f") == 0 && host_watch_ends == 0, "the watches of an open file");
    fuse_wb_release(&writer);
    fuse_put(&mnt, file);
    CHECK(host_watch_ends == 1 && host_watch_ended == entry.attr.ino, "end at its close");
    links = 2;
    begin(0);
    CHECK(fuse_unlink(&mnt, root, "f") == 0, "the removal of one name of two");
    fuse_wb_release(&writer);
    fuse_put(&mnt, file);
    CHECK(host_watch_ends == 1, "ends none");
    links = 1;
    host_watched = 0;
}

/** Another thread closes the file, whose bytes the daemon takes only then. */
static void close_file(void)
{
    CHECK(fuse_writeback(file, &writer, 1) == 0, "the write-back of the close");
    fuse_wb_release(&writer);
    fuse_put(&mnt, file);
    CHECK(file_gone(), "the last hold");
}

/** The daemon answers a LOOKUP with the file as it is before its last close,
 * which has written it back and ended its node when the answer is used: the
 * size is the one the close gave, and not the older one for good. With `late`
 * the close sends bytes alone, whose times an earlier write-back has given the
 * daemon with those of the first page. */
static void overtaken_lookup(int late)
{
    static const char page[FUSE_PAGE];
    uint64_t size = late ? 2 * FUSE_PAGE : FUSE_PAGE;
    struct vfs_stat st;

    begin(0);
    CHECK(fuse_wb_write(&writer, page, sizeof(page), 0) == (int32_t)sizeof(page),
          "a write kept in its page");
    if (late) {
        meanwhile = write_beside;
        CHECK(fuse_writeback(file, &writer, 1) == 0 && file->dirty_count == 1 && !file->times_dirty,
              "a page written during a write-back, whose times that one sends");
    }
    overtaking = close_file;
    file = look_up(root, "f", FILE_ID, 0);
    ask_early();
    invalidate();
    use_early();
    CHECK(file->attr_known && !fuse_fresh(file->attr_until),
          "the first attributes, though older than a change, which are asked for again");
    CHECK(!overtaking && file && fuse_getattr(&mnt, file, &st) == 0 && st.size == size &&
              file->attr.size == size,
          late ? "nor does one that such a page's close overtook"
               : "a LOOKUP that a close overtook leaves no older size");
    fuse_put(&mnt, file);
}

/** Another thread closes the file once the daemon has taken its first bytes and
 * refused later ones, for which the node is kept. */
static void close_refused(void)
{
    CHECK(fuse_writeback(file, &writer, 1) == 0, "the bytes the daemon takes");
    refused_at_last();
    CHECK(fs.kept == file && fs.kept_count == 1, "a file kept for the later ones");
}

/** A LOOKUP answered before the last close of a file that is then kept for its
 * failure leaves it no older size either. */
static void overtaken_kept(void)
{
    struct vfs_stat st;

    begin(0);
    CHECK(fuse_wb_write(&writer, "xyz", 3, 0) == 3, "a write the daemon takes");
    overtaking = close_refused;
    file = look_up(root, "f", FILE_ID, 0);
    CHECK(!fs.kept && fuse_getattr(&mnt, file, &st) == 0 && st.size == 3 && file->attr.size == 3,
          "a LOOKUP that a close overtook leaves a kept file no older size");
    fuse_put(&mnt, file);
    fuse_kept_drop(&fs);
}

/* The file as `close_and_find` finds it. */
static struct fuse_node *found_new;

/** Another thread closes the file, which gets a second link, and finds it. */
static void close_and_find(void)
{
    close_file();
    links = 2;
    found_new = look_up(root, "f", FILE_ID, 0);
}

/** A LOOKUP answered before the last close of its file and used after another
 * has found the file anew: what that one found stays. */
static void overtaken_twice(void)
{
    begin(0);
    CHECK(fuse_wb_write(&writer, "xyz", 3, 0) == 3, "a write before the close");
    overtaking = close_and_find;
    file = look_up(root, "f", FILE_ID, 0);
    CHECK(file == found_new && file->attr_known && file->attr.nlink == 2,
          "a LOOKUP older than the node leaves it no older attributes");
    links = 1;
    fuse_put(&mnt, found_new);
    fuse_put(&mnt, file);
}

/** The daemon answers a GETATTR before it carries out a chmod or a link, and
 * the answer is used after that call's: the attributes stay the newer ones. So
 * they do when a signal ends the wait for the chmod, whose answer never comes,
 * and the GETATTR's is used before. */
static void overtaken_getattr(void)
{
    struct vfs_stat st;

    begin(0);
    k_memset(&st, 0, sizeof(st));
    st.mode = 0600;
    CHECK(fuse_set_attrs(file, NULL, VFS_SET_MODE, &st) == 0, "a chmod");
    use_early();
    CHECK((file->attr.mode & 07777u) == 0600, "a GETATTR from before a chmod is not used after it");
    serve_entry(FILE_ID, 0);
    CHECK(fuse_link(&mnt, root, "g", file) == 0, "a link");
    use_early();
    CHECK(file->attr.nlink == 2, "nor is one from before a link");
    st.mode = 0640;
    set_cut = 1;
    CHECK(fuse_set_attrs(file, NULL, VFS_SET_MODE, &st) == -EINTR, "a chmod that a signal ends");
    CHECK(fuse_getattr(&mnt, file, &st) == 0 && (st.mode & 07777u) == 0640,
          "is asked for, whatever a GETATTR from before it said");
    links = 1;
    mode = 0644;
    end();
}

/* A file that was changed here, whose last hold `end_other` gives back. */
static struct fuse_node *changed_other;

/** Another thread's GETATTR from before a change is answered while the change
 * is out, and a write counts one more. */
static void ask_and_write(void)
{
    use_early();
    CHECK(fuse_wb_write(&writer, "xyz", 3, 0) == 3, "a write beside a change");
}

/** The same with the end of another file in place of the write. */
static void ask_and_end(void)
{
    use_early();
    fuse_put(&mnt, changed_other);
}

/** The answer of a chmod, or of a link, comes after another thread has got the
 * attributes of before it and something else was counted: what the change left
 * is what a stat gives. */
static void overtaken_answer(void)
{
    struct vfs_stat st;
    void *other = NULL;

    begin(0);
    k_memset(&st, 0, sizeof(st));
    st.mode = 0600;
    meanwhile = ask_and_write;
    CHECK(fuse_set_attrs(file, NULL, VFS_SET_MODE, &st) == 0, "a chmod beside a write");
    CHECK(fuse_getattr(&mnt, file, &st) == 0 && (st.mode & 07777u) == 0600,
          "leaves its mode, whatever was counted meanwhile");
    serve_entry(TWO_ID, 0);
    entry.attr.mode = FUSE_MODE_REG | 0644u;
    CHECK(fuse_lookup(&mnt, root, "other", &other) == 0, "another file");
    changed_other = other;
    fuse_attr_changed(changed_other);
    serve_entry(FILE_ID, 0);
    meanwhile = ask_and_end;
    CHECK(fuse_link(&mnt, root, "g", file) == 0, "a link beside the end of another file");
    CHECK(file->attr.nlink == 2, "gives the file its count");
    CHECK(fuse_getattr(&mnt, file, &st) == 0 && st.nlink == 2, "which a stat gives");
    serve_entry(TWO_ID, 0);
    entry.attr.mode = FUSE_MODE_REG | 0644u;
    meanwhile = use_early;
    CHECK(fuse_link(&mnt, root, "h", file) == 0, "a link that the daemon gives another node");
    CHECK(fuse_getattr(&mnt, file, &st) == 0 && st.nlink == 3, "and the linked one its count");
    links = 1;
    mode = 0644;
    end();
}

/** A creation that finds no memory for its node or its handle, at the first
 * request for memory or a later one, asks the daemon for nothing, so that the
 * call may run again; with memory it makes the file once. */
static void refused_creation(void)
{
    void *made = NULL;
    long at, before;
    int rc = -ENOMEM;

    served_cut(0);
    serve_entry(FILE_ID, 0);
    creations = 0;
    before = kheap_host_blocks;
    for (at = 1; at < 9 && rc == -ENOMEM; at++) {
        kheap_host_fail_in = at;
        rc = fuse_mknod(&mnt, root, "n", 0100600, 0, &made);
        CHECK(rc == 0 || (creations == 0 && kheap_host_blocks == before),
              "a creation refused memory has asked the daemon for nothing and kept nothing");
    }
    kheap_host_fail_in = 0;
    CHECK(rc == 0 && at > 2 && creations == 1, "one with memory makes the file once");
    fuse_put(&mnt, made);
    rc = -ENOMEM;
    creations = 0;
    before = kheap_host_blocks;
    for (at = 1; at < 9 && rc == -ENOMEM; at++) {
        kheap_host_fail_in = at;
        rc = fuse_create_open(&mnt, root, "o", 0600, 2, &made);
        CHECK(rc == 0 || (creations == 0 && kheap_host_blocks == before),
              "nor has the creation of an open");
    }
    kheap_host_fail_in = 0;
    CHECK(rc == 0 && at > 3 && creations == 1, "which has the room of its handle first too");
    fuse_put(&mnt, made);
}

/** A signal comes while an open makes its file, whose attributes have no time,
 * with CREATE, or with MKNOD for a daemon that has none: the open gets them all
 * the same, and a stat after the open is ended by the signal. */
static void signalled_creation(int by_mknod)
{
    static process_t maker;
    struct fuse_node *n;
    struct vfs_stat st;
    void *made = NULL;

    maker.serial = 1;
    fs.allow_other = 1;
    this_cpu()->current = &maker;
    no_create = by_mknod;
    served_cut(0);
    serve_entry(FILE_ID, 0);
    CHECK(fuse_create_open(&mnt, root, "f", 0600, 2, &made) == 0, "a file made by an open");
    n = made;
    CHECK(!n->made == by_mknod, "the handle that comes with CREATE alone");
    signalled = 1;
    CHECK(fuse_getattr(&mnt, n, &st) == 0,
          by_mknod ? "nor the open that made it with MKNOD"
                   : "a signal does not fail the open that made the file");
    fuse_made_drop(n);
    n->made_by = 0; /* as the open leaves it */
    CHECK(fuse_getattr(&mnt, n, &st) == -EINTR, "but a stat after the open");
    signalled = 0;
    no_create = 0;
    fs.no_create = 0;
    this_cpu()->current = NULL;
    fs.allow_other = 0;
    fuse_put(&mnt, n);
}

/** The unmount comes while the daemon has yet to answer the RELEASE of a file
 * with a failure to tell, which the connection's end then ends: the node goes
 * with the mount. */
static void unmounted_before_release(void)
{
    static struct vfs_mount other;
    long before = kheap_host_blocks;

    CHECK(fuse_mount_conn(&other, fs.conn) == 0, "another mount");
    releasing = look_up(other.root, "f", FILE_ID, 0);
    releasing->wb_fails = 1;
    fuse_put(&other, other.root);
    fuse_mount_ops()->unmount(&other);
    CHECK(!releasing && kheap_host_blocks == before, "an unmount leaves no node behind");
}

/** A read across the last page that an index names, of a file longer than
 * 16 TiB: the bytes are the file's, and those past that page are kept as no
 * page of its start. */
static void read_far(void)
{
    static char got[4 * FUSE_PAGE];
    uint32_t k;

    served_from = 0xfffffffeull * FUSE_PAGE;
    begin(4);
    for (k = 0; k < 4; k++) {
        k_memset(served + k * FUSE_PAGE, (int)('a' + k), FUSE_PAGE);
    }
    CHECK(fuse_cache_read(&writer, got, sizeof(got), served_from, 0) == (int32_t)sizeof(got) &&
              k_bytes_same(got, served, sizeof(got)),
          "a read across the last page kept");
    CHECK(fuse_cache_has(file, 0xfffffffeu) && fuse_cache_has(file, 0xffffffffu) &&
              !fuse_cache_has(file, 0) && !fuse_cache_has(file, 1),
          "whose far bytes are no page of the file's start");
    end();
    served_from = 0;
}

/** Run every row on one mount, and check at the end that nothing is left. */
int main(void)
{
    long blocks;
    unsigned int k;

    fs.conn = (struct fuse_conn *)&fs; /* never looked into */
    fs.max_read = 4 * FUSE_PAGE;
    fs.mnt = &mnt;
    root = fuse_root(&fs, 0755);
    CHECK(fuse_mount_register() == 0, "the types and the shrinker of the pages");
    mnt.root = root;
    mnt.priv = &fs;

    removed_directory();
    invalidated_name();
    moved_directory();
    removed_and_held();
    met_directory();
    left_name();

    write_part(&parts[0]); /* which makes the table of pages, kept from then on */
    blocks = kheap_host_blocks;
    for (k = 1; k < sizeof(parts) / sizeof(parts[0]); k++) {
        write_part(&parts[k]);
    }
    refused_write_back();
    refused_then_expired();
    refused_with_no_name();
    watches_end();
    one_name_left();
    refused_then_replaced();
    replaced_in_use();
    replaced_directory();
    overtaken_lookup(0);
    overtaken_lookup(1);
    overtaken_twice();
    overtaken_kept();
    overtaken_getattr();
    overtaken_answer();
    refused_creation();
    signalled_creation(0);
    signalled_creation(1);
    unmounted_before_release();
    read_far();
    CHECK(kheap_host_blocks == blocks, "every block given back");

    fuse_put(&mnt, root);
    CHECK(!fuse_node_find(&fs, FUSE_ROOT), "the root has gone");
    if (!failures) {
        dprintf(1, "fuse-cache-hosttest: ok\n");
    }
    return failures != 0;
}
