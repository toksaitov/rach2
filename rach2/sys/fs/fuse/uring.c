/* Linux FUSE ring commands and per-CPU delivery through registered pages. */

#include "uring.h"
#include "connection.h"

#include "../krffs.h"
#include "../../arch/arch.h"
#include "../../io/uring/internal.h"
#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../mm/paging.h"
#include "../../mm/pin.h"
#include "../../proc/process.h"
#include "../../proc/smp.h"
#include "../../syscall.h"
#include "../../syscall_internal.h"

#define FUSE_URING_REGISTER 1u
#define FUSE_URING_COMMIT   2u
#define FUSE_URING_HEADER   128u

struct fuse_uring_cmd_req {
    uint64_t flags;
    uint64_t commit_id;
    uint16_t qid; /* followed by six reserved bytes on the wire */
};

struct fuse_uring_header {
    char message[FUSE_URING_HEADER]; /* fuse_in or fuse_out at offset zero */
    char operation[FUSE_URING_HEADER];
    uint64_t flags, commit_id;
    uint32_t size, padding; /* payload bytes */
    uint64_t reserved;
};

struct fuse_uring_buffer {
    struct pin *pin;
    uint32_t offset; /* first byte in the first page */
};

struct fuse_uring_entry {
    struct fuse_uring_entry *next, *queue_next;
    struct fuse_conn *fc;
    struct uring *ring; /* with a reference, until the entry is dropped */
    struct mm *mm;      /* the address space that registered the buffers */
    struct pin_holder holder;
    struct fuse_uring_buffer header, payload;
    uint64_t tag; /* of the command waiting to fetch into this entry */
    uint64_t id;  /* of the delivered request, or zero */
    unsigned int qid;
    int pages, waiting, revoked;
};

/* Used by ring close, cancellation and pin revocation, under the big lock. The
 * three calls a ring makes without it take it only when there is something
 * here (`entries_none`, `reap_due`): an entry of the caller's ring was made by
 * an earlier call on it. An entry that another processor has just taken off
 * may still complete its command, on a ring whose close found nothing here. */
static struct fuse_uring_entry *entries;
static volatile int reap_due;

/** Whether no ring has an entry, asked without the big lock. */
static int entries_none(void)
{
    return *(struct fuse_uring_entry *const volatile *)&entries == NULL;
}

/** Bound each entry's payload by the negotiated transfer size, with the
 * Linux FUSE device's minimum buffer size. */
static uint32_t payload_room(const struct fuse_conn *fc)
{
    uint32_t size = fuse_conn_max_io(fc);

    return size < 8192u ? 8192u : size;
}

/** Return the size of the first fixed argument, or -1 for an opcode that
 * stays on the device. A request with only strings starts with payload. */
static int header_size(uint32_t opcode, uint32_t first)
{
    switch (opcode) {
    case FUSE_LOOKUP:
    case FUSE_READLINK:
    case FUSE_SYMLINK:
    case FUSE_UNLINK:
    case FUSE_RMDIR:
    case FUSE_REMOVEXATTR:
    case FUSE_STATFS:
        return 0;
    case FUSE_GETATTR:
    case FUSE_SETATTR:
    case FUSE_MKNOD:
    case FUSE_MKDIR:
    case FUSE_RENAME:
    case FUSE_RENAME2:
    case FUSE_LINK:
    case FUSE_OPEN:
    case FUSE_READ:
    case FUSE_WRITE:
    case FUSE_RELEASE:
    case FUSE_FSYNC:
    case FUSE_SETXATTR:
    case FUSE_GETXATTR:
    case FUSE_LISTXATTR:
    case FUSE_FLUSH:
    case FUSE_OPENDIR:
    case FUSE_READDIR:
    case FUSE_READDIRPLUS:
    case FUSE_RELEASEDIR:
    case FUSE_FSYNCDIR:
    case FUSE_CREATE:
    case FUSE_FALLOCATE:
    case FUSE_SYNCFS:
    case FUSE_TMPFILE:
        return first <= FUSE_URING_HEADER ? (int)first : -1;
    default:
        return -1;
    }
}

unsigned int fuse_uring_route(struct fuse_conn *fc, const struct fuse_in *in, uint32_t first_arg,
                              uint32_t reply_size, uint32_t *op_size)
{
    struct fuse_uring *fuse = fuse_conn_uring(fc);
    unsigned int cpu = arch_cpu_id();
    uint32_t room = payload_room(fc);
    int head = header_size(in->opcode, first_arg);

    if (fuse->registered != (unsigned int)smp_cpu_count() || head < 0 ||
        in->len - sizeof(*in) - (uint32_t)head > room || reply_size > room) {
        return 0;
    }
    *op_size = (uint32_t)head;
    return cpu + 1u;
}

/** Copy between kernel memory and live pinned frames, with no sleep. A
 * non-NULL `dest` reads the frames, otherwise `source` supplies bytes. */
static void buffer_copy(const struct fuse_uring_buffer *buf, void *dest, const void *source,
                        uint32_t len)
{
    uint32_t offset = buf->offset;
    uint32_t page = 0, n, flags, copied = 0;
    char *base;

    while (copied < len) {
        n = PAGE_SIZE - offset;
        if (n > len - copied) {
            n = len - copied;
        }
        base = kmap_cpu(pin_phys(buf->pin, page++), &flags);
        if (dest) {
            k_memcpy((char *)dest + copied, base + offset, n);
        } else if (source) {
            k_memcpy(base + offset, (const char *)source + copied, n);
        }
        kunmap_cpu(base, flags);
        offset = 0;
        copied += n;
    }
}

/** Copy the staged reply directly into the client's kernel reply buffer. */
static void reply_copy(void *source, void *dest, uint32_t size)
{
    buffer_copy(source, dest, NULL, size);
}

void fuse_uring_dispatch(struct fuse_conn *fc, unsigned int qid)
{
    struct fuse_uring_entry *entry;
    const struct fuse_in *in;
    const char *body;
    uint32_t head;
    struct fuse_uring_header header;

    for (entry = fuse_conn_uring(fc)->queues[qid]; entry; entry = entry->queue_next) {
        if (entry->waiting && !entry->revoked) {
            break;
        }
    }
    if (!entry) {
        return;
    }
    in = fuse_conn_uring_take(fc, qid, &head);
    if (!in) {
        return;
    }
    body = (const char *)(in + 1);
    k_memset(&header, 0, sizeof(header));
    k_memcpy(header.message, in, sizeof(*in));
    header.commit_id = in->unique;
    header.size = in->len - (uint32_t)sizeof(*in) - head;
    k_memcpy(header.operation, body, head);
    buffer_copy(&entry->payload, NULL, body + head, header.size);
    buffer_copy(&entry->header, NULL, &header, sizeof(header));
    entry->id = in->unique;
    entry->waiting = 0;
    uring_complete(entry->ring, entry->tag, 0);
}

/** Stop using a revoked mapping and wake the ring worker to drop its pins
 * outside the memory notifier. The callback must not sleep. */
static void revoked(struct pin *pin, void *owner)
{
    struct fuse_uring_entry *entry = owner;

    (void)pin;
    entry->revoked = 1;
    reap_due = 1;
    uring_async_kick();
}

/** Drop a detached or incompletely registered entry and its charges. */
static void free_entry(struct fuse_uring_entry *entry)
{
    unpin(entry->header.pin);
    unpin(entry->payload.pin);
    uring_charge(-entry->pages);
    kfree(entry);
}

/** Unlink an entry before waking either side or releasing its resources.
 * A nonzero error is also published to a command waiting for a request. */
static void drop_entry(struct fuse_uring_entry **link, int error)
{
    struct fuse_uring_entry *entry = *link;
    struct fuse_conn *fc = entry->fc;
    struct fuse_uring *fuse = fuse_conn_uring(fc);
    struct fuse_uring_entry **queue = &fuse->queues[entry->qid];
    struct fuse_uring_entry **at;
    struct fuse_out out;

    *link = entry->next;
    for (at = queue; *at != entry; at = &(*at)->queue_next) {
    }
    *at = entry->queue_next;
    if (!*queue) {
        fuse->registered--;
        fuse_conn_uring_fallback(fc, entry->qid);
    }
    if (entry->waiting && error) {
        uring_complete(entry->ring, entry->tag, error);
    }
    if (entry->id) {
        out.len = sizeof(out);
        out.unique = entry->id;
        out.error = -ECONNABORTED;
        fuse_conn_uring_reply(fc, entry->id, &out, 0, NULL, NULL);
    }
    uring_put(entry->ring);
    free_entry(entry);
    fuse_conn_put(fc);
}

void fuse_uring_abort(struct fuse_conn *fc)
{
    struct fuse_uring_entry **link = &entries;

    if (!fuse_conn_uring(fc)->registered) {
        return;
    }
    while (*link) {
        if ((*link)->fc == fc) {
            drop_entry(link, -ENOTCONN);
        } else {
            link = &(*link)->next;
        }
    }
}

void fuse_uring_close(struct uring *ring)
{
    struct fuse_uring_entry **link = &entries;

    if (entries_none()) {
        return;
    }
    bkl_enter();
    while (*link) {
        if ((*link)->ring == ring) {
            drop_entry(link, 0);
        } else {
            link = &(*link)->next;
        }
    }
    bkl_exit();
}

int fuse_uring_cancel(struct uring *ring, uint64_t tag)
{
    struct fuse_uring_entry **link;
    int rc = -ENOENT;

    if (entries_none()) {
        return -ENOENT;
    }
    bkl_enter();
    for (link = &entries; *link; link = &(*link)->next) {
        if ((*link)->ring == ring && (*link)->waiting && (*link)->tag == tag) {
            drop_entry(link, -ECANCELED);
            rc = 0;
            break;
        }
    }
    bkl_exit();
    return rc;
}

void fuse_uring_reap(void)
{
    struct fuse_uring_entry **link = &entries;

    if (!reap_due) {
        return;
    }
    bkl_enter();
    reap_due = 0;
    while (*link) {
        if ((*link)->revoked) {
            drop_entry(link, -EFAULT);
        } else {
            link = &(*link)->next;
        }
    }
    bkl_exit();
}

/** Pin one registered buffer and charge it to the ring's memory budget. */
static int pin_buffer(struct fuse_uring_entry *entry, struct fuse_uring_buffer *buf, uintptr_t addr,
                      uint32_t size)
{
    int pages, rc;

    buf->offset = (uint32_t)(addr & (PAGE_SIZE - 1u));
    pages = (int)((buf->offset + size + PAGE_SIZE - 1u) / PAGE_SIZE);
    if (!uring_charge(pages)) {
        return -ENOMEM;
    }
    entry->pages += pages;
    rc = pin_user(entry->mm, addr, size, PIN_WRITE | PIN_LONGTERM, &entry->holder, &buf->pin);
    return rc;
}

/** Validate the two iovecs and publish their pins after both are ready.
 * Pinning may sleep, so recheck the connection before adding the entry. */
static int register_entry(struct fuse_conn *fc, struct uring *ring, const struct uring_sqe *sqe,
                          unsigned int qid)
{
    struct kernel_iovec vec[2];
    struct fuse_uring_entry *entry;
    struct fuse_uring *fuse = fuse_conn_uring(fc);
    uint32_t room = payload_room(fc);
    int rc;

    if (sqe->len != 2) {
        return -EINVAL;
    }
    if (sqe->addr != (uintptr_t)sqe->addr || (in_compat_syscall() && sqe->addr > 0xffffffffu)) {
        return -EFAULT;
    }
    rc = (int)iov_import(vec, (uintptr_t)sqe->addr, 2, -1);
    if (rc < 0) {
        return rc;
    }
    if (vec[0].iov_len < sizeof(struct fuse_uring_header) || vec[1].iov_len < room) {
        return -EINVAL;
    }
    entry = kzalloc(sizeof(*entry));
    if (!entry) {
        return -ENOMEM;
    }
    entry->mm = current_proc->mm;
    entry->holder.release = revoked;
    entry->holder.owner = entry;
    rc = pin_buffer(entry, &entry->header, vec[0].iov_base, sizeof(struct fuse_uring_header));
    if (rc == 0) {
        rc = pin_buffer(entry, &entry->payload, vec[1].iov_base, room);
    }
    if (rc == 0) {
        rc = entry->revoked ? -EFAULT : fuse_conn_uring_status(fc);
    }
    if (rc) {
        free_entry(entry);
        return rc;
    }
    entry->fc = fc;
    fuse_conn_get(fc);
    entry->qid = qid;
    entry->ring = ring;
    uring_hold(ring);
    entry->tag = sqe->user_data;
    entry->waiting = 1;
    entry->next = entries;
    entries = entry;
    entry->queue_next = fuse->queues[qid];
    if (!entry->queue_next) {
        fuse->registered++;
    }
    fuse->queues[qid] = entry;
    return 0;
}

/** Finish a registered entry's request and rearm it with the new tag. */
static int commit_entry(struct fuse_conn *fc, struct uring *ring, unsigned int qid, uint64_t id,
                        uint64_t tag)
{
    struct fuse_uring_entry *entry;
    struct fuse_uring_header header;
    struct fuse_out out;

    if (!id) {
        return -EINVAL;
    }
    for (entry = fuse_conn_uring(fc)->queues[qid]; entry; entry = entry->queue_next) {
        if (entry->ring == ring && entry->id == id) {
            break;
        }
    }
    if (!entry) {
        return -ENOENT;
    }
    if (entry->revoked || entry->mm != current_proc->mm) {
        return -EFAULT;
    }
    buffer_copy(&entry->header, &header, NULL, sizeof(header));
    k_memcpy(&out, header.message, sizeof(out));
    if (header.size > payload_room(fc)) {
        header.size = 0;
        out.error = -EIO;
    }
    fuse_conn_uring_reply(fc, id, &out, header.size, reply_copy, &entry->payload);
    entry->id = 0;
    entry->tag = tag;
    entry->waiting = 1;
    return 0;
}

int fuse_uring_cmd(struct fuse_conn *fc, struct uring *ring, const struct uring_sqe *sqe,
                   const void *command, int *queued)
{
    struct fuse_uring_cmd_req cmd;
    int rc = fuse_conn_uring_status(fc);

    if (rc) {
        return rc;
    }
    k_memcpy(&cmd, command, sizeof(cmd));
    if (cmd.flags || cmd.qid >= (unsigned int)smp_cpu_count()) {
        return -EINVAL;
    }
    switch (sqe->off) {
    case FUSE_URING_REGISTER:
        rc = register_entry(fc, ring, sqe, cmd.qid);
        break;
    case FUSE_URING_COMMIT:
        rc = commit_entry(fc, ring, cmd.qid, cmd.commit_id, sqe->user_data);
        break;
    default:
        return -EINVAL;
    }
    if (!rc) {
        *queued = 1;
        fuse_uring_dispatch(fc, cmd.qid);
    }
    return rc;
}
