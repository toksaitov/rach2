/* The real block request pool and lag queue under explicit completion control.
 * host-deps: rach2/sys/tick.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/psi_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 */

#ifndef REQUEST_SOURCE
#define REQUEST_SOURCE "block/request.c"
#endif
#ifndef LAG_SOURCE
#define LAG_SOURCE "block/lag.c"
#endif
#include "block/block.c"
#include REQUEST_SOURCE
#include LAG_SOURCE

extern int printf(const char *format, ...);
extern void abort(void) __attribute__((noreturn));
extern void exit(int status) __attribute__((noreturn));

/** Stop at the first failed contract so a fault cannot corrupt later rows. */
static void check(int ok, const char *what)
{
    if (!ok) {
        printf("request-hosttest: fail: %s\n", what);
        exit(1);
    }
}

/* The boot processor's tick count, which both clocks advance by. */
volatile uint64_t kernel_ticks;

/** Count one tick and run the request pool's clock alone: the lag clock
 *  passes the tick over, so that the rows move the two apart. */
static void request_tick(void)
{
    kernel_ticks++;
    block_request_tick();
    lag_seen = (uint32_t)kernel_ticks;
}

/** Count one tick and run the lag wrapper's clock alone. */
static void lag_tick(void)
{
    kernel_ticks++;
    block_lag_tick();
    req_seen = (uint32_t)kernel_ticks;
}

/* Reuse freed addresses immediately, and count records and DMA pages apart;
 * one of each beyond the pool's sixteen is the reserved request's. */
static struct block_request records[17];
static uint8_t frames[17][PAGE_SIZE];
static int record_used[17];
static int frame_used[17];
static int record_count;
static int frame_count;
static uint32_t irq_depth;
struct percpu cpu_table[NR_CPUS];

#ifndef arch_cpu_id
/** Run as processor zero. */
unsigned int arch_cpu_id(void)
{
    return 0;
}
#endif

/** Whether two option strings are equal. */
static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Save the model's interrupt nesting and enter a masked region. */
uint32_t kirq_save(void)
{
    return irq_depth++;
}

/** Restore the nesting saved by the matching bracket. */
void kirq_restore(uint32_t flags)
{
    check(irq_depth == flags + 1, "interrupt brackets nest");
    irq_depth = flags;
}

/** Whether the model's interrupts are enabled. */
int kirq_enabled(void)
{
    return irq_depth == 0;
}

/** Run with the scheduler on, so that a caller-sync device must be reached
 *  from a system call, as it is once the boot has started init. */
int sched_is_enabled(void)
{
    return 1;
}

/** Allocate a zeroed request record at the first free address. */
void *kzalloc(size_t size)
{
    int i;

    if (size != sizeof(records[0])) {
        abort();
    }
    for (i = 0; i < 17; i++) {
        if (!record_used[i]) {
            record_used[i] = 1;
            record_count++;
            k_memset(&records[i], 0, size);
            return &records[i];
        }
    }
    return 0;
}

/* The lists of page frames a read into frames copies (`req_new`), each of
 * up to LIST_FRAMES frames, the first free one given and its address
 * reused at once. */
#define LIST_SLOTS  4
#define LIST_FRAMES 8
static uintptr_t lists[LIST_SLOTS][LIST_FRAMES];
static int list_used[LIST_SLOTS];
static int list_count; /* lists given out */

/** Give a request's list of frames, which is the one other allocation the
 *  pool makes from the heap. */
void *kmalloc(size_t size)
{
    int i;

    check(size > 0 && size <= sizeof(lists[0]) && size % sizeof(uintptr_t) == 0,
          "the heap is asked only for a list of up to eight frames");
    for (i = 0; i < LIST_SLOTS; i++) {
        if (!list_used[i]) {
            list_used[i] = 1;
            list_count++;
            return lists[i];
        }
    }
    return 0;
}

/** Release a record or a list of frames, retaining its bytes to expose
 *  premature reuse. */
void kfree(void *p)
{
    int i;

    for (i = 0; i < 17; i++) {
        if (p == &records[i] && record_used[i]) {
            record_used[i] = 0;
            record_count--;
            return;
        }
    }
    for (i = 0; i < LIST_SLOTS; i++) {
        if (p == lists[i] && list_used[i]) {
            list_used[i] = 0;
            list_count--;
            return;
        }
    }
    abort();
}

/* The model's page frames that a read into frames fills, at the physical
 * addresses (i + 1) * PAGE_SIZE, each with its count of references; a
 * count of 0 is a free frame, whose bytes nothing may write. */
#define USER_FRAMES 4
static uint8_t user_frames[USER_FRAMES][PAGE_SIZE];
static int frame_refs[USER_FRAMES];

/** The index of the model frame at `phys`, which must be one. */
static int frame_index(uintptr_t phys)
{
    check(phys % PAGE_SIZE == 0 && phys >= PAGE_SIZE && phys <= USER_FRAMES * PAGE_SIZE,
          "a frame named is one of the model's");
    return (int)(phys / PAGE_SIZE) - 1;
}

/** Take a reference on a frame in use. */
void frame_ref(uintptr_t phys)
{
    int i = frame_index(phys);

    check(frame_refs[i] > 0, "a reference is taken only on a frame in use");
    frame_refs[i]++;
}

/** Drop a reference; the last one frees the frame. */
void free_frame(uintptr_t phys)
{
    int i = frame_index(phys);

    check(frame_refs[i] > 0, "a frame's references are dropped once each");
    frame_refs[i]--;
}

/** The bytes of a frame in use, which the model maps at its own address. */
void *kmap_temp(uintptr_t phys)
{
    int i = frame_index(phys);

    check(frame_refs[i] > 0, "only a frame in use is mapped");
    return user_frames[i];
}

/** Nothing to unmap: `kmap_temp` maps nothing. */
void kunmap_temp(void *va)
{
    (void)va;
}

/** Allocate the first free DMA page. */
void *alloc_kernel_frame(void)
{
    int i;

    for (i = 0; i < 17; i++) {
        if (!frame_used[i]) {
            frame_used[i] = 1;
            frame_count++;
            return frames[i];
        }
    }
    return 0;
}

/** Release a DMA page once. */
void free_kernel_frame(void *p)
{
    int i;

    for (i = 0; i < 17; i++) {
        if (p == frames[i] && frame_used[i]) {
            frame_used[i] = 0;
            frame_count--;
            return;
        }
    }
    abort();
}

/* The model heap of multi-page buffers: HEAP_SLOTS runs of up to
 * REQ_KEEP_PAGES pages, the first free one given out whole and its address
 * reused at once. */
#define HEAP_SLOTS 6
static uint8_t heap[HEAP_SLOTS][REQ_KEEP_PAGES * PAGE_SIZE];
static uint32_t heap_pages[HEAP_SLOTS];    /* the pages given, 0 for a free run */
static uint32_t heap_run = REQ_KEEP_PAGES; /* the longest run the heap gives */
static int heap_count;                     /* runs given out */
static int heap_calls;                     /* allocations asked for, given or not */

/** Give the first free run for `count` pages, or NULL when `count` is
 *  longer than `heap_run` or every run is out. */
void *kalloc_pages_try(uint32_t count, uintptr_t *phys)
{
    int i;

    check(count > 1 && count <= REQ_KEEP_PAGES && !phys,
          "a request asks the heap for 2 to 32 pages and no physical address");
    heap_calls++;
    if (count > heap_run) {
        return 0;
    }
    for (i = 0; i < HEAP_SLOTS; i++) {
        if (!heap_pages[i]) {
            heap_pages[i] = count;
            heap_count++;
            return heap[i];
        }
    }
    return 0;
}

/** Take back a run given out, which must come back at the length it was
 *  given. */
void kfree_pages(void *p, uint32_t count)
{
    int i;

    for (i = 0; i < HEAP_SLOTS; i++) {
        if (p == heap[i] && heap_pages[i]) {
            check(heap_pages[i] == count, "a run is given back at the length it was given");
            heap_pages[i] = 0;
            heap_count--;
            return;
        }
    }
    abort();
}

/** The shrinker the pool registered, which the kept-buffer rows call as
 *  reclaim would. */
static struct mem_shrinker *registered_shrinker;

/** Record the pool's shrinker; reclaim runs only when a row calls it. */
void mem_shrinker_register(struct mem_shrinker *s)
{
    check(!registered_shrinker, "the pool registers its shrinker once");
    registered_shrinker = s;
}

/** The model clock, advanced only by explicit request ticks. */
uint32_t timer_now_us(void)
{
    return req_ticks * 10000u;
}

#include "latency.c"

/* What a row runs when the code under test logs a line, given the line's
 * format: a point between two holds of the pool's lock that a row can put a
 * device's answer into, as another processor's interrupt would come. */
static void (*klog_step)(const char *format);

/** Discard diagnostic records, after running the row's step, if any. */
void klog(int level, const char *subsystem, const char *format, ...)
{
    (void)level;
    (void)subsystem;
    if (klog_step) {
        klog_step(format);
    }
}

/** An unexpected path is a failed model setup. */
void k_panic(const char *why)
{
    printf("request-hosttest: panic: %s\n", why);
    abort();
}

/** Install a two-slot pool and a lag wrapper without write faults. */
int kcmdline_value(const char *key, char *out, unsigned int size)
{
    const char *value = same(key, "rach2.blocklag") ? "3" : same(key, "rach2.blockpool") ? "2" : 0;

    if (!value || size < 2) {
        return 0;
    }
    out[0] = value[0];
    out[1] = 0;
    return 1;
}

/** No disk probe option is present. */
int kcmdline_has(const char *key)
{
    (void)key;
    return 0;
}

/** The host fixture supplies its devices directly. */
int ahci_init(void)
{
    return -1;
}
/** The host fixture supplies its devices directly. */
int nvme_init(void)
{
    return -1;
}
/** The host fixture supplies its devices directly. */
int virtio_blk_init(void)
{
    return -1;
}
/** The host fixture supplies its devices directly. */
void platform_disks_probe(void)
{}
/** There is no disk registry in this model. */
int disk_count(void)
{
    return 0;
}
/** No registry entry is requested. */
struct disk *disk_at(int i)
{
    (void)i;
    return 0;
}
/** No partition table is scanned. */
int disk_scan(struct disk *d, block_device_t *dev)
{
    (void)d;
    (void)dev;
    return 0;
}

static int backing_calls;
static uint64_t backing_lba;
static int inside_transfer;

/** Stage bytes without completing the request; try delivery before ready. */
static int read_backing(block_device_t *dev, uint64_t lba, uint32_t count, void *buf)
{
    (void)dev;
    backing_calls++;
    backing_lba = lba;
    if (inside_transfer) {
        check(block_lag_answer(next_generation, 0) == -EAGAIN,
              "an unfinished backing transfer cannot be answered");
        lag_tick();
    }
    k_memset(buf, 0x5A, count * BLOCK_SECTOR_SIZE);
    return 0;
}

/** Observe the request's private copy of a caller's write. */
static int write_backing(block_device_t *dev, uint64_t lba, uint32_t count, const void *buf)
{
    (void)dev;
    (void)lba;
    check(count == 1 && ((const uint8_t *)buf)[0] == 0x37,
          "the backing write receives the caller's bytes");
    backing_calls++;
    return 0;
}

/** A separate sleeping device accepts requests without completing them. */
static int accept(block_device_t *dev, struct block_request *r)
{
    (void)dev;
    k_memset(r->page, 0x6B, r->count * BLOCK_SECTOR_SIZE);
    return 0;
}

static int waits;
static void (*wait_step)(wait_queue_t *, wq_cond_fn, void *);
/* The last queue a waker woke while it held a lock of its own, which only a
 * request's own caller's queue is. */
static wait_queue_t *last_woken;
static uint8_t output[BLOCK_SECTOR_SIZE];

/** Complete a synchronous write or flush only after its caller blocks. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    struct block_request *r = arg;

    if (wait_step) {
        wait_step(wq, cond, arg);
        return 0;
    }
    check(wq == r->waiter && wq != &pool_wq, "the caller sleeps on a queue of its own");
    last_woken = 0;
    check(!irq_depth && !cond(arg), "the caller waits with interrupts enabled");
    check(r->held_by_caller && r->held_by_device,
          "both owners retain the request while the caller waits");
    check(r->page != output, "the device owns a private page");
    waits++;
    check(block_lag_answer(r->generation, 0) == 0, "the blocked call can be answered");
    check(cond(arg) && last_woken == wq, "the completion wakes the caller's own queue");
    check(block_lag_answer(r->generation, 1) == 0, "a duplicate before caller release is dropped");
    check(r->status == 0 && r->held_by_caller && !r->held_by_device,
          "a duplicate preserves the completed result and caller ownership");
    return 0;
}

/** Wakes are notifications; the model calls each wait condition itself. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** A wake under the waker's lock: record the queue. */
void wq_wake_all_deferred(wait_queue_t *wq, uint64_t *cpus)
{
    (void)cpus;
    last_woken = wq;
}

/** A queue on a caller's stack needs nothing here. */
void wait_queue_init(wait_queue_t *wq)
{
    (void)wq;
}

/** No processor is interrupted in the model. */
void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

/** Require a successful fixture setup before dereferencing a request. */
static struct block_request *begin(block_device_t *dev, uint32_t *gen)
{
    struct block_request *r = block_request_begin(dev, 7, 1, gen);

    if (!r) {
        printf("request-hosttest: fail: request setup\n");
        abort();
    }
    return r;
}

/** Test refused admission, cleaning up an unexpectedly accepted request. */
static int refused(block_device_t *dev)
{
    uint32_t gen;
    struct block_request *r = block_request_begin(dev, 0, 1, &gen);
    int status;

    if (!r) {
        return 1;
    }
    block_lag_answer(gen, 0);
    block_request_ended(r, gen, output, &status);
    block_lag_answer(gen, 1);
    return 0;
}

static block_device_t backing, other;
static block_device_t *lag;
static block_partition_t first, second;

/** Expire a held request, leave its caller, and deliver its answer late. */
static void quarantine(struct block_request *fresh, uint32_t gf)
{
    struct block_request *a, *b;
    uint32_t ga, gb;
    int status, i;

    for (i = 0; i < 5; i++) {
        request_tick();
    }
    check(fresh->state == BLOCK_REQ_IN_FLIGHT && fresh->overdue == 1,
          "one expired period keeps a request in flight");
    request_tick();
    check(fresh->state == BLOCK_REQ_QUARANTINED && block_quarantines() == 1,
          "the last period quarantines the held request");
    check(block_request_ended(fresh, gf, output, &status) && status == -EIO,
          "the caller can leave a quarantined request");
    check(record_count == 1 && frame_count == 1 && fresh->held_by_device && !fresh->held_by_caller,
          "caller release cannot free a page still owned by the device");
    check(refused(&first.device) && lag->stalled, "a quarantined device admits no further request");
    b = begin(&other, &gb);
    check(block_lag_answer(gf, 0) == 0, "a late answer releases quarantine");
    check(record_count == 1 && frame_count == 1 && !lag->stalled,
          "late completion frees the abandoned page and clears the stall");
    a = begin(&first.device, &ga);
    check(a == fresh && ga != gf, "a freed quarantine slot can be reused");
    check(block_lag_answer(gf, 1) == 0 && a->state == BLOCK_REQ_IN_FLIGHT,
          "a duplicate after quarantine cannot complete the next request");
    check(block_lag_answer(ga, 0) == 0, "the new request completes by its own generation");
    check(block_request_ended(a, ga, output, &status) && status == 0, "the new read succeeds");
    check(block_lag_answer(ga, 1) == 0, "the final duplicate is dropped after release");
    block_request_complete(b, gb, 0);
    check(block_request_ended(b, gb, output, &status) && status == 0,
          "the other device stays usable");
}

/** Complete independent reads and reject stale answers after address reuse. */
static void completion(void)
{
    struct block_request *a, *b, *fresh;
    uint32_t ga, gb, gf;
    int status, i;

    inside_transfer = 1;
    a = begin(&first.device, &ga);
    inside_transfer = 0;
    check(backing_lba == 107 && backing_calls == 1, "a partition forwards its physical LBA once");
    check(a->owner == lag && a->device == &first.device,
          "the partition is accounted to its submitter");
    check(refused(&second.device), "two partitions share their device's pool allowance");
    b = begin(&other, &gb);
    check(block_in_flight() == 2 && record_count == 2 && frame_count == 2,
          "an independent device can use the remaining slot");
    for (i = 0; i < 1000; i++) {
        lag_tick();
    }
    check(a->state == BLOCK_REQ_IN_FLIGHT && a->page[0] == 0xEE,
          "timer activity cannot deliver a held read");
    k_memset(output, 0x11, sizeof(output));
    check(!block_request_ended(a, ga, output, &status) && output[0] == 0x11,
          "an unfinished read copies no bytes to its caller");
    block_request_complete(a, ga + 100, -EIO);
    check(a->state == BLOCK_REQ_IN_FLIGHT && a->held_by_device,
          "a wrong generation cannot complete or release a request");
    block_request_complete(b, gb, 0);
    check(a->state == BLOCK_REQ_IN_FLIGHT && block_overlaps() == 1,
          "an independent request completes while the held one waits");
    check(block_request_ended(b, gb, output, &status) && status == 0 && output[0] == 0x6B,
          "the independent read returns its own bytes");
    check(block_lag_answer(ga + 100, 0) == -ENOENT, "an unknown capture changes no request");
    check(block_lag_answer(ga, 1) == -EAGAIN, "a duplicate cannot precede its answer");
    check(block_lag_answer(ga, 0) == 0 && a->state == BLOCK_REQ_DONE,
          "an explicit answer completes the selected read");
    check(a->held_by_caller && !a->held_by_device && frame_count == 1,
          "completion retains the page until its caller consumes it");
    check(block_lag_answer(ga, 0) == -EAGAIN, "an answer is delivered only once");
    check(block_request_ended(a, ga, output, &status) && status == 0 && output[0] == 0x5A,
          "the completed read returns staged bytes");
    check(record_count == 0 && frame_count == 0, "both releases free the request and page");
    fresh = begin(&second.device, &gf);
    check(fresh == a && gf != ga, "a new request reuses the address with a new generation");
    check(block_lag_answer(ga, 1) == 0, "deliver the old duplicate after address reuse");
    check(fresh->state == BLOCK_REQ_IN_FLIGHT && fresh->page[0] == 0xEE && fresh->held_by_device,
          "a stale duplicate cannot change the reused request or its page");
    check(block_lag_answer(ga, 1) == -ENOENT, "a duplicate is delivered only once");
    quarantine(fresh, gf);
}

/** A synchronous write and flush retain their request until completion. */
static void write_and_flush(void)
{
    process_t process;

    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    k_memset(output, 0x37, sizeof(output));
    check(block_request(&first.device, 1, 0, 1, output) == 0,
          "a synchronous write waits for completion");
    check(block_flush(&first.device) == 0 && waits == 2,
          "a flush uses the same wait and ownership path");
    cpu_table[0].current = 0;
}

static struct block_request *own_held;
static int own_submits;
static uint64_t own_lba; /* the sector the last submit was given */

/** A driver on a lock of its own: its submit and flush run with interrupts
 *  on, and it holds the request for its interrupt. */
static int own_submit(block_device_t *dev, struct block_request *r)
{
    (void)dev;
    check(!irq_depth, "a driver is called with interrupts on");
    k_memset(r->page, 0x6B, r->count * BLOCK_SECTOR_SIZE);
    own_held = r;
    own_lba = r->lba;
    own_submits++;
    return 0;
}

/** The caller sleeps on its own request, and the driver's interrupt, with
 *  interrupts off, completes it, which ends the wait. */
static void interrupt_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    struct block_request *r = arg;
    uint32_t flags;

    check(r == own_held && !cond(arg) && !irq_depth && wq == r->waiter,
          "the caller waits on its own request's queue with interrupts on");
    last_woken = 0;
    flags = kirq_save();
    block_request_complete(r, r->generation, 0);
    kirq_restore(flags);
    check(cond(arg) && last_woken == wq,
          "a completion from the interrupt wakes the caller's queue");
}

/** A read, a flush and a view's read, from submit to completion to wait,
 *  each answered from the driver's interrupt. */
static void interrupt_path(void)
{
    block_device_t own = other;
    block_partition_t view;
    process_t process;

    own.flags = 0;
    own.submit = own_submit;
    own.flush = own_submit;
    own.deadline_ticks = 100;
    block_partition_init(&view, &own, 10, 100);
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    wait_step = interrupt_wait;
    k_memset(output, 0, sizeof(output));
    check(block_request(&own, 0, 0, 1, output) == 0 && output[0] == 0x6B,
          "a device's read is answered from its interrupt");
    check(block_flush(&own) == 0, "a device's flush is answered the same way");
    check(block_request(&view.device, 0, 0, 1, output) == 0 && own_lba == 10,
          "and so is a view's read, at the device's sector");
    check(own_submits == 3, "each is given to the driver once");
    wait_step = 0;
    cpu_table[0].current = 0;
    check(live == 0 && record_count == 0 && frame_count == 0,
          "the interrupt's rows leave no request behind");
}

/** Advance only the real request pool's logical clock. */
static void advance(unsigned ticks)
{
    while (ticks-- > 0) {
        request_tick();
    }
}

/** Answer `r`, and take the answer as its caller does: 1 when it is good. */
static int queue_answer(struct block_request *r, uint32_t gen)
{
    int status = 1;

    block_request_complete(r, gen, 0);
    return block_request_ended(r, gen, output, &status) && status == 0;
}

/**
 * The time of requests that a driver sends one at a time, for two units of one
 * stick and a device beside them, with four periods of four ticks: it begins
 * when a request is sent, and neither the wait behind another nor the time of
 * another stick's is a part of it. Behind a request that was given up on, or
 * with none out, the wait has an end too. The clock begins at `start`.
 */
static void queue_deadlines(uint32_t start)
{
    block_device_t unit[2], beside;
    struct block_request *front, *behind, *far;
    uint32_t gf, gb, gr;
    int round;

    check(live == 0, "the stick's rows start with no live request");
    req_ticks = start;
    unit[0] = other;
    unit[0].deadline_ticks = unit[0].deadline_limit = 4;
    unit[0].sender = unit;
    unit[1] = beside = unit[0];
    beside.sender = &beside;

    front = begin(&unit[0], &gf);
    behind = begin(&unit[1], &gb);
    block_request_sent(front);
    for (round = 0; round < 3; round++) {
        advance(15);
        check(front->state == BLOCK_REQ_IN_FLIGHT && front->overdue == 3,
              "a request that was sent has all of its periods from then on");
        check(behind->state == BLOCK_REQ_IN_FLIGHT && behind->overdue == 0,
              "and one that waits behind it has lost none");
        check(queue_answer(front, gf), "the first is answered in time");
        front = behind;
        gf = gb;
        behind = begin(&unit[round & 1], &gb);
        block_request_sent(front);
    }

    advance(16);
    check(front->state == BLOCK_REQ_QUARANTINED && behind->state == BLOCK_REQ_IN_FLIGHT,
          "a silent stick's first request is given up on, and not the one behind it");
    advance(16);
    check(behind->state == BLOCK_REQ_QUARANTINED && unit[0].stalled + unit[1].stalled != 0,
          "which ends too, its periods after those of the first");
    block_request_complete(front, gf, 0);
    block_request_sent(behind);
    check(behind->state == BLOCK_REQ_QUARANTINED, "one given up on stays so when it is sent");
    block_request_complete(behind, gb, 0);
    check(block_request_ended(front, gf, output, &round) && round == -EIO &&
              block_request_ended(behind, gb, output, &round) && round == -EIO && live == 0,
          "both callers have their failure, and nothing is left");

    far = begin(&beside, &gr);
    behind = begin(&unit[0], &gb);
    block_request_sent(far);
    advance(15);
    check(behind->state == BLOCK_REQ_IN_FLIGHT && behind->overdue == 3,
          "a request that is never sent has its periods, whatever another stick does");
    check(queue_answer(behind, gb) && queue_answer(far, gr), "both are answered");

    front = begin(&unit[0], &gf);
    behind = begin(&unit[1], &gb);
    block_request_sent(front);
    block_request_sent(behind);
    advance(7);
    check(front->overdue == 1 && behind->overdue == 1, "two that were sent both have periods");
    block_request_returned(behind);
    block_request_returned(front);
    advance(15);
    check(front->overdue == 3 && behind->overdue == 3,
          "that begin again when the driver has both back, and pass with none out");
    block_request_returned(behind);
    block_request_sent(front);
    advance(15);
    check(front->overdue == 3 && behind->overdue == 0,
          "one to be sent again behind the other loses none");
    check(queue_answer(front, gf) && queue_answer(behind, gb) && live == 0, "and both end well");
}

/** Consume a held read and its duplicate, checking its bytes and result. */
static void answer_read(struct block_request *r, uint32_t gen)
{
    int status;

    check(block_lag_answer(gen, 0) == 0, "deliver a read at the chosen logical tick");
    check(block_request_ended(r, gen, output, &status) && status == 0 && output[0] == 0x5A,
          "a read answered before quarantine succeeds with its staged bytes");
    check(block_lag_answer(gen, 1) == 0, "discard the read's duplicate");
}

/** Check exact deadline boundaries, including the request clock's wrap. */
static void deadline_edges(uint32_t start)
{
    struct block_request *r;
    uint32_t gen;
    unsigned period;

    check(live == 0, "the clock is set only with no live request");
    req_ticks = start;
    lag->deadline_ticks = 4;
    lag->deadline_limit = 4;
    r = begin(lag, &gen);
    advance(3);
    check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 0,
          "a request is not overdue one tick before its first deadline");
    answer_read(r, gen);
    for (period = 1; period < 4; period++) {
        r = begin(lag, &gen);
        advance(period * 4);
        check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == period && !lag->stalled,
              "each nonfinal deadline keeps the request in flight and the device usable");
        answer_read(r, gen);
    }
    r = begin(lag, &gen);
    advance(15);
    check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 3,
          "a request remains answerable one tick before its final deadline");
    answer_read(r, gen);
}

/** Run the request clock once after `n` ticks, as the boot processor's
 *  tick does after `n - 1` ticks that came with interrupts off. */
static void skip_ticks(uint32_t n)
{
    kernel_ticks += n;
    block_request_tick();
    lag_seen = (uint32_t)kernel_ticks;
}

/** Check that the deadlines and the wait count keep the tick count when one
 *  call counts several ticks, that a request taken inside such a span
 *  counts and takes its deadline from the tick it was taken, and that one
 *  answered inside such a span counts the ticks since the last call. */
static void skipped_ticks(void)
{
    struct block_request *r;
    uint32_t gen;
    uint64_t waited;

    check(live == 0, "no request is in flight before the skipped ticks");
    lag->deadline_ticks = 8;
    lag->deadline_limit = 4;
    r = begin(lag, &gen);
    waited = block_wait_ticks();
    skip_ticks(4);
    check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 0 && block_wait_ticks() == waited + 4,
          "one call after four ticks counts four wait ticks");
    skip_ticks(3);
    check(r->overdue == 0, "a request is not overdue one tick before its deadline of eight");
    skip_ticks(1);
    check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 1 && block_wait_ticks() == waited + 8,
          "three calls over eight ticks pass the first deadline");
    answer_read(r, gen);

    kernel_ticks += 3;
    r = begin(lag, &gen);
    waited = block_wait_ticks();
    skip_ticks(1);
    check(block_wait_ticks() == waited + 1,
          "a request taken three ticks into a skipped span counts one tick at the next call");
    skip_ticks(6);
    check(r->overdue == 0, "its deadline counts from when it was taken: not due after seven");
    skip_ticks(1);
    check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 1 && block_wait_ticks() == waited + 8,
          "and passed at eight, each of the eight counted once");
    answer_read(r, gen);

    r = begin(lag, &gen);
    waited = block_wait_ticks();
    skip_ticks(1);
    kernel_ticks += 2;
    answer_read(r, gen);
    check(block_wait_ticks() == waited + 3,
          "a request answered two ticks after the last call counts them at its completion");
    skip_ticks(0);
    check(block_wait_ticks() == waited + 3, "and the next call counts nothing more for it");
}

/** Check that a clock that moves on by many periods at once, as a guest's does
 *  whose host slept, uses up one period of a request in flight and not all:
 *  the device still has the others, each whole, to answer in. */
static void moved_clock(void)
{
    struct block_request *r;
    uint32_t gen;

    check(live == 0, "no request is in flight before the clock moves");
    lag->deadline_ticks = 4;
    lag->deadline_limit = 4;
    r = begin(lag, &gen);
    skip_ticks(100);
    check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 1,
          "a clock that moves on by 25 periods at once passes one deadline");
    advance(3);
    check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 1,
          "the next period is whole: it is not over after three ticks of four");
    advance(8);
    check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 3,
          "the request is answerable to the last tick of its last period");
    answer_read(r, gen);
}

static int flush_expires;
static uint32_t flush_generation;

/** Hold a flush until its first or final deadline. */
static void flush_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    struct block_request *r = arg;
    unsigned ticks = flush_expires ? 8 : 4;

    check(!irq_depth && !cond(arg) && (r->flags & BLOCK_REQ_FLUSH) && wq == r->waiter,
          "a flush blocks on its own queue with an owned request and interrupts enabled");
    last_woken = 0;
    flush_generation = r->generation;
    advance(ticks - 1);
    check(!cond(arg) && r->state == BLOCK_REQ_IN_FLIGHT && r->held_by_device,
          "a flush remains blocked until the chosen deadline or completion");
    request_tick();
    if (flush_expires) {
        check(r->state == BLOCK_REQ_QUARANTINED && r->overdue == 2 && r->held_by_device,
              "the final flush deadline quarantines its DMA page");
    } else {
        check(r->state == BLOCK_REQ_IN_FLIGHT && r->overdue == 1,
              "an overdue flush still waits for the device");
        check(block_lag_answer(r->generation, 0) == 0, "deliver the overdue flush");
    }
    check(cond(arg) && last_woken == wq, "the flush caller wakes on completion or quarantine");
}

/** Check late flush success and ownership after the final deadline. */
static void flush_deadlines(void)
{
    process_t process;

    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    lag->deadline_ticks = 4;
    lag->deadline_limit = 2;
    wait_step = flush_wait;
    flush_expires = 0;
    check(block_flush(lag) == 0 && record_count == 0 && frame_count == 0,
          "a flush answered after one deadline succeeds and releases its page");
    check(block_lag_answer(flush_generation, 1) == 0, "discard the late flush duplicate");
    flush_expires = 1;
    check(block_flush(lag) == -EIO && record_count == 1 && frame_count == 1 && lag->stalled,
          "a flush at its final deadline fails without freeing the device's page");
    check(block_lag_answer(flush_generation, 0) == 0 && record_count == 0 && frame_count == 0 &&
              !lag->stalled,
          "the quarantined flush's late completion frees its page and clears the stall");
    check(block_lag_answer(flush_generation, 1) == 0, "discard the quarantined flush duplicate");
    wait_step = 0;
    cpu_table[0].current = 0;
}

static struct block_request *pool_held;
static uint32_t pool_generation;
static unsigned pool_waits, admitted_waits;

/** Observe the full-pool wait, free a slot, then answer the admitted read. */
static void pool_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    check(!irq_depth && !cond(arg), "a pool or request waiter blocks with interrupts enabled");
    (void)wq;
    if (cond == waiter_woken) {
        pool_waits++;
        check(live == 2 && block_in_flight() == 2, "the third reader observes a full pool");
        advance(9);
        check(!cond(arg), "time alone cannot make a slot in the full pool");
        answer_read(pool_held, pool_generation);
        check(cond(arg), "a completed and consumed request admits the waiting reader");
    } else {
        struct block_request *r = arg;

        admitted_waits++;
        check(r->deadline == req_ticks + 4 && r->overdue == 0,
              "a queued reader's deadline starts at admission after the pool wait");
        block_request_complete(r, r->generation, 0);
        check(cond(arg), "the admitted reader completes normally");
    }
}

/** Two held devices fill the pool; a third waits and gets a fresh deadline. */
static void pool_deadline(void)
{
    block_device_t third;
    process_t process;
    struct block_request *b;
    uint32_t gb;
    int status;

    worst[LAT_DISK] = worst[LAT_DISK_WAIT] = 0;
    lag->deadline_ticks = other.deadline_ticks = 100;
    pool_held = begin(lag, &pool_generation);
    b = begin(&other, &gb);
    third = other;
    third.deadline_ticks = 4;
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    wait_step = pool_wait;
    check(block_request(&third, 0, 0, 1, output) == 0 && output[0] == 0x6B && pool_waits == 1 &&
              admitted_waits == 1,
          "a reader of the third device waits for a slot and succeeds");
    wait_step = 0;
    cpu_table[0].current = 0;
    check(latency_max(LAT_DISK_WAIT) == 90000 && latency_max(LAT_DISK) == 90000,
          "pool and device latency records use the controlled clock and distinct start events");
    block_request_complete(b, gb, 0);
    check(block_request_ended(b, gb, output, &status) && status == 0,
          "the second held device completes after the waiting reader");
}

static uint8_t big_output[24 * BLOCK_SECTOR_SIZE];

/** Complete a read of `count` sectors begun on the other device and consume
 *  it, checking that its bytes reach the caller. */
static void finish_other(struct block_request *r, uint32_t gen, uint32_t count)
{
    int status;

    block_request_complete(r, gen, 0);
    check(block_request_ended(r, gen, big_output, &status) && status == 0 &&
              big_output[count * BLOCK_SECTOR_SIZE - 1] == 0x6B,
          "a multi-page read returns the device's bytes to its caller");
}

/** Under the pool's lock, as the pool frees a request: both holders let
 *  `r` go. */
static void drop_both(struct block_request *r)
{
    uint32_t flags = pool_lock();

    req_let_go(r, 1);
    req_let_go(r, 0);
    pool_unlock(flags);
}

/** A read of two pages takes a new buffer of 32, kept when it is freed; a
 *  read of three takes the kept one, and a read of a page a DMA frame.
 *  Returns the kept buffer. */
static uint8_t *kept_take(void)
{
    struct block_request *r;
    uint8_t *first;
    uint32_t gen;

    r = block_request_begin(&other, 0, 16, &gen);
    check(r && r->pages == REQ_KEEP_PAGES && heap_count == 1 && heap_calls == 1 && frame_count == 0,
          "a read of two pages takes a new buffer of 32 pages from the heap");
    first = r->page;
    finish_other(r, gen, 16);
    check(keep_count == 1 && kept_bufs[0] == first && heap_count == 1 && record_count == 0,
          "the freed request's buffer is kept, not given back to the heap");

    r = block_request_begin(&other, 0, 24, &gen);
    check(r && r->page == first && r->pages == REQ_KEEP_PAGES && keep_count == 0 && heap_calls == 1,
          "a read of three pages takes the kept buffer and asks the heap for nothing");
    finish_other(r, gen, 24);
    check(keep_count == 1 && kept_bufs[0] == first && heap_count == 1,
          "the buffer is kept again when its second request is freed");

    r = block_request_begin(&other, 0, 8, &gen);
    check(r && r->pages == 1 && frame_count == 1 && keep_count == 1 && heap_calls == 1,
          "a read of one page takes a DMA frame and leaves the kept buffer");
    finish_other(r, gen, 8);
    check(frame_count == 0 && keep_count == 1, "the frame goes back and the buffer stays kept");
    return first;
}

/** Of five requests of two pages live at once, the first takes the kept
 *  buffer `first`; freed, four keep their buffers and the fifth gives its
 *  back. Returns the buffer kept last. */
static uint8_t *kept_limit(uint8_t *first)
{
    struct block_request *five[5];
    uint8_t *pages[5];
    uint32_t flags;
    int i;

    flags = kirq_save();
    for (i = 0; i < 5; i++) {
        five[i] = req_new(16, NULL);
        check(five[i] && five[i]->pages == REQ_KEEP_PAGES, "each of five requests gets 32 pages");
        pages[i] = five[i]->page;
    }
    kirq_restore(flags);
    check(pages[0] == first && keep_count == 0 && heap_count == 5 && heap_calls == 5 && live == 5,
          "of five live requests the first takes the kept buffer and four take new ones");
    for (i = 0; i < 4; i++) {
        drop_both(five[i]);
    }
    check(keep_count == REQ_KEEP && heap_count == 5 && kept_bufs[0] == pages[0] &&
              kept_bufs[3] == pages[3],
          "four freed requests leave their four buffers kept");
    drop_both(five[4]);
    check(keep_count == REQ_KEEP && heap_count == 4 && record_count == 0 && live == 0,
          "the fifth freed request gives its buffer back to the heap");
    for (i = 0; i < (int)REQ_KEEP; i++) {
        check(kept_bufs[i] != pages[4], "the buffer given back is not among the kept");
    }
    return pages[3];
}

/** The buffer kept last, `last`, is taken first. Reclaim that may not sleep
 *  then gets nothing; kswapd's gets buffers back until it has the frames it
 *  asked for, and, with none kept, nothing. */
static void kept_drain(uint8_t *last)
{
    struct block_request *r;
    uint32_t flags = kirq_save();

    r = req_new(16, NULL);
    kirq_restore(flags);
    check(r && r->page == last && keep_count == 3 && heap_calls == 5,
          "the buffer kept last is taken first");
    drop_both(r);
    check(keep_count == REQ_KEEP && kept_bufs[3] == last, "and it is kept again when freed");

    check(registered_shrinker == &keep_shrinker, "the pool registered its shrinker at init");
    check(registered_shrinker->shrink(registered_shrinker, 1, 0) == 0 && keep_count == REQ_KEEP &&
              heap_count == REQ_KEEP,
          "reclaim that may not sleep gets no kept buffer back");
    check(registered_shrinker->shrink(registered_shrinker, 1, 1) == REQ_KEEP_PAGES &&
              keep_count == REQ_KEEP - 1 && heap_count == REQ_KEEP - 1 && irq_depth == 0,
          "kswapd's reclaim of one frame gets one buffer back, 32 pages");
    check(registered_shrinker->shrink(registered_shrinker, REQ_KEEP * REQ_KEEP_PAGES, 1) ==
                  (REQ_KEEP - 1) * REQ_KEEP_PAGES &&
              keep_count == 0 && heap_count == 0,
          "a reclaim of 128 frames gets the other three back, 96 pages");
    check(registered_shrinker->shrink(registered_shrinker, 1, 1) == 0 && heap_count == 0,
          "with none kept, reclaim gets nothing");
}

/** With no record or DMA page to give, a read of a page takes the reserved
 *  request and gives it back at its end; a second one finds it taken. */
static void reserve_taken(void)
{
    struct block_request *r;
    uint32_t gen;
    int i, status, used[17];

    for (i = 0; i < 17; i++) {
        used[i] = frame_used[i];
        frame_used[i] = 1;
    }
    r = block_request_begin(&other, 0, 8, &gen);
    check(r && r == reserve_rec && r->page == reserve_page && reserve_busy && frame_count == 0,
          "a page the DMA pool refuses takes the reserved request");
    check(!block_request_begin(&other, 8, 8, &gen) && live == 1,
          "a second such page finds the reserved request taken");
    block_request_complete(r, gen, 0);
    check(block_request_ended(r, gen, big_output, &status) && status == 0 &&
              big_output[8 * BLOCK_SECTOR_SIZE - 1] == 0x6B,
          "the reserved request reads the device's bytes");
    check(!reserve_busy && live == 0 && record_count == 0 && frame_count == 0,
          "its end gives the reserved request back, record and page kept");
    for (i = 0; i < 17; i++) {
        frame_used[i] = used[i];
    }
}

/** With no kept buffer and no run of 32 pages, a read takes its own length,
 *  which is never kept; with no run of that either, it is refused. */
static void kept_fallback(void)
{
    struct block_request *r;
    uint32_t gen;

    heap_run = 3;
    r = block_request_begin(&other, 0, 24, &gen);
    check(r && r->pages == 3 && heap_count == 1 && heap_calls == 7,
          "with no kept buffer and no run of 32 pages, a read of three pages takes three");
    finish_other(r, gen, 24);
    check(keep_count == 0 && heap_count == 0,
          "a buffer of other than 32 pages goes back to the heap, never kept");

    heap_run = 2;
    check(!block_request_begin(&other, 0, 24, &gen) && heap_calls == 9 && record_count == 0 &&
              heap_count == 0 && live == 0,
          "a read the heap cannot hold even at its own length is refused and frees its record");
    heap_run = REQ_KEEP_PAGES;
}

/**
 * Check the kept buffers of REQ_KEEP_PAGES heap pages against Linux 6.12.115's
 * mempool: a freed element is kept while fewer than the minimum are and given
 * back to the allocator past it (mempool_free, mm/mempool.c:559-568), the
 * last kept is the first taken (remove_element, mm/mempool.c:167), and the
 * pool's end gives every element back (mempool_exit, mm/mempool.c:188-191).
 * The pool takes a kept buffer before it asks the heap, where mempool_alloc
 * asks its allocator first (mm/mempool.c:422-431), since a new buffer is
 * mapped and unmapped at a cost the transfer does not have. The rows count
 * the heap's calls from the first, so they run in this order.
 */
static void kept_buffers(void)
{
    check(live == 0 && keep_count == 0 && heap_count == 0 && heap_calls == 0,
          "the kept-buffer rows start with no request and no buffer");
    other.max_sectors = 24;
    kept_drain(kept_limit(kept_take()));
    kept_fallback();
    other.max_sectors = 0;
}

/* The device given page frames (`BLOCK_FRAMES`): the request it holds and
 * whether its wait answers at once or lets the request be quarantined. */
static struct block_request *frames_held;
static uint32_t frames_generation;
static int frames_expire;

/** A controller given frames: it records the request, which must name the
 *  frames in place of a buffer, and answers in the caller's wait. */
static int frames_submit(block_device_t *dev, struct block_request *r)
{
    (void)dev;
    check(r->frames && !r->page && r->count == 16,
          "a read into frames names the caller's frames and has no buffer");
    frames_held = r;
    frames_generation = r->generation;
    return 0;
}

/** The device fills each frame of `r` with `byte`, as its DMA would, which
 *  only a frame some holder still keeps may take. */
static void frames_dma(struct block_request *r, uint8_t byte)
{
    uint32_t i;

    for (i = 0; i < 2; i++) {
        check(frame_refs[frame_index(r->frames[i])] > 0,
              "the device writes only into frames a holder keeps");
        k_memset(user_frames[frame_index(r->frames[i])], byte, PAGE_SIZE);
    }
}

/** Answer the read into frames from the device's interrupt, or tick it to
 *  its last deadline, which quarantines it with the frames still the
 *  device's. */
static void frames_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    struct block_request *r = arg;
    uint32_t flags;

    check(r == frames_held && !cond(arg) && !irq_depth && wq == r->waiter,
          "the caller of a read into frames waits on its own request's queue");
    check(frame_refs[frame_index(r->frames[0])] == 2 && frame_refs[frame_index(r->frames[1])] == 2,
          "the request holds a reference on each of its frames");
    if (frames_expire) {
        advance(8);
        check(r->state == BLOCK_REQ_QUARANTINED && r->held_by_device && cond(arg),
              "the last deadline quarantines the read and wakes its caller");
        return;
    }
    frames_dma(r, 0x3C);
    flags = kirq_save();
    block_request_complete(r, r->generation, 0);
    kirq_restore(flags);
    check(cond(arg), "the completion ends the caller's wait");
}

/**
 * A read into page frames, as the file page cache reads a window
 * (`block_read_frames`): the device fills the frames themselves, with no
 * buffer and no copy, and the request's references come back at the end; a
 * read given up on keeps its references until the device answers late, so
 * that a frame the caller let go of is not freed, nor read into again,
 * while the device may still write it, as Linux leaves a folio locked until
 * its bio ends. The caller then reads the page again into a new frame, as a
 * fault does (`disk_page_fetch`).
 */
static void frames_read(void)
{
    block_device_t dev = other;
    uintptr_t want[2] = {PAGE_SIZE, 2 * PAGE_SIZE};
    process_t process;

    dev.flags = BLOCK_FRAMES;
    dev.submit = frames_submit;
    dev.max_sectors = 16;
    dev.deadline_ticks = 4;
    dev.deadline_limit = 2;
    dev.stalled = 0;
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    wait_step = frames_wait;
    frame_refs[0] = frame_refs[1] = 1;

    frames_expire = 0;
    check(block_read_frames(&dev, 0, 16, want) == 0 && user_frames[0][0] == 0x3C &&
              user_frames[1][PAGE_SIZE - 1] == 0x3C,
          "a read into frames lands in the caller's frames");
    check(frame_refs[0] == 1 && frame_refs[1] == 1 && list_count == 0 && record_count == 0 &&
              live == 0,
          "a completed read gives back its references, its list and its record");

    frames_expire = 1;
    check(block_read_frames(&dev, 0, 16, want) == -EIO, "a quarantined read into frames fails");
    check(frame_refs[0] == 2 && frame_refs[1] == 2 && list_count == 1 && record_count == 1 &&
              frames_held->held_by_device && !frames_held->held_by_caller,
          "a quarantined read keeps its references on the frames the device owns");
    free_frame(want[0]);
    free_frame(want[1]);
    check(frame_refs[0] == 1 && frame_refs[1] == 1,
          "the caller lets go of the frames, which stay held for the device");
    check(refused(&dev) && dev.stalled, "the stalled device admits no other request meanwhile");
    frame_refs[2] = 1;
    want[0] = 3 * PAGE_SIZE;
    frames_dma(frames_held, 0x77);
    check(user_frames[0][0] == 0x77 && user_frames[2][0] == 0,
          "the late transfer lands in the old frames, not the new one");
    block_request_complete(frames_held, frames_generation, 0);
    check(frame_refs[0] == 0 && frame_refs[1] == 0 && list_count == 0 && record_count == 0 &&
              live == 0 && !dev.stalled,
          "the late answer frees the old frames, the list and the record and clears the stall");
    frames_expire = 0;
    k_memset(user_frames[2], 0, PAGE_SIZE);
    frame_refs[3] = 1;
    want[1] = 4 * PAGE_SIZE;
    check(block_read_frames(&dev, 0, 16, want) == 0 && user_frames[2][0] == 0x3C &&
              user_frames[3][0] == 0x3C && frame_refs[2] == 1 && frame_refs[3] == 1,
          "the read again goes into the new frames");
    free_frame(want[0]);
    free_frame(want[1]);
    wait_step = 0;
    cpu_table[0].current = 0;
}

/* A read started without a waiter (`block_read_frames_async`): the request
 * the device holds, its generation, and what its completion was called
 * with. */
static struct block_request *async_held;
static uint32_t async_generation;
static uint64_t async_lba; /* the sector the device was given */
static int async_calls;
static int async_status;
static uint32_t async_index, async_pages;

/** A controller given frames that answers nothing by itself: it records
 *  the request for the row to answer. */
static int async_submit(block_device_t *dev, struct block_request *r)
{
    (void)dev;
    check(r->frames && !r->page && r->done_fn, "a read without a waiter names a completion");
    async_held = r;
    async_generation = r->generation;
    async_lba = r->lba;
    return 0;
}

/** The completion the reads call: it counts its calls and checks that the
 *  request still holds a reference on each frame it reports. */
static void async_done(void *arg, uint32_t index, const uintptr_t *frames, uint32_t pages,
                       int status)
{
    uint32_t i;

    check(arg == &async_calls, "the completion gets the caller's argument");
    check(block_device_holds(async_held->device) == (req_is_live(async_held) ? 1 : 0),
          "a read whose completion runs still holds its device, unless it is lost");
    for (i = 0; i < pages; i++) {
        check(frame_refs[frame_index(frames[i])] > 0,
              "a completion is called while the request holds its frames");
    }
    async_calls++;
    async_status = status;
    async_index = index;
    async_pages = pages;
}

/** The device's late answer, delivered at the tick's log of its
 *  quarantines: after the tick has let go of the pool's lock with the read
 *  quarantined and before it calls the completions it claimed. */
static void late_answer_step(const char *format)
{
    if (!same(format, "request deadline: %d slots quarantined")) {
        return;
    }
    klog_step = 0;
    check(async_held->state == BLOCK_REQ_QUARANTINED && async_calls == 0,
          "the answer comes between the quarantine and its completion");
    block_request_complete(async_held, async_generation, 0);
    check(async_calls == 0 && async_held->state == BLOCK_REQ_DONE && async_held->held_by_caller &&
              !async_held->held_by_device,
          "a late answer leaves the claimed completion to the tick and the request to its hold");
}

/** Set `dev` up as a device given frames with its own submit, two frames
 *  to a request, run from a system call. */
static void async_device(block_device_t *dev, uint64_t sectors)
{
    *dev = other;
    dev->flags = BLOCK_FRAMES;
    dev->submit = async_submit;
    dev->max_sectors = 16;
    dev->deadline_ticks = 4;
    dev->deadline_limit = 2;
    dev->stalled = 0;
    dev->sector_count = sectors;
    k_memset(&dev->stats, 0, sizeof(dev->stats));
}

/**
 * The quarantine of a read without a waiter against its late answer. The
 * tick quarantines the read under the pool's lock and calls its completion
 * after letting go of it, as it calls each with no lock of the pool's; an
 * answer of the device's in between must not leave the completion uncalled,
 * which would keep the caller's hold, the frames and the cache's locked
 * pages for good. The tick claims the call in the hold that quarantines.
 * Then the answer after the tick: the completion runs once, at the tick,
 * and the frames stay the request's until the answer.
 */
static void async_quarantine(void)
{
    block_device_t dev;
    uintptr_t want[2] = {PAGE_SIZE, 2 * PAGE_SIZE};
    struct block_frames_done done;
    process_t process;

    async_device(&dev, 1000);
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    frame_refs[0] = frame_refs[1] = 1;
    done.fn = async_done;
    done.arg = &async_calls;
    done.index = 5;

    async_calls = 0;
    check(block_read_frames_async(&dev, 0, 16, want, &done) == 16 && async_held &&
              frame_refs[0] == 2 && frame_refs[1] == 2,
          "a read without a waiter is submitted holding its frames");
    klog_step = late_answer_step;
    advance(8);
    check(!klog_step, "the tick quarantined the read and logged it");
    check(async_calls == 1 && async_status == -EIO && async_index == 5 && async_pages == 2,
          "the tick calls the completion of a read answered after its quarantine, once");
    check(frame_refs[0] == 1 && frame_refs[1] == 1 && live == 0 && record_count == 0 &&
              list_count == 0 && quarantined_count == 0 && !dev.stalled,
          "the read answered late and ended gives back its frames, its list and its record");
    check(dev.stats.in_flight == 0, "the ended read is no longer counted in flight");

    async_calls = 0;
    async_held = 0;
    check(block_read_frames_async(&dev, 0, 16, want, &done) == 16 && async_held,
          "a second read without a waiter is submitted");
    advance(8);
    check(async_calls == 1 && async_status == -EIO,
          "the tick calls a quarantined read's completion with -EIO");
    check(frame_refs[0] == 2 && frame_refs[1] == 2 && async_held->held_by_device &&
              !async_held->held_by_caller && live == 1,
          "the quarantined read keeps its frames for the device");
    advance(8);
    check(async_calls == 1, "a later tick calls no completion again");
    block_request_complete(async_held, async_generation, 0);
    check(async_calls == 1 && frame_refs[0] == 1 && frame_refs[1] == 1 && live == 0 &&
              list_count == 0 && !dev.stalled,
          "the late answer frees the read without a second call of its completion");
    free_frame(want[0]);
    free_frame(want[1]);
    async_held = 0;
    cpu_table[0].current = 0;
}

/* The waits `block_settle` made in the settle row. */
static int settle_waits;

/** Sleep in `block_settle`: the read in flight is answered, as its
 *  interrupt would end the sleep. */
static void settle_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    check(wq == &pool_wq && !cond(arg) && async_held,
          "a settle sleeps on the pool's queue while a read overlaps its sectors");
    settle_waits++;
    block_request_complete(async_held, async_generation, 0);
    async_held = 0;
    check(cond(arg), "the read's answer ends the settle");
}

/**
 * A settle through a partition. A partition's submit adds the view's
 * offset to the request's `lba`, so a read of sector 80 of a view at 2048
 * goes to the disk at 2128; a file system on the view frees sectors 80 to
 * 87 and settles them in the view's numbers, and must wait for that read,
 * which compares both in the disk's numbers. A settle of other sectors
 * goes on while the read is in flight, and a settle through the disk
 * itself, in its numbers, waits too.
 */
static void async_settle(void)
{
    block_device_t dev;
    block_partition_t view;
    uintptr_t want[1] = {PAGE_SIZE};
    struct block_frames_done done;
    process_t process;

    async_device(&dev, 4096);
    k_memset(&view, 0, sizeof(view));
    block_partition_init(&view, &dev, 2048, 1000);
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    frame_refs[0] = 1;
    done.fn = async_done;
    done.arg = &async_calls;
    done.index = 0;
    wait_step = settle_wait;
    settle_waits = 0;

    async_calls = 0;
    check(block_read_frames_async(&view.device, 80, 8, want, &done) == 8 && async_held &&
              async_lba == 2128 && async_held->device == &view.device,
          "a read through the view reaches the disk at the view's offset");
    block_settle(&view.device, 88, 8);
    block_settle(&view.device, 0, 80);
    block_settle(&dev, 80, 8);
    check(settle_waits == 0 && async_held,
          "a settle of sectors the read does not cover goes on while it is in flight");
    block_settle(&view.device, 80, 8);
    check(settle_waits == 1 && async_calls == 1 && async_status == 0,
          "a settle in the view's numbers waits for the read the disk has at 2128");

    check(block_read_frames_async(&view.device, 84, 8, want, &done) == 8 && async_held,
          "a second read through the view, of its sectors 84 to 91, is submitted");
    block_settle(&dev, 2135, 1);
    check(settle_waits == 2 && async_calls == 2,
          "a settle through the disk in its numbers waits for a read through the view");
    check(frame_refs[0] == 1 && live == 0 && list_count == 0, "the settled reads leave nothing");
    free_frame(want[0]);
    wait_step = 0;
    cpu_table[0].current = 0;
}

static struct block_request *set_held[BLOCK_WRITES_MOST]; /* by the first sector */
static int set_refuses;                                   /* the driver takes no more */

/** A driver that has several writes at once, each held for its interrupt. */
static int set_submit(block_device_t *dev, struct block_request *r)
{
    (void)dev;
    check(!irq_depth && r->write && r->flags == BLOCK_REQ_NOFLUSH && r->waiter,
          "a set's write reaches the driver with its flags and its queue");
    if (set_refuses) {
        return -EIO;
    }
    set_held[r->lba] = r;
    return 0;
}

/** Answer the write at sector `lba` with `status`, from the interrupt. */
static void set_answer(uint64_t lba, int status)
{
    uint32_t flags = kirq_save();

    block_request_complete(set_held[lba], set_held[lba]->generation, status);
    kirq_restore(flags);
}

static uint64_t set_next; /* the sector whose write is answered during a wait */

/** A caller with writes out sleeps on the set's queue until one is answered. */
static void set_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    struct block_writes *set = arg;

    check(wq == &set->wq && !irq_depth && !cond(arg), "the set's caller sleeps on its queue");
    last_woken = 0;
    set_answer(set_next, 0);
    check(cond(arg) && last_woken == wq, "an answer wakes the set's caller");
}

/** Send the write of `count` sectors at `lba` and return its place. */
static int set_send(struct block_writes *set, uint64_t lba, uint32_t count)
{
    uint8_t *data;
    int place = block_writes_begin(set, lba, count, &data);

    check(place >= 0 && place < BLOCK_WRITES_MOST, "a set with room takes a write");
    k_memset(data, (int)lba + 1, count * BLOCK_SECTOR_SIZE);
    check(block_writes_send(set, place, BLOCK_REQ_NOFLUSH) == 0, "and sends it without a wait");
    check(set_held[lba]->page[0] == lba + 1, "with the bytes the caller gave");
    return place;
}

/** Several writes of one caller: as many as a set holds, ended in the order of
 * the answers, one that fails, one refused, one given up on, and no room. */
static void write_sets(void)
{
    block_device_t own = other;
    struct block_writes set;
    process_t process;
    uint32_t gen;
    uint8_t *data;
    uint32_t run = heap_run, pool = pool_size, cap = device_cap;
    int i, place[BLOCK_WRITES_MOST], status;

    own.flags = 0;
    own.submit = set_submit;
    own.deadline_ticks = 4;
    own.deadline_limit = 1;
    k_memset(&own.stats, 0, sizeof(own.stats));
    k_memset(&process, 0, sizeof(process));
    check(!block_writes_open(&set, &own), "a caller outside a system call has no set");
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    own.flags = BLOCK_FAULT_SAFE;
    check(!block_writes_open(&set, &own), "nor has a device that answers in the call");
    own.flags = 0;
    check(block_writes_open(&set, &own), "a device that takes requests has sets");
    wait_step = set_wait;

    place[0] = set_send(&set, 0, 1);
    check(block_writes_begin(&set, 1, 1, &data) == -EAGAIN,
          "past the device's half of the pool a caller with a write out ends one first");
    set_answer(0, 0);
    check(block_writes_end(&set, 0, &status) == place[0] && status == 0, "which it can");

    pool_size = REQ_LIMIT;
    device_cap = REQ_LIMIT / 2;
    for (i = 0; i < BLOCK_WRITES_MOST; i++) {
        place[i] = set_send(&set, (uint64_t)i, 1);
    }
    check(block_writes_begin(&set, 90, 1, &data) == -EAGAIN, "a full set takes no more");
    check(own.stats.in_flight == BLOCK_WRITES_MOST, "each write is in progress");
    check(block_writes_end(&set, 0, &status) == -1, "none has been answered");
    set_answer(4, 0);
    check(block_writes_end(&set, 0, &status) == place[4] && status == 0, "the fifth ends first");
    check(block_writes_end(&set, 0, &status) == -1, "and alone");
    set_answer(1, -EIO);
    check(block_writes_end(&set, 1, &status) == place[1] && status == -EIO,
          "a write that fails ends with its error");
    check(process.disk_waits == 0, "an answer that is there costs no sleep");
    set_next = 5;
    check(block_writes_end(&set, 1, &status) == place[5] && status == 0 && process.disk_waits == 1,
          "a caller that waits gets the write that is answered");
    check(set_send(&set, 1, 1) == place[1], "a place that ended is free again");
    set_refuses = 1;
    i = block_writes_begin(&set, 2, 1, &data);
    check(i >= 0 && block_writes_send(&set, i, BLOCK_REQ_NOFLUSH) == -EIO && set.n == 4 &&
              !set.out[i],
          "a write that the driver refuses is out no more");
    set_refuses = 0;

    heap_run = 1;
    check(block_writes_begin(&set, 80, 16, &data) == -EAGAIN,
          "with writes out a request too long for the heap asks to end one");
    gen = set_held[0]->generation;
    advance(4);
    for (i = 0; i < 4; i++) {
        check(block_writes_end(&set, 0, &status) >= 0 && status == -EIO,
              "a write past its deadlines ends with an error");
    }
    check(set.n == 0 && block_writes_end(&set, 1, &status) == -1, "nothing is out");
    check(own.stats.in_flight == 0 && own.stats.writes == 3, "three writes ended well");
    check(record_count == 4 && set_held[0]->generation == gen, "the device keeps those it has");
    for (i = 0; i < 4; i++) {
        set_answer((uint64_t)i, 0);
    }
    check(block_writes_begin(&set, 80, 16, &data) == -ENOMEM,
          "with none out the caller hears of the heap");
    check(block_writes_begin(&set, own.sector_count, 1, &data) == -EIO, "no write past the end");
    heap_run = run;
    pool_size = pool;
    device_cap = cap;
    wait_step = 0;
    cpu_table[0].current = 0;
    check(live == 0 && quarantined_count == 0 && record_count == 0 && frame_count == 0,
          "the sets' rows leave no request behind");
}

static int lost_in_flush; /* the disk starts again by itself in its next flush */

/** A disk that answers in the call, and may start again in a flush. */
static int cache_submit(block_device_t *dev, struct block_request *r)
{
    own_submits++;
    if ((r->flags & BLOCK_REQ_FLUSH) && lost_in_flush) {
        lost_in_flush = 0;
        dev->restarts++;
    }
    block_request_complete(r, r->generation, 0);
    return 0;
}

/** Send one write of a set on `device` with `req_flags`, and return its
 *  status. */
static int set_write(block_device_t *device, uint32_t req_flags)
{
    struct block_writes set;
    uint8_t *data;
    int place, status = 1;

    check(block_writes_open(&set, device), "a disk with a cache has sets");
    place = block_writes_begin(&set, 3, 1, &data);
    check(place >= 0 && block_writes_send(&set, place, req_flags) == 0 &&
              block_writes_end(&set, 0, &status) == place,
          "a set's write is answered");
    return status;
}

/**
 * A disk that lost the writes in its cache, which its driver counted: the next
 * flush through each view of it fails, once, whether the disk has anything to
 * flush or not, and so does a write that stands for a flush. A write that owes
 * its flush, and one that owes none, are answered.
 */
static void lost_cache(void)
{
    block_device_t own = other;
    block_partition_t one, two;
    process_t process;
    int asked;

    own.flags = BLOCK_WRITE_THROUGH;
    own.submit = own.flush = cache_submit;
    own.unflushed = 0;
    own.restarts = own.restarts_told = 0;
    block_partition_init(&one, &own, 10, 100);
    block_partition_init(&two, &own, 200, 100);
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    asked = own_submits;
    check(block_flush(&one.device) == 0 && own_submits == asked,
          "a disk with nothing in its cache is not asked to flush it");
    own.restarts = 1;
    check(block_request_flags(&one.device, 1, 0, 1, output, BLOCK_REQ_NOFLUSH) == 0 &&
              block_request_flags(&one.device, 1, 0, 1, output, BLOCK_REQ_VOLATILE) == 0 &&
              block_request(&one.device, 0, 0, 1, output) == 0,
          "after a loss a write without a flush, and a read, are answered");
    check(block_request(&one.device, 1, 0, 1, output) == -EIO, "a write with one fails");
    check(block_request(&one.device, 1, 0, 1, output) == 0 && block_flush(&one.device) == 0,
          "once");
    asked = own_submits;
    check(block_flush(&two.device) == -EIO && own_submits == asked,
          "the other view's flush fails too, with nothing left to flush");
    check(block_flush(&two.device) == 0, "once");

    own.unflushed = 1;
    lost_in_flush = 1;
    check(block_flush(&one.device) == -EIO && own_submits == asked + 1,
          "a flush in which the disk starts again fails, though the disk answers it");
    check(set_write(&two.device, BLOCK_REQ_NOFLUSH) == 0, "a set's write without a flush does not");
    check(set_write(&two.device, 0) == -EIO && set_write(&two.device, 0) == 0,
          "a set's write with one does, once");

    own.restarts++;
    own.flush = 0;
    check(block_request(&own, 1, 0, 1, output) == 0 && block_flush(&own) == 0,
          "a disk that flushes each write itself reports its losses itself");
    cpu_table[0].current = 0;
    check(live == 0 && record_count == 0 && frame_count == 0,
          "the lost cache's rows leave no request behind");
}

static struct block_request *late_held[3]; /* what the disk keeps, in turn */
static int late_kept;                      /* how many it was given to keep */
static int late_keeps;                     /* it keeps what it is given */
static int late_submits;                   /* requests that reached it */

/** A disk that keeps the requests it is given while `late_keeps` is set, for a
 *  row to answer after their deadlines, and answers any other in the call. */
static int late_submit(block_device_t *dev, struct block_request *r)
{
    (void)dev;
    late_submits++;
    if (late_keeps) {
        late_held[late_kept++] = r;
    } else {
        block_request_complete(r, r->generation, 0);
    }
    return 0;
}

/** A caller's sleep through the one period of whatever the disk keeps. */
static void late_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    advance(4);
    check(cond(arg), "the caller of a request given up on wakes");
}

/**
 * Writes over the sectors of one that was given up on. The disk has two writes
 * and a flush past their deadlines and answers the second write, which ends its
 * stall, so it takes requests again while it may still carry out the first. A
 * write, a discard or a set's write that shares a sector with that one, through
 * whichever view, is refused, since the disk may end the two in either order
 * and leave the older bytes. Its neighbours, a read, a flush and the sector
 * that the flush's request names go on, and so does the same write once the
 * first is answered.
 */
static void late_writes(void)
{
    static uint8_t bytes[9 * BLOCK_SECTOR_SIZE];
    block_device_t own = other;
    block_partition_t view;
    struct block_writes set;
    process_t process;
    uint32_t pool = pool_size, cap = device_cap;
    uint8_t *data;
    int status, i;

    own.flags = 0;
    own.submit = late_submit;
    own.flush = late_submit;
    own.deadline_ticks = 4;
    own.deadline_limit = 1;
    own.max_discard = 64;
    block_partition_init(&view, &own, 100, 100);
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    pool_size = REQ_LIMIT;
    device_cap = REQ_LIMIT / 2;

    late_keeps = 1;
    check(block_writes_open(&set, &view.device), "the view has sets");
    for (i = 0; i < 2; i++) {
        int place = block_writes_begin(&set, i ? 40 : 8, 2, &data);

        check(place >= 0 && block_writes_send(&set, place, 0) == 0, "the disk takes two writes");
    }
    wait_step = late_wait;
    check(block_flush(&own) == -EIO, "a flush after them is given up on");
    wait_step = 0;
    for (i = 0; i < 2; i++) {
        check(block_writes_end(&set, 0, &status) >= 0 && status == -EIO, "and so are both");
    }
    late_keeps = 0;
    check(own.stalled && block_request(&view.device, 1, 60, 1, bytes) == -EIO,
          "the disk is stalled and takes nothing");
    block_request_complete(late_held[1], late_held[1]->generation, 0);
    check(!own.stalled && quarantined_count == 2,
          "an answer ends the stall, with a write and the flush kept");

    late_submits = 0;
    check(block_request(&view.device, 1, 9, 1, bytes) == -EIO,
          "a write of a sector that the disk may still write is refused");
    check(block_request(&own, 1, 100, 9, bytes) == -EIO, "through the disk itself too");
    check(block_writes_begin(&set, 8, 1, &data) == -EIO, "and in a set");
    check(block_discard(&view.device, 0, 20, 0) == -EIO, "and so is a discard over it");
    check(late_submits == 0, "none of them reaches the disk");
    check(block_request(&view.device, 1, 7, 1, bytes) == 0 &&
              block_request(&view.device, 1, 10, 1, bytes) == 0 &&
              block_discard(&view.device, 10, 20, 0) == 0,
          "the sectors beside it are written and discarded");
    check(block_request(&view.device, 0, 9, 1, bytes) == 0 && block_flush(&own) == 0,
          "a read of it and a flush go on");
    check(block_request(&own, 1, 0, 1, bytes) == 0, "a flush holds no sector");
    check(late_submits == 6, "those reach the disk");

    block_request_complete(late_held[0], late_held[0]->generation, 0);
    check(block_request(&view.device, 1, 8, 2, bytes) == 0 && late_submits == 7,
          "once the disk has answered, the sectors are written again");
    block_request_complete(late_held[2], late_held[2]->generation, 0);
    pool_size = pool;
    device_cap = cap;
    cpu_table[0].current = 0;
    check(live == 0 && quarantined_count == 0 && record_count == 0 && frame_count == 0,
          "the late writes' rows leave no request behind");
}

static int late_told;   /* the calls of the disk's `late` */
static int late_resets; /* whether they say that the disk was reset */

/** The disk's `late`: the pool's lock is free, and at the second call, when the
 *  requests' last period is over, a disk that is not reset answers the first of
 *  them. */
static int late_tell(block_device_t *dev)
{
    (void)dev;
    check(!req_lock.locked, "the device is told without the pool's lock");
    if (++late_told == 2 && !late_resets) {
        block_request_complete(late_held[0], late_held[0]->generation, 0);
    }
    return late_resets;
}

/**
 * Two writes the disk keeps, whose last period ends in a reset of it: they have
 * all their periods again, of which a clock that then moves on by minutes, as
 * after a reset in which the machine stood, takes one. They have them so once:
 * at a second reset they are given up on.
 */
static void late_renews(struct block_writes *set)
{
    int status, i;

    late_told = 0;
    advance(4);
    late_resets = 1;
    advance(4);
    check(late_told == 2 && quarantined_count == 0,
          "a reset at the last period leaves the requests waited for");
    late_resets = 0;
    kernel_ticks += 1000;
    block_request_tick();
    advance(3);
    check(late_told == 3 && quarantined_count == 0, "and a machine that stood takes one period");
    late_resets = 1;
    advance(1);
    check(late_told == 4 && quarantined_count == 2, "a second reset gives them no more");
    check(late_held[0]->periods == 4, "and the count of all their periods went on");
    late_resets = 0;
    for (i = 0; i < 2; i++) {
        check(block_writes_end(set, 0, &status) >= 0 && status == -EIO, "each fails, once");
        block_request_complete(late_held[i], late_held[i]->generation, 0);
    }
}

/**
 * Two writes the disk keeps, the second taken half a period after the first,
 * whose first period ends in a reset of it: each has whole periods from then
 * on, so that the second's next ends with the first's and not half a period
 * sooner.
 */
static void late_renews_whole(struct block_writes *set)
{
    uint8_t *data;
    int status, i;

    late_kept = 0;
    late_told = 0;
    for (i = 0; i < 2; i++) {
        int place = block_writes_begin(set, i ? 40 : 8, 2, &data);

        check(place >= 0 && block_writes_send(set, place, 0) == 0, "the disk keeps a write");
        advance(i ? 1 : 2);
    }
    late_resets = 1;
    check(late_told == 0, "no period is over yet");
    advance(1);
    check(late_told == 1, "the first write's is, and the disk is reset");
    late_resets = 0;
    advance(3);
    check(late_told == 1, "the second write has a whole period from the reset");
    for (i = 0; i < 2; i++) {
        block_request_complete(late_held[i], late_held[i]->generation, 0);
        check(block_writes_end(set, 0, &status) >= 0 && status == 0, "and each ends well");
    }
}

/** Send the disk two writes of `set`, which it keeps (`late_held`). */
static void late_two(struct block_writes *set)
{
    uint8_t *data;
    int i;

    late_kept = 0;
    for (i = 0; i < 2; i++) {
        int place = block_writes_begin(set, i ? 40 : 8, 2, &data);

        check(place >= 0 && block_writes_send(set, place, 0) == 0, "the disk keeps two writes");
    }
}

/**
 * A device with a `late` is told of each period of its requests' deadlines that
 * ends unanswered, once for the two that end together, the last one among them,
 * and may answer them then: the one answered at the last has ended well. The
 * other is given up on, which stalls the device, and it is told of that one's
 * periods until it has answered it too. A device that says it was reset has
 * its requests waited for again (`late_renews`, `late_renews_whole`).
 */
static void late_tells(void)
{
    block_device_t own = other;
    struct block_writes set;
    process_t process;
    uint32_t pool = pool_size, cap = device_cap;
    int status, first_status;

    own.flags = 0;
    own.submit = late_submit;
    own.flush = late_submit;
    own.late = late_tell;
    own.deadline_ticks = 4;
    own.deadline_limit = 2;
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    pool_size = REQ_LIMIT;
    device_cap = REQ_LIMIT / 2;

    late_keeps = 1;
    check(block_writes_open(&set, &own), "the disk has sets");
    late_two(&set);
    advance(3);
    check(late_told == 0, "nothing is told before a period is over");
    advance(1);
    check(late_told == 1 && quarantined_count == 0, "a period of two requests is told once");
    advance(4);
    check(late_told == 2 && quarantined_count == 1 && own.stalled,
          "and the last period, in which the device answers one of them");
    advance(8);
    check(late_told == 4 && late_held[1]->periods == 4,
          "a request given up on tells it at each period, and counts them on");
    check(block_writes_end(&set, 0, &first_status) >= 0 && block_writes_end(&set, 0, &status) >= 0,
          "both have ended");
    check(first_status + status == -EIO && first_status * status == 0,
          "the answered one well, and the other with EIO");
    block_request_complete(late_held[1], late_held[1]->generation, 0);
    advance(8);
    check(late_told == 4, "and no more once it is answered");
    late_two(&set);
    late_renews(&set);
    late_renews_whole(&set);
    late_keeps = 0;
    pool_size = pool;
    device_cap = cap;
    cpu_table[0].current = 0;
    check(live == 0 && quarantined_count == 0 && record_count == 0 && frame_count == 0,
          "the told device's rows leave no request behind");
}

/** The caller of a read into frames waits, and the driver tells the pool that
 *  the controller keeps the request for good (`block_request_lost`). */
static void lost_wait(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    struct block_request *r = arg;
    uint32_t flags = kirq_save();

    last_woken = 0;
    block_request_lost(r, r->generation);
    kirq_restore(flags);
    check(cond(arg) && last_woken == wq, "a lost request wakes its caller at once");
}

/** Whether the pool holds nothing of the lost request `r`, which its device
 *  holds alone, and answers for it change nothing. */
static int lost_for_good(struct block_request *r, uint32_t gen)
{
    int recs = record_count, pages = frame_count, held = list_count;

    block_request_complete(r, gen, 0);
    block_request_lost(r, gen);
    return r->held_by_device && !r->held_by_caller && r->status == -EIO && live == 0 &&
           quarantined_count == 0 && record_count == recs && frame_count == pages &&
           list_count == held;
}

/** A read with a buffer, and one that was given up on before. Each ends for its
 *  caller with -EIO, its record and its page are not given back or out again,
 *  and the device's stall ends. */
static void lost_buffers(void)
{
    struct block_request *r, *next;
    uint32_t gen, gn;
    int status;

    other.deadline_ticks = 3;
    other.deadline_limit = 2;
    r = begin(&other, &gen);
    block_request_lost(r, gen + 100);
    check(r->state == BLOCK_REQ_IN_FLIGHT && live == 1, "a wrong generation loses no request");
    block_request_lost(r, gen);
    k_memset(output, 0x11, sizeof(output));
    check(block_request_ended(r, gen, output, &status) && status == -EIO && output[0] == 0x11,
          "a lost read ends with -EIO and copies no bytes");
    check(lost_for_good(r, gen) && record_count == 1 && frame_count == 1,
          "its record and its page stay the device's, whatever comes for it later");
    next = begin(&other, &gn);
    check(next != r && next->page != r->page, "the next read is given neither of them");
    advance(6);
    check(next->state == BLOCK_REQ_QUARANTINED && other.stalled, "a read is given up on");
    check(block_request_ended(next, gn, output, &status) && status == -EIO,
          "which its caller leaves");
    block_request_lost(next, gn);
    check(!other.stalled, "its loss ends the device's stall");
    next->status = -EIO;
    check(lost_for_good(next, gn) && record_count == 2 && frame_count == 2,
          "and keeps its record and its page too");
    kfree(r);
    free_kernel_frame(r->page);
    kfree(next);
    free_kernel_frame(next->page);
}

/** Reads into frames, one with a waiter and one without: the caller is answered
 *  once, and the request keeps its references, so that the frames are not free
 *  once the caller has let go of them. */
static void lost_frames(void)
{
    block_device_t dev;
    uintptr_t want[2] = {PAGE_SIZE, 2 * PAGE_SIZE};
    struct block_frames_done done;
    process_t process;
    int i;

    async_device(&dev, 1000);
    k_memset(&process, 0, sizeof(process));
    process.in_syscall = 1;
    cpu_table[0].current = &process;
    frame_refs[0] = frame_refs[1] = 1;
    dev.submit = frames_submit;
    wait_step = lost_wait;
    check(block_read_frames(&dev, 0, 16, want) == -EIO, "a lost read into frames fails");
    wait_step = 0;
    check(lost_for_good(frames_held, frames_generation) && frame_refs[0] == 2 &&
              frame_refs[1] == 2 && list_count == 1 && record_count == 1,
          "and keeps its references, its list and its record");

    done.fn = async_done;
    done.arg = &async_calls;
    done.index = 5;
    dev.submit = async_submit;
    async_calls = 0;
    check(block_read_frames_async(&dev, 0, 16, want, &done) == 16 && frame_refs[0] == 3,
          "a read without a waiter is submitted holding its frames");
    block_request_lost(async_held, async_generation);
    check(async_calls == 1 && async_status == -EIO && async_pages == 2 && dev.stats.in_flight == 0,
          "its loss calls its completion with -EIO, once");
    check(lost_for_good(async_held, async_generation) && async_calls == 1 && frame_refs[0] == 3 &&
              frame_refs[1] == 3,
          "and it keeps its references too");
    free_frame(want[0]);
    free_frame(want[1]);
    check(frame_refs[0] == 2 && frame_refs[1] == 2, "which hold the frames without the caller's");
    for (i = 0; i < 2; i++) {
        struct block_request *r = i ? async_held : frames_held;

        frame_refs[0]--;
        frame_refs[1]--;
        kfree(r->frames);
        kfree(r);
    }
    async_held = frames_held = 0;
    cpu_table[0].current = 0;
}

/** The reserved request, lost: no caller waits for it to come back, and the
 *  next request makes another. */
static void lost_reserve(void)
{
    struct block_request *r, *was = reserve_rec;
    uint8_t *page = reserve_page;
    uint32_t gen;
    int i, status, used[17];

    for (i = 0; i < 17; i++) {
        used[i] = frame_used[i];
        frame_used[i] = 1;
    }
    r = block_request_begin(&other, 0, 8, &gen);
    check(r && r == was && reserve_busy, "a page the DMA pool refuses takes the reserved request");
    block_request_lost(r, gen);
    check(block_request_ended(r, gen, big_output, &status) && status == -EIO &&
              lost_for_good(r, gen),
          "whose loss ends it like any other");
    check(!reserve_rec && !reserve_page && reserve_ready(&other),
          "the pool has no reserved request, and nobody waits for one");
    for (i = 0; i < 17; i++) {
        frame_used[i] = used[i];
    }
    r = begin(&other, &gen);
    check(reserve_rec && reserve_rec != was && reserve_page != page && !reserve_busy && r != was,
          "the next request makes another, of other memory");
    block_request_complete(r, gen, 0);
    check(block_request_ended(r, gen, output, &status) && status == 0, "and ends well");
    record_count = frame_count = 0; /* the new reserve's stay taken, and the lost one's */
}

/** Check the requests that a driver has lost to a controller it cannot stop. */
static void lost_requests(void)
{
    check(live == 0 && record_count == 0 && frame_count == 0, "the lost rows start with none");
    other.stalled = 0;
    lost_buffers();
    lost_frames();
    lost_reserve();
}

/** Install the fixture, run the lifecycle rows and check every release. */
int main(void)
{
    int i;

    k_memset(&backing, 0, sizeof(backing));
    backing.read = read_backing;
    backing.write = write_backing;
    backing.sector_count = 1000;
    backing.sector_size = BLOCK_SECTOR_SIZE;
    check(block_lag_hold(1) == -ENODEV, "holding before installation fails");
    lag = block_lag_wrap(&backing);
    check(block_lag_answer(1, 0) == -EPERM, "explicit answers require held mode");
    check(block_lag_hold(1) == 0, "hold timer delivery");
    lag->deadline_ticks = 3;
    lag->deadline_limit = 2;
    block_partition_init(&first, lag, 100, 100);
    block_partition_init(&second, lag, 200, 100);
    other = *lag;
    other.submit = accept;
    other.flags = 0;
    block_request_init();
    check(!reserve_rec && record_count == 0, "the pool's set-up takes nothing from the heap");
    reserve_make();
    check(reserve_rec && reserve_page && record_count == 1 && frame_count == 1,
          "the pool takes its reserved request at its first use");
    record_count = 0; /* the reserved request's record and page stay taken */
    frame_count = 0;
    completion();
    write_and_flush();
    interrupt_path();
    deadline_edges(100);
    deadline_edges(0xFFFFFFF8u);
    queue_deadlines(100);
    queue_deadlines(0xFFFFFFF8u);
    skipped_ticks();
    moved_clock();
    flush_deadlines();
    pool_deadline();
    kept_buffers();
    reserve_taken();
    frames_read();
    async_quarantine();
    async_settle();
    write_sets();
    lost_cache();
    late_writes();
    late_tells();
    lost_requests();
    check(record_count == 0 && frame_count == 0 && heap_count == 0 && keep_count == 0 &&
              list_count == 0 && live == 0 && quarantined_count == 0,
          "every request, page and buffer is released at the end");
    for (i = 0; i < LAG_QUEUE; i++) {
        check(!queue[i].used, "every captured answer and duplicate is consumed");
    }
    check(irq_depth == 0, "all interrupt brackets are closed");
    printf("request-hosttest: result: pass\n");
    return 0;
}
