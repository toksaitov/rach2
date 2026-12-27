/**
 * loop_attach_hosttest.c: loop attachment, of rach2/sys/block/loop.c, across
 * the relocation of a KRFFS file and the reuse of its old extent.
 *
 * host-deps: rach2/sys/block/chain.c rach2/sys/lib/kstring.c
 * host-deps: rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/nodelock_none.c
 * host-deps: tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/devkick_none.c tests/host/compat/work_host.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 *
 * The test includes the kernel's krffs.c and loop.c. A file is known by a
 * record (`struct file_record`), as krffsmount.c keeps one, whose place the
 * KRFFS core changes when a write moves the file, while the attachment waits
 * for a modelled namespace lock too. A row that changes what a path names moves
 * a modelled walk sequence, so that the attachment walks again; VFS dispatch,
 * description counts and cache I/O are stubs.
 */
#include "fs/krffs.c"
#include "block/loop.c"
#include "compat/work_host.h"

extern int printf(const char *format, ...);
extern int memcmp(const void *a, const void *b, unsigned long size);

/* The repair in krffs.c indexes names with these; no row here reaches it,
   so the index is never had and the search would be left owed. */
void *kmalloc(size_t size)
{
    (void)size;
    return (void *)0;
}

/** Nothing to give back, since `kmalloc` gives nothing. */
void kfree(void *p)
{
    (void)p;
}

#define IMAGE_BYTES 65536u
static uint8_t image[IMAGE_BYTES];
static struct vfs_mount mount, other_mount;
static block_device_t disk;
/* What a loop device has below it when its file is on another's volume. */
static block_device_t under_loop;
/* A file as a mount's operations are given it, whatever the place its node has
   in the image now. */
struct file_record {
    uint64_t at;
};
static struct file_record records[3];
static uint32_t record_count;

/** The phase of a file in the fixture's production boot image. */
static uint32_t root_phase(void *handle)
{
    return krffs_file_phase(krffs_root_region(), ((struct file_record *)handle)->at);
}

static const struct vfs_ops root_ops = {.phase = root_phase};
const struct vfs_type vfs_krffs_type = {"krffs", 0, &root_ops};
/* Mounted KRFFS, `mount(2)`'s type, apart from the boot root's. */
const struct vfs_type vfs_krffs_volume_type = {"krffs", 0, &root_ops};
/* A type that keeps its files in whole blocks, as ext2 does. */
static const struct vfs_ops block_ops = {0};
static const struct vfs_type block_type = {"ext2", 0, &block_ops};
/* The one thread, which runs the kernel's works too, and whether it does. */
static process_t thread;
struct percpu cpu_table[NR_CPUS] = {{.current = &thread}};
static int in_works;
static struct file_record *image_file;
static uint64_t original;
/* What runs while the attachment waits for the namespace lock. */
static void (*waiting)(void);
/* The failed checks, the namespace lock's depth, the open handles, the
   published descriptions, the active resolver operations, whether the
   writer's descriptor is busy, and the resolutions. */
static int failures, depth, opened, refs, active, busy, resolves;
/* The faults a row sets: an open's error, a sync's error, a path resolving
   on another mount, a missing path, a shared mapping of the file, and a
   shared mapping made during the sync. */
static int open_error, sync_error, switch_mount, missing, mapped, map_in_sync;
/* The failed write-backs of the file, and those a sync has reported. */
static uint32_t file_errors, file_reported;
/* Whether the disk under the file refuses each write of it, which then fails
   and is an error of the file; and whether the file is on a type whose writes
   wait for the disk. */
static int write_refused, write_waits;
/* The file's inode number, past 32 bits as a FUSE daemon may give one. */
#define FILE_INO (((uint64_t)7 << 32) | 5u)
static char payload[4096], replacement[512], output[512];
/* The walk sequence, which each modelled change of what a path names moves. */
static uint64_t seq_now;

/** Count a failed check and print `what`. */
static void check(int ok, const char *what)
{
    if (!ok) {
        printf("loop-attach-hosttest: fail: %s\n", what);
        failures++;
    }
}

/** The kernel log; the records are dropped. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    (void)format;
}

/** The console; output is dropped. */
void console_printf(const char *format, ...)
{
    (void)format;
}

/** Supply a fixed timestamp. */
void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = 1;
    *nanoseconds = 0;
}

/** The stamp of the last walk: the modelled sequence, checked. */
void vfs_stamp_get(struct vfs_stamp *st)
{
    st->seq = seq_now;
    st->on = 1;
}

/** Whether no modelled change came since the stamp `st`. */
int vfs_stamp_still(const struct vfs_stamp *st)
{
    return st->seq == seq_now;
}

/* Another thread has the file's lock; and the times reclaim was told that a
   short wait may give it what it passed by. */
static int taken, passes;

/** Take the lock of the file for reclaim, unless another has it. */
int vfs_node_trylock(const struct vfs_ref *ref)
{
    if (taken) {
        return 0;
    }
    vfs_ns_lock(ref->mnt);
    return 1;
}

/** Give back the hold of `vfs_node_trylock`. */
void vfs_node_untry(const struct vfs_ref *ref)
{
    vfs_ns_unlock(ref->mnt);
}

/** Count what reclaim passed by. */
void mem_reclaim_busy(void)
{
    passes++;
}

/** Finish the waiting writer before granting the attachment's lock. */
void vfs_ns_lock(struct vfs_mount *mnt)
{
    void (*run)(void) = waiting;

    check(mnt == (switch_mount ? &other_mount : &mount), "attachment locks the resolved mount");
    waiting = NULL;
    if (run) {
        check(depth == 1 && busy, "writer holds the lock before attachment waits");
        run();
        check(depth == 0 && !busy, "writer releases the lock before attachment resumes");
    }
    depth++;
}

/** Check lock balance. */
void vfs_ns_unlock(struct vfs_mount *mnt)
{
    check((mnt == &mount || mnt == &other_mount) && depth > 0, "namespace lock is balanced");
    depth--;
}

/** The record of the file at `path`, which the production KRFFS walker finds,
 * made at its first lookup; NULL for none. */
static struct file_record *record_of(const char *path)
{
    uint64_t at = krffs_walk(krffs_root_region(), path);
    uint32_t i;

    if (at == KRFFS_NO_NODE) {
        return NULL;
    }
    for (i = 0; i < record_count; i++) {
        if (records[i].at == at) {
            return &records[i];
        }
    }
    records[record_count].at = at;
    return &records[record_count++];
}

/** Resolve through the production KRFFS path walker. */
int vfs_resolve(const struct vfs_ref *start, const char *path, int flags, struct vfs_ref *out,
                char *leaf, uint32_t cap)
{
    (void)start;
    (void)flags;
    (void)leaf;
    (void)cap;
    resolves++;
    if (missing) {
        return -ENOENT;
    }
    out->node = record_of(path);
    out->mnt = switch_mount ? &other_mount : &mount;
    if (!out->node) {
        return -ENOENT;
    }
    active++;
    return 0;
}

/** No row attaches by descriptor: entering a mount for one fails. */
int vfs_enter_held(struct vfs_mount *mnt)
{
    (void)mnt;
    check(0, "no row attaches a loop device by descriptor");
    return -EBUSY;
}

/** No row attaches by descriptor, so nothing holds a node here. */
void vfs_ref_hold(const struct vfs_ref *ref)
{
    (void)ref;
    check(0, "no row attaches a loop device by descriptor");
}

/** Release a resolver's active operation. */
void vfs_ref_release(struct vfs_ref *ref)
{
    check(ref->mnt != NULL && active > 0, "resolution reference is balanced");
    active--;
}

/** End a resolver operation after transfer to the loop description. */
void vfs_leave(struct vfs_mount *mnt)
{
    (void)mnt;
    check(active > 0, "publication ends an active operation");
    active--;
}

/** Read a file's attributes from its node's header. */
int vfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    krffs_node_t head;

    (void)mnt;
    k_memset(st, 0, sizeof(*st));
    if (krffs_head(krffs_root_region(), ((struct file_record *)node)->at, &head) != 0) {
        return -EIO;
    }
    st->mode = KRFFS_IS_DIR(head.mode) ? 0040000u : 0100000u;
    st->size = head.data_size;
    st->ino = FILE_INO;
    return 0;
}

/** Open a file, whose handle is its record too; fails with `open_error` when it
 * is set. */
int vfs_open_node(struct vfs_mount *mnt, void *node, int flags, void **handle)
{
    (void)mnt;
    (void)flags;
    if (open_error) {
        return open_error;
    }
    *handle = node;
    opened++;
    return 0;
}

/** Release an opened handle. */
void vfs_release(struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    (void)handle;
    check(opened > 0, "open handle is balanced");
    opened--;
}

/** Count the published description. */
void vfs_desc_open(struct vfs_mount *mnt)
{
    (void)mnt;
    refs++;
}

/** Start a description's cursors into the write-back errors at none,
 * which no row reports. */
void vfs_wb_err_sample(struct vfs_mount *mnt, uint32_t *file, uint32_t *fs)
{
    (void)mnt;
    *file = 0;
    *fs = 0;
}

/** Start a cursor into the file's own write-back errors at the last one that
 * a sync has reported. */
uint32_t vfs_ino_err_sample(struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    check(ino == FILE_INO, "the cursor is the attached file's");
    return file_reported;
}

/** Report a failed write-back of the file that `*seen` has not seen, once. */
int vfs_ino_err_check(struct vfs_mount *mnt, uint64_t ino, uint32_t *seen)
{
    int rc = *seen != file_errors ? -ENOSPC : 0;

    (void)mnt;
    check(ino == FILE_INO, "the errors asked for are the attached file's");
    *seen = file_reported = file_errors;
    return rc;
}

/** The errors of the file `node` under the number it has now, which is the one
 * it was attached with. */
int vfs_node_err_check(struct vfs_mount *mnt, void *node, uint64_t ino, uint32_t *seen)
{
    check(node != NULL, "the errors asked for are a file's that is held");
    return vfs_ino_err_check(mnt, ino, seen);
}

/** Close the published description. The last put of a removed file asks its
 * disk for blocks, and one that sleeps its caller takes only a thread in a
 * call, which a work's is while it is marked so. */
void vfs_desc_close(struct vfs_mount *mnt, void *node, void *handle)
{
    (void)node;
    check(!in_works || thread.in_syscall, "late: a work lets the file go as a thread in a call");
    vfs_release(mnt, handle);
    refs--;
}

/* What another thread does while a read of the file sleeps, while a sync of it
 * does, and while the cache's farewell to the device does, once each. */
static void (*in_read)(void), (*in_sync)(void), (*in_farewell)(void);

/** Run what `*hook` names, once. */
static void run_hook(void (**hook)(void))
{
    void (*run)(void) = *hook;

    *hook = NULL;
    if (run) {
        run();
    }
}

/* The reads or writes of the file, and the syncs of it, that find no memory
   before one does, and whether the kernel says that it refused some, and not a
   daemon of FUSE; the bytes one call moves at most, or 0 for all. */
static int refusals, sync_refusals, unmarked;
static uint32_t piece;
/* The waits for memory a transfer made, those of a caller that is dying, which
   end at once (`dying`), and the ticks it slept then. What runs in a wait. */
static int memory_waits, dying, turns;
static void (*in_wait)(void);

/** Whether a call that `*left` refusals await finds no memory. */
static int refused(int *left)
{
    if (*left == 0) {
        return 0;
    }
    (*left)--;
    thread.call_refused = unmarked ? 0 : CALL_REFUSED;
    return 1;
}

/** The wait of a call that was refused memory, made with no lock of the file
 * held, and inside a transfer. */
int mem_call_wait(uint64_t *since)
{
    (void)since;
    check(depth == 0 && thread.device_io == 1,
          "a transfer waits for memory with the file's lock let "
          "go");
    memory_waits++;
    run_hook(&in_wait);
    return !dying;
}

/** No memory group of the model is at a limit. */
int mem_limit_room(void)
{
    return 0;
}

/** Count a tick's sleep. */
void mem_reclaim_turn(void)
{
    turns++;
}

/** Interrupts are on, and threads sleep in this model. */
int kirq_enabled(void)
{
    return 1;
}

/** `kirq_enabled`. */
int sched_is_enabled(void)
{
    return 1;
}

/* The mount that has the bytes of the file, when the file's own is an
   overlay's, or NULL. */
static struct vfs_mount *behind;

/** The file behind that of an overlay, which has the same handle here. */
int vfs_behind(const struct vfs_mount **mnt, void **handle)
{
    (void)handle;
    if (!behind || *mnt == behind) {
        return 0;
    }
    *mnt = behind;
    return 1;
}

/** Read through the production interface. */
int32_t vfs_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset)
{
    (void)mnt;
    run_hook(&in_read);
    count = piece && count > piece ? piece : count;
    if (offset != 0 && refused(&refusals)) {
        return -ENOMEM;
    }
    return krffs_read_at(krffs_root_region(), ((struct file_record *)handle)->at, buf, count,
                         (uint32_t)offset);
}

/** Write through the production interface, which keeps the record at the place
 * the file has. */
int32_t vfs_write(struct vfs_mount *mnt, void *handle, const void *buf, uint32_t count,
                  uint64_t offset)
{
    struct file_record *f = handle;

    (void)mnt;
    if (write_refused) {
        file_errors++;
        return -EIO;
    }
    count = piece && count > piece ? piece : count;
    if (offset != 0 && refused(&refusals)) {
        return -ENOMEM;
    }
    return krffs_write_at(krffs_root_region(), &f->at, buf, count, (uint32_t)offset);
}

/** Whether a write of the file waits for its disk. */
int vfs_write_waits(const struct vfs_mount *mnt)
{
    (void)mnt;
    return write_waits;
}

/** Sync the backing file and return `sync_error`; with `map_in_sync` the
 * file is mapped shared during the sync, as another process could map it. */
int vfs_fsync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    (void)mnt;
    (void)handle;
    (void)seen;
    if (map_in_sync) {
        mapped = 1;
    }
    run_hook(&in_sync);
    return refused(&sync_refusals) ? -ENOMEM : sync_error;
}

/* The file is on a mount with `sync`, and the fdatasyncs it was asked for. */
static int mount_syncs, data_syncs;

/** Whether a write to the file ends with its fdatasync. */
int vfs_write_syncs(const struct vfs_mount *mnt, void *handle)
{
    (void)mnt;
    (void)handle;
    return mount_syncs;
}

/** Count the fdatasync of the backing file, with no lock of it held, and
 * return `sync_error`. */
int vfs_fdatasync(struct vfs_mount *mnt, void *handle, uint32_t *seen)
{
    (void)mnt;
    (void)handle;
    (void)seen;
    check(depth == 0, "the file is synced with its lock let go");
    data_syncs++;
    return refused(&sync_refusals) ? -ENOMEM : sync_error;
}

/** Report whether a shared mapping has the file's pages in memory. */
int filemap_disk_shared_mapped(const struct vfs_mount *mnt, uint64_t ino)
{
    (void)mnt;
    (void)ino;
    return mapped;
}

/** No file of the model is in memory: nothing maps its own pages. */
int filemap_memory_shared_writable(const struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    return 0;
}

/** No row keeps resident file pages for a private mapping. */
void filemap_disk_written(const struct vfs_mount *mnt, uint64_t ino, uint64_t off, const void *buf,
                          uint32_t len)
{
    (void)mnt;
    (void)ino;
    (void)off;
    (void)buf;
    (void)len;
}

/** Report the modeled writer's descriptor state. */
int fd_node_busy(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    return busy;
}

/* A writable attachment's reservation of its file (`wres`), which no row
 * judges: one description stands for every attachment's. */
static struct open_file reservation;

struct open_file *fd_ofd_new(void)
{
    return &reservation;
}

int fd_ofd_access(struct open_file *ofd, const struct vfs_ref *ref, int access)
{
    (void)ofd;
    (void)ref;
    (void)access;
    return 0;
}

void fd_ofd_unref(struct open_file *ofd)
{
    (void)ofd;
}

/** The mount itself: these rows have no bind mounts. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m;
}

/** No interrupt comes in these rows; the mask is not modelled. */
uint32_t kirq_save(void)
{
    return 0;
}

/** Nothing to put back. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

/** The medium of a file never goes in these rows. */
int vfs_mount_gone(const struct vfs_mount *mnt)
{
    (void)mnt;
    return 0;
}

/* The buffers of a loop device in the model's cache: those a thread holds,
 * those dirty that nobody holds, and what a thread does behind a detach's
 * look at the cache, a hold and dirty blocks that come with the first answer
 * of `bcache_invalidate` that finds none. */
static int held, dirty, late_held, late_dirty;

/** The buffers of the device that a thread holds, which only the held rows
 * have. */
int bcache_device_holds(block_device_t *dev)
{
    (void)dev;
    return held;
}

/** No loop cache buffer is dirty in these rows, so that a sync is the flush of
 * a device marked unflushed. */
int bcache_sync(block_device_t *dev)
{
    return block_flush_skips(dev) ? 0 : dev->flush(dev, NULL);
}

/** Drop the device's buffers, or -EBUSY while one is held or dirty; the
 * answer that finds none brings what `held_behind_row` set to come behind
 * it. */
int bcache_invalidate(block_device_t *dev)
{
    (void)dev;
    if (held || dirty) {
        return -EBUSY;
    }
    held = late_held;
    dirty = late_dirty;
    late_held = late_dirty = 0;
    return 0;
}

/** Give up the device's dirty buffers and count them; a held one stays
 * until its holder lets it go. */
int bcache_drop(block_device_t *dev)
{
    int dropped = dirty;

    (void)dev;
    dirty = 0;
    return dropped;
}

/** The cache's farewell to a device, which sleeps: a buffer that a thread holds
 * stays until its release, and no row has a dirty one then. */
void bcache_device_gone(block_device_t *dev)
{
    (void)dev;
    run_hook(&in_farewell);
}

/** The clock of the works, which stands still: none waits for a time. */
uint64_t rtc_ticks_now(void)
{
    return 0;
}

/** Make an image file followed by a file that prevents in-place growth. */
static void reset(void)
{
    krffs_node_t *root = (krffs_node_t *)image;
    krffs_node_t *free_node = (krffs_node_t *)(image + sizeof(*root));

    k_memset(image, 0, sizeof(image));
    k_memset(loops, 0, sizeof(loops));
    root->magic = free_node->magic = KRFFS_FILE_SYSTEM_MAGIC;
    root->type = KRFFS_ROOT_NODE;
    root->id = KRFFS_ROOT_ID;
    root->mode = KRFFS_S_IFDIR | 0755;
    root->size = free_node->previous_node_size = sizeof(*root);
    root->previous_node_size = free_node->size = IMAGE_BYTES - sizeof(*root);
    free_node->type = KRFFS_FREE_NODE;
    check(init_krffs(image, sizeof(image)) == 0, "initialize the KRFFS root");
    k_memset(payload, 0x31, sizeof(payload));
    k_memset(replacement, 0x72, sizeof(replacement));
    check(krffs_create_at(&krffs_root_mount, "/image") == 0, "create the backing file");
    record_count = 0;
    image_file = record_of("/image");
    check(vfs_write(&mount, image_file, payload, 512, 0) == 512, "write the backing file");
    original = image_file->at;
    check(krffs_create_at(&krffs_root_mount, "/blocker") == 0, "create the adjacent file");
    check(vfs_write(&mount, record_of("/blocker"), replacement, 512, 0) == 512,
          "write the adjacent file");
    mount.type = &vfs_krffs_type;
    mount.dev = &disk;
    k_memset(&disk, 0, sizeof(disk));
    held = dirty = late_held = late_dirty = 0;
    depth = opened = refs = active = busy = resolves = 0;
    open_error = sync_error = switch_mount = missing = mapped = map_in_sync = 0;
    file_errors = file_reported = 0;
    mount_syncs = data_syncs = 0;
    write_refused = write_waits = 0;
    refusals = sync_refusals = unmarked = memory_waits = dying = turns = 0;
    piece = 0;
    behind = NULL;
    waiting = in_read = in_sync = in_farewell = in_wait = NULL;
    works_pass();
}

/** Complete relocation while attachment waits, then release the writer. */
static void move_file(void)
{
    check(vfs_write(&mount, image_file, payload, sizeof(payload), 0) == sizeof(payload) &&
              image_file->at != original &&
              ((krffs_node_t *)(image + original))->type == KRFFS_FREE_NODE,
          "writer relocates and frees the old extent during lock wait");
    busy = 0;
    vfs_ns_unlock(&mount);
}

/** Reuse the freed location and require loop I/O to retain the image. */
static void relocation_row(void)
{
    struct file_record *reused;
    block_device_t *loop;
    int rc;

    reset();
    depth = busy = 1;
    waiting = move_file;
    rc = loop_attach(0, "/image", 1);
    check(rc == 0, "attachment succeeds after the writer completes");
    check(resolves == 1 && loops[0].node == image_file && loops[0].handle == image_file,
          "attachment keeps the file it found, whose move changes no name");
    check(krffs_create_at(&krffs_root_mount, "/replacement") == 0, "reuse the released extent");
    reused = record_of("/replacement");
    check(vfs_write(&mount, reused, replacement, 512, 0) == 512 && reused->at == original,
          "another file occupies the old backing location");
    loop = loop_attached_at(0);
    check(loop && loop->sector_count == sizeof(payload) / 512,
          "attachment uses the relocated file's size");
    check(loop && loop->read(loop, 0, 1, output) == 0 && memcmp(output, payload, 512) == 0,
          "loop read avoids the reused old extent");
    k_memset(output, 0x55, sizeof(output));
    check(loop && loop->write(loop, 0, 1, output) == 0 && loops[0].in_flight == 0,
          "loop writes the relocated image and ends its transfer");
    check(vfs_read(&mount, reused, output, 512, 0) == 512 && memcmp(output, replacement, 512) == 0,
          "loop write preserves the replacement file");
    check(loop_detach(0) == 0 && !depth && !opened && !refs && !active,
          "detach releases the relocated attachment");
}

/** The disk-root fixture writes directly to its image. */
static int root_flush(void)
{
    return 0;
}

/** Publish the relocated file's sector phase, then reuse the slot on RAM. */
static void phase_row(void)
{
    block_device_t *loop;
    uint32_t phase;

    reset();
    check(init_krffs_disk_root(image, sizeof(image), BLOCK_SECTOR_SIZE, root_flush, NULL) == 0,
          "phase: mount the backing image as a disk root");
    depth = busy = 1;
    waiting = move_file;
    check(loop_attach(0, "/image", 1) == 0, "phase: attach the relocated file");
    loop = loop_attached_at(0);
    phase = (uint32_t)(image_file->at + sizeof(krffs_node_t)) % BLOCK_SECTOR_SIZE;
    check(phase != 0 && loop && loop->sector_phase == phase,
          "phase: publish the relocated data's offset within the disk sector");
    check(loop_detach(0) == 0, "phase: detach the disk image");
    check(init_krffs(image, sizeof(image)) == 0 && loop_attach(0, "/image", 1) == 0,
          "phase: reuse the slot for a RAM image");
    loop = loop_attached_at(0);
    check(loop && loop->sector_phase == 0, "phase: the reused slot is aligned");
    check(loop_detach(0) == 0, "phase: detach the RAM image");
}

/**
 * A loop device over a file of the boot root, which has no device, so the
 * device has no `backing`, and a second one over a file of a volume on the
 * first. With a phase under it the second is refused with ELOOP, since the
 * cache blocks of the volume between them do not begin on sectors of the
 * medium and the second device's phase could not place their edges; with
 * none it is refused while that volume is KRFFS, whose relocation could move
 * the file off its phase, and attached on one that keeps files in whole
 * blocks, as on Linux.
 */
static void nested_row(void)
{
    static struct vfs_mount bound;
    block_device_t *first;

    reset();
    mount.dev = NULL;
    check(loop_attach(0, "/image", 1) == 0 && loop_attached_at(0) &&
              loop_attached_at(0)->backing == NULL,
          "nested: a loop device over the boot root has no backing");
    first = loop_attached_at(0);
    mount.dev = first;
    first->sector_phase = 16;
    check(loop_attach(1, "/blocker", 1) == -ELOOP && !loops[1].used,
          "nested: a loop device over a file on a device with a phase is refused");
    first->sector_phase = 0;
    check(loop_attach(1, "/blocker", 1) == -ELOOP && !loops[1].used,
          "nested: a loop device over a KRFFS file on a loop device is refused");
    mount.type = &vfs_krffs_volume_type;
    check(loop_attach(1, "/blocker", 1) == -ELOOP && !loops[1].used,
          "nested: a loop device over a mounted KRFFS volume's file on a loop device is refused");
    mount.type = &block_type;
    bound.type = &vfs_krffs_volume_type;
    mount.bind_of = &bound;
    check(loop_attach(1, "/blocker", 1) == -ELOOP && !loops[1].used,
          "nested: a loop device over a file through a bind of KRFFS on a loop device is refused");
    mount.bind_of = NULL;
    check(loop_attach(1, "/blocker", 1) == 1 && loop_attached_at(1) &&
              loop_attached_at(1)->backing == first,
          "nested: a loop device over a block file system's file on a device of phase 0 "
          "is attached");
    check(loop_detach(1) == 0, "nested: the second detaches");
    mount.type = &vfs_krffs_type;
    mount.dev = NULL;
    check(loop_detach(0) == 0 && !depth && !opened && !refs && !active,
          "nested: the first detaches whole");
}

/** Model a path that now resolves on another mount, a change of what it
 * names. */
static void change_mount(void)
{
    seq_now++;
    busy = 0;
    vfs_ns_unlock(&mount);
    switch_mount = 1;
}

/** Model a path removed while attachment waits. */
static void remove_path(void)
{
    seq_now++;
    missing = 1;
    busy = 0;
    vfs_ns_unlock(&mount);
}

/** A path that resolves on another mount once the attachment holds the
 * first mount's lock is walked again, and the file it names now is attached
 * under the other mount's lock. */
static void moved_row(void)
{
    reset();
    other_mount.type = &vfs_krffs_type;
    other_mount.dev = &disk;
    depth = busy = 1;
    waiting = change_mount;
    check(loop_attach(0, "/image", 1) == 0 && resolves == 2 && loops[0].mnt == &other_mount,
          "a path that moved to another mount is walked again and attached there");
    check(loop_detach(0) == 0 && !depth && !opened && !refs && !active,
          "detach releases the attachment on the other mount");
}

/** Check cleanup after each failing step under the namespace lock: a path
 * that went, an open or a sync that failed, a writer in flight, and a
 * shared mapping of the file made before the attach or while its sync
 * slept. */
static void error_rows(void)
{
    int row;

    for (row = 1; row < 7; row++) {
        int expected = -EBUSY;

        reset();
        if (row == 1) {
            depth = busy = 1;
            waiting = remove_path;
            expected = -ENOENT;
        } else if (row == 2) {
            open_error = expected = -EACCES;
        } else if (row == 3) {
            sync_error = expected = -EIO;
        } else if (row == 4) {
            busy = 1;
        } else if (row == 5) {
            mapped = 1;
        } else {
            map_in_sync = 1;
        }
        check(loop_attach(0, "/image", 1) == expected,
              "attachment returns the failing step's error");
        check(!loops[0].used && !depth && !opened && !refs && !active,
              "failed attachment releases locks and references");
    }
}

/** A write-back of the file that failed, and whose pages were not kept, as on
 * FUSE, fails the next flush of the device alone, though the sync itself has
 * nothing left that fails; one that nobody was told of before the attachment
 * fails that, and one already told does not. */
static void flush_row(void)
{
    block_device_t *loop;

    reset();
    file_errors = 1;
    check(loop_attach(0, "/image", 1) == -ENOSPC && !loops[0].used && !opened && !refs,
          "flush: a lost write nobody was told of fails the attachment");
    check(loop_attach(0, "/image", 1) == 0, "flush: a lost write told before does not");
    loop = loop_attached_at(0);
    check(loop && loop->flush(loop, NULL) == 0, "flush: a flush with nothing lost succeeds");
    file_errors++;
    check(loop && loop->flush(loop, NULL) == -EIO, "flush: a lost write of the file fails a flush");
    check(loop && loop->flush(loop, NULL) == 0, "flush: the flush after it succeeds");
    check(loops[0].in_flight == 0 && loop_detach(0) == 0 && !depth && !opened && !refs && !active,
          "flush: the attachment detaches whole");
}

/** A write that the disk under the file refuses fails, where the file's type
 * waits for its disk, and the flush after it has nothing more to say; a
 * write-back lost behind it still fails one. On a type that does not wait, the
 * flush says it too, since the error may be of a write answered before. */
static void refused_write_row(void)
{
    static uint8_t sector[BLOCK_SECTOR_SIZE];
    block_device_t *loop;

    reset();
    check(loop_attach(0, "/image", 1) == 0, "refused write: the image attaches");
    loop = loop_attached_at(0);
    write_refused = write_waits = 1;
    check(loop && loop->write(loop, 0, 1, sector) == -EIO, "refused write: the write fails");
    write_refused = 0;
    check(loop && loop->flush(loop, NULL) == 0, "refused write: the flush after it does not");
    file_errors++;
    check(loop && loop->flush(loop, NULL) == -EIO && loop->flush(loop, NULL) == 0,
          "refused write: a write-back lost later fails one flush");
    write_refused = 1;
    write_waits = 0;
    check(loop && loop->write(loop, 0, 1, sector) == -EIO,
          "refused write: so does one that waits not");
    write_refused = 0;
    check(loop && loop->flush(loop, NULL) == -EIO && loop->flush(loop, NULL) == 0,
          "refused write: whose error a flush tells once");
    check(loop_detach(0) == 0 && !depth && !opened && !refs && !active,
          "refused write: the attachment detaches whole");
}

/** A write to a device over a file on a mount with `sync` is answered once the
 * file's fdatasync has ended, and with an error when that or a write-back
 * before it failed; one on another mount leaves the sync to the flush. */
static void sync_mount_row(void)
{
    static uint8_t sector[BLOCK_SECTOR_SIZE];
    block_device_t *loop;

    reset();
    check(loop_attach(0, "/image", 1) == 0, "sync mount: the image attaches");
    loop = loop_attached_at(0);
    check(loop && loop->write(loop, 0, 1, sector) == 0 && data_syncs == 0 && loop->unflushed,
          "sync mount: a write on another mount leaves the sync to the flush");
    mount_syncs = 1;
    check(loop && loop->write(loop, 0, 1, sector) == 0 && data_syncs == 1,
          "sync mount: a write ends with the file's fdatasync");
    file_errors++;
    check(loop && loop->write(loop, 0, 1, sector) == -EIO && data_syncs == 2,
          "sync mount: a write-back that failed fails the write after it");
    sync_error = -ENOSPC;
    check(loop && loop->write(loop, 0, 1, sector) == -EIO && data_syncs == 3,
          "sync mount: a sync that fails fails the write");
    sync_error = 0;
    check(loop && loop->write(loop, 0, 1, sector) == 0 && loops[0].in_flight == 0,
          "sync mount: the write after it is answered");
    check(loop_detach(0) == 0 && !depth && !opened && !refs && !active,
          "sync mount: the attachment detaches whole");
}

/** Model a medium that is pulled while a transfer waits for memory. */
static void medium_goes(void)
{
    loops[0].dev.flags |= BLOCK_GONE;
}

/** The image of 4 KiB attached for a row of a want of memory, `why`, whose
 * calls move 1 KiB at a time. */
static block_device_t *memory_loop(const char *why)
{
    reset();
    check(vfs_write(&mount, image_file, payload, sizeof(payload), 0) == sizeof(payload) &&
              loop_attach(0, "/image", 1) == 0,
          why);
    piece = 1024;
    return loop_attached_at(0);
}

/** A transfer that finds no memory waits and goes on where it was, in the read,
 * the write and either sync, with the marks of its caller's call as they were.
 */
static void memory_row(void)
{
    static uint8_t out[4096], in[4096];
    block_device_t *loop = memory_loop("memory: the image attaches");
    uint32_t i;

    for (i = 0; i < sizeof(out); i++) {
        out[i] = (uint8_t)(i + (i >> 8));
    }
    thread.call_refused = CALL_PAGE;
    thread.heap_refused = 3;
    thread.frame_refused = 1;
    refusals = 3;
    check(loop->write(loop, 0, 8, out) == 0 && memory_waits == 3 && refusals == 0,
          "memory: a write asks again for what it found no memory for");
    refusals = 2;
    check(loop->read(loop, 0, 8, in) == 0 && memory_waits == 5 && memcmp(in, out, sizeof(in)) == 0,
          "memory: a read does too, and finds every byte of the write");
    sync_refusals = 2;
    check(loop->flush(loop, NULL) == 0 && memory_waits == 7 && !loop->unflushed,
          "memory: so does a flush");
    mount_syncs = sync_refusals = 1;
    check(loop->write(loop, 0, 1, out) == 0 && memory_waits == 8 && data_syncs == 2,
          "memory: and the sync of a write on a mount with sync");
    check(thread.call_refused == CALL_PAGE && thread.heap_refused == 3 &&
              thread.frame_refused == 1 && thread.device_io == 0 && turns == 0,
          "memory: the marks of the caller's own call stay");
    thread.call_refused = thread.heap_refused = thread.frame_refused = 0;
    check(loop_detach(0) == 0 && !opened && !refs, "memory: the attachment detaches whole");
}

/** The write of a caller that is dying waits a tick each time and is made. An
 * ENOMEM that no refusal of the kernel's stands for, and one of a medium that
 * is gone, is an error. */
static void memory_end_row(void)
{
    static uint8_t out[4096];
    block_device_t *loop = memory_loop("memory's end: the image attaches");

    dying = 1;
    refusals = 2;
    check(loop->write(loop, 0, 8, out) == 0 && turns == 2,
          "memory's end: the write of a caller that is dying is made");
    memory_waits = 0;
    unmarked = refusals = 1;
    check(loop->write(loop, 0, 8, out) == -EIO && memory_waits == 0,
          "memory's end: another's ENOMEM is an error at once");
    unmarked = 0;
    refusals = 100;
    in_wait = medium_goes;
    check(loop->write(loop, 0, 8, out) == -EIO && memory_waits == 1,
          "memory's end: the wait ends with the medium");
    loops[0].dev.flags &= ~BLOCK_GONE;
    check(loop_detach(0) == 0 && !opened && !refs, "memory's end: the attachment detaches whole");
}

/** A write or a flush of reclaim's (`device_try`) that would wait, for the
 * file's lock or for memory, or that is to a device over another loop device's
 * volume, is put off with -EAGAIN; the same from anybody else, or from reclaim
 * inside another device's transfer, is made. */
static void reclaim_row(void)
{
    static uint8_t out[4096];
    block_device_t *loop = memory_loop("reclaim: the image attaches");
    uint32_t writes = loops[0].writes;

    passes = 0;
    thread.device_try = 1;
    taken = 1;
    check(loop->write(loop, 0, 8, out) == -EAGAIN && passes == 1 && loops[0].writes == writes &&
              loop_file_busy(loop),
          "reclaim: a write is put off while another has the file's lock");
    thread.device_io = 1;
    check(loop->write(loop, 0, 8, out) == 0 && passes == 1,
          "reclaim: but not one inside another device's transfer");
    thread.device_io = 0;
    taken = 0;
    check(loop->write(loop, 0, 8, out) == 0 && passes == 1 && !loop_file_busy(loop),
          "reclaim: with the lock free it is made");
    refusals = 1;
    check(loop->write(loop, 0, 8, out) == -EAGAIN && passes == 2 && loop->unflushed,
          "reclaim: a write that finds no memory is put off, a part of it made");
    refusals = 0;
    sync_refusals = 1;
    check(loop->flush(loop, NULL) == -EAGAIN && passes == 3 && loop->unflushed,
          "reclaim: so is a flush");
    mount_syncs = sync_refusals = 1;
    check(loop->write(loop, 0, 1, out) == -EAGAIN && passes == 4,
          "reclaim: and a write whose sync finds none");
    mount_syncs = 0;
    under_loop.flags = BLOCK_CALLER_SYNC;
    loop->backing = &under_loop;
    check(loop->write(loop, 0, 8, out) == -EAGAIN && loop->flush(loop, NULL) == -EAGAIN &&
              passes == 6,
          "reclaim: a device over another loop device's volume is left to the flusher");
    thread.device_try = 0;
    check(loop->write(loop, 0, 8, out) == 0 && loop->flush(loop, NULL) == 0 && passes == 6,
          "reclaim: which writes it");
    loop->backing = &disk;
    check(memory_waits == 0 && turns == 0 && loops[0].in_flight == 0,
          "reclaim: nothing waited, and no transfer is left in flight");
    check(loop_detach(0) == 0 && !opened && !refs, "reclaim: the attachment detaches whole");
}

/** A device over a file whose syncs have come to fail, as those of a volume
 * that stopped at an error do for good, is detached all the same, and lets go
 * of the file. */
static void failed_file_row(void)
{
    static uint8_t sector[BLOCK_SECTOR_SIZE];
    block_device_t *loop;

    reset();
    check(loop_attach(0, "/image", 1) == 0, "failed file: it attaches");
    loop = loop_attached_at(0);
    check(loop && loop->write(loop, 0, 1, sector) == 0 && loop->unflushed,
          "failed file: a write is answered");
    sync_error = -EIO;
    check(loop && loop->flush(loop, NULL) == -EIO && loop->flush(loop, NULL) == -EIO,
          "failed file: every flush fails");
    check(loop_detach(0) == 0 && !loops[0].used && !depth && !opened && !refs && !active,
          "failed file: the device detaches whole");
}

/**
 * A thread of the cache holds a block of the device, on its way to write it
 * and not yet inside the device, when the medium under the file goes. The
 * settle and a detach by hand let the file go and keep the slot, so that no
 * file is attached there until the block is let go: the holder's write is
 * refused, where it would have gone into the file attached next.
 */
static void held_gone_row(void)
{
    struct file_record *blocker;
    block_device_t *loop;

    reset();
    blocker = record_of("/blocker");
    check(loop_attach(0, "/image", 1) == 0, "held: the image attaches");
    loop = loop_attached_at(0);
    held = 1;
    loop_device_gone(&disk);
    check(loop_control_ioctl(LOOP_CTL_GET_FREE, 0) == 1 && loops[0].used && !opened && !refs,
          "held: a settle lets the file of a gone device go and keeps the slot of a held block");
    check(loop_attach(0, "/blocker", 1) == -EBUSY, "held: no file is attached at the kept slot");
    check(loop && loop->write(loop, 0, 1, payload) == -EIO, "held: the holder's write is refused");
    check(vfs_read(&mount, blocker, output, 512, 0) == 512 && memcmp(output, replacement, 512) == 0,
          "held: the held block is not written into another file");
    check(loop_detach(0) == -EBUSY && loops[0].used, "held: a detach by hand keeps the slot too");
    held = 0;
    check(loop_control_ioctl(LOOP_CTL_GET_FREE, 0) == 0 && !loops[0].used,
          "held: the slot is free once the block is let go");
    check(loop_attach(0, "/blocker", 1) == 0 && loop_detach(0) == 0 && !loops[0].used,
          "held: another file attaches there then, and detaches");
    check(!depth && !opened && !refs && !active, "held: nothing is left of either attachment");
}

/** The same block, held when a detach by hand is the first to release the
 * device whose medium went: the file is let go, the slot is kept and the
 * detach answers EBUSY, and the detach after the block is let go frees it. */
static void held_detach_row(void)
{
    reset();
    check(loop_attach(0, "/image", 1) == 0, "held: the image attaches again");
    held = 1;
    loop_device_gone(&disk);
    check(loop_detach(0) == -EBUSY && loops[0].used && !opened && !refs,
          "held: a detach by hand of a gone device lets the file go and keeps the slot");
    held = 0;
    check(loop_detach(0) == 0 && !loops[0].used, "held: the next detach frees the slot");
}

/** A block taken, and two dirtied, behind the look at the cache of a detach
 * of a device whose medium is there: the detach lets the file go and answers
 * 0, gives up the dirty blocks, which have nowhere to be written, and keeps
 * the slot until the held one is let go. */
static void held_behind_row(void)
{
    reset();
    check(loop_attach(0, "/image", 1) == 0, "held: the image attaches a third time");
    late_held = 1;
    late_dirty = 2;
    check(loop_detach(0) == 0 && !loop_attached_at(0) && !opened && !refs,
          "held: a detach that a block is taken behind lets the file go");
    check(loops[0].used && dirty == 0,
          "held: it keeps the slot, and gives up the blocks dirtied behind it");
    check(loop_attach(0, "/blocker", 1) == -EBUSY, "held: no file is attached at that slot");
    held = 0;
    check(loop_attach(0, "/blocker", 1) == 0 && loop_detach(0) == 0 && !loops[0].used,
          "held: the attach after the block is let go frees the slot and takes it");
    check(!depth && !opened && !refs && !active, "held: nothing is left of the attachments");
}

/** A device whose medium went under a mount lets its file go with the last
 * mount, and one whose node alone is open with the close or a work before it,
 * each with no control command between: the file's own mount cannot end while
 * the file is held. The slot takes no other file while the node is open. */
static void gone_mount_row(void)
{
    block_device_t *loop;

    reset();
    check(loop_attach(0, "/image", 1) == 0, "gone: the image attaches");
    loop = loop_mount_hold(0);
    check(loop && loop_mount_hold(0) == loop, "gone: two mounts hold the device");
    loop_device_gone(&disk);
    check(loops[0].used && opened && refs, "gone: the device keeps its file under the mounts");
    loop_mount_drop(loop);
    check(loops[0].used && opened && refs, "gone: it keeps the file under the mount that is left");
    loop_mount_drop(loop);
    check(!loops[0].used && !depth && !opened && !refs && !active,
          "gone: the end of the last mount lets the file go and frees the slot");
    reset();
    check(loop_attach(0, "/image", 1) == 0, "gone: the image attaches again");
    loop_node_opened(0);
    loop_device_gone(&disk);
    loop_node_closed(0);
    check(!loops[0].used && !depth && !opened && !refs && !active,
          "gone: the close of the node lets the file go and frees the slot");
    reset();
    check(loop_attach(0, "/image", 1) == 0, "gone: the image attaches a third time");
    loop_node_opened(0);
    loop_device_gone(&disk);
    works_pass();
    check(loops[0].used && !opened && !refs && !active,
          "gone: the file is let go with the node open, and the slot kept");
    check(loop_attach(0, "/blocker", 1) == -EBUSY && loop_detach(0) == -EBUSY,
          "gone: no file is attached there while the node is open");
    loop_node_closed(0);
    check(!loops[0].used, "gone: the close of the node frees the slot");
}

/** Another program opens the node of the first device. */
static void node_opens(void)
{
    loop_node_opened(0);
}

/** A detach by hand of a device whose node a program has open, or opens while
 * the detach syncs it, is answered and left to the program's close: what the
 * program writes until then goes into its file, no file is attached there
 * meanwhile, and the close lets the file go. */
static void open_node_row(void)
{
    struct file_record *blocker;
    block_device_t *loop;
    int late;

    for (late = 0; late < 2; late++) {
        reset();
        blocker = record_of("/blocker");
        check(loop_attach(0, "/image", 1) == 0, "open node: the image attaches");
        loop = loop_attached_at(0);
        if (late) {
            check(loop && loop->write(loop, 0, 1, payload) == 0, "open node: a write to sync");
            in_sync = node_opens;
        } else {
            loop_node_opened(0);
        }
        check(loop_detach(0) == 0 && loops[0].opens == 1 && loop_attached_at(0) && opened && refs,
              "open node: a detach keeps the device that a program has open");
        check(loop_attach(0, "/blocker", 1) == -EBUSY, "open node: no file is attached there");
        k_memset(output, 0x55, sizeof(output));
        check(loop && loop->write(loop, 0, 1, output) == 0 &&
                  vfs_read(&mount, blocker, output, 512, 0) == 512 &&
                  memcmp(output, replacement, 512) == 0,
              "open node: the program writes into its own file");
        loop_node_closed(0);
        check(!loops[0].used && !depth && !opened && !refs && !active,
              "open node: the last close lets the file go and frees the slot");
    }
}

/** LOOP_CLR_FD is left to the last close of others than its caller. Of its only
 * holder it lets the file go at once, and no other is attached there until the
 * holder closes the node. A mount refuses a detach by hand. */
static void clear_node_row(void)
{
    block_device_t *loop;

    reset();
    check(loop_attach(0, "/image", 1) == 0, "open node: the image attaches for LOOP_CLR_FD");
    loop_node_opened(0);
    loop_node_opened(0);
    check(loop_ioctl(0, 1, LOOP_CLR_FD, 0) == 0 && loop_attached_at(0),
          "open node: LOOP_CLR_FD is left to the other's close");
    loop_node_closed(0);
    check(loop_ioctl(0, 1, LOOP_CLR_FD, 0) == 0 && !loop_attached_at(0) && !opened && !refs,
          "open node: LOOP_CLR_FD of the only holder detaches at once");
    check(loop_ioctl(0, 1, LOOP_CLR_FD, 0) == -ENXIO &&
              loop_control_ioctl(LOOP_CTL_GET_FREE, 0) == 1 &&
              loop_attach(0, "/blocker", 1) == -EBUSY,
          "open node: no file is attached there while the holder has it open");
    loop_node_closed(0);
    check(!loops[0].used && loop_control_ioctl(LOOP_CTL_GET_FREE, 0) == 0,
          "open node: the holder's close frees the slot");
    check(loop_attach(0, "/image", 1) == 0, "open node: the image attaches for a mount");
    loop = loop_mount_hold(0);
    loop_node_opened(0);
    check(loop && loop_detach(0) == -EBUSY && !loops[0].autoclear,
          "open node: a detach of a mounted device is refused, and left to nobody");
    loop_mount_drop(loop);
    loop_node_closed(0);
    check(loop_attached_at(0) && loop_detach(0) == 0 && !loops[0].used && !opened && !refs,
          "open node: the device detaches once it is unmounted");
}

/** The end of the one mount of the first device. */
static void last_mount_ends(void)
{
    loop_mount_drop(&loops[0].dev);
}

/** The medium goes and the mount of the first device ends. */
static void medium_and_mount_go(void)
{
    loop_device_gone(&disk);
    last_mount_ends();
}

/** Whether the first device has let its file go and its slot is free. */
static int let_go(void)
{
    return !loops[0].used && !depth && !opened && !refs && !active;
}

/** Run the works that are due, whose thread is in no call before or after. */
static void run_works(void)
{
    in_works = 1;
    works_pass();
    in_works = 0;
    check(!thread.in_syscall, "late: the thread of the works is in no call after them");
}

/** A device over a file of an overlay stands on the device under the layer that
 * has the file, with the phase the file has there, refuses a file there that it
 * could not place, and goes with that device. */
static void overlay_row(void)
{
    static const struct vfs_type overlay = {"overlay", 0, &block_ops};
    static struct vfs_mount layer;
    block_device_t *first;

    reset();
    mount.type = &overlay;
    mount.dev = NULL;
    layer.type = &block_type;
    layer.dev = &disk;
    behind = &layer;
    check(loop_attach(0, "/image", 1) == 0 && loop_attached_at(0) &&
              loop_attached_at(0)->backing == &disk,
          "overlay: the device under the layer is the one below");
    first = loop_attached_at(0);
    layer.dev = first;
    layer.type = &vfs_krffs_volume_type;
    check(loop_attach(1, "/blocker", 1) == -ELOOP && !loops[1].used,
          "overlay: a file of a KRFFS layer on a loop device is refused");
    layer.type = &block_type;
    disk.flags = 0;
    loop_device_gone(&disk);
    check(!loop_attached_at(0), "overlay: a medium that goes takes the device with it");
    run_works();
    check(!loops[0].used && !depth && !opened && !refs && !active, "overlay: the file is let go");
    disk.flags = 0;
    disk.sector_phase = 16;
    layer.dev = &disk;
    check(loop_attach(0, "/image", 1) == -ELOOP && !loops[0].used && !opened && !refs,
          "overlay: a file off the medium's sectors is refused");
    mount.type = &vfs_krffs_type;
    mount.dev = &disk;
}

/** The last mount ends while the cache's farewell to the device, or a transfer
 * inside the file, is still under way, which keeps the device then: the end of
 * that has the kernel's work let the file go, with no control command. So it is
 * for a device that nothing held as its medium went. The file is not let go
 * while the transfer runs, and once only, by a thread marked as in a call. */
static void gone_late_row(void)
{
    block_device_t *loop;

    reset();
    check(loop_attach(0, "/image", 1) == 0 && loop_mount_hold(0), "late: the image is mounted");
    in_farewell = last_mount_ends;
    loop_device_gone(&disk);
    check(loops[0].mounts == 0, "late: the mount ends during the farewell");
    run_works();
    check(let_go(), "late: the end of the farewell lets the file go and frees the slot");
    reset();
    check(loop_attach(0, "/image", 1) == 0, "late: the image attaches for a transfer");
    loop = loop_mount_hold(0);
    in_read = medium_and_mount_go;
    check(loop && loop->read(loop, 0, 1, output) == 0 && opened == 1 && refs == 1,
          "late: the file is there until the transfer inside it ends");
    run_works();
    check(let_go(), "late: the end of the transfer lets the file go and frees the slot");
    run_works();
    reset();
    check(loop_attach(0, "/image", 1) == 0, "late: the image attaches with no mount");
    loop_device_gone(&disk);
    run_works();
    check(let_go(), "late: a device that nothing holds lets its file go by itself");
}

/** Copy a loop ioctl's status block in, which fails: no row issues one. */
int copy_from_user(void *dst, const void __user *src, size_t n)
{
    (void)dst;
    (void)src;
    (void)n;
    return -1;
}

/** Copy a loop ioctl's status block out, which fails: no row issues one. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    (void)dst;
    (void)src;
    (void)n;
    return -1;
}

/** Run the relocation row, the phase and nested rows, the moved path's
 *  row, the error rows, the flush's, the sync mount's, those of a want of
 *  memory, the failed file's, the three of a held block, the two of a gone
 *  medium under a mount, the overlay's and the open node's, and return 1 when
 *  any check failed. */
int main(void)
{
    relocation_row();
    phase_row();
    nested_row();
    moved_row();
    error_rows();
    flush_row();
    refused_write_row();
    sync_mount_row();
    memory_row();
    memory_end_row();
    reclaim_row();
    failed_file_row();
    held_gone_row();
    held_detach_row();
    held_behind_row();
    gone_mount_row();
    gone_late_row();
    overlay_row();
    open_node_row();
    clear_node_row();
    if (!failures) {
        printf("loop-attach-hosttest: result: pass: relocation, reuse and cleanup\n");
    }
    return failures != 0;
}
