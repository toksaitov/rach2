/**
 * fuse_passthrough_hosttest.c: the reads and writes of a FUSE file that passes
 * through to a backing file, rach2/sys/fs/fuse/passthrough.c, beside what
 * others do to that file meanwhile.
 *
 * host-deps: rach2/sys/fs/fuse/passthrough.c rach2/sys/fs/fsize.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c
 *
 * The backing file is a model of one of ext2: its bytes, its two locks, which
 * every write needs and none of which may be held while a page of the caller's
 * is brought in, and the pages a mapping holds, whose bytes the file has only
 * after a write-back. One page of the caller's memory may be absent, where a
 * copy ends as the kernel's does under a file's lock. What another thread does
 * runs as that page is brought in, or as the file is read, so that each race
 * is certain.
 *
 * An append goes to the end the backing file has, past what another wrote
 * there, with the parts of a vector as one, and is cut at RLIMIT_FSIZE there. A
 * write goes on past an absent page, into the pages of a mapping made
 * meanwhile, and ends where a loop device was attached. A read takes each page
 * from the mapping that began to store while it slept. A sync writes the pages
 * of the mappings and then the file, and a write on a mount with `sync`, or to
 * an overlay over one, ends with one; it tells an earlier failure of the file's
 * own write-back once, and not to an open made after another was told, and the
 * failure of a volume that went read-only for it by its cause. A file that is
 * immutable or append-only refuses the opens and the writes that chattr(1)
 * says. A backing file that passes through to another finds the end of an
 * append itself, and SIGKILL ends the wait for its lock. An open to write is a
 * writer of the backing file until its last hold goes, a mapping's among them.
 */
#include "block/loop.h"
#include "fs/fd.h"
#include "fs/fuse/device.h"
#include "fs/fuse/fusefs.h"
#include "fs/overlay/overlay.h"
#include "io/inotify.h"
#include "lib/kerrno.h"
#include "lib/kstring.h"
#include "mm/filemap.h"
#include "mm/kheap.h"
#include "mm/paging.h"
#include "mm/usercopy.h"
#include "proc/percpu.h"
#include "proc/process.h"
#include "syscall_internal.h"

extern int dprintf(int fd, const char *format, ...);
extern long kheap_host_blocks; /* the blocks of the heap in use */

#define CHECK(c, detail)                                                 \
    do {                                                                 \
        if (!(c)) {                                                      \
            dprintf(2, "fuse-passthrough-hosttest: fail: %s\n", detail); \
            failures++;                                                  \
        }                                                                \
    } while (0)

#define PAGES 4u
#define BYTES (PAGES * PAGE_SIZE)

/* The number of the backing file, and what `vfs_open_node` gives for it. */
#define FILE_INO 7u
static char opened;

struct percpu cpu_table[NR_CPUS];
unsigned int host_cpu;

static int failures;

/* The backing file: its bytes, its size and flags, and its locks. */
static char bytes[BYTES];
static uint64_t size;
static uint32_t file_flags;
static int write_held, node_held;

/* The pages a mapping holds: whether there are any, whether it stores, and
 * what it has stored. */
static int mapped, stores;
static char pages[BYTES];

/* A loop device stands on the file. */
static int looped;

/* The syncs asked, in order: 'p' for the pages of the mappings, 'd' for
 * fdatasync, 's' for fsync, 'w' for a range's bytes; and what the next one
 * answers. */
static char syncs[16];
static uint32_t synced;
static int sync_error;

/* The failure of an earlier write-back of the file alone, or 0. */
static int own_error;

/* Whether a sync has told it, and what the pages of the mappings answer. */
static int own_told, pages_error;

/* The backing file passes through to another, whose end is `below`; and the
 * wait for its lock is ended by SIGKILL. */
static int stacked, killed;
static uint64_t below;

/* The caller's memory, its page that is absent, or PAGES for none, and
 * whether it can be brought in. */
static char user[BYTES] __attribute__((aligned(PAGE_SIZE)));
static uint32_t absent;
static int unreachable;

/* What another thread does while a page is brought in, or while the file is
 * read, or NULL. */
static void (*meanwhile)(void);

/* What another writer does that waits for the file's write lock, or NULL. */
static void (*waiting)(void);

/* The events a watch on the backing file asks for, and those it has had: 1 for
 * a read and 2 for a write, each a hexadecimal digit, the last lowest. */
static uint32_t watched, events;

/* The signals sent to the caller for the size limit. */
static int limit_signals;

static struct vfs_ops ext2_ops;
const struct vfs_type vfs_ext2_type = {.ops = &ext2_ops};
const struct vfs_type vfs_overlay_type;
static struct vfs_mount disk = {.type = &vfs_ext2_type};
static struct vfs_mount passing; /* the FUSE mount */
static struct open_file daemon_ofd;

/* The description an open to write has of the backing file, the writers the
 * file counts, what the count answers, and the holds of the node and of the
 * mount. */
static struct open_file own_ofd;
static int writers, writer_error, node_holds, mount_holds;
static struct process caller;
static struct cred caller_cred;

static struct fuse_fs fs;
static struct fuse_node node;
static struct fuse_file file;
static void *table;

/** Let the other thread in, once. */
static void let_in(void)
{
    void (*other)(void) = meanwhile;

    meanwhile = NULL;
    if (other) {
        other();
    }
}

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

/** One table of backing files. */
void **fuse_conn_backing(struct fuse_conn *fc)
{
    (void)fc;
    return &table;
}

/** A connection with passthrough. */
uint32_t fuse_conn_stack_depth(const struct fuse_conn *fc)
{
    (void)fc;
    return 1;
}

/** The disk is no FUSE mount. */
int fuse_mount_is(const struct vfs_mount *base)
{
    return base == &passing;
}

/** No page of the node is kept. */
void fuse_cache_drop(struct fuse_node *n, uint64_t from, uint64_t to)
{
    (void)n;
    CHECK(from < to && to <= n->attr.size + BYTES, "the pages a write drops");
}

/** The attributes expire. */
void fuse_attr_changed(struct fuse_node *n)
{
    n->attr_until = 0;
}

/* ---- The daemon's descriptor ---- */

/** The one descriptor. */
fd_entry_t *fd_get(fd_table_t *fds, int fd)
{
    static fd_entry_t entry;

    (void)fds;
    entry.ofd = &daemon_ofd;
    return fd == 0 ? &entry : NULL;
}

/** One more reference. */
void fd_ofd_ref(struct open_file *ofd)
{
    ofd->refcount++;
}

/** The description of an open to write, which one open at a time has. */
struct open_file *fd_ofd_new(void)
{
    CHECK(own_ofd.refcount == 0, "one open to write at a time");
    k_memset(&own_ofd, 0, sizeof(own_ofd));
    own_ofd.refcount = 1;
    return &own_ofd;
}

/** Count a writer of the backing file, or refuse it with `writer_error`. */
int fd_ofd_access(struct open_file *ofd, const struct vfs_ref *ref, int access)
{
    CHECK(ofd == &own_ofd && ref->mnt == &disk && ref->node == bytes && access == 1,
          "the backing file is what is written");
    if (writer_error == 0) {
        ofd->access = access;
        writers++;
    }
    return writer_error;
}

/** One reference less. The last of an open's description takes its writer and
 * its holds, and releases its handle; the daemon's is static. */
void fd_ofd_unref(struct open_file *ofd)
{
    if (!ofd || --ofd->refcount != 0 || ofd != &own_ofd) {
        return;
    }
    writers -= ofd->access;
    if (ofd->vmnt) {
        vfs_release(ofd->vmnt, ofd->fhandle);
        node_holds--;
        mount_holds--;
    }
}

/** Hold the node of the backing file. */
void vfs_ref_hold(const struct vfs_ref *r)
{
    CHECK(r->node == bytes, "the backing file's node");
    node_holds++;
}

/** Hold the mount of the backing file. */
void vfs_desc_open(struct vfs_mount *mnt)
{
    CHECK(mnt == &disk, "the backing file's mount");
    mount_holds++;
}

/** The backing file has no name. */
struct vfs_name *vfs_name_ref(struct vfs_name *n)
{
    return n;
}

/** SIGXFSZ is the only signal sent here. */
void signal_post_thread(process_t *t, int signo, const struct k_siginfo *info)
{
    (void)t;
    (void)info;
    limit_signals += signo == SIGXFSZ;
}

/* ---- The caller's memory ---- */

/** Whether `addr` is in `user`. */
int buffer_is_user(uintptr_t addr)
{
    return addr - (uintptr_t)user < sizeof(user);
}

/** Copy to where the absent page begins, and return the bytes left. */
size_t copy_from_buffer(void *dst, const void *src, size_t n, int fault)
{
    uintptr_t hole = (uintptr_t)user + absent * PAGE_SIZE, at = (uintptr_t)src;
    size_t whole = n;

    CHECK(fault == BUFFER_NOFAULT, "a copy under the file's lock takes no fault");
    if (buffer_is_user(at) && absent < PAGES && at + n > hole && at < hole + PAGE_SIZE) {
        n = at < hole ? hole - at : 0;
    }
    k_memcpy(dst, src, n);
    return whole - n;
}

/** Bring the absent page in, which may wait for another file's lock. */
int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
{
    CHECK(buffer_is_user(addr) && len > 0 && !write, "the memory brought in");
    CHECK(write_held && !node_held, "a fault with the node lock let go and the write lock held");
    if (unreachable) {
        return 0;
    }
    absent = PAGES;
    let_in();
    return 1;
}

/* ---- The backing file ---- */

/** The mount is its own base. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *mnt)
{
    return mnt;
}

/** Each file has its locks. */
int vfs_file_locked(const struct vfs_mount *mnt)
{
    (void)mnt;
    return 1;
}

/** Take the write lock, which comes before the node lock. */
void vfs_write_lock(const struct vfs_ref *ref)
{
    (void)ref;
    CHECK(!write_held && !node_held, "the write lock first");
    write_held = 1;
}

/** Give the write lock back. */
void vfs_write_unlock(const struct vfs_ref *ref)
{
    (void)ref;
    CHECK(write_held && !node_held, "the write lock last");
    write_held = 0;
    if (waiting) {
        waiting();
        waiting = NULL;
    }
}

/** Take the node lock. */
void vfs_node_lock(const struct vfs_ref *ref)
{
    (void)ref;
    CHECK(!node_held, "the node lock once");
    node_held = 1;
}

/** Take the node lock, unless SIGKILL ends the wait. */
int vfs_node_lock_killable(const struct vfs_ref *ref)
{
    if (killed) {
        return -EINTR;
    }
    vfs_node_lock(ref);
    return 0;
}

/** Give the node lock back, which a killed caller does not hold. */
void vfs_node_unlock(const struct vfs_ref *ref)
{
    (void)ref;
    CHECK(node_held || killed, "the node lock held");
    node_held = 0;
}

/** The size and the flags of the file. */
int vfs_getattr(struct vfs_mount *mnt, void *of, struct vfs_stat *st)
{
    (void)mnt;
    (void)of;
    k_memset(st, 0, sizeof(*st));
    st->mode = FUSE_MODE_REG | 0644u;
    st->size = size;
    st->flags = file_flags;
    st->flags_known = 1;
    return 0;
}

/** Open the file, which any caller may. */
int vfs_open_node(struct vfs_mount *mnt, void *of, int flags, void **handle)
{
    (void)mnt;
    (void)of;
    (void)flags;
    *handle = &opened;
    return 0;
}

/** Nothing to release. */
void vfs_release(struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    CHECK(handle == &opened, "the handle released");
}

/** Read the bytes the file has, a page at the most, as a write-back or another
 * writer has left them, while another thread runs. */
int32_t vfs_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset)
{
    (void)mnt;
    (void)handle;
    if (offset >= size) {
        return 0;
    }
    if (count > size - offset) {
        count = (uint32_t)(size - offset);
    }
    k_memcpy(buf, bytes + offset, count);
    let_in();
    return (int32_t)count;
}

/** Write under both locks, up to the caller's page that is absent. */
int32_t vfs_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                  uint64_t offset)
{
    (void)mnt;
    (void)handle;
    CHECK(write_held && node_held, "a write under the file's locks");
    CHECK(!looped, "a write under a loop device");
    CHECK(offset + count <= BYTES, "a write the file can hold");
    count -= (uint32_t)copy_from_buffer(bytes + offset, buf, count, BUFFER_NOFAULT);
    if (count > 0 && offset + count > size) {
        size = offset + count;
    }
    return (int32_t)count;
}

/** Append to the file below, for a backing file that passes through to it. */
int32_t vfs_append(struct vfs_mount *mnt, void *handle, const struct kernel_iovec *iov, int count,
                   uint64_t *end)
{
    uint32_t len = 0;
    int i;

    (void)mnt;
    CHECK(handle == &opened && write_held && node_held, "an append under the file's locks");
    if (!stacked) {
        return -EOPNOTSUPP;
    }
    for (i = 0; i < count; i++) {
        len += (uint32_t)iov[i].iov_len;
    }
    below += len;
    *end = below;
    return (int32_t)len;
}

/** Whether a sync has told the failure of the file's write-back. */
uint32_t vfs_ino_err_sample(struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    CHECK(ino == FILE_INO, "the backing file's number");
    return (uint32_t)own_told;
}

/** Tell the failure of the file's write-back to the open that has not heard. */
int vfs_ino_err_check(struct vfs_mount *mnt, uint64_t ino, uint32_t *seen)
{
    int rc = *seen ? 0 : own_error;

    (void)mnt;
    CHECK(ino == FILE_INO && seen == &file.backing_own_seen, "the file's own errors");
    *seen = own_error != 0;
    own_told |= rc != 0;
    return rc;
}

/** The same for a file whose number its driver changes, which no file here
 * has. */
int vfs_node_err_check(struct vfs_mount *mnt, void *node, uint64_t ino, uint32_t *seen)
{
    (void)node;
    return vfs_ino_err_check(mnt, ino, seen);
}

/** Note a sync of the kind `c`, and give its answer. */
static int sync_noted(char c)
{
    CHECK(!write_held && !node_held, "a sync with no lock of the file's");
    if (synced < sizeof(syncs) - 1u) {
        syncs[synced++] = c;
    }
    return c == 'p' ? pages_error : sync_error;
}

/** Note an fsync. */
int vfs_fsync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    (void)mnt;
    CHECK(handle == &opened && seen == &file.backing_seen, "an fsync through the file's own open");
    return sync_noted('s');
}

/** Note an fdatasync. */
int vfs_fdatasync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    (void)mnt;
    CHECK(handle == &opened && seen == &file.backing_seen, "an fdatasync through its own open");
    return sync_noted('d');
}

/* The bytes the last write-back of a range was asked for. */
static uint64_t range_from, range_end;

/** Note a write-back of the file's data, with no cursor of an error. */
int vfs_write_data(struct vfs_mount *mnt, void *handle, uint64_t from, uint64_t end)
{
    (void)mnt;
    CHECK(handle == &opened, "a write-back through the file's own open");
    range_from = from;
    range_end = end;
    return sync_noted('w');
}

/* The backing file is an overlay's, whose upper layer is on a mount with
 * `sync`. */
static int upper_syncs;

/** Whether a write to the file ends with its fdatasync. */
int vfs_write_syncs(const struct vfs_mount *mnt, void *handle)
{
    CHECK(handle == &opened, "the mounts are asked by the file's own open");
    return (mnt->flags & VFS_MS_SYNCHRONOUS) != 0 || upper_syncs;
}

/** No write-back has failed. */
void vfs_wb_err_sample(struct vfs_mount *mnt, uint32_t *of_file, uint32_t *of_fs)
{
    (void)mnt;
    *of_file = *of_fs = 0;
}

/** Whether a loop device stands on the file. */
int loop_backs(struct vfs_mount *mnt, void *of)
{
    (void)mnt;
    (void)of;
    return looped;
}

/* ---- The mapping ---- */

/** Whether a mapping holds pages of the file. */
int filemap_disk_mapped(const struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    CHECK(ino == FILE_INO, "the backing file's number");
    return mapped;
}

/** Whether the mapping may have stored into them. */
int filemap_disk_stores(const struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    CHECK(ino == FILE_INO, "the backing file's number");
    return stores;
}

/** Every page is in memory once the mapping stores. */
int32_t filemap_read_resident(const struct open_file *ofd, uint64_t pos, char *buf, uint32_t len)
{
    (void)ofd;
    CHECK(stores && pos % PAGE_SIZE + len <= PAGE_SIZE, "a read of one page of the mapping");
    k_memcpy(buf, pages + pos, len);
    return (int32_t)len;
}

/** The pages take what a write put in the file, under the same locks. */
void filemap_disk_written(const struct vfs_mount *mnt, uint64_t ino, uint64_t pos, const void *src,
                          uint32_t len)
{
    (void)mnt;
    (void)ino;
    CHECK(mapped && node_held, "the pages take a write under the file's lock");
    k_memcpy(pages + pos, src, len);
}

/** No row stores behind the end. */
void filemap_file_grows(struct vfs_mount *mnt, void *of, uint64_t from)
{
    (void)mnt;
    (void)of;
    (void)from;
    CHECK(node_held, "the bytes behind the end go under the file's lock");
}

/** A watch asks for `watched`. */
int inotify_desc_wanted(struct open_file *ofd, uint32_t mask)
{
    return ofd == &daemon_ofd && (watched & mask) != 0;
}

/** Note the event, which no lock of the file is held for. */
void inotify_desc(struct open_file *ofd, uint32_t mask)
{
    CHECK(ofd == &daemon_ofd && !write_held && !node_held, "an event of the backing file");
    events = events * 16 + (mask == IN_ACCESS ? 1u : mask == IN_MODIFY ? 2u : 15u);
}

/** Note the write-back of the pages. */
int filemap_write_file(const struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    CHECK(ino == FILE_INO, "the backing file's number");
    return sync_noted('p');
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

/** Begin a row: a backing file of `len` bytes 'a', the caller's memory full of
 * 'b', and a file opened with `flags` that passes through to it, whose size the
 * kernel keeps as it is now. The open's answer. */
static int begin(uint32_t len, uint32_t flags)
{
    struct fuse_backing_map map = {0, 0, 0};
    int id;

    k_memset(bytes, 0, sizeof(bytes));
    k_memset(bytes, 'a', len);
    k_memset(pages, 0, sizeof(pages));
    k_memset(user, 'b', sizeof(user));
    k_memset(syncs, 0, sizeof(syncs));
    size = len;
    absent = PAGES;
    mapped = stores = looped = unreachable = 0;
    sync_error = pages_error = own_error = own_told = 0;
    stacked = killed = 0;
    synced = 0;
    disk.flags = 0;
    caller.rlim[RLIM_FSIZE].cur = RLIM_INFINITY;
    caller.sig_pending = 0;
    k_memset(&node, 0, sizeof(node));
    k_memset(&file, 0, sizeof(file));
    node.fs = &fs;
    node.type = FUSE_MODE_REG;
    node.attr.size = len;
    file.node = &node;
    file.flags = flags;
    file.daemon_flags = FUSE_OPEN_PASSTHROUGH;
    id = fuse_backing_open(NULL, &map);
    CHECK(id > 0, "the daemon registers its file");
    file.backing_id = id;
    return fuse_file_io_open(&file);
}

/** End the row: every hold and lock given back. */
static void end(void)
{
    fuse_file_io_release(&file);
    CHECK(!node.backing && !node.backing_opens, "the node leaves passthrough");
    CHECK(fuse_backing_close(NULL, file.backing_id) == 0, "the daemon takes its file back");
    fuse_backing_table_free(table);
    table = NULL;
    file_flags = 0;
    CHECK(daemon_ofd.refcount == 1 && kheap_host_blocks == 0, "each hold given back once");
    CHECK(!own_ofd.refcount && !writers && !node_holds && !mount_holds, "and the writer's");
    CHECK(!write_held && !node_held && !meanwhile, "each lock given back");
}

/** `fuse_backing_write` of the first `count` bytes of the caller's memory. */
static int32_t write_user(uint32_t count, uint64_t *at, int append)
{
    struct kernel_iovec all_of;

    all_of.iov_base = (uintptr_t)user;
    all_of.iov_len = count;
    return fuse_backing_write(&file, &all_of, 1, at, append);
}

/** Another writer has the write lock at last, and appends 10 bytes 'w'. */
static void other_appends(void)
{
    k_memset(bytes + size, 'w', 10);
    size += 10;
}

/** An append of three parts, one of them empty, beside a writer that waits for
 * the file: its bytes come after the last part and not between two, and the
 * limit cuts the parts as one. */
static void vector_row(void)
{
    struct kernel_iovec parts[3];
    uint64_t at = 100;

    CHECK(begin(100, OFD_APPEND | 1u) == 0, "a file opened to append by a vector");
    parts[0].iov_base = parts[1].iov_base = (uintptr_t)user;
    parts[2].iov_base = (uintptr_t)user + PAGE_SIZE;
    parts[0].iov_len = 20;
    parts[1].iov_len = 0;
    parts[2].iov_len = 30;
    k_memset(user + PAGE_SIZE, 'd', 30);
    waiting = other_appends;
    absent = 1;
    CHECK(fuse_backing_write(&file, parts, 3, &at, 1) == 50 && at == 150, "an append of a vector");
    CHECK(all(bytes + 100, 'b', 20) && all(bytes + 120, 'd', 30) && all(bytes + 150, 'w', 10) &&
              size == 160,
          "lets no other writer in between two parts");
    caller.rlim[RLIM_FSIZE].cur = 185;
    CHECK(fuse_backing_write(&file, parts, 3, &at, 1) == 25 && at == 185 && size == 185 &&
              all(bytes + 160, 'b', 20) && all(bytes + 180, 'd', 5),
          "and is cut at the limit within a part");
    end();
}

/** Another writer has made the backing file longer than the size kept: an
 * append goes after its bytes, and is cut, or refused with SIGXFSZ, where the
 * limit meets that end and not the size kept. */
static void append_row(void)
{
    uint64_t at = 100;

    CHECK(begin(100, OFD_APPEND | 1u) == 0, "a file opened to append");
    k_memset(bytes + 100, 'c', 50);
    size = 150;
    CHECK(write_user(20, &at, 1) == 20, "an append");
    CHECK(all(bytes + 100, 'c', 50) && all(bytes + 150, 'b', 20) && size == 170,
          "goes after the bytes another wrote");
    CHECK(at == 170 && node.attr.size == 170, "and the size kept is the file's");
    caller.rlim[RLIM_FSIZE].cur = 175;
    CHECK(write_user(20, &at, 1) == 5 && size == 175, "an append is cut at the limit");
    limit_signals = 0;
    CHECK(write_user(20, &at, 1) == -EFBIG && limit_signals == 1 && size == 175,
          "and refused from there on");
    end();
}

/** A watch on the backing file hears of a read and a write that move a byte,
 * and of nothing else. */
static void watch_row(void)
{
    char got[10];
    uint64_t at = 0;

    CHECK(begin(100, 2u) == 0, "a file opened under a watch");
    watched = IN_ACCESS | IN_MODIFY;
    events = 0;
    CHECK(fuse_backing_read(&file, got, 10, 0) == 10 && write_user(10, &at, 0) == 10 &&
              events == 0x12,
          "a watch on the backing file hears of a read and a write");
    looped = 1;
    CHECK(fuse_backing_read(&file, got, 10, 100) == 0 && write_user(10, &at, 0) == -EBUSY &&
              events == 0x12,
          "and of none that moved nothing");
    looped = 0;
    watched = 0;
    end();
}

/** The backing file passes through to another in its turn, which has grown past
 * the size that its mount keeps: an append goes to the end the file below has,
 * and SIGKILL ends the wait for the lock with nothing written. */
static void stacked_row(void)
{
    uint64_t at = 100;

    CHECK(begin(100, OFD_APPEND | 1u) == 0, "a file opened to append");
    stacked = 1;
    below = 150;
    CHECK(write_user(20, &at, 1) == 20 && below == 170 && at == 170,
          "an append goes to the end of the file below");
    CHECK(size == 100 && node.attr.size == 170, "and not to the size kept between");
    killed = 1;
    CHECK(write_user(20, &at, 1) == -EINTR && below == 170 && at == 170,
          "a killed append writes nothing");
    killed = 0;
    looped = 1;
    CHECK(write_user(20, &at, 1) == -EBUSY && below == 170, "nor does one beside a loop device");
    end();
}

/** Another thread maps the file. */
static void map_file(void)
{
    mapped = 1;
    k_memcpy(pages, bytes, sizeof(pages));
}

/** Another thread attaches the file to a loop device. */
static void attach(void)
{
    looped = 1;
}

/** A page of the caller's memory is absent when the write comes to it. */
static void absent_row(void)
{
    uint64_t at = 10;

    CHECK(begin(100, 2u) == 0, "a file opened to write");
    absent = 1;
    CHECK(write_user(3 * PAGE_SIZE, &at, 0) == 3 * PAGE_SIZE &&
              all(bytes + 10, 'b', 3 * PAGE_SIZE) && at == 10 + 3 * PAGE_SIZE,
          "a write goes on past an absent page");
    end();
    at = 0;
    (void)begin(100, 2u);
    absent = 0;
    meanwhile = map_file;
    CHECK(write_user(3 * PAGE_SIZE, &at, 0) == 3 * PAGE_SIZE && all(bytes, 'b', 3 * PAGE_SIZE) &&
              all(pages, 'b', 3 * PAGE_SIZE),
          "into the pages of a mapping made while it was brought in");
    end();
    at = 0;
    (void)begin(100, 2u);
    absent = 1;
    meanwhile = attach;
    CHECK(write_user(3 * PAGE_SIZE, &at, 0) == PAGE_SIZE && at == PAGE_SIZE,
          "and ends where a loop device was attached meanwhile");
    end();
    at = 0;
    (void)begin(100, 2u);
    absent = 0;
    unreachable = 1;
    CHECK(write_user(PAGE_SIZE, &at, 0) == -EFAULT && at == 0,
          "memory that cannot be had is EFAULT");
    unreachable = 0;
    caller.sig_pending = KSIG_BIT(SIGKILL);
    CHECK(write_user(PAGE_SIZE, &at, 0) == -EINTR, "and SIGKILL ends the write");
    end();
}

/** Another thread's mapping stores into every page. */
static void store_all(void)
{
    mapped = stores = 1;
    k_memset(pages, 'm', sizeof(pages));
}

/** A mapping begins to store while a read sleeps on its first page. */
static void read_row(void)
{
    static char got[BYTES];

    CHECK(begin(3 * PAGE_SIZE, 0) == 0, "a file opened to read");
    meanwhile = store_all;
    CHECK(fuse_backing_read(&file, got, sizeof(got), 0) == 3 * PAGE_SIZE &&
              all(got, 'a', PAGE_SIZE) && all(got + PAGE_SIZE, 'm', 2 * PAGE_SIZE),
          "a read takes each page from where its newest bytes are");
    end();
}

/** What a sync asks of the backing file, and a write-back of a range, and a
 * write on a mount with `sync`. */
static void sync_row(void)
{
    uint64_t at = 0;

    CHECK(begin(100, 2u) == 0, "a file opened to write");
    CHECK(fuse_backing_sync(&file, 0) == 0 && k_bytes_same(syncs, "ps", 3),
          "a sync writes the pages of the mappings and then the file");
    CHECK(fuse_backing_sync(&file, 1) == 0 && k_bytes_same(syncs, "pspd", 5),
          "or the file's data alone");
    CHECK(write_user(10, &at, 0) == 10 && synced == 4, "a write syncs nothing");
    disk.flags = VFS_MS_SYNCHRONOUS;
    CHECK(write_user(10, &at, 0) == 10 && k_bytes_same(syncs, "pspdpd", 7),
          "but on a mount with sync");
    disk.flags = 0;
    upper_syncs = 1;
    CHECK(write_user(10, &at, 0) == 10 && k_bytes_same(syncs, "pspdpdpd", 9),
          "or to an overlay whose upper layer is on one");
    upper_syncs = 0;
    disk.flags = VFS_MS_SYNCHRONOUS;
    sync_error = -EIO;
    CHECK(write_user(10, &at, 0) == -EIO && at == 40, "whose failure is the write's");
    end();
    (void)begin(100, 2u);
    own_error = -ENOSPC;
    CHECK(fuse_backing_sync(&file, 0) == -ENOSPC && fuse_backing_sync(&file, 0) == 0,
          "a sync tells an earlier failure of the file's own write-back, once");
    fuse_file_io_release(&file);
    CHECK(fuse_file_io_open(&file) == 0 && fuse_backing_sync(&file, 0) == 0,
          "and tells it to no later open");
    synced = 0;
    CHECK(fuse_backing_write_data(&file, 4096, 8192) == 0 && k_bytes_same(syncs, "pw", 2) &&
              range_from == 4096 && range_end == 8192,
          "a range's write-back writes the pages of the mappings and the bytes, and syncs nothing");
    pages_error = -EROFS;
    CHECK(fuse_backing_sync(&file, 0) == -EROFS, "the pages' failure is the sync's");
    sync_error = -EIO;
    CHECK(fuse_backing_sync(&file, 0) == -EIO,
          "but that of a volume gone read-only is the one that made it so");
    end();
}

/** The flags of chattr(1) on the backing file, which the daemon's attributes do
 * not show. */
static void flags_row(void)
{
    uint64_t at = 0;

    file_flags = VFS_FL_IMMUTABLE;
    CHECK(begin(100, 2u) == -EIO, "an immutable file opens for no write");
    end();
    file_flags = VFS_FL_IMMUTABLE;
    CHECK(begin(100, 0) == 0, "but to read");
    end();
    file_flags = VFS_FL_APPEND;
    CHECK(begin(100, 1u) == -EIO, "an append-only file opens for no write in place");
    end();
    file_flags = VFS_FL_APPEND;
    CHECK(begin(100, OFD_APPEND | 1u) == 0, "but to append");
    CHECK(write_user(10, &at, 0) == -EPERM && all(bytes, 'a', 100),
          "and takes none once F_SETFL cleared O_APPEND");
    CHECK(write_user(10, &at, 1) == 10 && at == 110, "only an append");
    end();
}

/** An open to write is a writer of the backing file, whose mount then stays
 * writable, until the file is closed and no mapping holds its description; one
 * to read is none, and one that the count refuses is EIO. */
static void writer_row(void)
{
    struct open_file fuse_ofd;
    struct open_file *held;
    fd_entry_t entry;

    k_memset(&fuse_ofd, 0, sizeof(fuse_ofd));
    k_memset(&entry, 0, sizeof(entry));
    fuse_ofd.vmnt = &passing;
    fuse_ofd.fhandle = &file;
    entry.ofd = &fuse_ofd;
    CHECK(begin(100, 0) == 0 && writers == 0, "an open to read is no writer");
    CHECK(fuse_map_backing(&entry) == &daemon_ofd, "and maps the daemon's description");
    end();
    CHECK(begin(100, 1u) == 0 && writers == 1, "an open to write is a writer");
    end();
    CHECK(begin(100, 2u) == 0 && writers == 1, "and so is one to read and write");
    held = fuse_map_backing(&entry);
    CHECK(held == &own_ofd && held->vmnt == &disk && held->vnode == bytes &&
              held->ino == FILE_INO && held->fhandle == &opened,
          "whose mapping has the open's own description");
    fd_ofd_ref(held);
    fuse_file_io_release(&file);
    CHECK(writers == 1 && node_holds == 1 && mount_holds == 1,
          "and stays a writer once the file is closed");
    fd_ofd_unref(held);
    CHECK(writers == 0, "until it is unmapped");
    end();
    writer_error = -ETXTBSY;
    CHECK(begin(100, 2u) == -EIO, "no open to write of a file that runs as a program");
    end();
    CHECK(begin(100, 0) == 0, "but one to read");
    end();
    writer_error = 0;
    file_flags = VFS_FL_IMMUTABLE;
    CHECK(begin(100, 2u) == -EIO && writers == 0, "an open that fails later leaves no writer");
    end();
}

/** Run every row. */
int main(void)
{
    k_memset(caller_cred.cap_eff, 0xff, sizeof(caller_cred.cap_eff)); /* the daemon is root */
    caller.cred = &caller_cred;
    cpu_table[0].current = &caller;
    daemon_ofd.refcount = 1;
    daemon_ofd.vmnt = &disk;
    daemon_ofd.vnode = bytes;
    daemon_ofd.ino = FILE_INO;
    append_row();
    vector_row();
    watch_row();
    stacked_row();
    absent_row();
    read_row();
    sync_row();
    flags_row();
    writer_row();
    if (failures == 0) {
        dprintf(1, "fuse-passthrough-hosttest: PASS\n");
    }
    return failures != 0;
}
