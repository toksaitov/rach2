/*
 * disk.c: the disk registry, its records, and the scan of a disk's
 * partition table into views.
 */

#include "disk.h"
#include "diskinfo.h"
#include "../fs/sysfs_dev.h"
#include "../klog.h"
#include "../fs/bcache.h"
#include "../fs/devfs.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../proc/wait_queue.h"

static struct disk disks[DISK_MAX];
static int ndisks;

/* The lock of the table of the disks (disk.h). */
static struct spinlock table_lock = SPINLOCK_INIT_NAMED("disks");

uint32_t disks_lock(void)
{
    return spin_lock_irqsave(&table_lock);
}

void disks_unlock(uint32_t flags)
{
    spin_unlock_irqrestore(&table_lock, flags);
}

/** Copy IDENTIFY's string at `first_word` into `out`, or make it empty when
 * there is no IDENTIFY answer. */
static void ata_string_or_empty(char *out, int chars, const volatile uint16_t *id, int first_word)
{
    if (id) {
        diskinfo_ata_string(out, chars, id, first_word);
    } else {
        out[0] = '\0';
    }
}

/** Set the model of `d` to a stick's vendor and product, joined by a space,
 * and its serial number. */
static void stick_names(struct disk *d, const struct disk_stick *stick)
{
    int n = 0, i;

    for (i = 0; stick->vendor[i] && n < DISK_MODEL_CHARS; i++) {
        d->model[n++] = stick->vendor[i];
    }
    if (n > 0 && n < DISK_MODEL_CHARS && stick->product[0]) {
        d->model[n++] = ' ';
    }
    for (i = 0; stick->product[i] && n < DISK_MODEL_CHARS; i++) {
        d->model[n++] = stick->product[i];
    }
    d->model[n] = '\0';
    for (i = 0; i < DISK_SERIAL_MAX && stick->serial[i]; i++) {
        d->serial[i] = stick->serial[i];
    }
    d->serial[i] = '\0';
}

/**
 * The record a disk on `dev` takes, under `disks_lock`: the one it had, when
 * a driver was brought up again from the debug shell, so that it keeps its
 * number and its nodes; else the first released, so that a stick plugged,
 * pulled and plugged takes the lowest number free; else a new one, and
 * `*made` is set. NULL when the registry is full.
 */
static struct disk *record_take(const block_device_t *dev, int *made)
{
    int i;

    *made = 0;
    for (i = 0; i < ndisks; i++) {
        if (disks[i].dev == dev) {
            return &disks[i];
        }
    }
    for (i = 0; i < ndisks; i++) {
        if (disks[i].released) {
            return &disks[i];
        }
    }
    if (ndisks >= DISK_MAX) {
        return 0;
    }
    disks[ndisks].number = ndisks;
    *made = 1;
    return &disks[ndisks++];
}

/**
 * Register a disk with the names `identify` or `stick` gives, a stick when
 * `removable` (`disk_register`, `disk_register_stick`).
 *
 * Every byte of a disk is counted in 64 bits, from its raw window's size to
 * the offsets of its reads, so a device whose size would wrap is not
 * registered. The record is filled in one hold of the table's lock. A record
 * used before has its nodes already, which are named again for the table. A
 * disk with no model string is logged as giving none.
 */
static struct disk *enter_disk(block_device_t *dev, const char *transport, int location,
                               const volatile uint16_t *identify, const struct disk_stick *stick,
                               int removable)
{
    struct disk *d;
    uint32_t flags;
    char count[24];
    int i, made;

    if (!dev) {
        return 0;
    }
    if (block_sectors(dev) > ~(uint64_t)0 / BLOCK_SECTOR_SIZE) {
        klog(KLOG_WARN, "disk", "%s %d: not registered: more sectors than 64 bits of bytes count",
             transport, location);
        return 0;
    }
    flags = disks_lock();
    d = record_take(dev, &made);
    if (!d) {
        disks_unlock(flags);
        klog(KLOG_WARN, "disk", "%s %d: not registered: the registry has %d disks", transport,
             location, DISK_MAX);
        return 0;
    }
    d->present = 1;
    d->released = 0;
    d->removable = removable;
    d->size_lock = 0;
    d->dev = dev;
    d->transport = transport;
    d->location = location;
    ata_string_or_empty(d->model, DISK_MODEL_CHARS, identify, 27);
    ata_string_or_empty(d->serial, DISK_SERIAL_CHARS, identify, 10);
    ata_string_or_empty(d->firmware, DISK_FIRMWARE_CHARS, identify, 23);
    if (stick) {
        stick_names(d, stick);
    }
    d->table.kind = PART_UNREAD;
    d->table.count = 0;
    d->backing = dev;
    for (i = 0; i < DISK_PARTS; i++) {
        d->views[i].present = 0;
    }
    d->whole.present = 0;
    d->opens = 0;
    d->writer_held = 0;
    if (d->number == 0 && identify) {
        diskinfo_record_identify(transport, location, identify, dev->sector_count);
    }
    disks_unlock(flags);
    if (made) {
        devfs_disk_nodes(d);
    }
    (void)diskinfo_u64_dec(count, (int)sizeof(count), dev->sector_count);
    if (d->model[0] != '\0') {
        klog(KLOG_INFO, "disk", "disk%d: %s %d: %s sectors, model %s", d->number, transport,
             location, count, d->model);
    } else {
        klog(KLOG_INFO, "disk", "disk%d: %s %d: %s sectors, and it gives no model", d->number,
             transport, location, count);
    }
    return d;
}

struct disk *disk_register(block_device_t *dev, const char *transport, int location,
                           const volatile uint16_t *identify)
{
    return enter_disk(dev, transport, location, identify, 0, 0);
}

struct disk *disk_register_stick(block_device_t *dev, int location, const struct disk_stick *stick)
{
    return enter_disk(dev, "usb", location, 0, stick, 1);
}

struct disk *disk_at(int n)
{
    if (n < 0 || n >= ndisks || disks[n].released) {
        return 0;
    }
    return &disks[n];
}

void disk_withdraw(struct disk *d)
{
    uint32_t flags = disks_lock();

    d->present = 0;
    disks_unlock(flags);
    sysfs_dev_kick();
}

int disk_holds(const struct disk *d)
{
    uint32_t flags = disks_lock();
    int held = d->opens + devfs_disk_claims(d);

    disks_unlock(flags);
    return held;
}

void disk_release(struct disk *d)
{
    uint32_t flags = disks_lock();
    int i;

    d->present = 0;
    d->released = 1;
    d->dev = 0;
    d->backing = 0;
    d->table.kind = PART_UNREAD;
    d->table.count = 0;
    d->whole.present = 0;
    for (i = 0; i < DISK_PARTS; i++) {
        d->views[i].present = 0;
    }
    d->opens = 0;
    d->writer_held = 0;
    disks_unlock(flags);
    sysfs_dev_kick();
}

const char *disk_table_name(const struct disk *d)
{
    switch (d->table.kind) {
    case PART_MBR:
        return "mbr";
    case PART_GPT:
        return "gpt";
    case PART_GPT_BAD:
        return "gpt-bad";
    case PART_NONE:
        return d->table.volume ? "one volume" : "none";
    default:
        return "unread";
    }
}

struct disk *disk_of(block_device_t *dev)
{
    block_device_t *physical = dev ? block_physical(dev) : 0;
    int i;

    for (i = 0; i < ndisks; i++) {
        if (!disks[i].released && disks[i].dev == physical) {
            return &disks[i];
        }
    }
    return 0;
}

int disk_count(void)
{
    return ndisks;
}

void disks_flush(void)
{
    int n;

    for (n = 0; n < DISK_MAX; n++) {
        uint32_t flags = disks_lock();
        const struct disk *d = disk_at(n);
        block_device_t *dev = d && d->present ? d->dev : 0;

        disks_unlock(flags);
        if (dev && dev->unflushed && block_flush(dev) != 0) {
            klog(KLOG_WARN, "disk", "disk%d: the flush of its cache failed", n);
        }
    }
}

/** The `part_read_fn` of a scan: read through the device `ctx`. */
static int read_backing(void *ctx, uint64_t lba, uint32_t count, void *buf)
{
    return block_request((block_device_t *)ctx, 0, lba, count, buf);
}

/* One work area, held by the scan that has it: a scan reads through the
 * device and sleeps there, so two `BLKRRPART` calls on two disks would
 * otherwise write over each other's table between the header it checked
 * and the entries it checks against it. The table is read here too, since a
 * reader of the disk's own must not find half of one. A caller that finds
 * the area held waits; the flag is taken under `disks_lock`. */
static uint8_t scan_work[PART_WORK_BYTES];
static struct part_table scan_table;
static int scan_busy;
static wait_queue_t scan_wq;

/** The wait condition of a scan: no other scan holds the work area. */
static int scan_free(void *arg)
{
    (void)arg;
    return !*(const volatile int *)&scan_busy;
}

/** Take the work area, waiting while another scan has it, as none does at
 * boot, where no process could wait. */
static void scan_take(void)
{
    uint32_t flags = disks_lock();

    while (scan_busy) {
        disks_unlock(flags);
        wq_wait_event_nointr(&scan_wq, scan_free, 0);
        flags = disks_lock();
    }
    scan_busy = 1;
    disks_unlock(flags);
}

/** Give the work area back. */
static void scan_give(void)
{
    uint32_t flags = disks_lock();

    scan_busy = 0;
    disks_unlock(flags);
    wq_wake_all(&scan_wq);
}

/**
 * Take the views of `d` out of use, give it no table and the device `backing`
 * to cut the next views from, and drop the cached blocks of the old views.
 *
 * The buffer cache keys a block by its device and its number within that
 * device, so a view that moves to another place on the medium must leave no
 * block of its old place behind. With `asked`, for a scan of a disk in use,
 * a disk with a claim or a second open node keeps its views, -EBUSY: the look
 * and the taking are one hold of the lock under which a window is opened and
 * claimed, so nobody has a view that goes, and no block of one is held or
 * dirty. The blocks are dropped here, which may sleep, with the views out of
 * reach. 0 otherwise.
 */
static int drop_table(struct disk *d, block_device_t *backing, int asked)
{
    uint32_t had = 0, flags = disks_lock();
    int i;

    if (asked && (d->opens > 1 || devfs_disk_claims(d) != 0)) {
        disks_unlock(flags);
        return -EBUSY;
    }
    for (i = 0; i < DISK_PARTS; i++) {
        had |= d->views[i].present ? 1u << i : 0u;
        d->views[i].present = 0;
    }
    d->backing = backing;
    k_memset(&d->table, 0, sizeof(d->table)); /* PART_UNREAD */
    disks_unlock(flags);
    for (i = 0; i < DISK_PARTS; i++) {
        if (had & (1u << i)) {
            (void)bcache_invalidate(&d->views[i].part.device);
        }
    }
    return 0;
}

/** Give `d` the table read into `scan_table` and a view of `backing` for each
 * of its entries. The views are present once their nodes have the names of
 * the table (`devfs_disk_part_nodes`), so no reader finds one by an old
 * name. */
static void set_table(struct disk *d, block_device_t *backing)
{
    uint32_t flags = disks_lock();
    int i;

    d->table = scan_table;
    for (i = 0; i < d->table.count; i++) {
        const struct part_entry *e = &d->table.parts[i];

        block_partition_init(&d->views[i].part, block_lag_partition_backing(backing, e->start_lba),
                             e->start_lba, e->sector_count);
    }
    disks_unlock(flags);
    devfs_disk_part_nodes(d);
    flags = disks_lock();
    for (i = 0; i < d->table.count; i++) {
        d->views[i].present = 1;
    }
    disks_unlock(flags);
}

/**
 * `disk_scan_by`, with the work area held, or `disk_rescan` with `asked`
 * (`drop_table`). The scan sleeps, so the views go out of use before it. The
 * table is read through the device itself, which answers at boot where no
 * process could sleep on the lag device; the views go over `backing`.
 */
static int scan_held(struct disk *d, block_device_t *backing, part_read_fn read, int asked)
{
    int rc = drop_table(d, backing, asked);

    if (rc != 0) {
        return rc;
    }
    rc = part_scan(&scan_table, read, d->dev, block_sectors(d->dev), scan_work);
    if (rc != 0) {
        sysfs_dev_kick(); /* the partitions it had are gone */
        klog(KLOG_WARN, "disk", "disk%d: the first sector could not be read", d->number);
        return -EIO;
    }
    set_table(d, backing);
    sysfs_dev_kick();
    if (d->table.refused != 0) {
        klog(KLOG_WARN, "disk", "disk%d: %d partition entries refused", d->number,
             d->table.refused);
    }
    if (d->table.backup_used) {
        klog(KLOG_WARN, "disk", "disk%d: the primary GPT is damaged; the backup served", d->number);
    }
    if (d->table.kind == PART_GPT_BAD) {
        klog(KLOG_WARN, "disk", "disk%d: a GPT whose headers both fail; no partitions", d->number);
    }
    return 0;
}

int disk_scan_by(struct disk *d, block_device_t *backing, part_read_fn read)
{
    int rc;

    scan_take();
    rc = scan_held(d, backing, read, 0);
    scan_give();
    return rc;
}

int disk_scan(struct disk *d, block_device_t *backing)
{
    return disk_scan_by(d, backing, read_backing);
}

int disk_rescan(struct disk *d)
{
    int rc;

    scan_take();
    rc = scan_held(d, d->backing, read_backing, 1);
    scan_give();
    if (rc != 0) {
        return rc;
    }
    klog(KLOG_INFO, "disk", "disk%d: table read again: %d partitions", d->number, d->table.count);
    return 0;
}
