/**
 * Host test of the file page cache, mm/filecache.c: the insertion of a page
 * read while another processor frees the file's record, and invalidations
 * that drop a batch of pages in each hold of the cache's lock.
 *
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/spinlock_host.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * filecache.c is included whole, so that a row calls `fc_new` and
 * `fc_insert` as `fc_store` does. The frames are a table of host pages with
 * a count of references each, and the file is a record whose identity,
 * size and modification time `vfs_getattr` gives. The interrupt flag's
 * restore, which follows every give of `fc_lock`, runs a hook a row sets on
 * the restore it names, which stands for another processor that takes the
 * lock the moment it is free.
 *
 * The rows: an empty cache takes a page at the high watermark, where reclaim
 * stops, since a read below it waits for reclaim; a page stored is read back; a
 * second copy of a page held is not kept, and the page held stays, as Linux's
 * -EEXIST; a page inserted while a shrink between the insertion's two holds of
 * `fc_lock` frees the file's record, the record of its one page, is not kept,
 * and nothing reads the freed record, which AddressSanitizer would stop; a page
 * whose file changed, so that its insertion makes a new record, is kept under
 * that record though the old one is freed between the holds; and every frame
 * goes back.
 *
 * The readahead rows start a window of a file as a read past its mark
 * does (`fc_read_async`), with a file system whose `read_frames` keeps the
 * completion and a reference on each frame, as a request does, and ends
 * the reads when the row says: the window's pages are in the cache locked,
 * and neither read nor lent, until the completion unlocks them; a failed
 * read drops them; and a read whose pages a change of the file dropped
 * while it was in flight finds no page to unlock, and its frames come back
 * when its request lets them go. A file that ends inside a page reads as
 * zeros behind its end there, whatever the device had.
 *
 * The fault rows have a mapping's fault read a page (`filecache_fault`):
 * the window's pages but those the fault has already are started, and the
 * fault sleeps until its own page's read ends; a page another reader has
 * locked is waited for with nothing started; one the cache has costs no
 * wait; and a failed read is told by the page's absence. A window started
 * ahead (`filecache_ahead`) waits for nothing. The mark of its page is told
 * once, also while the page is locked, and the page is lent to its own fault
 * alone. A window with a few pages in memory between those it reads is one
 * read, into a frame of nobody's for those, and one with many is two. Reclaim's
 * give of a page (`filecache_give`) frees the frame it names and no other.
 *
 * The completion rows free a window between two of a completion's wakes,
 * by the starter's put and by another completion, and check that the wakes
 * after it read nothing of it and wake the right queues; the insertion row
 * fails a run's second insertion, by another reader's store of that page
 * between two of `fc_lock_run`'s, and checks that each frame left over is
 * freed once.
 *
 * The lending row lends the pages of a file in one run (`fc_lend`), with the
 * references asked for: the pages of `phys` that are not 0, a page still
 * locked for its read and every page of a file that changed are left as
 * they are, and the pages lent end at the young end of the use order, in
 * the file's order, whether they lay there side by side or apart. The question
 * mincore(2) asks (`filecache_has`) tells the same pages and moves none.
 *
 * The batch rows set a batch of four pages, so that the drops cross
 * several holds of `fc_lock`. The interrupt flag's model clears the flag at
 * each save and puts back what was saved at each restore, and counts the
 * pages each outermost hold drops. A whole-file drop of 14 pages and the
 * range walks of POSIX_FADV_DONTNEED to the file's end and of a truncation
 * drop at most a batch in a hold, give way with interrupts on after each
 * batch of entries examined, those out of the range included, and keep
 * their place while another processor drops the page after the walk's
 * place, adds a page or drops the whole file during a give. A DONTNEED or
 * a write of fewer pages than the file has looks up only its own pages, a
 * batch of them to a hold, and goes on past a page dropped during a give.
 *
 * The walk rows check that a range walk waits while another walk of its
 * file runs, and holds the record though reclaim empties its list; that a
 * walk that ends while another waits wakes the file's queue; and that a
 * whole-file drain past eight cursors examines each entry once, counting
 * the cursors against the batch.
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

/* The batch rows' batch, so that a few pages cross several holds. */
#define FC_DROP_BATCH 4u

#include "mm/filecache.c"

extern int printf(const char *format, ...);
extern void exit(int status);

static int fails;

/** Count a failure and print `row` when `ok` is 0. */
static void check(int ok, const char *row)
{
    if (!ok) {
        printf("filecache-hosttest: fail: %s\n", row);
        fails++;
    }
}

struct percpu cpu_table[NR_CPUS];

/* The frames: page `i` is the frame at `(i + 1) * PAGE_SIZE`, free while
   its count is 0. */
#define FRAMES (8u * FC_DROP_BATCH + 168u)
static uint8_t frame_mem[FRAMES][PAGE_SIZE];
static uint32_t frame_refs[FRAMES];

/** The index in the table of the frame at `phys`. */
static uint32_t frame_index(uintptr_t phys)
{
    uint32_t i = (uint32_t)(phys / PAGE_SIZE) - 1u;

    check(phys % PAGE_SIZE == 0 && i < FRAMES, "a frame is one of the table's");
    return i < FRAMES ? i : 0;
}

/** A free frame with one reference, or 0 when every frame is taken. */
uintptr_t alloc_user_frame(void)
{
    uint32_t i;

    for (i = 0; i < FRAMES; i++) {
        if (frame_refs[i] == 0) {
            frame_refs[i] = 1;
            return (uintptr_t)(i + 1u) * PAGE_SIZE;
        }
    }
    return 0;
}

/** Take a reference to the frame at `phys`. */
void frame_ref(uintptr_t phys)
{
    frame_refs[frame_index(phys)]++;
}

/** `frame_ref` of each frame of `phys` that `which` names. */
void frame_ref_some(const uintptr_t *phys, uint32_t which, uint32_t refs_each)
{
    uint32_t i, n;

    for (i = 0; i < 32u; i++) {
        for (n = 0; (which & (1u << i)) && n < refs_each; n++) {
            frame_ref(phys[i]);
        }
    }
}

/* The frames that the cache has said it holds (`lru_file_hold`). */
static unsigned char file_held[FRAMES];
static uint32_t files_held;

/** Record that the cache holds the frame at `phys`, which it did not. */
void lru_file_hold(uintptr_t phys, uint32_t holder)
{
    uint32_t i = frame_index(phys);

    check(holder == LRU_FILE_CACHE && !file_held[i], "a frame joins the files' count once");
    file_held[i] = 1;
    files_held++;
}

/** Record that the cache lets go of the frame at `phys`, which it held. */
void lru_file_drop(uintptr_t phys, uint32_t holder)
{
    uint32_t i = frame_index(phys);

    check(holder == LRU_FILE_CACHE && file_held[i], "a frame leaves the files' count once");
    file_held[i] = 0;
    files_held--;
}

/** Drop a reference to the frame at `phys`; the references left. */
uint32_t frame_unref(uintptr_t phys)
{
    uint32_t i = frame_index(phys);

    check(frame_refs[i] > 0, "a frame let go has a reference");
    if (frame_refs[i] > 0) {
        frame_refs[i]--;
    }
    check(frame_refs[i] > 0 || !file_held[i], "no free frame is in the files' count");
    return frame_refs[i];
}

/* The frame of which the running thread's unmap batch holds references, and how
 * many. */
static uintptr_t batch_frame;
static uint32_t batch_refs;

/** Drop a reference to the frame at `phys`; those left besides the batch's. */
uint32_t paging_unref_left(uintptr_t phys)
{
    return frame_unref(phys) - (phys == batch_frame ? batch_refs : 0u);
}

/** Drop a reference to the frame at `phys`. */
void free_frame(uintptr_t phys)
{
    (void)frame_unref(phys);
}

/** The watermarks the rows' table was sized for: the cache takes a new
 * frame while a quarter of the frames are free, and reuses its oldest while
 * a sixteenth are. */
size_t mem_wmark_min(void)
{
    return FRAMES / 16u;
}

size_t mem_wmark_high(void)
{
    return FRAMES / 4u - 1u;
}

/** No background reclaim in this model. */
uint32_t mem_reclaim(void)
{
    return 0;
}

/* The frames a reader last wanted room for, and those that such a reclaim has
 * to give back, the last first. */
static uint32_t room_wanted, room_count;
static uintptr_t *room_frames;

/** Give frames of `room_frames` back until `frames` are free above the min
 * watermark. */
uint32_t mem_reclaim_ahead(uint32_t frames)
{
    uint32_t got = 0;

    room_wanted = frames;
    while (room_count && frame_free_count() < mem_wmark_min() + frames) {
        free_frame(room_frames[--room_count]);
        got++;
    }
    return got;
}

/* How often a group at its limit makes room for a refused page yet. */
static int limit_rooms;

/** Whether the group made room, which it does `limit_rooms` times. */
int mem_limit_room(void)
{
    if (limit_rooms == 0) {
        return 0;
    }
    limit_rooms--;
    return 1;
}

/* The pages that scans passed over for a short wait. */
static uint32_t busy_pages;

/** Count such a page. */
void mem_reclaim_busy(void)
{
    busy_pages++;
}

/** No frame is within a group's memory.low in these rows. */
int mem_frame_protected(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/** Nor is one when the cache recycles a record. */
int mem_frame_low(uintptr_t phys)
{
    (void)phys;
    return 0;
}

/* The stalls of memory marked. */
static uint32_t memstalls;

/** Count a stall of memory. */
void psi_memstall_enter(unsigned long *pflags)
{
    memstalls++;
    *pflags = 1;
}

void psi_memstall_leave(unsigned long *pflags)
{
    (void)pflags;
}

int psi_io_enter(void)
{
    return 1;
}

void psi_io_leave(int token)
{
    (void)token;
}

/** The frames of the table. */
size_t frame_total_count(void)
{
    return FRAMES;
}

/* Free frames of a larger machine, which no allocation gets. */
static size_t frames_more;

/** The frames nobody holds. */
size_t frame_free_count(void)
{
    size_t n = frames_more;
    uint32_t i;

    for (i = 0; i < FRAMES; i++) {
        n += frame_refs[i] == 0;
    }
    return n;
}

/** The host page of the frame at `phys`. */
void *kmap_temp(uintptr_t phys)
{
    return frame_mem[frame_index(phys)];
}

/** Nothing to unmap. */
void kunmap_temp(void *va)
{
    (void)va;
}

/** The host page of the frame at `phys`, with the interrupt flag as it is. */
void *kmap_cpu(uintptr_t phys, uint32_t *flags)
{
    *flags = 0;
    return kmap_temp(phys);
}

/** Nothing to unmap. */
void kunmap_cpu(void *va, uint32_t flags)
{
    (void)va;
    (void)flags;
}

/** Copy the frame at `src` to the frame at `dst`; 0. */
int paging_copy_frame(uintptr_t dst, uintptr_t src)
{
    __builtin_memcpy(kmap_temp(dst), kmap_temp(src), PAGE_SIZE);
    return 0;
}

/** No row copies to a program. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    (void)dst;
    (void)src;
    (void)n;
    check(0, "no row copies to a program");
    return -EFAULT;
}

/** No row copies past a fault. */
size_t copy_to_user_left(void __user *dst, const void *src, size_t n)
{
    return copy_to_user(dst, src, n) == 0 ? 0 : n;
}

/** The kernel log; the records are dropped. */
void klog(int level, const char *sys, const char *fmt, ...)
{
    (void)level;
    (void)sys;
    (void)fmt;
}

/* The type `fc_file_of` takes for ext2's, by its operations, none of which it
 * calls. */
static const struct vfs_ops fake_ext2_ops;
const struct vfs_type vfs_ext2_type = {.name = "ext2", .ops = &fake_ext2_ops};

/* A file: what `vfs_getattr` gives for the node that points here. */
struct fake_file {
    uint64_t ino;
    uint32_t generation;
    uint64_t size;
    int64_t mtime;
};

/** A mount is its own base. */
const struct vfs_mount *vfs_mount_base(const struct vfs_mount *m)
{
    return m;
}

/** The attributes of the regular file `node`, a `struct fake_file`. */
int vfs_getattr(struct vfs_mount *mnt, void *node, struct vfs_stat *st)
{
    const struct fake_file *file = node;

    (void)mnt;
    __builtin_memset(st, 0, sizeof(*st));
    st->mode = 0100644u;
    st->ino = file->ino;
    st->generation = file->generation;
    st->size = file->size;
    st->mtime_sec = file->mtime;
    return 0;
}

/** No row reads through the file system. */
int32_t vfs_read(struct vfs_mount *mnt, void *handle, void *buf, uint32_t count, uint64_t offset)
{
    (void)mnt;
    (void)handle;
    (void)buf;
    (void)count;
    (void)offset;
    check(0, "no row reads through the file system");
    return -EIO;
}

/* The byte the readahead rows' pages are filled with. */
#define RA_FILL 0x66

/* The read the readahead rows' file system has started and not ended: its
   completion, first page, count and frames, each frame with a reference of
   the read's own, as a request holds one. */
static struct block_frames_done ra_done;
static uint32_t ra_count;
static uintptr_t ra_frames[8];
static int ra_started;

extern long kheap_host_fail_in; /* of kheap_host.c: the allocation that fails, from 1 */

/* With `ra_at_once` a read ends in the call that starts it: the reads made so,
 * with the first page and the count of each. */
static int ra_at_once;
static uint32_t ra_runs, ra_run[8][2];

/**
 * Start the read of the readahead rows' frames: keep the completion and a
 * reference on each frame, as `block_read_frames_async` does, and answer
 * that every page is started. A read that waits is no row's.
 */
int32_t vfs_read_frames(struct vfs_mount *mnt, void *handle, uint32_t first, uint32_t count,
                        const uintptr_t *frames, const struct block_frames_done *done)
{
    uint32_t i;

    (void)mnt;
    (void)handle;
    if (done && ra_at_once && ra_runs < 8u) {
        ra_run[ra_runs][0] = first;
        ra_run[ra_runs++][1] = count;
        for (i = 0; i < count; i++) {
            __builtin_memset(kmap_temp(frames[i]), RA_FILL, PAGE_SIZE);
        }
        done->fn(done->arg, done->index, frames, count, 0);
        return (int32_t)count;
    }
    if (!done || ra_started || count > 8u) {
        check(0, "only a readahead row reads through the file system, one read at a time");
        return -EIO;
    }
    ra_done = *done;
    ra_count = count;
    for (i = 0; i < count; i++) {
        ra_frames[i] = frames[i];
        frame_ref(frames[i]);
    }
    ra_started = 1;
    return (int32_t)count;
}

/** End the started read with `status`, its frames filled with RA_FILL when
 * it is 0, as the device's answer does, and let go of its references. */
static void ra_end(int status)
{
    uint32_t i;

    if (!ra_started) {
        check(0, "a read was started");
        return;
    }
    for (i = 0; status == 0 && i < ra_count; i++) {
        __builtin_memset(kmap_temp(ra_frames[i]), RA_FILL, PAGE_SIZE);
    }
    ra_done.fn(ra_done.arg, ra_done.index, ra_frames, ra_count, status);
    for (i = 0; i < ra_count; i++) {
        free_frame(ra_frames[i]);
    }
    ra_started = 0;
}

/** A request's most sectors. */
uint32_t block_max_sectors(block_device_t *device)
{
    (void)device;
    return BLOCK_REQ_MAX_SECTORS;
}

/* The sectors the model's disk has a window for. */
static uint32_t model_ahead = BLOCK_AHEAD_SECTORS;

/** The model's window: `model_ahead`. */
uint32_t block_ahead_sectors(block_device_t *device)
{
    (void)device;
    return model_ahead;
}

/* Run once by the next wait whose condition is false, as the range walk
   that another processor runs would end while the waiter sleeps; and the
   waits made since a row cleared the count. */
static void (*wait_hook)(void);
static uint32_t waits;
static uint32_t irq_on; /* defined with the interrupt flag's model below */

/** Count the wait and, while its condition is false, run `wait_hook`, which
 *  must make it true; a wait with no hook to end it fails the test and
 *  exits, since the waiter would wait for ever. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    void (*fn)(void) = wait_hook;

    (void)wq;
    check(!fc_lock.locked && irq_on, "a waiter sleeps with the cache lock free");
    waits++;
    if (cond(arg)) {
        return 0;
    }
    if (!fn) {
        check(0, "only a row that ends the other walk waits");
        exit(1);
    }
    wait_hook = 0;
    fn();
    check(cond(arg), "the wait's condition holds once the other walk has ended");
    return 0;
}

/* The queues woken since a row cleared `woken_count`, in order, and what
   runs at the next wake, once, as another processor would run between two
   wakes of a completion's. */
#define WOKEN_MOST 8u
static wait_queue_t *woken[WOKEN_MOST];
static uint32_t woken_count;
static void (*wake_hook)(void);

/** Nobody sleeps to be woken: record the queue, then run and clear
 *  `wake_hook`. */
void wq_wake_all(wait_queue_t *wq)
{
    void (*fn)(void) = wake_hook;

    if (woken_count < WOKEN_MOST) {
        woken[woken_count] = wq;
    }
    woken_count++;
    if (fn) {
        wake_hook = 0;
        fn();
    }
}

/* Run once at the restore `restore_countdown` counts down to, then
   cleared. */
static void (*restore_hook)(void);
static int restore_countdown;

/* The interrupt flag, 1 while interrupts are on; the cache's pages when
   the outermost hold began; the holds that ended, and the most pages one
   of them dropped. */
static uint32_t irq_on = 1;
static uint32_t hold_start;
static uint32_t holds;
static uint32_t hold_most;

/** Turn interrupts off and return the flag they had. */
uint32_t kirq_save(void)
{
    uint32_t was = irq_on;

    if (was) {
        hold_start = pages;
    }
    irq_on = 0;
    return was;
}

/** Put back the flag `flags`, count a hold that turns interrupts on again,
 *  then run and clear `restore_hook` at the restore a row named. */
void kirq_restore(uint32_t flags)
{
    void (*fn)(void) = restore_hook;

    check(flags <= 1, "a restore puts back a flag that a save gave");
    irq_on = flags;
    if (flags) {
        holds++;
        if (hold_start > pages && hold_start - pages > hold_most) {
            hold_most = hold_start - pages;
        }
    }
    if (fn && --restore_countdown == 0) {
        restore_hook = 0;
        fn();
    }
}

/* The frames the hook's shrink gave back. */
static uint32_t shrunk;

/** Shrink the whole cache, as a reclaim on another processor would: the
 *  file's last page goes and its record is freed with it. */
static void shrink_all(void)
{
    shrunk = filecache_shrink(FRAMES);
}

static struct vfs_mount mount;
static struct fake_file file_a = {7, 1, 3 * PAGE_SIZE, 100};
static struct fake_file file_b = {8, 1, 2 * PAGE_SIZE, 100};
static struct fake_file file_c = {9, 1, 3 * PAGE_SIZE, 100};
static struct fake_file large_file = {10, 1, (FC_DROP_BATCH + 3u) * PAGE_SIZE, 100};
/* What the refault history answers for a page put in, and the bits it was last
 * told of a page that went. */
static int refault_answer;
static uint32_t remembered_bits, remembered;

/** The refault history. */
uint32_t lru_file_key(const void *mnt, uint64_t ino)
{
    (void)mnt;
    return (uint32_t)ino;
}

void lru_remember(uint32_t a, uint32_t b, uint32_t bits)
{
    (void)a;
    (void)b;
    remembered_bits = bits;
    remembered++;
}

int lru_refault(uint32_t a, uint32_t b, uintptr_t phys)
{
    (void)a;
    (void)b;
    (void)phys;
    return refault_answer;
}

int lru_refault_workingset(uint32_t a, uint32_t b)
{
    (void)a;
    (void)b;
    return 0;
}

static void (*give_way_hook)(void);
static uint32_t give_way_below;
static uint32_t give_way_at; /* when not 0, the give that runs the hook */
static uint32_t gives;

/** Count the give and run one concurrent operation, at the give
 *  `give_way_at` names, or once the drop has freed some pages. */
void sched_give_way(void)
{
    void (*fn)(void) = give_way_hook;

    check(!fc_lock.locked, "the cache lock is free when the walk gives way");
    check(irq_on, "interrupts are on when the walk gives way");
    gives++;
    if (fn && (give_way_at ? gives == give_way_at : filecache_pages() < give_way_below)) {
        give_way_hook = 0;
        fn();
    }
}

/**
 * Insert page `pgoff` of `node`, filled with `fill`, as `fc_store` does,
 * with `hook` run at the first give of `fc_lock` inside `fc_insert`, the
 * one between its two holds; 1 when the page was kept.
 */
static int insert_page(struct fake_file *node, uint32_t pgoff, int fill, void (*hook)(void))
{
    struct fc_file f;
    struct fc_page *p;
    uint32_t flags, epoch = filecache_epoch(&mount, node);
    int kept;

    if (!fc_file_of(&mount, node, &f)) {
        check(0, "the fake file is a cached file");
        return 0;
    }
    flags = spin_lock_irqsave(&fc_lock);
    p = fc_new(0);
    spin_unlock_irqrestore(&fc_lock, flags);
    if (!p) {
        check(0, "a page record and frame are had");
        return 0;
    }
    __builtin_memset(kmap_temp((uintptr_t)p->pfn * PAGE_SIZE), fill, PAGE_SIZE);
    restore_hook = hook;
    restore_countdown = 1;
    kept = fc_insert(&f, pgoff, p, epoch);
    restore_hook = 0;
    if (!kept) {
        fc_free(p);
    }
    return kept;
}

/** With the cache empty a page is had while the free count is at the high
 * watermark, where reclaim stops, and none one frame below, where a reader has
 * reclaim give one back first. */
static void row_at_high(void)
{
    static uint8_t held[FRAMES];
    uint32_t i, flags;
    struct fc_page *p;

    check(filecache_pages() == 0, "the cache is empty");
    for (i = 0; i < FRAMES && frame_free_count() > mem_wmark_high(); i++) {
        held[i] = frame_refs[i] == 0;
        frame_refs[i] += held[i];
    }
    flags = spin_lock_irqsave(&fc_lock);
    p = fc_new(0);
    check(p != NULL && frame_free_count() == mem_wmark_high() - 1u,
          "a page is had at the high watermark");
    check(fc_new(0) == NULL, "and none below it with no page to use again");
    spin_unlock_irqrestore(&fc_lock, flags);
    if (p) {
        fc_free(p);
    }
    while (i-- > 0) {
        frame_refs[i] -= held[i];
    }
}

/** Whether page `pgoff` of `node` reads back as bytes of `fill`. */
static int reads_as(struct fake_file *node, uint32_t pgoff, int fill)
{
    static uint8_t out[PAGE_SIZE];
    uint32_t i;

    if (!filecache_read_node(&mount, node, pgoff, out)) {
        return 0;
    }
    for (i = 0; i < PAGE_SIZE; i++) {
        if (out[i] != (uint8_t)fill) {
            return 0;
        }
    }
    return 1;
}

/** Whether page `pgoff` of `node` is in the cache locked for its read,
 * marked when `mark` is 1. */
static int locked_page(struct fake_file *node, uint32_t pgoff, int mark)
{
    struct fc_file f;
    struct fc_page *p;

    p = fc_file_of(&mount, node, &f) ? fc_lookup(&f, pgoff) : NULL;
    return p && (p->pfn & FC_LOCK) && ((p->pfn & FC_MARK) != 0) == mark;
}

/* The batch rows' and the fault row's file: 14 pages, three batches and a
   half. */
#define WIDE_PAGES (3u * FC_DROP_BATCH + 2u)
static struct fake_file wide_file = {11, 1, WIDE_PAGES *PAGE_SIZE, 100};

/** Start a window of both pages of `file_b`, page 1 marked, as a read past
 * its mark does; 1 when its read was started. */
static int ra_start(void)
{
    static struct open_file ofd;
    struct fc_file f;

    ofd.vmnt = &mount;
    ofd.vnode = &file_b;
    ofd.fhandle = &file_b;
    if (!fc_file_of(&mount, &file_b, &f)) {
        check(0, "the readahead row's file is a cached file");
        return 0;
    }
    fc_read_async(&ofd, &f, 0, 2, 1, filecache_epoch(&mount, &file_b));
    return ra_started && ra_count == 2;
}

/**
 * A window's pages are in the cache locked, page 1 marked, and neither read,
 * lent, started again nor taken by reclaim while its read runs; its answer
 * unlocks them. A failed read drops its pages. A change of the file while its
 * read runs drops them, and the answer then finds no page and lets the frames
 * go.
 */
static void row_readahead_locks(void)
{
    uintptr_t lent[2] = {0, 0};
    uint32_t before = filecache_pages(), free_before;
    struct fc_file f;

    check(ra_start() && filecache_pages() == before + 2 && locked_page(&file_b, 0, 0) &&
              locked_page(&file_b, 1, 1),
          "a window's pages go into the cache locked, its mark among them");
    check(!reads_as(&file_b, 0, 0) && !reads_as(&file_b, 0, RA_FILL),
          "a locked page is not read from the cache");
    check(fc_file_of(&mount, &file_b, &f) && fc_lend(&f, 0, 2, lent, 1) == 0 && lent[0] == 0,
          "nor lent to a mapping");
    ra_started = 0;
    fc_read_async(NULL, &f, 0, 2, FILECACHE_NO_MARK, filecache_epoch(&mount, &file_b));
    check(!ra_started, "and a window over them starts no read");
    ra_started = 1;
    busy_pages = 0;
    (void)filecache_shrink(FRAMES);
    check(busy_pages == 2 && filecache_pages() == 2 && locked_page(&file_b, 0, 0),
          "reclaim passes over them, for a short wait, and takes the others");
    before = 0;
    ra_end(0);
    check(reads_as(&file_b, 0, RA_FILL) && reads_as(&file_b, 1, RA_FILL) &&
              !locked_page(&file_b, 0, 0) && !locked_page(&file_b, 1, 0),
          "the read's answer unlocks the pages, which then read back");

    filecache_forget(&mount, &file_b);
    check(ra_start(), "a window is started again");
    ra_end(-EIO);
    check(filecache_pages() == before && !reads_as(&file_b, 0, RA_FILL),
          "a failed read drops its pages");

    free_before = (uint32_t)frame_free_count();
    check(ra_start(), "and again");
    filecache_forget(&mount, &file_b);
    check(filecache_pages() == before && frame_free_count() == free_before - 2u,
          "a change of the file drops the locked pages, whose frames the read still holds");
    ra_end(0);
    check(filecache_pages() == before && frame_free_count() == free_before,
          "and the read's answer finds no page and lets the frames go");
}

/** The bytes of page `pgoff` of `node`, as a mapping is lent it, that are not
 * `fill` before byte `end` or not 0 from there on; PAGE_SIZE + 1 for a page
 * that is not lent. */
static uint32_t lent_wrong(struct fake_file *node, uint32_t pgoff, int fill, uint32_t end)
{
    uintptr_t phys = 0;
    const uint8_t *page;
    struct fc_file f;
    uint32_t i, wrong = 0;

    if (!fc_file_of(&mount, node, &f) || fc_lend(&f, pgoff, 1, &phys, 1) != 1u) {
        return PAGE_SIZE + 1u;
    }
    page = kmap_temp(phys);
    for (i = 0; i < PAGE_SIZE; i++) {
        wrong += page[i] != (i < end ? (uint8_t)fill : 0u);
    }
    free_frame(phys);
    return wrong;
}

/**
 * The read of a file's last page without a wait takes the block the file ends
 * in whole, and the device may have bytes behind the end, which a stop left
 * there. A mapping is lent the frame, and keeps it when the file grows, so the
 * frame has zeros there from the read's answer on; a file that ends with its
 * page has every byte.
 */
static void row_readahead_end(void)
{
    static const uint32_t ends[] = {1, 100, PAGE_SIZE - 1u, PAGE_SIZE};
    uint64_t size = file_b.size;
    uint32_t i;

    for (i = 0; i < sizeof(ends) / sizeof(ends[0]); i++) {
        file_b.size = PAGE_SIZE + ends[i];
        check(ra_start(), "a window to the file's end is started");
        ra_end(0);
        check(lent_wrong(&file_b, 0, RA_FILL, PAGE_SIZE) == 0,
              "a page before the file's end has every byte the device gave");
        check(lent_wrong(&file_b, 1, RA_FILL, ends[i]) == 0,
              "the last page has zeros behind the file's end");
        filecache_forget(&mount, &file_b);
    }
    file_b.size = size;
}

/** The device's answer to the started read, while a fault waits for it. */
static void answer_read(void)
{
    ra_end(0);
}

/** The same with an error. */
static void answer_failure(void)
{
    ra_end(-EIO);
}

/** Fault page `pgoff` of the file of `e` with the window of `count` pages from
 * `start`, of which it has those of `have`, and no mark. */
static int fault_window(const struct fd_entry *e, uint32_t pgoff, uint32_t start, uint32_t count,
                        uint32_t have)
{
    struct filecache_window w;

    w.start = start;
    w.count = count;
    __builtin_memset(w.have, 0, sizeof(w.have));
    w.have[0] = have;
    w.mark = FILECACHE_NO_MARK;
    return filecache_fault(e, pgoff, &w);
}

/**
 * A fault that finds page 3 of the wide file missing reads pages 1 to 4 of
 * the window 1 to 5, whose last the fault has already, and sleeps once for
 * its own. A page another reader has locked is waited for with no read
 * started, and one the cache has is not waited for. After a failed read the
 * page is missing and the fault is told that it read.
 */
static void row_fault_waits(void)
{
    static struct process faulting;
    static struct open_file ofd;
    static struct fd_entry e;
    uint32_t before = filecache_pages(), i;
    uintptr_t lent = 0;

    cpu_table[0].current = &faulting;
    ofd.vmnt = &mount;
    ofd.vnode = &wide_file;
    ofd.fhandle = &wide_file;
    e.ofd = &ofd;
    waits = 0;
    wait_hook = answer_read;
    check(fault_window(&e, 3, 1, 5, 1u << 4) == 1 && waits == 1 && !wait_hook,
          "a fault whose page the cache lacks starts a read and waits for it once");
    check(filecache_pages() == before + 4 && !locked_page(&wide_file, 3, 0),
          "of every page of the window but the one the fault has");
    for (i = 1; i < 5; i++) {
        check(reads_as(&wide_file, i, RA_FILL), "each of which the cache then has");
    }
    check(faulting.disk_waits == 1, "and the wait counts as one for a disk");
    check(filecache_lend(&e, 3, 1, &lent, 1) == 1, "the fault's page is lent to it");
    free_frame(lent);
    check(fault_window(&e, 3, 1, 5, 0) == 0 && waits == 1 && !ra_started,
          "a page the cache has is neither read nor waited for");
    filecache_forget(&mount, &wide_file);

    check(ra_start(), "another reader starts a window");
    ofd.vnode = &file_b;
    ofd.fhandle = &file_b;
    wait_hook = answer_read;
    check(fault_window(&e, 0, 0, 2, 0) == 0 && waits == 2 && !wait_hook,
          "a fault of a page of it waits for that read and starts none");
    check(reads_as(&file_b, 0, RA_FILL), "which gives it the page");
    filecache_forget(&mount, &file_b);

    wait_hook = answer_failure;
    check(fault_window(&e, 0, 0, 2, 0) == 1 && !reads_as(&file_b, 0, RA_FILL) &&
              filecache_pages() == before,
          "a read that fails leaves the page missing, and the fault knows that it read");
    cpu_table[0].current = NULL;
}

/** The end of the run that a window's read makes from page 0 with records at
 * the pages of `recs`, of 12 (`fc_holes_end`), and whether each page between
 * two of them got the one frame of nobody's, in `*filled`. */
static uint32_t holes_end(uint32_t recs, int *filled)
{
    static struct fc_page some;
    struct fc_holes h;
    uint32_t i, end;

    __builtin_memset(&h, 0, sizeof(h));
    fc_run_init(&h.run, 12);
    h.count = 12;
    for (i = 0; i < h.count; i++) {
        h.run.recs[i] = recs & (1u << i) ? &some : NULL;
        h.run.phys[i] = recs & (1u << i) ? PAGE_SIZE : 0;
    }
    end = fc_holes_end(&h, 0);
    *filled = 1;
    for (i = 0; i < h.count; i++) {
        *filled = *filled && h.run.phys[i] == (recs & (1u << i) ? PAGE_SIZE
                                               : i < end        ? h.scrap
                                                                : 0);
    }
    if (h.scrap) {
        free_frame(h.scrap);
    }
    return end;
}

/** Which pages of a window one read takes. */
static void row_holes(void)
{
    uint32_t before = (uint32_t)frame_free_count();
    int filled;

    check(holes_end(0x7u, &filled) == 3 && filled, "a read ends with the last page to read");
    check(holes_end(0x61u, &filled) == 7 && filled, "and goes over four pages in memory");
    check(holes_end(0xc1u, &filled) == 1 && filled, "but not over five");
    check(holes_end(0x843u, &filled) == 12 && filled, "each time from the last page to read on");
    check(frame_free_count() == before, "with one frame for them all");
}

/**
 * A window started ahead for a mapping: pages 1 to 7 of the wide file, of which
 * the mapping has 3 and 4, and 5 marked, are one read, and nobody waits.
 */
static void row_ahead(void)
{
    static struct open_file ofd;
    static struct fd_entry e;
    uint32_t before = filecache_pages(), frames = (uint32_t)frame_free_count(), i, slept = waits;
    struct filecache_window w = {1, 7, 5, {3u << 2}}, look = {0, 9, FILECACHE_NO_MARK, {0}};
    uintptr_t lent[7] = {0, 0, 0, 0, 0, 0, 0}, phys;

    ofd.vmnt = &mount;
    ofd.vnode = &wide_file;
    ofd.fhandle = &wide_file;
    e.ofd = &ofd;
    filecache_ahead(&e, &w);
    check(ra_started && ra_count == 7 && waits == slept && filecache_pages() == before + 5u,
          "a window over two pages in memory is one read, of five pages for the cache");
    check(ra_frames[2] == ra_frames[3] && ra_frames[2] != ra_frames[1],
          "and those two go to one frame");
    filecache_present(&e, &look);
    check(look.have[0] == 0xe6u && filecache_has(&e, 0, 9) == 0,
          "the pages being read are told as such");
    check(filecache_marked(&e, 5) && !filecache_marked(&e, 5) && !filecache_marked(&e, 6),
          "the mark is told once, before the read ends, and of its page alone");
    ra_end(0);
    check(frame_free_count() == frames - 5u &&
              !filecache_holds(&mount, wide_file.ino, 3, ra_frames[2]),
          "the frame of nobody's goes back with the read's end");
    for (i = 1; i < 8; i++) {
        check(reads_as(&wide_file, i, RA_FILL) == (i != 3 && i != 4), "and the others are read");
    }
    w.start = 8;
    w.count = 2;
    w.have[0] = 0;
    w.mark = 8;
    filecache_ahead(&e, &w);
    ra_end(0);
    check(filecache_lend(&e, 5, 5, lent, 1) == 0x17u && lent[3] == 0,
          "a marked page is not lent round another's fault");
    check(filecache_lend(&e, 8, 1, &lent[3], 1) == 1u, "but to its own");
    for (i = 0; i < 5; i++) {
        free_frame(lent[i]);
    }
    phys = lent[0];
    check(!filecache_give(&mount, wide_file.ino, 6, phys) &&
              !filecache_give(&mount, wide_file.ino + 1u, 5, phys) &&
              filecache_holds(&mount, wide_file.ino, 5, phys),
          "reclaim's give takes no page of another place or file");
    check(filecache_give(&mount, wide_file.ino, 5, phys) && frame_refs[frame_index(phys)] == 0 &&
              !filecache_holds(&mount, wide_file.ino, 5, phys),
          "and frees the one it names");
    filecache_forget(&mount, &wide_file);
    check(filecache_pages() == before && frame_free_count() == frames, "nothing is left over");
}

/** Below the high watermark a page for a read's window takes the place of the
 * oldest in the cache, and below the min one it gets none; a page for a
 * mapping's is still a new one. */
static void row_fault_frames(void)
{
    static struct open_file ofd;
    static struct fd_entry e;
    struct filecache_window w = {0, 2, 1, {0}};
    uintptr_t held[FRAMES];
    uint32_t had, n = 0, flags;
    struct fc_page *p;

    check(insert_page(&file_a, 0, 0x21, 0) && insert_page(&file_a, 1, 0x22, 0),
          "two pages are kept");
    while (frame_free_count() >= mem_wmark_high()) {
        held[n++] = alloc_user_frame();
    }
    flags = spin_lock_irqsave(&fc_lock);
    had = pages;
    p = fc_new(FC_FOR_FAULT);
    check(p && pages == had, "a mapping's window gets a new page below the high watermark");
    if (p) {
        fc_free(p);
    }
    p = fc_new(FC_FOR_READ);
    check(p && pages == had - 1u, "and a read's gets the oldest");
    if (p) {
        fc_free(p);
    }
    while (frame_free_count() >= mem_wmark_min()) {
        held[n++] = alloc_user_frame();
    }
    had = pages;
    check(fc_new(FC_FOR_READ) == NULL && pages == had,
          "below the min watermark a read's gets none");
    check(fc_new(FC_FOR_AHEAD) == NULL && pages == had,
          "nor one past the first pages of a mapping's window");
    p = fc_new(FC_FOR_FAULT);
    check(p && pages == had, "and a mapping's a new one still");
    if (p) {
        fc_free(p);
    }
    while (frame_free_count() + 1u < mem_wmark_high()) {
        free_frame(held[--n]);
    }
    spin_unlock_irqrestore(&fc_lock, flags);
    had = pages;
    ofd.vmnt = &mount;
    ofd.vnode = &file_b;
    ofd.fhandle = &file_b;
    e.ofd = &ofd;
    filecache_ahead(&e, &w);
    check(pages == had + 2u && locked_page(&file_b, 1, 1), "as the two of a window ahead do");
    ra_end(0);
    while (n) {
        free_frame(held[--n]);
    }
    filecache_forget(&mount, &file_a);
    filecache_forget(&mount, &file_b);
}

/* The long window's file. */
#define LONG_PAGES 80u
static struct fake_file long_file = {12, 1, LONG_PAGES *PAGE_SIZE, 100};

/** Start the reads of all of the long file but its page 34, page 60 marked, on
 * a disk that answers at once: the pages the cache then has more. */
static uint32_t long_ahead(const struct fd_entry *e)
{
    struct filecache_window w = {0, LONG_PAGES, 60, {0, 1u << 2}};
    uint32_t before = filecache_pages();

    ra_at_once = 1;
    ra_runs = 0;
    filecache_ahead(e, &w);
    ra_at_once = 0;
    return filecache_pages() - before;
}

/** The long window of `e` with memory short: how far it reads and where its
 * mark goes, with no reclaim for it and with one that makes its room. */
static void row_long_window_short(const struct fd_entry *e)
{
    uintptr_t held[FRAMES];
    uint32_t n = 0;

    while (frame_free_count() > mem_wmark_min() + 40u) {
        held[n++] = alloc_user_frame();
    }
    check(long_ahead(e) == 41 && frame_free_count() == mem_wmark_min() - 1u,
          "with memory short it ends where the free frames come to the min watermark");
    check(!filecache_marked(e, 30) && filecache_marked(e, 31),
          "and a mark past that end moves to the last quarter of what is read");
    filecache_forget(&mount, &long_file);
    room_frames = held;
    room_count = n;
    check(long_ahead(e) == LONG_PAGES - 1u && room_wanted == LONG_PAGES && room_count < n &&
              filecache_marked(e, 60),
          "it is whole, its mark in place, where reclaim makes the room it asks for");
    n = room_count;
    room_count = 0;
    filecache_forget(&mount, &long_file);
    while (n) {
        free_frame(held[--n]);
    }
}

/** A window of more than 32 pages: its reads, what it takes when the heap or
 * the frames are short, and how long the disk and the memory let it be. */
static void row_long_window(void)
{
    static struct open_file ofd;
    static struct fd_entry e;
    static struct block_device disk;
    struct filecache_window look = {30, 40, FILECACHE_NO_MARK, {0}};
    uint32_t frames = (uint32_t)frame_free_count(), i, all = 1;

    ofd.vmnt = &mount;
    ofd.vnode = &long_file;
    ofd.fhandle = &long_file;
    e.ofd = &ofd;
    check(long_ahead(&e) == LONG_PAGES - 1u && ra_runs == 1 && ra_run[0][0] == 0 &&
              ra_run[0][1] == LONG_PAGES,
          "a long window is one read, over a page past its 32nd that the mapping has");
    for (i = 0; i < LONG_PAGES; i++) {
        all = all && reads_as(&long_file, i, RA_FILL) == (i != 34);
    }
    check(all && frame_free_count() == frames - (LONG_PAGES - 1u), "which brings every other");
    filecache_present(&e, &look);
    check(look.have[0] == ~(1u << 4) && look.have[1] == 0xFFu,
          "a look at 40 pages tells each, and none past them");
    check(filecache_marked(&e, 60), "the mark is where it was put");
    filecache_forget(&mount, &long_file);

    kheap_host_fail_in = 1;
    check(long_ahead(&e) == LONG_PAGES - 1u && kheap_host_fail_in == 0 && ra_runs == 3 &&
              ra_run[1][0] == 32 && ra_run[1][1] == 32 && ra_run[2][0] == 64 && ra_run[2][1] == 16,
          "with no heap for its arrays it goes in reads of 32 pages");
    for (i = 0, all = 1; i < LONG_PAGES; i++) {
        all = all && reads_as(&long_file, i, RA_FILL) == (i != 34);
    }
    check(all, "each of which ends its own pages");
    filecache_forget(&mount, &long_file);

    row_long_window_short(&e);

    check(filecache_window_pages(&e) == 32, "a mount of no disk has windows of 32 pages");
    mount.dev = &disk;
    check(filecache_window_pages(&e) == 32, "as has a disk that asks for no more");
    model_ahead = 4096;
    check(filecache_window_pages(&e) == 32, "and one that does in a machine of little memory");
    frames_more = 1600;
    i = (uint32_t)(filecache_pages() + frame_free_count() - mem_wmark_min()) / 16u;
    check(i > 100 && filecache_window_pages(&e) == i,
          "it gets a sixteenth of the free and the cache's pages");
    frames_more = 100000;
    check(filecache_window_pages(&e) == 512 && fc_max_pages(&ofd, 1) == 512,
          "and all it asks for where that is less, for a mapping and a read");
    ofd.ra.twice = 1;
    check(fc_max_pages(&ofd, 1) == 1024 && filecache_window_pages(&e) == 512,
          "twice as much for a read after POSIX_FADV_SEQUENTIAL");
    frames_more = 0;
    model_ahead = BLOCK_AHEAD_SECTORS;
    check(fc_max_pages(&ofd, 1) == 64, "which is 64 pages on any other disk");
    mount.dev = NULL;
    check(frame_free_count() == frames, "nothing is left over");
}

/** Have a fault wait for a page that another reader reads, which the refault
 * history answers for with `answer`, and evict it after: whether the wait was
 * marked as a stall of memory, with the bits of the eviction in
 * `remembered_bits`. */
static int wait_stalls(const struct fd_entry *e, int answer)
{
    uint32_t before = memstalls;

    refault_answer = answer;
    check(ra_start(), "another reader starts a window");
    refault_answer = 0;
    wait_hook = answer_read;
    check(fault_window(e, 0, 0, 2, 0) == 0 && !wait_hook, "the fault waits for its read");
    remembered_bits = 0xFFu;
    (void)filecache_shrink(FRAMES);
    return memstalls != before;
}

/**
 * The wait for a page is a stall of memory only when the page went from the
 * working set and came back soon, as Linux's wait for a folio marked
 * PG_workingset is. One that comes back soon for the first time is none, but
 * goes the next time as one of the working set.
 */
static void row_fault_stalls(void)
{
    static struct process faulting;
    static struct open_file ofd;
    static struct fd_entry e;

    cpu_table[0].current = &faulting;
    ofd.vmnt = &mount;
    ofd.vnode = &file_b;
    ofd.fhandle = &file_b;
    e.ofd = &ofd;
    check(!wait_stalls(&e, 0) && remembered_bits == 0,
          "the wait for a page that no history holds is no stall of memory");
    check(!wait_stalls(&e, LRU_REFAULT_RECENT) && remembered_bits == LRU_SHADOW_WORKINGSET,
          "nor is that for a page's first return, which then goes from the working set");
    check(wait_stalls(&e, LRU_REFAULT_WORKINGSET) && remembered_bits == LRU_SHADOW_WORKINGSET,
          "the wait for a page back from the working set is one");
    cpu_table[0].current = NULL;
}

/* The window and frames of the completion rows, which their hooks end. */
static struct fc_flight *race_w;
static struct fc_run race_run;

/** The starter's put on another processor, as `fc_read_async` makes it
 *  once its read is submitted: its frames' references and its hold of the
 *  window, which is the last and frees the window. */
static void starter_put(void)
{
    free_frame(race_run.phys[0]);
    free_frame(race_run.phys[1]);
    fc_flight_put(race_w);
}

/** Another request's completion on another processor, of the window's
 *  page 2, which ends its last page and frees the window. */
static void other_done(void)
{
    fc_done(race_w, 2, race_run.phys + 2, 1, 0);
}

/**
 * Lock pages 0 to `n - 1` of `file_c` for a read as `fc_read_async` does,
 * filled with `fill` as the device's answer leaves them and held by the
 * request too, and give them a window whose `pending` is `pending`; 1 when
 * all `n` were put in.
 */
static int race_lock(uint32_t n, int fill, uint32_t pending)
{
    struct fc_file f;
    uint32_t i;

    if (!fc_file_of(&mount, &file_c, &f)) {
        check(0, "the completion rows' file is a cached file");
        return 0;
    }
    fc_run_init(&race_run, n);
    if (fc_lock_run(&f, 0, n, FILECACHE_NO_MARK, filecache_epoch(&mount, &file_c), &race_run) !=
        n) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        frame_ref(race_run.phys[i]); /* the request's */
        __builtin_memset(kmap_temp(race_run.phys[i]), fill, PAGE_SIZE);
    }
    race_w = kmalloc(sizeof(*race_w));
    race_w->mnt = f.mnt;
    race_w->ino = f.ino;
    race_w->start = 0;
    race_w->pending = pending;
    return 1;
}

/** Whether the completion rows woke page `pgoff`'s queue `at`th. */
static int woke(uint32_t at, uint32_t pgoff)
{
    return at < woken_count && woken[at] == fc_page_wq(&mount, file_c.ino, pgoff);
}

/**
 * A completion's wakes against the free of its window. `fc_done` gives up
 * its pages and then wakes each page's queue: the starter's put, when only
 * its hold is left, or the completion of the window's last other pages, may
 * free the window on another processor between two of those wakes, and the
 * wakes that follow must not read it, which AddressSanitizer would stop,
 * and must still wake the pages' own queues. Each hook here frees the
 * window at the completion's first wake.
 */
static void row_done_free(void)
{
    uint32_t free_before = (uint32_t)frame_free_count(), i;

    check(race_lock(2, 0x5C, 3), "a window of two pages is locked, its starter still holding it");
    woken_count = 0;
    wake_hook = starter_put;
    fc_done(race_w, 0, race_run.phys, 2, 0);
    check(!wake_hook && woken_count == 2 && woke(0, 0) && woke(1, 1),
          "the starter's put frees the window at the first wake, and both pages' queues are woken");
    check(reads_as(&file_c, 0, 0x5C) && reads_as(&file_c, 1, 0x5C) && !locked_page(&file_c, 0, 0) &&
              !locked_page(&file_c, 1, 0),
          "the answer unlocks both pages, which read back");
    for (i = 0; i < 2; i++) {
        free_frame(race_run.phys[i]); /* the request lets go */
    }
    fc_run_free(&race_run);
    check(frame_free_count() == free_before - 2u, "the cache alone holds the two frames");
    filecache_forget(&mount, &file_c);

    check(race_lock(3, 0x5D, 3), "a window of three pages is locked, its starter gone");
    for (i = 0; i < 3; i++) {
        free_frame(race_run.phys[i]); /* the starter's, given back after its put */
    }
    woken_count = 0;
    wake_hook = other_done;
    fc_done(race_w, 0, race_run.phys, 2, 0);
    check(!wake_hook && woken_count == 3 && woke(0, 0) && woke(1, 2) && woke(2, 1),
          "a completion of the last page frees the window at another's first wake, and every "
          "page's queue is woken");
    check(reads_as(&file_c, 0, 0x5D) && reads_as(&file_c, 1, 0x5D) && reads_as(&file_c, 2, 0x5D),
          "both answers unlock their pages");
    for (i = 0; i < 3; i++) {
        free_frame(race_run.phys[i]);
    }
    fc_run_free(&race_run);
    filecache_forget(&mount, &file_c);
    check(frame_free_count() == free_before, "the forgotten pages give their frames back");
}

/** A concurrent reader's store of page 1 of `file_c`, between the insertions
 *  of a run's pages 0 and 1. */
static void store_page_1(void)
{
    check(insert_page(&file_c, 1, 0x77, 0), "the other reader's page 1 is kept");
}

/**
 * An insertion failure in the middle of a run. `fc_lock_run` makes a frame
 * for each of pages 0 to 2 and inserts them in turn; another reader's store
 * of page 1 after page 0's insertion fails page 1's, and the run is the one
 * page. Every frame left over holds the cache's reference and the
 * starter's, both of which the cleanup drops: a frame with only the first
 * would be freed by the first drop and lose another owner's reference at
 * the second.
 */
static void row_lock_run_fail(void)
{
    uint32_t free_before = (uint32_t)frame_free_count(), epoch;
    struct fc_file f;
    struct fc_run r;
    uint32_t n;

    if (!fc_file_of(&mount, &file_c, &f)) {
        check(0, "the insertion row's file is a cached file");
        return;
    }
    fc_run_init(&r, 3);
    epoch = filecache_epoch(&mount, &file_c);
    restore_hook = store_page_1;
    restore_countdown = 3; /* fc_lock_run's give, then page 0's insertion's two */
    n = fc_lock_run(&f, 0, 3, FILECACHE_NO_MARK, epoch, &r);
    check(!restore_hook && n == 1, "the run ends at the page the other reader stored");
    check(locked_page(&file_c, 0, 0) && reads_as(&file_c, 1, 0x77),
          "page 0 is in the cache locked, and page 1 is the other reader's");
    check(n == 1 && frame_refs[frame_index(r.phys[0])] == 2 &&
              frame_refs[frame_index(r.phys[1])] == 0 && frame_refs[frame_index(r.phys[2])] == 0,
          "page 0's frame keeps both references, and the frames left over are freed once each");
    free_frame(r.phys[0]); /* the starter's */
    fc_run_free(&r);
    filecache_forget(&mount, &file_c);
    check(frame_free_count() == free_before, "every frame of the run comes back");
}

/** Cache enough pages of one file to cross a batch boundary. */
static void fill_large_file(void)
{
    uint32_t i;

    for (i = 0; i < FC_DROP_BATCH + 3u; i++) {
        check(insert_page(&large_file, i, 0x11, 0), "the large file's page is kept");
    }
}

/** Reclaim an old page and replace it while its detached inode is drained. */
static void replace_invalidated_page(void)
{
    check(filecache_pages() == 3, "the invalidation gives way after one batch");
    check(!reads_as(&large_file, 0, 0x11), "the remaining stale pages are hidden");
    check(filecache_shrink(1) == 1, "reclaim can take a detached page");
    check(insert_page(&large_file, 0, 0x22, 0), "a new record accepts a replacement page");
}

/** Try an insertion with the current epoch while unmount is draining. */
static void store_during_unmount(void)
{
    check(!insert_page(&large_file, 0, 0x33, 0), "the unmount refuses even a fresh insertion");
}

/** A detached file allows a new record, while an unmount bars insertion. */
static void row_batched_drop(void)
{
    static struct vfs_mount other;
    static uint8_t buf[PAGE_SIZE];

    fill_large_file();
    give_way_below = filecache_pages();
    give_way_hook = replace_invalidated_page;
    filecache_forget(&mount, &large_file);
    check(!give_way_hook && filecache_pages() == 1 && reads_as(&large_file, 0, 0x22),
          "the invalidation drains the old record and leaves the new one");
    filecache_forget(&mount, &large_file);

    other.type = &vfs_ext2_type;
    other.state = VFS_ACTIVE;
    filecache_store_node(&other, &large_file, 0, buf, filecache_epoch(&other, &large_file));
    check(insert_page(&file_a, 0, 0x44, 0), "another file of the same mount is kept");
    fill_large_file();
    mount.state = VFS_UNMOUNTING;
    give_way_below = filecache_pages();
    give_way_hook = store_during_unmount;
    filecache_forget_mount(&mount);
    check(!give_way_hook && filecache_pages() == 1 && frame_free_count() == FRAMES - 1u &&
              filecache_read_node(&other, &large_file, 0, buf),
          "the unmount gives way, drops all its pages and leaves the other mount's page");
    filecache_forget(&other, &large_file);
    check(filecache_pages() == 0 && frame_free_count() == FRAMES,
          "every frame comes back after the other mount's page is dropped");
    give_way_hook = 0;
}

/** Cache every page of the wide file, page `i` filled with `i + 1`. */
static void fill_wide_file(void)
{
    uint32_t i;

    for (i = 0; i < WIDE_PAGES; i++) {
        check(insert_page(&wide_file, i, (int)i + 1, 0), "the wide file's page is kept");
    }
}

/** Start counting holds, drops in a hold and gives. */
static void count_holds(void)
{
    holds = 0;
    hold_most = 0;
    gives = 0;
}

/** Whether the pages of the wide file that read back are exactly those
 *  set in `want`, a bit for each page. */
static int wide_holds(uint32_t want)
{
    uint32_t i;

    for (i = 0; i < WIDE_PAGES; i++) {
        if (reads_as(&wide_file, i, (int)i + 1) != (int)((want >> i) & 1u)) {
            return 0;
        }
    }
    return 1;
}

/* The page the hook below drops, the walk's next one. */
static uint32_t drop_pgoff;

/** Drop page `drop_pgoff` of the wide file and add page 0 back, as
 *  reclaim and a reader on other processors would while a walk gives
 *  way. */
static void drop_next_and_add(void)
{
    struct fc_file f;
    struct fc_page *p;
    uint32_t flags;

    check(fc_file_of(&mount, &wide_file, &f), "the wide file is a cached file");
    flags = spin_lock_irqsave(&fc_lock);
    p = fc_lookup(&f, drop_pgoff);
    check(p != NULL, "the walk's next page is cached");
    if (p) {
        fc_drop(p);
    }
    spin_unlock_irqrestore(&fc_lock, flags);
    check(insert_page(&wide_file, 0, 1, 0), "a page added during the walk is kept");
}

/** Drop the whole wide file while a range walk gives way. */
static void forget_wide(void)
{
    filecache_forget(&mount, &wide_file);
}

/** Cache pages `from` to `to` of the wide file, page `i` filled with
 *  `i + 1`. */
static void fill_wide_pages(uint32_t from, uint32_t to)
{
    uint32_t i;

    for (i = from; i <= to; i++) {
        check(insert_page(&wide_file, i, (int)i + 1, 0), "the wide file's page is kept");
    }
}

/**
 * The batch rows. The list of a file's pages has the newest first, so a
 * walk of pages 1 to 13 examines 13, 12, ... and gives way after 13 to 10,
 * 9 to 6 and 5 to 2; the walk of pages 1 to 12 gives way before page 8,
 * which the hook drops. The lookups of pages 2 to 11 give way after page 5,
 * before page 6, which the hook drops, and after page 9.
 */
static void row_batched_holds(void)
{
    static struct open_file ofd;
    struct filecache_was was;
    uint32_t all = (1u << WIDE_PAGES) - 1u;

    mount.state = VFS_ACTIVE;
    fill_wide_file();
    count_holds();
    filecache_forget(&mount, &wide_file);
    check(filecache_pages() == 0 && frame_free_count() == FRAMES,
          "a whole-file drop drops every page");
    check(gives >= 3 && holds >= 4 && hold_most <= FC_DROP_BATCH && irq_on,
          "a whole-file drop gives way, interrupts on, after each batch of pages");

    ofd.vmnt = &mount;
    ofd.vnode = &wide_file;
    fill_wide_file();
    count_holds();
    filecache_dontneed(&ofd, 0, PAGE_SIZE);
    check(wide_holds(all & ~1u), "DONTNEED drops only the page of its range");
    check(gives == 0 && hold_most <= 1u && irq_on,
          "DONTNEED of fewer pages than the file has looks up its page, with no give");

    count_holds();
    filecache_dontneed(&ofd, 13u * PAGE_SIZE, 0);
    check(wide_holds(all & ~1u & ~(1u << 13)), "DONTNEED to the end drops only its range's page");
    check(gives >= 3 && hold_most <= 1u && irq_on,
          "and walks the list, giving way after each batch of entries, kept pages included");

    count_holds();
    drop_pgoff = 8;
    give_way_at = 1;
    give_way_hook = drop_next_and_add;
    filecache_dontneed(&ofd, 6u * PAGE_SIZE, 0);
    check(!give_way_hook && wide_holds(0x3Fu),
          "the walk goes on past a page dropped during its give, and keeps a page added");
    check(hold_most <= FC_DROP_BATCH && irq_on, "and drops at most a batch in a hold");

    fill_wide_pages(6u, WIDE_PAGES - 1u);
    filecache_dontneed(&ofd, 0, PAGE_SIZE);
    count_holds();
    drop_pgoff = 6;
    give_way_at = 1;
    give_way_hook = drop_next_and_add;
    filecache_dontneed(&ofd, 2u * PAGE_SIZE, 10u * PAGE_SIZE);
    check(!give_way_hook && wide_holds(all & ~(0x3FFu << 2)),
          "the lookups go on past a page dropped during their give, and keep a page added");
    check(gives == 2 && hold_most <= FC_DROP_BATCH && irq_on,
          "and give way after each batch of pages looked up");

    filecache_before(&mount, &wide_file, &was);
    count_holds();
    give_way_at = 0;
    filecache_changed(&mount, &wide_file, &was, 12u * PAGE_SIZE, 13u * PAGE_SIZE + 1u);
    check(wide_holds(0x3u) && gives == 0 && irq_on,
          "a write drops the pages it wrote by looking them up, with no give");

    fill_wide_pages(2u, WIDE_PAGES - 1u);
    filecache_before(&mount, &wide_file, &was);
    wide_file.size = 4u * PAGE_SIZE;
    count_holds();
    filecache_changed(&mount, &wide_file, &was, 4u * PAGE_SIZE, ~(uint64_t)0);
    check(wide_holds(0xFu), "a truncation drops the pages past its new size and keeps the others");
    check(gives >= 2 && hold_most <= FC_DROP_BATCH && irq_on,
          "a truncation's range walk gives way after each batch of pages examined");
    filecache_forget(&mount, &wide_file);
    check(filecache_pages() == 0 && frame_free_count() == FRAMES, "every frame comes back");

    wide_file.size = WIDE_PAGES * PAGE_SIZE;
    fill_wide_file();
    filecache_before(&mount, &wide_file, &was);
    wide_file.size = 2u * PAGE_SIZE;
    count_holds();
    give_way_at = 1;
    give_way_hook = forget_wide;
    filecache_changed(&mount, &wide_file, &was, 2u * PAGE_SIZE, ~(uint64_t)0);
    check(!give_way_hook && filecache_pages() == 0 && frame_free_count() == FRAMES,
          "a whole-file drop during a truncation's give drains the record the walk holds");
    check(hold_most <= FC_DROP_BATCH && irq_on, "and each drops at most a batch in a hold");
    give_way_at = 0;
    give_way_hook = 0;
    wide_file.size = WIDE_PAGES * PAGE_SIZE;
}

/* The wide file's open description for the walk rows. */
static struct open_file walk_ofd;

/** The wide file's record, or NULL. Under `fc_lock`. */
static struct fc_inode *wide_record(void)
{
    struct fc_file f;

    return fc_file_of(&mount, &wide_file, &f) ? fc_find(f.mnt, f.ino) : NULL;
}

/** Stand for a range walk of the wide file that has the record and gives
 *  way, as another processor's would. */
static struct fc_inode *start_other_walk(void)
{
    struct fc_inode *rec;
    uint32_t flags = spin_lock_irqsave(&fc_lock);

    rec = wide_record();
    check(rec != NULL, "the wide file has a record");
    if (rec) {
        rec->walks++;
        rec->walking = 1;
    }
    spin_unlock_irqrestore(&fc_lock, flags);
    return rec;
}

/* The record the wait hook below expects. */
static struct fc_inode *other_rec;

/** End the walk `start_other_walk` stood for while the waiter sleeps, then
 *  have reclaim take every page of the cache, as on other processors. */
static void end_other_walk(void)
{
    uint32_t flags = spin_lock_irqsave(&fc_lock);

    check(wide_record() == other_rec && other_rec->walking && other_rec->walks == 2,
          "the waiter holds the record beside the walk that runs");
    other_rec->walking = 0;
    fc_walk_put(other_rec);
    spin_unlock_irqrestore(&fc_lock, flags);
    shrink_all();
    flags = spin_lock_irqsave(&fc_lock);
    check(shrunk == WIDE_PAGES && wide_record() == other_rec && !other_rec->pages,
          "reclaim empties the list and the record stays while the waiter holds it");
    spin_unlock_irqrestore(&fc_lock, flags);
}

/** Stand for a range walk of the wide file that finds this one running
 *  and waits. */
static void add_waiter(void)
{
    uint32_t flags = spin_lock_irqsave(&fc_lock);

    other_rec = wide_record();
    check(other_rec && other_rec->walking, "the walk that gives way holds the walk's place");
    if (other_rec) {
        other_rec->walks++;
    }
    spin_unlock_irqrestore(&fc_lock, flags);
}

/* The cursors the drain row puts at the head of the wide file's list. */
#define WALK_CURSORS (2u * FC_DROP_BATCH)

/**
 * The walk rows. A range walk of a file waits, with `fc_lock` free, while
 * another walk of it runs, so that walks never pass each other's cursors;
 * the record lives while a walk waits for it, though reclaim empties its
 * list, and the waiter's walk frees it. A walk that ends while another
 * waits wakes the file's queue and leaves the record to the waiter. A
 * whole-file drain walks the list once, counting the cursors it passes
 * against the batch, so 14 pages behind 8 cursors take five gives, where a
 * drain that went back to the head for each page would pass the cursors
 * again for each.
 */
static void row_walks_wait(void)
{
    static struct fc_page cursors[WALK_CURSORS];
    struct fc_inode *rec;
    uint32_t i, n, flags;
    struct fc_page *p;

    walk_ofd.vmnt = &mount;
    walk_ofd.vnode = &wide_file;
    fill_wide_file();
    other_rec = start_other_walk();
    waits = 0;
    woken_count = 0;
    wait_hook = end_other_walk;
    filecache_dontneed(&walk_ofd, 0, WIDE_PAGES * PAGE_SIZE);
    check(!wait_hook && waits >= 1,
          "a range walk waits, the cache lock free, while another walk of its file runs");
    flags = spin_lock_irqsave(&fc_lock);
    check(!wide_record(), "the waiter's walk frees the record that reclaim emptied");
    spin_unlock_irqrestore(&fc_lock, flags);
    check(woken_count == 0 && filecache_pages() == 0 && frame_free_count() == FRAMES,
          "a walk that leaves no waiter wakes nobody, and every frame comes back");

    fill_wide_file();
    count_holds();
    woken_count = 0;
    give_way_at = 1;
    give_way_hook = add_waiter;
    filecache_dontneed(&walk_ofd, 0, WIDE_PAGES * PAGE_SIZE);
    give_way_at = 0;
    flags = spin_lock_irqsave(&fc_lock);
    rec = wide_record();
    check(!give_way_hook && rec == other_rec && rec && !rec->walking && rec->walks == 1 &&
              !rec->pages,
          "a walk that ends while another waits leaves the record, its list empty, to it");
    check(woken_count == 1 && rec && woken[0] == fc_walk_wq(rec), "and wakes the file's queue");
    if (rec) {
        fc_walk_put(rec);
    }
    check(!wide_record(), "the waiter's end frees the record");
    spin_unlock_irqrestore(&fc_lock, flags);

    fill_wide_file();
    flags = spin_lock_irqsave(&fc_lock);
    rec = wide_record();
    check(rec != NULL, "the wide file has a record");
    if (rec) {
        rec->walks++;
        for (i = 0; i < WALK_CURSORS; i++) {
            __builtin_memset(&cursors[i], 0, sizeof(cursors[i]));
            fc_cursor_put(&cursors[i], &rec->pages);
        }
    }
    spin_unlock_irqrestore(&fc_lock, flags);
    count_holds();
    filecache_forget(&mount, &wide_file);
    check(filecache_pages() == 0 && frame_free_count() == FRAMES,
          "a whole-file drain past cursors drops every page");
    check(gives == (WIDE_PAGES + WALK_CURSORS) / FC_DROP_BATCH && hold_most <= FC_DROP_BATCH,
          "and examines each entry once, the cursors counted against the batch");
    flags = spin_lock_irqsave(&fc_lock);
    n = 0;
    for (p = rec ? rec->pages : NULL; p; p = p->sibling) {
        n += p->file == NULL;
    }
    check(rec && rec->drained && n == WALK_CURSORS,
          "the drained record keeps the cursors and is left to the walk that holds it");
    if (rec) {
        for (i = 0; i < WALK_CURSORS; i++) {
            fc_cursor_take(&cursors[i]);
        }
        fc_walk_put(rec);
    }
    spin_unlock_irqrestore(&fc_lock, flags);
}

/** The cache says that it holds a frame as the page of the file it keeps it
 * for alone, also once the file has changed, until it drops the page. */
static void row_holds_frame(void)
{
    struct fc_file f;
    struct fc_page *p;
    uintptr_t phys;

    p = insert_page(&file_a, 0, 0x66, 0) && fc_file_of(&mount, &file_a, &f) ? fc_lookup(&f, 0)
                                                                            : NULL;
    if (!p) {
        check(0, "a page is kept for the row of held frames");
        return;
    }
    phys = fc_phys(p);
    check(filecache_holds(&mount, f.ino, 0, phys), "the cache holds the frame it keeps as a page");
    check(!filecache_holds(&mount, f.ino, 1, phys) &&
              !filecache_holds(&mount, f.ino + 1u, 0, phys) &&
              !filecache_holds(&mount, f.ino, 0, phys + PAGE_SIZE),
          "and not as another page, as another file's or in place of another frame");
    file_a.mtime++;
    check(!reads_as(&file_a, 0, 0x66) && filecache_holds(&mount, f.ino, 0, phys),
          "a page read before the file changed holds its frame though no read finds it");
    filecache_forget(&mount, &file_a);
    check(!filecache_holds(&mount, f.ino, 0, phys), "and lets it go when it is dropped");
}

/** Whether the use order is the pages `want[i]` of the files `of[i]`, from
 * the oldest on, the same both ways. */
static int use_order(struct fake_file *const *of, const uint32_t *want, uint32_t n)
{
    const struct fc_page *p = oldest, *before = NULL;
    uint32_t i;

    for (i = 0; i < n; i++, before = p, p = p->younger) {
        if (!p || p->older != before || p->file->ino != of[i]->ino || p->pgoff != want[i]) {
            return 0;
        }
    }
    return !p && youngest == before;
}

/** A run of a file's pages is lent as one page after the other would be. */
static void row_lend_run(void)
{
    struct fake_file *const by_file[2][5] = {{&file_c, &file_c, &file_a, &file_a, &file_a},
                                             {&file_a, &file_a, &file_a, &file_c, &file_c}};
    struct fake_file *const apart[5] = {&file_a, &file_c, &file_c, &file_a, &file_a};
    static const uint32_t pages_of[3][5] = {{0, 1, 0, 1, 2}, {0, 1, 2, 0, 1}, {0, 0, 1, 1, 2}};
    uintptr_t phys[3] = {0, 0, 0};
    struct fc_file a, c;
    struct open_file ofd;
    struct fd_entry e;
    struct fc_page *p;
    uint32_t i;

    if (!insert_page(&file_c, 0, 1, 0) || !insert_page(&file_a, 0, 2, 0) ||
        !insert_page(&file_a, 1, 3, 0) || !insert_page(&file_c, 1, 4, 0) ||
        !insert_page(&file_a, 2, 5, 0) || !fc_file_of(&mount, &file_a, &a) ||
        !fc_file_of(&mount, &file_c, &c)) {
        check(0, "the pages of the lending row are kept");
        return;
    }
    check(fc_lend(&a, 0, 3, phys, 2) == 7u && use_order(by_file[0], pages_of[0], 5),
          "the pages lent are the youngest, in the file's order");
    for (i = 0; i < 3; i++) {
        p = fc_lookup(&a, i);
        check(p && phys[i] == fc_phys(p) && frame_refs[frame_index(phys[i])] == 3,
              "each has the references asked for beside the cache's");
        free_frame(phys[i]);
        free_frame(phys[i]);
        phys[i] = 0;
    }
    check(fc_lend(&c, 0, 3, phys, 1) == 3u && phys[2] == 0 && use_order(by_file[1], pages_of[1], 5),
          "the oldest pages move too, and a page the cache has not is 0");
    free_frame(phys[0]);
    free_frame(phys[1]);
    phys[0] = 0x123000u;
    phys[1] = 0;
    check(fc_lend(&a, 0, 3, phys, 1) == 6u && phys[0] == 0x123000u &&
              use_order(apart, pages_of[2], 5),
          "a page the caller has is neither lent nor moved");
    free_frame(phys[1]);
    free_frame(phys[2]);
    phys[0] = phys[1] = phys[2] = 0;
    k_memset(&ofd, 0, sizeof(ofd));
    k_memset(&e, 0, sizeof(e));
    ofd.vmnt = &mount;
    ofd.vnode = &file_a;
    e.ofd = &ofd;
    check(filecache_has(&e, 0, 4) == 7u && filecache_has(&e, 2, 2) == 1u &&
              use_order(apart, pages_of[2], 5),
          "the pages the cache has are told, and none moves");
    p = fc_lookup(&a, 1);
    if (p) {
        p->pfn |= FC_LOCK;
        check(filecache_has(&e, 0, 3) == 5u, "a page still being read is not told");
        check(fc_lend(&a, 0, 3, phys, 1) == 5u && phys[1] == 0,
              "a page still being read is not lent");
        p->pfn &= ~FC_LOCK;
        free_frame(phys[0]);
        free_frame(phys[2]);
        phys[0] = phys[2] = 0;
    }
    file_a.mtime++;
    check(fc_file_of(&mount, &file_a, &a) && fc_lend(&a, 0, 3, phys, 1) == 0 && phys[0] == 0,
          "no page of a file that changed is lent");
    check(filecache_has(&e, 0, 3) == 0, "or told");
    filecache_forget(&mount, &file_a);
    filecache_forget(&mount, &file_c);
}

/** Take the record of the cache's one page, page 0 of `file_a`, for a new page
 * while the free count is a frame below the high watermark: the evictions
 * remembered meanwhile. */
static uint32_t record_taken(void)
{
    static uint8_t held[FRAMES];
    struct fc_page *p;
    uint32_t i, flags;

    remembered = 0;
    for (i = 0; i < FRAMES && frame_free_count() >= mem_wmark_high(); i++) {
        held[i] = frame_refs[i] == 0;
        frame_refs[i] += held[i];
    }
    flags = spin_lock_irqsave(&fc_lock);
    p = fc_record(0);
    spin_unlock_irqrestore(&fc_lock, flags);
    check(p != NULL && filecache_pages() == 0, "the oldest page's record is taken");
    kfree(p);
    while (i-- > 0) {
        frame_refs[i] -= held[i];
    }
    return remembered;
}

/** Which pages that leave the cache count as evicted: those whose frames go
 * with them, at once or at the flush of reclaim's unmap batch, and none that a
 * mapping still holds. */
static void row_evictions(void)
{
    struct fc_file a;
    struct fc_page *p;
    uintptr_t phys;

    check(insert_page(&file_a, 0, 0x11, 0) && fc_file_of(&mount, &file_a, &a), "a page is kept");
    p = fc_lookup(&a, 0);
    phys = p ? fc_phys(p) : 0;
    frame_ref(phys); /* an entry's, which reclaim's take left to its batch */
    batch_frame = phys;
    batch_refs = 1;
    check(filecache_give(&mount, file_a.ino, 0, phys) == 1,
          "a frame that only the unmap batch holds counts as given back");
    batch_refs = 0;
    free_frame(phys);

    check(insert_page(&file_a, 0, 0x11, 0), "the page is kept again");
    p = fc_lookup(&a, 0);
    phys = p ? fc_phys(p) : 0;
    frame_ref(phys); /* a mapping's */
    check(record_taken() == 0, "a record taken from a page that is mapped remembers no eviction");
    free_frame(phys);
    check(insert_page(&file_a, 0, 0x11, 0) && record_taken() == 1,
          "and one taken from a page that nothing maps does");
}

/** The scan lets go no more pages than its turn, mapped ones, which give no
 * frame, among them: those behind them, just read ahead, stay. */
static void row_turn(void)
{
    struct fc_file a;
    const struct fc_page *p;
    uintptr_t mapped[4];
    uint32_t i, scanned = 0;
    int same;

    for (i = 0; i < 6; i++) {
        check(insert_page(&file_a, i, 0x20u + i, 0), "a page is read ahead");
    }
    check(fc_file_of(&mount, &file_a, &a), "the file has its pages");
    for (i = 0; i < 4; i++) {
        p = fc_lookup(&a, i);
        mapped[i] = p ? fc_phys(p) : 0;
        frame_ref(mapped[i]);
    }
    check(filecache_scan(2, 4, FRAMES, &scanned, &same) == 0 && filecache_pages() == 2 &&
              fc_lookup(&a, 4) && fc_lookup(&a, 5),
          "a turn of four pages passes the four mapped ones and leaves the two behind them");
    check(filecache_scan(2, 2, FRAMES, &scanned, &same) == 2 && filecache_pages() == 0,
          "and the next takes those");
    for (i = 0; i < 4; i++) {
        free_frame(mapped[i]);
    }
}

int main(void)
{
    mount.type = &vfs_ext2_type;
    mount.state = VFS_ACTIVE;
    init_filecache();
    check(buckets != NULL, "the tables are made");
    row_at_high();
    row_turn();

    check(insert_page(&file_a, 0, 0x11, 0) && filecache_pages() == 1,
          "a page is kept under a new record");
    check(reads_as(&file_a, 0, 0x11), "and reads back");
    check(!insert_page(&file_a, 0, 0x55, 0) && filecache_pages() == 1,
          "a second copy of a page held is not kept");
    check(reads_as(&file_a, 0, 0x11), "and the page held stays");

    shrunk = 0;
    check(!insert_page(&file_a, 1, 0x22, shrink_all),
          "a page whose current record is freed between the holds is not kept");
    check(shrunk == 1 && filecache_pages() == 0,
          "the shrink between the holds took the record's one page");
    check(!reads_as(&file_a, 1, 0x22), "and the page is not found");

    check(insert_page(&file_a, 0, 0x33, 0) && filecache_pages() == 1,
          "a page is kept under a new record again");
    file_a.mtime = 101;
    shrunk = 0;
    check(insert_page(&file_a, 1, 0x44, shrink_all),
          "a page of a changed file is kept though its old record goes between the holds");
    check(shrunk == 1 && filecache_pages() == 1, "under the record the insertion made");
    check(reads_as(&file_a, 1, 0x44) && !reads_as(&file_a, 0, 0x33),
          "which has the new page and not the old");

    check(files_held == filecache_pages(), "the files' count has the cache's pages");

    row_holds_frame();
    row_lend_run();
    row_readahead_locks();
    row_readahead_end();
    row_fault_waits();
    row_holes();
    row_ahead();
    row_fault_frames();
    row_long_window();
    row_fault_stalls();
    row_done_free();
    row_lock_run_fail();

    mount.state = VFS_UNMOUNTING;
    filecache_forget_mount(&mount);
    check(filecache_pages() == 0 && frame_free_count() == FRAMES,
          "every frame goes back with the mount's pages");
    check(files_held == 0, "and none stays in the files' count");
    mount.state = VFS_ACTIVE;
    row_batched_drop();
    row_batched_holds();
    row_walks_wait();
    row_evictions();
    return fails != 0;
}
