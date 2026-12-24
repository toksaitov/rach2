/*
 * usbdisk.c: a USB stick's logical unit as a disk of the registry, from its
 * arrival to the last hold on it.
 *
 * Three things happen here. A logical unit the class driver has brought up
 * is registered as a disk, given the lowest free number, and has its
 * partition table read by the partition service, as a SATA disk's is. A
 * stick that has gone stops being served, its nodes are hidden and its cache
 * buffers are dealt with. And a stick that has gone and that nothing holds
 * any more is reclaimed: its number and its node slots go to the next disk
 * registered, and the class driver's transport slot goes back when no other
 * logical unit of the same stick still uses it.
 *
 * The step of the USB stack, which finds an arrival and a departure, only
 * notes them in the stick's record and wakes the thread `usb-storage`, which
 * does the three in passes (`usbdisk_service`), as Linux's hub thread
 * registers and disconnects a device (`hub_event`, drivers/usb/core/hub.c)
 * and usb-storage scans it from a work item of its own
 * (`usb_stor_scan_dwork`, drivers/usb/storage/usb.c). A pass sleeps for the
 * sectors of a table and for the buffer cache's write lock, which a writer
 * may hold for a long walk. Before the first thread runs, `usb_init` makes a
 * pass itself, so that a stick plugged in at boot is a disk when init
 * starts.
 *
 * What holds a stick is counted in the hold of `disks_lock` that finds its
 * window: an open node by the disk's `opens`, a mount and an area of swap by a
 * claim, each until its last use of the device has ended. A pass hides the
 * windows of a stick that has gone first, so that nothing new holds it, and the
 * counts of `usbdisk_holds` only fall from then on: once they are 0 nobody
 * reaches the stick's device.
 */

#include "usbdisk.h"
#include "loop.h"
#include "../fs/bcache.h"
#include "../fs/devfs.h"
#include "../fs/vfs.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../proc/mutex.h"
#include "../proc/process.h"
#include "../proc/sched.h"
#include "../proc/wait_queue.h"
#include "../timer.h"
#include "../udelay.h"
#include "../usb/msc.h"
#include "../usb/usb.h"
#include "block.h"
#include "disk.h"
#include "diskinfo.h"

/* What a stick is doing. A record is free in NONE and taken in every other
 * state. */
#define STICK_NONE     0
#define STICK_ARRIVED  1 /* up, not yet registered */
#define STICK_SCANNING 2 /* registered, its table being read */
#define STICK_LIVE     3 /* published */
#define STICK_CLOSING  4 /* gone; the holds are being waited out */

/* The step takes a free record and marks one closing; every other change is
 * a pass's. Both change `state`, `turn`, `slot`, `lun` and `disk` under
 * `usbdisk_lock`, under which /proc/usb copies them; `marked` is the pass's
 * alone. */
struct usbdisk {
    int state;
    uint32_t turn; /* the sticks that have had the record, this one the last */
    int slot;      /* the class driver's slot */
    int lun;       /* the logical unit on it */
    int marked;    /* `close_down` has ended: the nodes hidden and the caches told */
    struct disk *disk;
};

static struct usbdisk sticks[USBDISK_MAX];
static uint32_t teardowns;

/* The records' states, and `asked`. Taken with interrupts off, and only the
 * class driver's lock is taken inside it (`msc_lun_device`). */
static struct spinlock usbdisk_lock = SPINLOCK_INIT_NAMED("usbdisk_lock");

/* Set by the step when it changed a record, and cleared as a pass begins. */
static volatile int asked;

/* Held by the pass under way, which sleeps; outside every other lock. */
static struct mutex pass_mutex = {0,
                                  -1,
                                  0,
                                  {0}
#ifdef RACH2_LOCKDEP
                                  ,
                                  LOCKDEP_MAP_STATIC("usbdisk_pass")
#endif
};

/* Where `usb-storage` sleeps. */
static wait_queue_t storage_wq;

#ifndef RACH2_HOSTTEST
/* The thread `usb-storage`, NULL until init's first exec starts it. */
static process_t *storage_thread;
#endif

void usbdisk_arrived(int slot, int lun)
{
    uint32_t flags = spin_lock_irqsave(&usbdisk_lock);
    int n;

    for (n = 0; n < USBDISK_MAX; n++) {
        if (sticks[n].state == STICK_NONE) {
            break;
        }
    }
    if (n < USBDISK_MAX) {
        sticks[n].turn++;
        sticks[n].slot = slot;
        sticks[n].lun = lun;
        sticks[n].marked = 0;
        sticks[n].disk = 0;
        sticks[n].state = STICK_ARRIVED;
        asked = 1;
    }
    spin_unlock_irqrestore(&usbdisk_lock, flags);
    if (n == USBDISK_MAX) {
        klog(KLOG_WARN, "usbdisk", "refused: slot %d lun %d: every record is taken", slot, lun);
        return;
    }
    wq_wake_all(&storage_wq);
}

void usbdisk_left(int slot)
{
    uint32_t flags = spin_lock_irqsave(&usbdisk_lock);
    int n;
    int named = 0;

    for (n = 0; n < USBDISK_MAX; n++) {
        if (sticks[n].state != STICK_NONE && sticks[n].slot == slot) {
            block_device_t *dev = msc_lun_device(slot, sticks[n].lun);

            named = 1;
            if (dev) {
                dev->flags |= BLOCK_GONE;
            }
            sticks[n].state = STICK_CLOSING;
            asked = 1;
        }
    }
    spin_unlock_irqrestore(&usbdisk_lock, flags);
    if (!named) {
        msc_release(slot);
        return;
    }
    wq_wake_all(&storage_wq);
}

uint32_t usbdisk_teardowns(void)
{
    return teardowns;
}

int usbdisk_free(void)
{
    uint32_t flags = spin_lock_irqsave(&usbdisk_lock);
    int n;
    int free_records = 0;

    for (n = 0; n < USBDISK_MAX; n++) {
        if (sticks[n].state == STICK_NONE) {
            free_records++;
        }
    }
    spin_unlock_irqrestore(&usbdisk_lock, flags);
    return free_records;
}

/** Copy the record `n` into `*out`: 1, or 0 when it is free. */
static int stick_look(int n, struct usbdisk *out)
{
    uint32_t flags = spin_lock_irqsave(&usbdisk_lock);

    *out = sticks[n];
    spin_unlock_irqrestore(&usbdisk_lock, flags);
    return out->state != STICK_NONE;
}

/** How many partitions the disk `d` has. */
static int parts_of(const struct disk *d)
{
    uint32_t flags = disks_lock();
    int count = d->table.count;

    disks_unlock(flags);
    return count;
}

/** The view `k` of the disk `d`: a partition's, or the whole disk's for -1. */
static block_device_t *view_of(struct disk *d, int k)
{
    return k < 0 ? &d->whole.part.device : &d->views[k].part.device;
}

/** What holds the disk `d` by the counts that are kept: its open nodes and
 * the claims on it, then its mounts and their users. */
static int counted_holds(struct disk *d)
{
    int k, held = disk_holds(d), parts = parts_of(d);

    for (k = -1; k < parts; k++) {
        held += vfs_device_holds(view_of(d, k));
    }
    return held;
}

/** The buffers of the disk `d` that somebody holds, which only a walk over
 * the whole cache for each view finds. */
static int buffer_holds(struct disk *d)
{
    int k, held = 0, parts = parts_of(d);

    for (k = -1; k < parts; k++) {
        held += bcache_device_holds(view_of(d, k));
    }
    return held;
}

/** The requests of the disk `d` that its device may still answer. */
static int request_holds(struct disk *d)
{
    int k, held = 0, parts;
    uint32_t flags = disks_lock();
    block_device_t *dev = d->dev; /* NULL, with no request, once released */

    parts = d->table.count;
    disks_unlock(flags);
    for (k = -1; k < parts; k++) {
        held += block_device_holds(view_of(d, k));
    }
    return held + block_device_holds(dev);
}

/** Everything that holds the disk `d`, counted in the order of `stick_held`. */
static int all_holds(struct disk *d)
{
    int held = counted_holds(d);

    held += buffer_holds(d);
    return held + request_holds(d);
}

int usbdisk_holds(int n)
{
    struct usbdisk s;

    if (n < 0 || n >= USBDISK_MAX || !stick_look(n, &s) || !s.disk) {
        return 0;
    }
    return all_holds(s.disk);
}

/**
 * Whether anything holds the stick `n`, whose nodes are hidden.
 *
 * Each kind of holder is looked at only once what could begin it anew was seen
 * to have ended, as in `vblk_disk_held`: nothing opens or claims a disk
 * withdrawn, a claim ends after its mount has its record, a buffer is read or
 * written for one of those, and a request is made for a buffer or an open. So
 * no holder passes from a count not yet read to one already read. The cache is
 * asked only when no count before it holds the stick: one that was pulled while
 * mounted is asked about ten times a second until its mount goes.
 */
static int stick_held(int n)
{
    struct disk *d = sticks[n].disk;

    return d && (counted_holds(d) != 0 || buffer_holds(d) != 0 || request_holds(d) != 0);
}

/** Whether the caller can sleep for a stick's answer: a thread in a call or
 * marked as in one, with the scheduler on. */
static int may_sleep(void)
{
    return sched_is_enabled() && proc_in_syscall();
}

/**
 * A scan's read of the unit `ctx`, a `part_read_fn`.
 *
 * The thread sleeps for each answer as any reader does. Before the first
 * thread, and in the kernel's own shell, the request is started and looked
 * at every millisecond instead, and the stack is served in between
 * (`usb_serve_idle`); the request's own deadline ends the wait for a stick
 * that never answers.
 */
static int unit_read(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    block_device_t *dev = (block_device_t *)ctx;
    uint8_t *out = (uint8_t *)buf;

    if (may_sleep()) {
        return block_request(dev, 0, lba, count, buf);
    }
    while (count > 0) {
        uint32_t some = count > BLOCK_REQ_SECTORS ? BLOCK_REQ_SECTORS : count;
        uint32_t generation = 0;
        struct block_request *r = block_request_begin(dev, lba, some, &generation);
        int status = 0;

        if (!r) {
            return -EIO;
        }
        while (!block_request_ended(r, generation, out, &status)) {
            k_udelay(1000);
            usb_serve_idle();
        }
        if (status != 0) {
            return status;
        }
        lba += some;
        out += some * BLOCK_SECTOR_SIZE;
        count -= some;
    }
    return 0;
}

/** Move the record `n` from state `from` to `to`, and return 1, or 0 when
 * the step has marked it closing meanwhile. */
static int move_on(int n, int from, int to)
{
    uint32_t flags = spin_lock_irqsave(&usbdisk_lock);
    int same = sticks[n].state == from;

    if (same) {
        sticks[n].state = to;
    }
    spin_unlock_irqrestore(&usbdisk_lock, flags);
    return same;
}

/**
 * Register the unit that arrived as a disk, with its identity from INQUIRY,
 * read its table and publish its whole-disk window. A unit whose device has
 * gone, or that the registry has no room for, is closed, and a table that
 * cannot be read leaves the disk with none (`PART_UNREAD`).
 *
 * The device's record is the class driver's, which keeps it until this
 * file lets go of it (`msc_release`), so a stick pulled during the scan
 * leaves the scan a device that answers `-EIO`; it is then not published,
 * and the pass that follows bids it farewell.
 */
static void bring_up(int n)
{
    struct usbdisk *s = &sticks[n];
    block_device_t *dev = msc_lun_device(s->slot, s->lun);
    struct msc_ident ident;
    struct disk_stick stick;
    struct disk *d;
    uint32_t flags;
    int named;

    if (dev == 0) {
        (void)move_on(n, STICK_ARRIVED, STICK_CLOSING);
        return;
    }
    named = msc_lun_ident(s->slot, s->lun, &ident) == 0;
    stick.vendor = ident.vendor;
    stick.product = ident.product;
    stick.serial = ident.serial;
    d = disk_register_stick(dev, s->slot * MSC_MAX_LUNS + s->lun, named ? &stick : 0);
    if (d == 0) {
        klog(KLOG_WARN, "usbdisk", "slot %d lun %d: the registry is full", s->slot, s->lun);
        (void)move_on(n, STICK_ARRIVED, STICK_CLOSING);
        return;
    }
    flags = spin_lock_irqsave(&usbdisk_lock);
    s->disk = d;
    spin_unlock_irqrestore(&usbdisk_lock, flags);
    if (!move_on(n, STICK_ARRIVED, STICK_SCANNING)) {
        return;
    }
    (void)disk_scan_by(d, dev, unit_read);
    if (!move_on(n, STICK_SCANNING, STICK_LIVE)) {
        return;
    }
    devfs_disk_publish(d);
    klog(KLOG_INFO, "usbdisk", "disk%d: %s: %d MiB, %d partitions, %d passed over", d->number,
         disk_table_name(d), (int)(dev->sector_count / 2048), d->table.count, d->table.refused);
}

/** The stick has gone: hide its nodes, and tell the loop devices and the
 * buffer cache that each of its views has gone. The cache's write lock may
 * be waited for; the disk stays, since only a marked stick is reclaimed. */
static void close_down(int n)
{
    struct disk *d = sticks[n].disk;
    int k;

    if (d) {
        disk_withdraw(d);
        for (k = -1; k < d->table.count; k++) {
            loop_device_gone(view_of(d, k));
            bcache_device_gone(view_of(d, k));
        }
    }
    sticks[n].marked = 1;
}

/**
 * Nothing holds the stick any more: its number goes back, and its transport
 * slot with it when no other logical unit of the same stick has a record.
 *
 * The slot is the transport, and a device with several logical units has a
 * record for each. Releasing it while another unit is still held would leave
 * that unit's holders addressing storage the next device to arrive can take.
 */
static void reclaim(int n)
{
    struct disk *d = sticks[n].disk;
    int number = d ? d->number : -1;
    int slot = sticks[n].slot;
    int shared = 0;
    uint32_t flags;
    int k;

    if (d) {
        disk_release(d);
    }
    flags = spin_lock_irqsave(&usbdisk_lock);
    for (k = 0; k < USBDISK_MAX; k++) {
        if (k != n && sticks[k].state != STICK_NONE && sticks[k].slot == slot) {
            shared = 1;
        }
    }
    sticks[n].disk = 0;
    sticks[n].marked = 0;
    sticks[n].state = STICK_NONE;
    spin_unlock_irqrestore(&usbdisk_lock, flags);
    if (!shared) {
        msc_release(slot);
    }
    teardowns++;
    if (number >= 0) {
        klog(KLOG_INFO, "usbdisk", "disk%d: reclaimed", number);
    }
}

/** Bid farewell to each stick that has gone, and reclaim each that nothing
 * holds. Returns how many are still held. */
static int see_off(void)
{
    int n, held = 0;

    for (n = 0; n < USBDISK_MAX; n++) {
        if (sticks[n].state != STICK_CLOSING) {
            continue;
        }
        if (!sticks[n].marked) {
            close_down(n);
        }
        if (stick_held(n)) {
            held++;
        } else {
            reclaim(n);
        }
    }
    return held;
}

int usbdisk_service(void)
{
    int n, held;

    if (!mutex_trylock(&pass_mutex)) {
        return 0;
    }
    do {
        asked = 0;
        sched_mb(); /* before the records are read, which the step set before `asked` */
        held = see_off();
        for (n = 0; n < USBDISK_MAX && sticks[n].state != STICK_ARRIVED; n++) {
        }
        if (n < USBDISK_MAX) {
            bring_up(n);
            asked = 1; /* another may have arrived, or this one gone */
        }
    } while (asked);
    mutex_unlock(&pass_mutex);
    return held;
}

#ifndef RACH2_HOSTTEST
/* How often a stick that has gone and is still held is looked at again:
 * nothing tells of the last hold's end. */
#define HELD_LOOK_TICKS (TICK_HZ / 10)

/** The condition `usb-storage` sleeps on: the step has changed a record, or
 * the time in `*arg` to look at a held stick again has come, 0 for none. */
static int pass_due(void *arg)
{
    uint64_t deadline = *(const uint64_t *)arg;

    return asked || (deadline != 0 && tick_count() >= deadline);
}

/**
 * The thread `usb-storage`: a pass each time the step has noted a stick that
 * arrived or left, and ten a second while a stick that has gone is held.
 *
 * It is marked as inside a call while it passes, as the flusher is
 * (fs/writeback.c), so that a stick sleeps it for each sector of a table.
 */
static void storage_main(void)
{
    uint64_t deadline;

    arch_irq_enable();
    for (;;) {
        current_proc->in_syscall = 1;
        sched_mb();
        deadline = usbdisk_service() ? tick_count() + HELD_LOOK_TICKS : 0;
        current_proc->in_syscall = 0;
        sched_mb();
        current_proc->wakeup_tick = deadline;
        (void)wq_wait_event_idle(&storage_wq, pass_due, &deadline);
        current_proc->wakeup_tick = 0;
    }
}

void usbdisk_thread_start(void)
{
    if (storage_thread) {
        return;
    }
    storage_thread = kthread_create("usb-storage", storage_main);
    if (!storage_thread) {
        klog(KLOG_ERR, "usbdisk", "thread: refused: no record or stack for it");
    }
}
#endif

/** Append `text` to `out`, of `size` bytes, at `at`, keeping a byte for the
 * terminator. Returns the new end. */
static int put(char *out, int size, int at, const char *text)
{
    while (*text && at < size - 1) {
        out[at++] = *text++;
    }
    return at;
}

/** Append a 64-bit sector count, which a stick past 2 TiB has, as `put`
 * appends. */
static int put_sectors(char *out, int size, int at, uint64_t value)
{
    char digits[24];

    if (diskinfo_u64_dec(digits, (int)sizeof(digits), value) > 0) {
        at = put(out, size, at, digits);
    }
    return at;
}

/** Append `value` in decimal, as `put` appends. */
static int putnum(char *out, int size, int at, uint32_t value)
{
    char digits[12];
    int n = 0;

    do {
        digits[n++] = (char)('0' + value % 10);
        value /= 10;
    } while (value > 0);
    while (n > 0 && at < size - 1) {
        out[at++] = digits[--n];
    }
    return at;
}

/** The line of /proc/usb for the record `s`, a copy, as `usbdisk_describe`
 * gives it. */
static int stick_line(const struct usbdisk *s, char *out, int size)
{
    struct msc_ident ident;
    struct disk *d = s->disk;
    int at = 0;

    if (msc_lun_ident(s->slot, s->lun, &ident) != 0) {
        return 0;
    }
    at = put(out, size, at, "disk");
    if (d) {
        at = putnum(out, size, at, (uint32_t)d->number);
    } else {
        at = put(out, size, at, "?");
    }
    at = put(out, size, at, " ");
    at = put(out, size, at, ident.vendor[0] ? ident.vendor : "?");
    at = put(out, size, at, " ");
    at = put(out, size, at, ident.product[0] ? ident.product : "?");
    at = put(out, size, at, " ");
    at = put_sectors(out, size, at, ident.blocks);
    at = put(out, size, at, " sectors ");
    at = putnum(out, size, at, d ? (uint32_t)parts_of(d) : 0u);
    at = put(out, size, at, " parts ");
    at = put(out, size, at,
             s->state == STICK_CLOSING ? "closing"
             : s->state == STICK_LIVE  ? "ready"
                                       : "reading");
    at = put(out, size, at, " flushes ");
    at = putnum(out, size, at, ident.flushes);
    if (ident.write_protect) {
        at = put(out, size, at, " ro");
    }
    if (s->state == STICK_CLOSING) {
        at = put(out, size, at, " holds ");
        at = putnum(out, size, at, d ? (uint32_t)all_holds(d) : 0u);
    }
    at = put(out, size, at, "\n");
    out[at] = '\0';
    return at;
}

/** The line is made again when the record changed meanwhile, so that it is
 * never of two sticks. The next stick may have the last one's record, slot and
 * disk, so its `turn` tells them apart. */
int usbdisk_describe(int n, char *out, int size)
{
    struct usbdisk s, now;
    int len, there;

    if (n < 0 || n >= USBDISK_MAX || out == 0 || size < 64) {
        return 0;
    }
    there = stick_look(n, &now);
    do {
        s = now;
        len = there ? stick_line(&s, out, size) : 0;
        there = stick_look(n, &now);
    } while (now.turn != s.turn || now.state != s.state || now.disk != s.disk);
    return len;
}
