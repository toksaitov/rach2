/* Registered files, pinned buffers, completion notification and file I/O. */

#include "../../fs/fd.h"
#include "../../fs/fuse/device.h"
#include "../../fs/fuse/transport.h"
#include "../../fs/fuse/uring.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/refcount.h"
#include "../../mm/kheap.h"
#include "../../mm/paging.h"
#include "../../mm/pin.h"
#include "../../mm/usercopy.h"
#include "../../proc/process.h"
#include "../../proc/smp.h"
#include "../../syscall.h"
#include "../eventfd.h"
#include "internal.h"

#define URING_REG_MAX   1024u
#define URING_FIXED_MAX (1024u * 1024u)

struct uring_file {
    struct fd_kept *kept;
    fd_entry_t *entry;
};

/* A registered table, of files or of buffers, stays as it is made. The ring has
 * a reference and so has each operation that uses it, so that a table taken
 * from the ring lasts until those are done. */
struct uring_files {
    volatile unsigned int refs;
    uint32_t count;
    struct uring_file *files;
};

/* A registered buffer. An unmap of it or the end of its address space takes
 * the pin's frames back and tells it first (`buffer_gone`): `gone`, under the
 * table's lock, and no transfer takes a frame after. */
struct uring_buffer {
    uintptr_t addr;
    uintptr_t len;
    struct pin *pin;
    struct pin_holder holder;
    struct uring_buffers *table;
    int gone;
};

struct uring_buffers {
    volatile unsigned int refs;
    struct spinlock lock;
    uint32_t count;
    uint32_t pages;
    struct uring_buffer *buffers;
};

struct uring_probe_op {
    uint8_t op;
    uint8_t reserved;
    uint16_t flags;
    uint32_t pad;
};

struct uring_probe {
    uint8_t last_op;
    uint8_t ops_len;
    uint16_t reserved;
    uint32_t pad[3];
};

/** Return the held files once unregister and every active user are done. */
static void files_put(struct uring_files *files)
{
    uint32_t i;

    if (files && ref_put(&files->refs)) {
        for (i = 0; i < files->count; i++) {
            fd_unkeep(files->files[i].kept);
        }
        kfree(files->files);
        kfree(files);
    }
}

/** Pin the table to the ring only after every element was copied and held. */
static int32_t register_files(struct uring_resources *res, uintptr_t arg, uint32_t count)
{
    struct uring_files *files;
    struct uring_file *file;
    uint32_t i, flags;
    int32_t fd, rc = 0;

    if (res->files) {
        return -EBUSY;
    }
    if (!count || count > URING_REG_MAX) {
        return -EINVAL;
    }
    if (!user_span_ok(arg, count * sizeof(fd))) {
        return -EFAULT;
    }
    files = kzalloc(sizeof(*files));
    if (!files) {
        return -ENOMEM;
    }
    files->files = kzalloc(count * sizeof(*files->files));
    if (!files->files) {
        kfree(files);
        return -ENOMEM;
    }
    files->refs = 1;
    files->count = count;
    for (i = 0; i < count; i++) {
        if (copy_from_user(&fd, (const void __user *)(arg + i * sizeof(fd)), sizeof(fd)) != 0) {
            rc = -EFAULT;
            break;
        }
        if (fd == -1) {
            continue;
        }
        file = &files->files[i];
        file->kept = fd_keep(current_proc, fd, &file->entry, &rc);
        if (!file->kept) {
            break;
        }
        if ((file->entry->flags & FD_FLAG_PATH) ||
            ((file->entry->type != FD_TYPE_FILE || file->entry->ops) &&
             !fuse_device_is(file->entry))) {
            rc = -EBADF;
            break;
        }
    }
    if (rc != 0) {
        files_put(files);
        return rc;
    }
    flags = spin_lock_irqsave(&res->lock);
    res->files = files;
    spin_unlock_irqrestore(&res->lock, flags);
    return 0;
}

/** Return the pins and their charge once unregister and every active user are
 * done. The pins are the memory's, whose calls the big lock covers. */
static void buffers_put(struct uring_buffers *buffers)
{
    uint32_t i;

    if (!buffers || !ref_put(&buffers->refs)) {
        return;
    }
    bkl_enter();
    for (i = 0; i < buffers->count; i++) {
        unpin(buffers->buffers[i].pin);
    }
    bkl_exit();
    uring_charge(-(int)buffers->pages);
    kfree(buffers->buffers);
    kfree(buffers);
}

/** The frames of the buffer `owner` are about to go (`struct pin_holder`): once
 * this returns no transfer takes one, and each that did has a reference. */
static void buffer_gone(struct pin *pin, void *owner)
{
    struct uring_buffer *buf = owner;
    uint32_t flags = spin_lock_irqsave(&buf->table->lock);

    (void)pin;
    buf->gone = 1;
    spin_unlock_irqrestore(&buf->table->lock, flags);
}

/** Read a native or compat iovec and pin its writable memory, under the big
 * lock, as every pin is made. */
static int32_t pin_iovec(struct uring_buffers *table, uint32_t index, uintptr_t arg, int small)
{
    struct uring_buffer *buf = &table->buffers[index];
    uintptr_t vec[2];
    uint32_t words[2], pages;
    int32_t rc;

    if (small) {
        if (copy_from_user(words, (const void __user *)(arg + index * sizeof(words)),
                           sizeof(words)) != 0) {
            return -EFAULT;
        }
        vec[0] = words[0];
        vec[1] = words[1];
    } else if (copy_from_user(vec, (const void __user *)(arg + index * sizeof(vec)), sizeof(vec)) !=
               0) {
        return -EFAULT;
    }
    if (!vec[0] || !vec[1] || vec[1] > URING_FIXED_MAX) {
        return -EFAULT;
    }
    if (!user_span_ok(vec[0], vec[1])) {
        return -EFAULT;
    }
    pages = (uint32_t)(((vec[0] & (PAGE_SIZE - 1)) + vec[1] + PAGE_SIZE - 1) / PAGE_SIZE);
    if (!uring_charge((int)pages)) {
        return -ENOMEM;
    }
    table->pages += pages;
    buf->addr = vec[0];
    buf->len = vec[1];
    buf->table = table;
    buf->holder.release = buffer_gone;
    buf->holder.owner = buf;
    bkl_enter();
    rc = pin_user(current_proc->mm, buf->addr, buf->len, PIN_WRITE | PIN_LONGTERM, &buf->holder,
                  &buf->pin);
    bkl_exit();
    return rc;
}

/** Pin all buffers before publishing a new table. May fault and sleep. */
static int32_t register_buffers(struct uring_resources *res, uintptr_t arg, uint32_t count)
{
    struct uring_buffers *table;
    int small = sizeof(uintptr_t) == 4 || in_compat_syscall();
    uint32_t i, flags;
    int32_t rc;

    if (res->buffers) {
        return -EBUSY;
    }
    if (!count || count > URING_REG_MAX) {
        return -EINVAL;
    }
    if (!user_span_ok(arg, count * (small ? 8u : 16u))) {
        return -EFAULT;
    }
    table = kzalloc(sizeof(*table));
    if (!table) {
        return -ENOMEM;
    }
    table->buffers = kzalloc(count * sizeof(*table->buffers));
    if (!table->buffers) {
        kfree(table);
        return -ENOMEM;
    }
    table->refs = 1;
    spin_lock_init(&table->lock, "uring_buffers");
    table->count = count;
    for (i = 0; i < count; i++) {
        rc = pin_iovec(table, i, arg, small);
        if (rc != 0) {
            buffers_put(table);
            return rc;
        }
    }
    flags = spin_lock_irqsave(&res->lock);
    res->buffers = table;
    spin_unlock_irqrestore(&res->lock, flags);
    return 0;
}

/** Whether the caller cleared the probe header and every supplied record. */
static int probe_empty(const struct uring_probe *p, const struct uring_probe_op *ops,
                       uint32_t count)
{
    uint32_t i;

    if (p->last_op || p->ops_len || p->reserved || p->pad[0] || p->pad[1] || p->pad[2]) {
        return 0;
    }
    for (i = 0; i < count; i++) {
        if (ops[i].op || ops[i].reserved || ops[i].flags || ops[i].pad) {
            return 0;
        }
    }
    return 1;
}

/** Return the operation probe after checking the caller's zeroed buffer. */
static int32_t probe(uintptr_t arg, uint32_t count)
{
    struct uring_probe *p;
    struct uring_probe_op *ops;
    uint32_t i, len;
    int32_t rc = -EFAULT;

    if (count > 256u) {
        return -EINVAL;
    }
    len = sizeof(*p) + count * sizeof(*ops);
    p = kmalloc(len);
    if (!p) {
        return -ENOMEM;
    }
    ops = (void *)(p + 1);
    if (copy_from_user(p, (const void __user *)arg, len) == 0) {
        if (!probe_empty(p, ops, count)) {
            kfree(p);
            return -EINVAL;
        }
        p->last_op = uring_supported(URING_OP_URING_CMD) ? URING_OP_URING_CMD : URING_OP_WRITE;
        p->ops_len = (uint8_t)(count > p->last_op + 1u ? p->last_op + 1u : count);
        for (i = 0; i < p->ops_len; i++) {
            ops[i].op = (uint8_t)i;
            if (uring_supported((uint8_t)i)) {
                ops[i].flags = URING_PROBE_SUPPORTED;
            }
        }
        rc = copy_to_user((void __user *)arg, p, len) == 0 ? 0 : -EFAULT;
    }
    kfree(p);
    return rc;
}

/** Release one registration after detaching it from the ring, so that an
 * operation has a reference to what it found or finds nothing. */
static int32_t unregister(struct uring_resources *res, uint32_t op)
{
    uint32_t flags = spin_lock_irqsave(&res->lock);
    struct uring_files *files = op == URING_UNREGISTER_FILES ? res->files : NULL;
    struct uring_buffers *buffers = op == URING_UNREGISTER_BUFFERS ? res->buffers : NULL;
    struct eventfd *event = op == URING_UNREGISTER_EVENTFD ? res->event : NULL;

    if (files) {
        res->files = NULL;
    }
    if (buffers) {
        res->buffers = NULL;
    }
    if (event) {
        res->event = NULL;
    }
    spin_unlock_irqrestore(&res->lock, flags);
    files_put(files);
    buffers_put(buffers);
    if (event) {
        eventfd_put(event);
    }
    return files || buffers || event ? 0 : -ENXIO;
}

/** Take an eventfd context reference for completion notification. */
static int32_t register_event(struct uring_resources *res, uintptr_t arg, uint32_t count)
{
    struct eventfd *event;
    uint32_t flags;
    int32_t fd, err;

    if (count != 1) {
        return -EINVAL;
    }
    if (res->event) {
        return -EBUSY;
    }
    if (copy_from_user(&fd, (const void __user *)arg, sizeof(fd)) != 0) {
        return -EFAULT;
    }
    event = eventfd_get(fd, &err);
    if (!event) {
        return err;
    }
    flags = spin_lock_irqsave(&res->lock);
    res->event = event;
    spin_unlock_irqrestore(&res->lock, flags);
    return 0;
}

void uring_resources_init(struct uring_resources *res)
{
    mutex_init(&res->registering, "uring_register");
    spin_lock_init(&res->lock, "uring_resources");
}

/** The counter is raised under the lock, so that it stays meanwhile. */
void uring_resources_signal(struct uring_resources *res)
{
    uint32_t flags;

    if (*(struct eventfd *const volatile *)&res->event == NULL) {
        return;
    }
    flags = spin_lock_irqsave(&res->lock);
    if (res->event) {
        eventfd_signal(res->event);
    }
    spin_unlock_irqrestore(&res->lock, flags);
}

int32_t uring_resources_ctl(struct uring_resources *res, uint32_t op, uintptr_t arg, uint32_t count)
{
    int32_t rc;

    mutex_lock(&res->registering);
    switch (op) {
    case URING_REGISTER_FILES:
        rc = register_files(res, arg, count);
        break;
    case URING_REGISTER_BUFFERS:
        rc = register_buffers(res, arg, count);
        break;
    case URING_REGISTER_EVENTFD:
        rc = register_event(res, arg, count);
        break;
    case URING_UNREGISTER_FILES:
    case URING_UNREGISTER_BUFFERS:
    case URING_UNREGISTER_EVENTFD:
        rc = arg || count ? -EINVAL : unregister(res, op);
        break;
    case URING_REGISTER_PROBE:
        rc = probe(arg, count);
        break;
    default:
        rc = -EINVAL;
        break;
    }
    mutex_unlock(&res->registering);
    return rc;
}

void uring_resources_close(struct uring_resources *res)
{
    (void)unregister(res, URING_UNREGISTER_BUFFERS);
    (void)unregister(res, URING_UNREGISTER_EVENTFD);
    (void)unregister(res, URING_UNREGISTER_FILES);
}

/** Copy to or from the held frames, one temporary CPU mapping at a time. */
static void fixed_copy(const uintptr_t *frames, unsigned int offset, char *buf, uint32_t len,
                       int to_frames)
{
    uint32_t n, flags;
    void *page;
    char *at;

    while (len) {
        n = PAGE_SIZE - offset;
        if (n > len) {
            n = len;
        }
        page = kmap_cpu(*frames++, &flags);
        at = (char *)page + offset;
        if (to_frames) {
            memcpy(at, buf, n);
        } else {
            memcpy(buf, at, n);
        }
        kunmap_cpu(page, flags);
        offset = 0;
        buf += n;
        len -= n;
    }
}

/** Take a reference to each of the `n` frames of `buf` from page `start`, into
 * `frames`: 0, or -EFAULT when its memory has gone. */
static int32_t frames_take(struct uring_buffer *buf, uint32_t start, uintptr_t *frames, uint32_t n)
{
    uint32_t flags = spin_lock_irqsave(&buf->table->lock), i;
    int32_t rc = buf->gone ? -EFAULT : 0;

    for (i = 0; i < n && rc == 0; i++) {
        frames[i] = pin_phys(buf->pin, start + i);
        frame_ref(frames[i]);
    }
    spin_unlock_irqrestore(&buf->table->lock, flags);
    return rc;
}

/** Transfer through the buffer `buf` that `sqe` selects, whose table the caller
 * holds, after keeping its frames across the I/O. */
static int32_t fixed_transfer(struct uring_buffer *buf, fd_entry_t *file,
                              const struct uring_sqe *sqe)
{
    uint32_t start, offset, n, i;
    uintptr_t addr = (uintptr_t)sqe->addr;
    uintptr_t *frames;
    char *bounce;
    int write = sqe->opcode == URING_OP_WRITE_FIXED;
    int32_t rc = -ENOMEM;

    if (buf->gone || addr < buf->addr || addr - buf->addr > buf->len ||
        sqe->len > buf->len - (addr - buf->addr)) {
        return -EFAULT;
    }
    if (file->ofd->status_flags & OFD_DIRECT) {
        return -EOPNOTSUPP;
    }
    if (!sqe->len) {
        return fd_ring_rw(file, 0, 0, (int64_t)sqe->off, write, 0);
    }
    offset = (uint32_t)(addr & (PAGE_SIZE - 1));
    start = (uint32_t)((addr - (buf->addr & ~(uintptr_t)(PAGE_SIZE - 1))) / PAGE_SIZE);
    n = (offset + sqe->len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (!uring_charge((int)n)) {
        return -ENOMEM;
    }
    frames = kmalloc(n * sizeof(*frames));
    bounce = kmalloc(sqe->len);
    if (frames && bounce) {
        rc = frames_take(buf, start, frames, n);
    }
    if (rc == 0) {
        if (write) {
            fixed_copy(frames, offset, bounce, sqe->len, 0);
        }
        user_window_open(bounce, sqe->len);
        rc = fd_ring_rw(file, (uintptr_t)bounce, sqe->len, (int64_t)sqe->off, write, 0);
        user_window_close();
        if (!write && rc > 0) {
            fixed_copy(frames, offset, bounce, (uint32_t)rc, 1);
        }
        for (i = 0; i < n; i++) {
            free_frame(frames[i]);
        }
    }
    kfree(bounce);
    kfree(frames);
    uring_charge(-(int)n);
    return rc;
}

/** Serve a fixed read or write through the registered table, held for it. */
static int32_t fixed_rw(struct uring_resources *res, fd_entry_t *file, const struct uring_sqe *sqe)
{
    uint32_t flags = spin_lock_irqsave(&res->lock);
    struct uring_buffers *table = res->buffers;
    int32_t rc = -EFAULT;

    if (table) {
        ref_get(&table->refs);
    }
    spin_unlock_irqrestore(&res->lock, flags);
    if (table && sqe->buf_index < table->count) {
        rc = fixed_transfer(&table->buffers[sqe->buf_index], file, sqe);
    }
    buffers_put(table);
    return rc;
}

/** Look up a file, holding its table across use when it is registered. */
static fd_entry_t *file_get(struct uring_resources *res, const struct uring_sqe *sqe,
                            struct uring_files **held)
{
    struct uring_files *files;
    fd_entry_t *entry = NULL;
    uint32_t flags;

    *held = NULL;
    if (sqe->flags & URING_SQE_FIXED_FILE) {
        flags = spin_lock_irqsave(&res->lock);
        files = res->files;
        if (files && sqe->fd >= 0 && (uint32_t)sqe->fd < files->count) {
            entry = files->files[sqe->fd].entry;
        }
        if (entry) {
            ref_get(&files->refs);
            *held = files;
        }
        spin_unlock_irqrestore(&res->lock, flags);
        return entry;
    }
    entry = fd_get(current_proc->fds, sqe->fd);
    return entry && !(entry->flags & FD_FLAG_PATH) ? entry : NULL;
}

/** FUSE's connections and the entries registered with them are the big
 * lock's. */
int32_t uring_device_cmd(struct uring *ring, struct uring_resources *res,
                         const struct uring_sqe *sqe, const void *command, int *queued)
{
    struct uring_files *files;
    fd_entry_t *entry = file_get(res, sqe, &files);
    struct fuse_conn *fc;
    int32_t rc;

    if (!entry) {
        return -EBADF;
    }
    rc = -EOPNOTSUPP;
    bkl_enter();
    fc = fuse_device_entry_conn(entry);
    if (fc) {
        rc = fuse_uring_cmd(fc, ring, sqe, command, queued);
        fuse_conn_put(fc);
    }
    bkl_exit();
    files_put(files);
    return rc;
}

int32_t uring_data(struct uring_resources *res, const struct uring_sqe *sqe)
{
    struct uring_files *files;
    fd_entry_t *entry = file_get(res, sqe, &files);
    int32_t rc;

    if (!entry) {
        return -EBADF;
    }
    if (sqe->opcode == URING_OP_FSYNC) {
        rc = fd_ring_sync(entry, (sqe->op_flags & URING_FSYNC_DATASYNC) != 0);
    } else if (sqe->op_flags) {
        rc = -EOPNOTSUPP;
    } else if (sqe->addr != (uintptr_t)sqe->addr ||
               (in_compat_syscall() && sqe->addr > 0xffffffffu)) {
        rc = -EFAULT;
    } else if (sqe->opcode == URING_OP_READ_FIXED || sqe->opcode == URING_OP_WRITE_FIXED) {
        rc = fixed_rw(res, entry, sqe);
    } else {
        rc = fd_ring_rw(entry, (uintptr_t)sqe->addr, sqe->len, (int64_t)sqe->off,
                        sqe->opcode == URING_OP_WRITE || sqe->opcode == URING_OP_WRITEV,
                        sqe->opcode == URING_OP_READV || sqe->opcode == URING_OP_WRITEV);
    }
    files_put(files);
    return rc;
}
