/*
 * disk.h: the disk registry, every disk a driver has found, in the order
 * found.
 *
 * A driver publishes a whole-disk `block_device` for each disk it brings
 * up and registers it here with its transport, its place on that transport,
 * and the IDENTIFY words it answered. The registry gives the disk its
 * number, which is the N of `/dev/diskN`, reads its partition table with
 * `part_scan`, and keeps the partition views the nodes and the mounts use:
 * view `i` is the table's entry `i`, and the node is named by the entry's
 * own number. Disk 0 is the first disk registered, which is what `block0`
 * points at.
 *
 * The raw writer's reservation is per disk: a reflash of one disk does not
 * lock out a kernel install on another, and the two boot windows of the
 * boot disk are under that disk's reservation.
 *
 * The table of the disks is these records with their windows, the nodes devfs
 * names the windows by, the loop devices' apart, and the claims of the mounts
 * and the areas of swap (../fs/devfs.h). It is under `disks_lock`. A record is
 * one of a fixed array and a driver keeps its device's record for good, so what
 * a reader copied stays readable when the disk goes, and only the lock says of
 * which disk it is. A disk is held by an open node of it (`opens`) and by a
 * claim, each taken in the hold that finds the window present: while a disk has
 * either, `disk_rescan` leaves its views in place and its driver does not let
 * go of its record (`disk_holds`), and what the holder reads of the record, the
 * window it has and the device, stays as it is without the lock.
 */

#ifndef _DISK_H_
#define _DISK_H_

#include "../lib/kint.h"
#include "block.h"
#include "partition.h"

#define DISK_MAX   8
#define DISK_PARTS PART_MAX

/* IDENTIFY's other string fields, in characters, as ATA lays them out; the
 * model's is DISK_MODEL_CHARS (block.h). */
#define DISK_SERIAL_CHARS   20 /* words 10-19 */
#define DISK_FIRMWARE_CHARS 8  /* words 23-26 */

/** A raw window: a partition view and whether its node exists now. */
struct disk_window {
    int present;
    block_partition_t part;
};

struct spinlock;

/** What a stick's INQUIRY says of it, which stands for the IDENTIFY words a
 * stick has none of. */
struct disk_stick {
    const char *vendor, *product; /* the model, joined by a space */
    const char *serial;           /* at most DISK_SERIAL_MAX characters of it are kept */
};

/** A registered disk, its partition table and the raw windows over it. */
struct disk {
    int present;
    int number;            /* N of /dev/diskN, the index in the registry */
    block_device_t *dev;   /* the whole disk, as the driver published it */
    const char *transport; /* "ahci", "ata", "nvme", "usb" or "virtio" */
    int location;          /* the place on the transport: the AHCI port;
                            * the ATA channel times 2 plus the drive; the
                            * NVMe controller times NVME_NAMESPACES plus
                            * the namespace; the stick's slot times
                            * MSC_MAX_LUNS plus its unit; the virtio block
                            * device's place among those found */
    char model[DISK_MODEL_CHARS + 1];
    char serial[DISK_SERIAL_MAX + 1];
    char firmware[DISK_FIRMWARE_CHARS + 1];
    struct part_table table;
    block_device_t *backing;              /* what the views are cut from: `dev`,
                                           * or the lag device over disk 0 */
    struct disk_window whole;             /* `/dev/diskN`, over `dev` */
    struct disk_window views[DISK_PARTS]; /* view `i` of `table.parts[i]` */
    int opens;                            /* descriptions open on its nodes */
    int removable; /* a stick: its whole window is always published, and it may go */
    int released;  /* gone and let go of; the number is free */
    /* The range the raw writer holds on this disk, while `writer_held`. */
    int writer_held;
    uint64_t writer_first, writer_last;
    /* The lock, taken with interrupts off, under which the driver changes
     * the size of a disk in use and moves the whole window with it; NULL
     * for a disk whose size does not change. `devfs_disk_publish` holds it
     * while it cuts the window. Cleared by `disk_register`. */
    struct spinlock *size_lock;
};

/**
 * Register a disk a driver has brought up.
 *
 * `identify` is the 256-word IDENTIFY answer, or NULL for a device that
 * gave none, whose strings are then empty. Returns the record, or NULL when
 * the registry is full or the device has more sectors than 64 bits count in
 * bytes; the driver keeps its device either way.
 */
struct disk *disk_register(block_device_t *dev, const char *transport, int location,
                           const volatile uint16_t *identify);

/**
 * Register the stick at `location` as `disk_register` does a disk, removable
 * and with the names `stick` gives, or with none for NULL. They are set with
 * the rest of the record, so that no reader finds a stick that says it is a
 * fixed disk.
 */
struct disk *disk_register_stick(block_device_t *dev, int location, const struct disk_stick *stick);

/** `d` has gone: hide its nodes, and wake kueventd to tell. The record stays
 * while something holds the disk (`disk_release`), and nothing new does, since
 * no window of it is found. */
void disk_withdraw(struct disk *d);

/** What holds `d` in the table: its open nodes and the claims on its ranges,
 * which begin before a mount has its record and an area of swap is on. */
int disk_holds(const struct disk *d);

/**
 * Let go of `d`: a disk that has gone and that nothing holds. Its number is
 * free for the next disk registered; its nodes stay made and are named
 * again for that disk. No reader of the table reaches the driver's device
 * through the record after this returns.
 */
void disk_release(struct disk *d);

/**
 * Take the lock of the table of the disks, with interrupts off, and return
 * the flags `disks_unlock` puts back. It is a leaf: nothing under it sleeps,
 * logs or takes another lock. A disk's `size_lock` is taken before it.
 */
uint32_t disks_lock(void);

/** Give back what `disks_lock` took. */
void disks_unlock(uint32_t flags);

/** The table's kind as words: `mbr`, `gpt`, `gpt-bad`, `one volume`,
 * `none` or `unread`. */
const char *disk_table_name(const struct disk *d);

/** Disk `n`, or NULL when there is none; a released disk is NULL too. Under
 * `disks_lock`, as is every use of what it returns, but where the boot and the
 * drivers bring the disks up. */
struct disk *disk_at(int n);

/** The disk whose medium `dev` is or stands on, or NULL. Under `disks_lock`,
 * but at boot. */
struct disk *disk_of(block_device_t *dev);

/** How many disks are registered. */
int disk_count(void);

/**
 * Flush the cache of every disk that is present and has answered a write since
 * its last flush (`unflushed`), one after another, before the power goes, as
 * Linux's `sd_shutdown` does (drivers/scsi/sd.c): the raw writes of a stick
 * that nobody synced may be in its cache alone. A flush that fails is logged
 * and the next disk taken. A disk that no longer answers holds the machine up
 * for four minutes at most, the deadline of its request and as long again after
 * a reset, and one with nothing to flush, such as a stick that was only read,
 * not at all. The caller is in a system call and holds no lock.
 */
void disks_flush(void);

/**
 * Read `d`'s partition table and publish its partition views over
 * `backing`, which is `d->dev` or the lag device wrapping it.
 *
 * The table is read from `d->dev` itself through `block_request`, which
 * answers in the call on a polled device, so this runs where the drivers
 * bring their disks up, before the scheduler, and sleeps on a device that
 * sleeps when a process calls it later. One scan runs at a time; a second
 * caller sleeps until the first is done. The cached blocks of the old views
 * are dropped first. While the disk is read it has no table and no
 * partitions, and then the whole table at once.
 *
 * @return 0, or `-EIO` when the first sector would not read, which leaves the
 *         disk with no partitions and its views withdrawn.
 */
int disk_scan(struct disk *d, block_device_t *backing);

/** `disk_scan` with the sectors read by `read`, whose `ctx` is `d->dev`: a
 * stick's, whose boot has no thread to sleep for an answer (usbdisk.c). */
int disk_scan_by(struct disk *d, block_device_t *backing, part_read_fn read);

/**
 * Read `d`'s table again, for a table rewritten under a running system
 * (`BLKRRPART`).
 *
 * Refused with `-EBUSY` while a range of the disk is claimed, by a mount or an
 * area of swap, or a node of the disk is open by anyone but the caller, because
 * a view that moved under a mount would corrupt its file system; the caller
 * holds one descriptor, the whole-disk node it asked through. The disk is
 * judged in the hold of `disks_lock` that takes its views out of use, once a
 * scan under way has ended, since a view it published may have been mounted
 * meanwhile.
 *
 * @return 0 after the scan, or `-EIO` when the first sector would not read,
 *         which leaves the disk with no partitions and its views withdrawn: a
 *         caller told the table had been read would take that for a disk whose
 *         table is empty.
 */
int disk_rescan(struct disk *d);

#endif /* _DISK_H_ */
