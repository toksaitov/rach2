/* io_uring setup, shared queue mappings and submission and completion. */

#include "../../arch/arch.h"
#include "../../component.h"
#include "../../fs/file.h"
#include "../../fs/fuse/uring.h"
#include "../../lib/kstring.h"
#include "../../lib/kerrno.h"
#include "../../mm/kheap.h"
#include "../../mm/paging.h"
#include "../../mm/usercopy.h"
#include "../../mm/vm.h"
#include "../../proc/process.h"
#include "../../proc/sched.h"
#include "../../proc/wait_queue.h"
#include "../../syscall.h"
#include "../anon.h"
#include "../poll.h"
#include "../eventfd.h"
#include "internal.h"

#define URING_SQ_MAX     32768u
#define URING_CQ_MAX     (2u * URING_SQ_MAX)
#define URING_PAGE_MAX   8192u
#define URING_CMD_OFFSET 48u /* start of the device command in a 128-byte SQE */

/* The heads and tails are separate from the kernel's authoritative counts. */
struct uring_shared {
    uint32_t sq_head;
    uint32_t sq_tail;
    uint32_t cq_head;
    uint32_t cq_tail;
    uint32_t sq_mask;
    uint32_t cq_mask;
    uint32_t sq_entries;
    uint32_t cq_entries;
    uint32_t sq_flags;
    uint32_t cq_flags;
    uint32_t sq_dropped;
    uint32_t cq_overflow;
    uint32_t pad[4];
};

struct uring_area {
    uint32_t refs;
    uint32_t pages;
    void *base;
};

struct uring {
    struct anon_obj anon;
    wait_queue_t wait;
    struct uring_resources resources;
    struct uring_area *queues;
    struct uring_area *entries;
    struct uring_shared *shared;
    char *sqes;
    struct uring_cqe *cqes;
    uint32_t *array;
    uint32_t sq_entries;
    uint32_t sqe_size; /* bytes in each submission entry */
    uint32_t cq_entries;
    uint32_t sq_head;
    uint32_t sq_dropped;
    uint32_t cq_head;
    uint32_t cq_tail;
    uint32_t reserved; /* completion slots held by in-flight requests */
    int submit_all;    /* IORING_SETUP_SUBMIT_ALL: a refused entry ends no batch */
};

static int async_available;
static uint32_t area_pages;
static struct spinlock area_lock;

/** Read a user-published index before using entries that depend on it. */
static uint32_t load_index(const volatile uint32_t *index)
{
    uint32_t value = *index;

    sched_mb();
    return value;
}

/** Make the entries preceding the index visible to an acquiring reader. */
static void publish_index(volatile uint32_t *index, uint32_t value)
{
    sched_mb();
    *index = value;
}

/** Change the charge against the total mapping budget, under its lock. */
int uring_charge(int pages)
{
    uint32_t flags = spin_lock_irqsave(&area_lock);
    uint32_t total = area_pages + pages;
    int ok = total <= URING_PAGE_MAX;

    if (ok) {
        area_pages = total;
    }
    spin_unlock_irqrestore(&area_lock, flags);
    return ok;
}

/** Free the shared pages when the descriptor and the last mapping are gone. */
static void area_put(void *obj)
{
    struct uring_area *area = obj;

    uint32_t flags;
    int last;

    if (!area) {
        return;
    }
    flags = spin_lock_irqsave(&area_lock);
    last = --area->refs == 0;
    spin_unlock_irqrestore(&area_lock, flags);
    if (last) {
        kfree_pages(area->base, area->pages);
        uring_charge(-(int)area->pages);
        kfree(area);
    }
}

/** Allocate a zeroed mapping and reserve its pages against the machine
 * limit. */
static struct uring_area *area_new(uint32_t bytes)
{
    struct uring_area *area;
    uint32_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;

    if (!uring_charge((int)pages)) {
        return NULL;
    }
    area = kzalloc(sizeof(*area));
    if (area) {
        area->base = kalloc_pages_try(pages, NULL);
        if (area->base) {
            memset(area->base, 0, (size_t)pages * PAGE_SIZE);
            area->pages = pages;
            area->refs = 1;
            return area;
        }
        kfree(area);
    }
    uring_charge(-(int)pages);
    return NULL;
}

/** Resolve a mapped ring page, or signal a fault beyond the allocation. */
static int area_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    struct uring_area *area = obj;

    if (pgoff >= area->pages) {
        return -1;
    }
    *phys = paging_virt_to_phys((uintptr_t)area->base + (uintptr_t)pgoff * PAGE_SIZE);
    return 0;
}

static const struct vm_device_ops area_vm = {area_page, area_put, NULL, 1, NULL, 0};

/** Map a shared ring or the SQEs, with an area reference for the VM file. */
static int32_t uring_mmap(fd_entry_t *e, vma_t *vma)
{
    struct uring *ring = e->priv;
    struct uring_area *area;
    uint32_t flags;
    int rc;

    switch ((uint64_t)vma->pgoff * PAGE_SIZE) {
    case URING_OFF_SQ_RING:
    case URING_OFF_CQ_RING:
        area = ring->queues;
        break;
    case URING_OFF_SQES:
        area = ring->entries;
        break;
    default:
        return -EINVAL;
    }
    if (vma->end > (uintptr_t)area->pages * PAGE_SIZE || (vma->prot & VM_PROT_EXEC)) {
        return -EINVAL;
    }
    flags = spin_lock_irqsave(&area_lock);
    area->refs++;
    spin_unlock_irqrestore(&area_lock, flags);
    vma->pgoff = 0;
    rc = vm_device_map(vma, &area_vm, area, 0);
    if (rc != 0) {
        area_put(area);
    }
    return rc;
}

/** Sample the consumer's head, ignoring an advance beyond the CQ tail. */
static uint32_t cq_ready(struct uring *ring)
{
    uint32_t head = load_index(&ring->shared->cq_head);

    if (head - ring->cq_head <= ring->cq_tail - ring->cq_head) {
        ring->cq_head = head;
    }
    return ring->cq_tail - ring->cq_head;
}

/** Report completions to poll and room in the submission queue to writers. */
static short uring_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    struct uring *ring = e->priv;
    short ready = 0;

    *wq = &ring->wait;
    if (cq_ready(ring)) {
        ready |= POLLIN | POLLRDNORM;
    }
    if (load_index(&ring->shared->sq_tail) - ring->sq_head < ring->sq_entries) {
        ready |= POLLOUT | POLLWRNORM;
    }
    return ready & events;
}

/** Drop the open file's areas. A mapping may keep its pages past close. */
static void ring_free(struct uring *ring)
{
    area_put(ring->queues);
    area_put(ring->entries);
    kfree(ring);
}

/** Release the last reference to the ring description. */
static void uring_close(fd_entry_t *e)
{
    struct uring *ring = e->priv;

    uring_async_close(ring);
    fuse_uring_close(ring);
    uring_resources_close(&ring->resources);
    ring_free(ring);
}

static const struct file_ops uring_ops = {NULL,        NULL,       uring_poll, NULL,
                                          uring_close, uring_mmap, NULL,       0};

/** Round a nonzero, bounded queue size to a power of two. */
static uint32_t queue_size(uint32_t n)
{
    uint32_t size = 1;

    while (size < n) {
        size *= 2;
    }
    return size;
}

/** Validate setup options and return the two queue sizes and mapping
 * layouts. */
static int layout(struct uring_params *p, uint32_t entries)
{
    uint32_t cq_entries = p->cq_entries;

    if (!entries ||
        (p->flags &
         ~(URING_SETUP_CQSIZE | URING_SETUP_CLAMP | URING_SETUP_SUBMIT_ALL | URING_SETUP_SQE128)) ||
        p->reserved[0] || p->reserved[1] || p->reserved[2]) {
        return -EINVAL;
    }
    if (entries > URING_SQ_MAX) {
        if (!(p->flags & URING_SETUP_CLAMP)) {
            return -EINVAL;
        }
        entries = URING_SQ_MAX;
    }
    p->sq_entries = queue_size(entries);
    if (!(p->flags & URING_SETUP_CQSIZE)) {
        cq_entries = 2 * p->sq_entries;
    } else if (cq_entries > URING_CQ_MAX && (p->flags & URING_SETUP_CLAMP)) {
        cq_entries = URING_CQ_MAX;
    }
    if (!cq_entries || cq_entries > URING_CQ_MAX || queue_size(cq_entries) < p->sq_entries) {
        return -EINVAL;
    }
    p->cq_entries = queue_size(cq_entries);
    p->features =
        URING_FEAT_SINGLE_MMAP | URING_FEAT_NODROP | URING_FEAT_RW_CUR_POS | URING_FEAT_EXT_ARG;
    memset(&p->sq, 0, sizeof(p->sq));
    memset(&p->cq, 0, sizeof(p->cq));
    p->sq.head = offsetof(struct uring_shared, sq_head);
    p->sq.tail = offsetof(struct uring_shared, sq_tail);
    p->sq.mask = offsetof(struct uring_shared, sq_mask);
    p->sq.entries = offsetof(struct uring_shared, sq_entries);
    p->sq.stat = offsetof(struct uring_shared, sq_flags);
    p->sq.payload = offsetof(struct uring_shared, sq_dropped);
    p->sq.extra = sizeof(struct uring_shared) + p->cq_entries * sizeof(struct uring_cqe);
    p->cq.head = offsetof(struct uring_shared, cq_head);
    p->cq.tail = offsetof(struct uring_shared, cq_tail);
    p->cq.mask = offsetof(struct uring_shared, cq_mask);
    p->cq.entries = offsetof(struct uring_shared, cq_entries);
    p->cq.stat = offsetof(struct uring_shared, cq_overflow);
    p->cq.payload = sizeof(struct uring_shared);
    p->cq.extra = offsetof(struct uring_shared, cq_flags);
    return 0;
}

/** Allocate and initialize the ring before it can be found by a descriptor. */
static struct uring *ring_new(const struct uring_params *p)
{
    struct uring *ring = kzalloc(sizeof(*ring));

    if (!ring) {
        return NULL;
    }
    ring->queues = area_new(p->sq.extra + p->sq_entries * sizeof(uint32_t));
    ring->sqe_size = (p->flags & URING_SETUP_SQE128) ? 128u : sizeof(struct uring_sqe);
    ring->submit_all = (p->flags & URING_SETUP_SUBMIT_ALL) != 0;
    ring->entries = area_new(p->sq_entries * ring->sqe_size);
    if (!ring->queues || !ring->entries) {
        ring_free(ring);
        return NULL;
    }
    ring->anon.name = "[io_uring]";
    wait_queue_init(&ring->wait);
    ring->shared = ring->queues->base;
    ring->sqes = ring->entries->base;
    ring->cqes = (void *)((char *)ring->shared + p->cq.payload);
    ring->array = (void *)((char *)ring->shared + p->sq.extra);
    ring->sq_entries = p->sq_entries;
    ring->cq_entries = p->cq_entries;
    ring->shared->sq_entries = ring->sq_entries;
    ring->shared->cq_entries = ring->cq_entries;
    ring->shared->sq_mask = ring->sq_entries - 1;
    ring->shared->cq_mask = ring->cq_entries - 1;
    return ring;
}

/** Create a close-on-exec ring descriptor and return its layout to the
 * caller. */
static long uring_setup(isr_params_t *params)
{
    void __user *out = (void __user *)SC_ARG(params, 1);
    struct uring_params p;
    struct uring *ring;
    fd_entry_t *e;
    int fd, rc;

    if (copy_from_user(&p, out, sizeof(p)) != 0) {
        return -EFAULT;
    }
    rc = layout(&p, (uint32_t)SC_ARG(params, 0));
    if (rc != 0) {
        return rc;
    }
    ring = ring_new(&p);
    if (!ring) {
        return -ENOMEM;
    }
    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        ring_free(ring);
        return fd;
    }
    if (copy_to_user(out, &p, sizeof(p)) != 0) {
        fd_free(current_proc->fds, fd);
        ring_free(ring);
        return -EFAULT;
    }
    e = fd_slot(current_proc->fds, fd);
    e->type = FD_TYPE_ANON;
    e->ops = &uring_ops;
    e->priv = ring;
    e->flags = FD_FLAG_READ | FD_FLAG_WRITE | FD_FLAG_CLOEXEC;
    fd_install(current_proc->fds, fd);
    return fd;
}

/** Look up and hold the ring's descriptor through the current call. */
static int uring_lookup(int fd, struct uring **out)
{
    fd_entry_t *e = fd_get(current_proc->fds, fd);

    if (!e) {
        return -EBADF;
    }
    if (e->ops != &uring_ops || (e->flags & FD_FLAG_PATH)) {
        return -EOPNOTSUPP;
    }
    *out = e->priv;
    return 0;
}

void uring_complete(struct uring *ring, uint64_t data, int32_t result)
{
    struct uring_cqe *cqe = &ring->cqes[ring->cq_tail & (ring->cq_entries - 1)];

    ring->reserved--;
    cqe->user_data = data;
    cqe->res = result;
    cqe->flags = 0;
    ring->cq_tail++;
    publish_index(&ring->shared->cq_tail, ring->cq_tail);
    wq_wake(&ring->wait, WQ_DATA);
    if (ring->resources.event &&
        !(load_index(&ring->shared->cq_flags) & URING_CQ_EVENTFD_DISABLED)) {
        eventfd_signal(ring->resources.event);
    }
}

/** Whether the opcode uses a file data or synchronization operation. */
static int data_op(uint8_t op)
{
    return (op >= URING_OP_READV && op <= URING_OP_WRITE_FIXED) || op == URING_OP_READ ||
           op == URING_OP_WRITE;
}

/** Whether the opcode submits or cancels a request the worker can own. */
static int async_op(uint8_t op)
{
    return op == URING_OP_POLL_ADD || op == URING_OP_POLL_REMOVE || op == URING_OP_TIMEOUT ||
           op == URING_OP_TIMEOUT_REMOVE || op == URING_OP_ASYNC_CANCEL;
}

int uring_supported(uint8_t op)
{
    return op == URING_OP_NOP || data_op(op) ||
           (async_available && (async_op(op) || op == URING_OP_URING_CMD));
}

/** Whether the file operation of `sqe` has a field it does not take, as
 * Linux's io_fsync_prep and io_prep_rw judge it: a sync takes only its
 * flag, and only a fixed read or write a buffer's index. */
static int data_fields_bad(const struct uring_sqe *sqe)
{
    if (sqe->opcode == URING_OP_FSYNC) {
        return sqe->addr || sqe->off || sqe->len || sqe->buf_index ||
               (sqe->op_flags & ~URING_FSYNC_DATASYNC);
    }
    return sqe->buf_index && sqe->opcode != URING_OP_READ_FIXED &&
           sqe->opcode != URING_OP_WRITE_FIXED;
}

/** Whether the asynchronous operation of `sqe` has a field it does not
 * take, as Linux's io_poll_add_prep, io_timeout_prep and the preps of the
 * removals judge it: a poll takes its events in 16 bits and no multishot,
 * a timeout one relative timespec and no count, and a removal or a
 * cancellation only its target's tag. */
static int async_fields_bad(const struct uring_sqe *sqe)
{
    if (sqe->opcode == URING_OP_POLL_ADD) {
        return sqe->off || sqe->addr || sqe->len || sqe->op_flags > 0xffffu;
    }
    if (sqe->opcode == URING_OP_TIMEOUT) {
        return sqe->len != 1 || sqe->off || sqe->op_flags;
    }
    return sqe->off || sqe->len || sqe->op_flags;
}

/**
 * The error with which the ring refuses the copied entry `sqe` before it
 * runs, as Linux's io_init_req and the operation's prep refuse one: EINVAL
 * for a field its operation does not take, EOPNOTSUPP for an operation the
 * kernel does not serve; or 0. A refused entry ends the batch unless the
 * ring has IORING_SETUP_SUBMIT_ALL (`submit`). What the entry names, its
 * file, its buffers and its timespec, is read as it runs.
 */
static int32_t sqe_check(const struct uring *ring, const struct uring_sqe *sqe)
{
    if (sqe->opcode == URING_OP_URING_CMD && async_available) {
        return ring->sqe_size != 128u || sqe->personality || sqe->ioprio || sqe->extra ||
                       (sqe->flags & ~URING_SQE_FIXED_FILE) || sqe->op_flags || sqe->buf_index
                   ? -EINVAL
                   : 0;
    }
    if (sqe->personality || sqe->ioprio || sqe->extra || sqe->addr3 || sqe->pad) {
        return -EINVAL;
    }
    if (data_op(sqe->opcode)) {
        return (sqe->flags & ~URING_SQE_FIXED_FILE) || data_fields_bad(sqe) ? -EINVAL : 0;
    }
    if (sqe->flags || sqe->buf_index) {
        return -EINVAL;
    }
    if (async_available && async_op(sqe->opcode)) {
        return async_fields_bad(sqe) ? -EINVAL : 0;
    }
    if (sqe->opcode == URING_OP_NOP) {
        return sqe->op_flags ? -EINVAL : 0;
    }
    return -EOPNOTSUPP;
}

/** Serve a copied entry that `sqe_check` accepted, leaving a CQ slot open
 * for pending cancellation. */
static int32_t run_sqe(struct uring *ring, const struct uring_sqe *sqe, const void *command,
                       int *queued)
{
    if (sqe->opcode == URING_OP_URING_CMD && async_available) {
        return ring->reserved == ring->cq_entries
                   ? -EAGAIN
                   : uring_device_cmd(ring, &ring->resources, sqe, command, queued);
    }
    if (data_op(sqe->opcode)) {
        return uring_data(&ring->resources, sqe);
    }
    if (async_available && async_op(sqe->opcode)) {
        if ((sqe->opcode == URING_OP_POLL_ADD || sqe->opcode == URING_OP_TIMEOUT) &&
            ring->reserved == ring->cq_entries) {
            return -EAGAIN;
        }
        return uring_async_submit(ring, sqe, queued);
    }
    return 0;
}

/** Consume the submitted range, reserving CQ space before an operation
 * sleeps. An entry `sqe_check` refuses completes with its error and, unless
 * the ring has IORING_SETUP_SUBMIT_ALL, is the batch's last, counted among
 * those consumed, as in Linux's io_submit_sqes. */
static long submit(struct uring *ring, uint32_t count)
{
    uint32_t tail = load_index(&ring->shared->sq_tail);
    uint32_t available = tail - ring->sq_head;
    uint32_t done = 0, index;
    union {
        struct uring_sqe base;
        char extended[128];
    } sqe;
    int32_t rc;
    int queued, refused;

    if (available > ring->sq_entries) {
        tail = ring->sq_head + ring->sq_entries;
    }
    while (done < count && tail - ring->sq_head && tail - ring->sq_head <= ring->sq_entries) {
        if (cq_ready(ring) + ring->reserved == ring->cq_entries) {
            return done ? (long)done : -EBUSY;
        }
        index = ((volatile uint32_t *)ring->array)[ring->sq_head & (ring->sq_entries - 1)];
        if (index < ring->sq_entries) {
            memcpy(&sqe, ring->sqes + index * ring->sqe_size, ring->sqe_size);
        }
        ring->sq_head++;
        publish_index(&ring->shared->sq_head, ring->sq_head);
        wq_wake(&ring->wait, WQ_ROOM);
        done++;
        if (index >= ring->sq_entries) {
            ring->sq_dropped++;
            publish_index(&ring->shared->sq_dropped, ring->sq_dropped);
            continue;
        }
        ring->reserved++;
        queued = 0;
        rc = sqe_check(ring, &sqe.base);
        refused = rc != 0;
        if (!refused) {
            rc = run_sqe(ring, &sqe.base, sqe.extended + URING_CMD_OFFSET, &queued);
        }
        if (!queued) {
            uring_complete(ring, sqe.base.user_data, rc);
        }
        if (refused && !ring->submit_all) {
            break;
        }
    }
    return done;
}

struct uring_wait {
    struct uring *ring;
    uint32_t min;
};

/** Whether the completion count meets the caller's minimum. */
static int wait_ready(void *arg)
{
    struct uring_wait *wait = arg;

    return cq_ready(wait->ring) >= wait->min;
}

/** Check and extract the mask and optional relative timeout of a CQ wait. */
static int wait_args(uint32_t flags, uintptr_t arg, size_t size, struct poll_deadline *deadline)
{
    struct uring_getevents ext;
    int64_t ts[2];

    deadline->set = 0;
    if (!(flags & URING_ENTER_EXT_ARG)) {
        return arg && size != 8 ? -EINVAL : poll_mask_set(arg, (uint32_t)size);
    }
    if (size != sizeof(ext)) {
        return -EINVAL;
    }
    if (copy_from_user(&ext, (const void __user *)arg, sizeof(ext)) != 0) {
        return -EFAULT;
    }
    if (ext.min_wait_us) {
        return -EINVAL;
    }
    if (ext.ts != (uintptr_t)ext.ts || ext.sigmask != (uintptr_t)ext.sigmask ||
        (in_compat_syscall() && (ext.ts > 0xffffffffu || ext.sigmask > 0xffffffffu))) {
        return -EFAULT;
    }
    if (ext.ts) {
        if (copy_from_user(ts, (const void __user *)(uintptr_t)ext.ts, sizeof(ts)) != 0) {
            return -EFAULT;
        }
        if (ts[0] < 0 || ts[1] < 0 || ts[1] >= 1000000000) {
            return -EINVAL;
        }
        poll_ts_deadline(ts[0], (uint32_t)ts[1], deadline);
    }
    return poll_mask_set((uintptr_t)ext.sigmask, ext.sigmask_size);
}

/** Submit entries and optionally wait on the CQ with a temporary signal
 * mask. */
static long uring_enter(isr_params_t *params)
{
    uint32_t flags = (uint32_t)SC_ARG(params, 3);
    uint32_t requested = (uint32_t)SC_ARG(params, 1);
    struct uring_wait wait;
    struct poll_deadline deadline;
    long done;
    int rc;

    if (flags & ~(URING_ENTER_GETEVENTS | URING_ENTER_EXT_ARG)) {
        return -EINVAL;
    }
    rc = uring_lookup((int)SC_ARG(params, 0), &wait.ring);
    if (rc != 0) {
        return rc;
    }
    done = submit(wait.ring, requested);
    if (done < 0 || (uint32_t)done < requested || !(flags & URING_ENTER_GETEVENTS)) {
        return done;
    }
    wait.min = (uint32_t)SC_ARG(params, 2);
    if (wait.min > wait.ring->cq_entries) {
        wait.min = wait.ring->cq_entries;
    }
    rc = wait_args(flags, SC_ARG(params, 4), SC_ARG(params, 5), &deadline);
    if (rc == 0) {
        if (deadline.set) {
            rc = poll_wait_queue(&wait.ring->wait, wait_ready, &wait, &deadline, "io_cqring_wait");
            if (rc >= 0) {
                rc = rc == 0 && !cq_ready(wait.ring) ? -ETIME : 0;
            }
        } else {
            rc = wq_wait_event_as(&wait.ring->wait, wait_ready, &wait, "io_cqring_wait");
        }
        rc = poll_mask_done(done > 0 ? 0 : rc);
    }
    return done > 0 || rc == 0 ? done : rc;
}

/** Validate a ring descriptor and refuse unimplemented registration
 * commands. */
static long uring_register(isr_params_t *params)
{
    struct uring *ring;
    int rc = uring_lookup((int)SC_ARG(params, 0), &ring);

    return rc != 0 ? rc
                   : uring_resources_ctl(&ring->resources, (uint32_t)SC_ARG(params, 1),
                                         SC_ARG(params, 2), (uint32_t)SC_ARG(params, 3));
}

/** Register the fixed Linux call numbers on the native and compat tables. */
void uring_start(void)
{
    static const struct syscall_def calls[] = {
        {"io_uring_setup", 425, 425, uring_setup, NULL, 0},
        {"io_uring_enter", 426, 426, uring_enter, NULL, 0},
        {"io_uring_register", 427, 427, uring_register, NULL, 0}};
    unsigned int i;

    spin_lock_init(&area_lock, "uring_area");
    async_available = uring_async_start();
    for (i = 0; i < sizeof(calls) / sizeof(calls[0]); i++) {
        (void)syscall_register(&calls[i]);
    }
}
