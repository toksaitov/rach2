/*
 * block.c: the disk probe, the partition views, and the drivers' command
 * and wait counters.
 */

#include "block.h"

#include "../klog.h"
#include "../platform.h"
#include "ahci.h"
#include "nvme.h"
#include "virtio_blk.h"
#include "disk.h"
#include "../serial.h"

#include "../cmdline.h"
#include "../lib/kerrno.h"
#include "../lib/spinlock.h"

block_device_t *block0 = 0;

/**
 * Pass a partition-relative read to the backing device, with the partition
 * offset added and the range checked against the partition's length.
 */
static int block_partition_read(block_device_t *device, uint64_t lba, uint32_t count, void *buffer)
{
    block_partition_t *partition = (block_partition_t *)device;
    uint64_t size = block_sectors(device);

    if (count == 0 || lba > size || count > size - lba) {
        return -EIO;
    }

    return partition->backing->read(partition->backing, partition->start_lba + lba, count, buffer);
}

/**
 * Pass a partition-relative write to the backing device, with the partition
 * offset added and the range checked against the partition's length.
 */
static int block_partition_write(block_device_t *device, uint64_t lba, uint32_t count,
                                 const void *buffer)
{
    block_partition_t *partition = (block_partition_t *)device;
    uint64_t size = block_sectors(device);

    if (count == 0 || lba > size || count > size - lba) {
        return -EIO;
    }

    return partition->backing->write(partition->backing, partition->start_lba + lba, count, buffer);
}

/** The view's `write_cached`: the range checked and the view's offset added,
 * as `block_partition_write` does. */
static int block_partition_write_cached(block_device_t *device, uint64_t lba, uint32_t count,
                                        const void *buffer)
{
    block_partition_t *partition = (block_partition_t *)device;
    uint64_t size = block_sectors(device);

    if (count == 0 || lba > size || count > size - lba) {
        return -EIO;
    }
    return partition->backing->write_cached(partition->backing, partition->start_lba + lba, count,
                                            buffer);
}

int block_restart_told(block_device_t *device)
{
    block_device_t *disk = device;
    uint32_t restarts;

    while (disk->read == block_partition_read) {
        disk = ((block_partition_t *)disk)->backing;
    }
    restarts = disk->restarts;
    if (device->restarts_told == restarts) {
        return 0;
    }
    device->restarts_told = restarts;
    return -EIO;
}

/** The view's `flush_now`: the backing device's, and `-EIO` too for a restart
 * of the disk that this view was not told of. */
static int block_partition_flush_now(block_device_t *device)
{
    block_partition_t *partition = (block_partition_t *)device;
    int rc = partition->backing->flush_now(partition->backing);
    int told = block_restart_told(device);

    return rc != 0 ? rc : told;
}

/** Pass a sleeping request to the backing device with the view's offset
 * added. The backing device completes the same request, so nothing needs
 * mapping back. */
static int block_partition_submit(block_device_t *device, struct block_request *request)
{
    block_partition_t *partition = (block_partition_t *)device;
    uint64_t size = block_sectors(device);

    if (!partition->backing->submit || request->count == 0 || request->lba > size ||
        request->count > size - request->lba) {
        return -EIO;
    }
    request->lba += partition->start_lba;
    return partition->backing->submit(partition->backing, request);
}

uint32_t block_flags(block_device_t *device)
{
    while (device->read == block_partition_read) {
        device = ((block_partition_t *)device)->backing;
    }
    return device->flags;
}

uint32_t block_max_sectors(block_device_t *device)
{
    while (device->read == block_partition_read) {
        device = ((block_partition_t *)device)->backing;
    }
    if (device->max_sectors == 0) {
        return BLOCK_REQ_SECTORS;
    }
    return device->max_sectors > BLOCK_REQ_MAX_SECTORS ? BLOCK_REQ_MAX_SECTORS
                                                       : device->max_sectors;
}

uint32_t block_ahead_sectors(block_device_t *device)
{
    uint32_t twice = 2u * block_max_sectors(device);

    return (block_flags(device) & BLOCK_ROTATES) && twice > BLOCK_AHEAD_SECTORS
               ? twice
               : BLOCK_AHEAD_SECTORS;
}

/** Pass a flush to the backing device; installed only when it has one. */
static int block_partition_flush(block_device_t *device, struct block_request *request)
{
    block_partition_t *partition = (block_partition_t *)device;

    return partition->backing->flush(partition->backing, request);
}

void block_partition_init(block_partition_t *partition, block_device_t *backing, uint64_t start_lba,
                          uint64_t sector_count)
{
    uint64_t size = block_sectors(backing);

    if (start_lba > size) {
        start_lba = size;
        sector_count = 0;
    } else if (sector_count > size - start_lba) {
        sector_count = size - start_lba;
    }

    partition->backing = backing;
    partition->device.flags = backing->flags;
    partition->device.deadline_ticks = backing->deadline_ticks;
    partition->device.deadline_limit = backing->deadline_limit;
    partition->device.submit = block_partition_submit;
    partition->device.flush = backing->flush ? block_partition_flush : 0;
    partition->start_lba = start_lba;

    partition->device.sector_size = backing->sector_size;
    partition->device.sector_phase = backing->sector_phase;
    partition->device.size_seq &= ~1u; /* odd garbage would spin readers */
    block_set_sectors(&partition->device, sector_count);
    partition->device.read = block_partition_read;
    partition->device.write = block_partition_write;
    partition->device.write_cached = backing->write_cached ? block_partition_write_cached : 0;
    partition->device.flush_now = backing->flush_now ? block_partition_flush_now : 0;
    partition->device.drvdata = partition;
    (void)block_restart_told(&partition->device); /* none before the view is its */
}

int block_ready(void)
{
    if (block0) {
        return 0;
    }
    return block_probe();
}

/**
 * Disk 0's views go over the lag device when `rach2.blocklag` asks for one;
 * its whole-disk window keeps the real device.
 */
void block_scan_disks(void)
{
    int i;

    for (i = 0; i < disk_count(); i++) {
        struct disk *d = disk_at(i);

        if (d) {
            (void)disk_scan(d, i == 0 ? block_lag_wrap(d->dev) : d->dev);
        }
    }
}

/**
 * `rach2.nodisk` is for a first boot on unfamiliar hardware: a controller that
 * does not answer its reset holds the boot here for the whole of its bounded
 * wait, and on a machine with no serial port leaving the disks alone is the
 * way to tell whether that is what stopped the boot. `rach2.disk=ahci` is
 * accepted for the boot lines that have it and changes nothing.
 */
int block_probe(void)
{
    if (kcmdline_has("rach2.nodisk")) {
        klog(KLOG_INFO, "block", "skipped: rach2.nodisk");
        return -1;
    }
    klog(KLOG_INFO, "block", "started");
    block0 = 0;
    (void)ahci_init();
    (void)nvme_init();
    (void)virtio_blk_init();
    platform_disks_probe();
    if (!block0) {
        return -1;
    }
    block_scan_disks();
    return 0;
}

/*
 * The drivers' counters, for /proc/disk. A request of any size returns the
 * same answer however many commands carried it, and only the time differs;
 * these let a test require the batching without timing it. Drivers count
 * from under their own locks on several processors at once, so the counts
 * are under `count_lock`, taken with interrupts off after any other.
 */
static struct spinlock count_lock = SPINLOCK_INIT_NAMED("block_count_lock");
static uint64_t cmd_count;
static uint64_t flush_count;
static uint64_t poll_count;
static uint64_t wait_tick_count;
static uint64_t drain_count;
static uint64_t queued_count;
static uint64_t queued_beside_count;
static uint64_t queued_error_count;
static uint32_t queued_most;

/** Add `n` to the counter `*c` under `count_lock`. */
static void count_add(uint64_t *c, uint32_t n)
{
    uint32_t flags = spin_lock_irqsave(&count_lock);

    *c += n;
    spin_unlock_irqrestore(&count_lock, flags);
}

/** The counter `*c`, read whole under `count_lock`. */
static uint64_t count_read(const uint64_t *c)
{
    uint32_t flags = spin_lock_irqsave(&count_lock);
    uint64_t n = *c;

    spin_unlock_irqrestore(&count_lock, flags);
    return n;
}

void block_count_command(void)
{
    count_add(&cmd_count, 1);
}

void block_count_flush(void)
{
    count_add(&flush_count, 1);
}

uint64_t block_commands(void)
{
    return count_read(&cmd_count);
}

uint64_t block_flushes(void)
{
    return count_read(&flush_count);
}

void block_count_poll(void)
{
    count_add(&poll_count, 1);
}

void block_count_drain(void)
{
    count_add(&drain_count, 1);
}

uint64_t block_drains(void)
{
    return count_read(&drain_count);
}

void block_count_queued(uint32_t tags)
{
    uint32_t flags = spin_lock_irqsave(&count_lock), n = 0;

    for (; tags; tags &= tags - 1u) {
        n++;
    }
    queued_count++;
    queued_beside_count += n > 1;
    if (n > queued_most) {
        queued_most = n;
    }
    spin_unlock_irqrestore(&count_lock, flags);
}

void block_count_queued_error(void)
{
    count_add(&queued_error_count, 1);
}

void block_queued_counts(uint64_t *queued, uint64_t *beside, uint32_t *most, uint64_t *errors)
{
    uint32_t flags = spin_lock_irqsave(&count_lock);

    *queued = queued_count;
    *beside = queued_beside_count;
    *most = queued_most;
    *errors = queued_error_count;
    spin_unlock_irqrestore(&count_lock, flags);
}

void block_count_wait_ticks(uint32_t n)
{
    count_add(&wait_tick_count, n);
}

uint64_t block_polls(void)
{
    return count_read(&poll_count);
}

uint64_t block_wait_ticks(void)
{
    return count_read(&wait_tick_count);
}

block_device_t *block_submitter(block_device_t *dev)
{
    while (dev && dev->submit == block_partition_submit) {
        dev = ((block_partition_t *)dev->drvdata)->backing;
    }
    return dev;
}

uint64_t block_submitter_lba(block_device_t *dev, uint64_t lba)
{
    while (dev && dev->submit == block_partition_submit) {
        lba += ((block_partition_t *)dev->drvdata)->start_lba;
        dev = ((block_partition_t *)dev->drvdata)->backing;
    }
    return lba;
}

block_device_t *block_physical(block_device_t *dev)
{
    for (;;) {
        block_device_t *under = block_lag_backing(dev);

        if (!under && dev && dev->submit == block_partition_submit) {
            under = ((block_partition_t *)dev->drvdata)->backing;
        }
        if (!under) {
            return dev;
        }
        dev = under;
    }
}
