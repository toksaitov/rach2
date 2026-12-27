/*
 * devfs.c: the devices of /dev, as devfs.h describes them: their file
 * operations, the table that names them, the raw windows onto the disks,
 * and the claims and the writer reservation that keep two users off one
 * range of sectors.
 */

#include "../klog.h"
#include "../syscall.h"
#include "devfs.h"
#include "kmsg.h"
#include "posixacl.h"
#include "procfs.h"
#include "synthfs.h"
#include "sysfs.h"
#include "sysfs_dev.h"
#include "devtree.h"
#include "vfs.h"
#include "walkseq.h"

#include "../block/loop.h"
#include "fd.h"
#include "file.h"
#include "../proc/process.h"
#include "../proc/tgroup.h"
#include "../mm/usercopy.h"
#include "../lib/kstring.h"
#include "../lib/krandom.h"
#include "../block/mbr.h"
#include "../lib/kerrno.h"
#include "../mm/paging.h"
#include "../mm/kheap.h"
#include "../mm/vm.h"
#include "../io/poll.h"
#include "../tty/pty.h"
#include "../block/block.h"
#include "../block/gpt.h"
#include "../block/usbdisk.h"
#include "../block/recovery.h"
#include "../block/disk.h"
#include "../serial.h"
#include "../rtc.h"
#include "../lib/spinlock.h"
#include "../irq.h"
#include "../proc/mutex.h"
#include "../proc/suspend.h"
#include "../proc/wait_queue.h"
#include "../evdev.h"
#include "../rfkill.h"
#include "../audio/dsp.h"
#include "../audio/mixer.h"
#include "../network/wireless/wsim.h"

/* The open flags `devfs_open` acts on, at Linux's values. */
#define DEVFS_O_CLOEXEC   02000000
#define DEVFS_O_CREAT     0100
#define DEVFS_O_EXCL      0200
#define DEVFS_O_DIRECTORY 0200000

/*
 * The memory devices. /dev/null, /dev/zero and the random devices take a
 * write whole and discard it, and /dev/full fails one with -ENOSPC. A read
 * of zeros or random bytes is copied out of a buffer of 256 bytes on the
 * stack, a piece at a time, so a large count takes no more stack.
 */

/** read of /dev/null and of the devices with nothing to read: the end of
 * the file. */
static int32_t dev_eof_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return 0;
}

/** write that takes the whole buffer and discards it. */
static int32_t dev_sink_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    return (int32_t)count;
}

/** Copy `count` zero bytes, or random ones when `random`, to `buf`; the
 * bytes copied, those before a fault among them, or -EFAULT when none were,
 * as Linux's read_zero counts what clear_user cleared
 * (drivers/char/mem.c:504-519). */
static int32_t dev_fill_read(fd_entry_t *e, char __user *buf, uint32_t count, int random)
{
    char tmp[256];
    uint32_t done = 0;
    size_t left;

    (void)e;
    if (!random) {
        k_memset(tmp, 0, count < sizeof(tmp) ? count : sizeof(tmp));
    }
    while (done < count) {
        uint32_t chunk = count - done;
        if (chunk > sizeof(tmp)) {
            chunk = (uint32_t)sizeof(tmp);
        }
        if (random) {
            krandom_bytes(tmp, chunk);
        }
        left = copy_to_user_left((void __user *)(buf + done), tmp, chunk);
        done += chunk - (uint32_t)left;
        if (left != 0) {
            return done > 0 ? (int32_t)done : -EFAULT;
        }
    }
    return (int32_t)count;
}

/** read of /dev/zero and /dev/full: zero bytes. */
static int32_t dev_zero_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    return dev_fill_read(e, buf, count, 0);
}

/**
 * Read /dev/random or /dev/urandom, failing closed: -EIO when the CSPRNG was
 * seeded only from boot jitter, so no weak randomness is handed out for a
 * key. With RDSEED/RDRAND present the source is trusted and reads succeed.
 */
static int32_t dev_rand_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    if (!krandom_is_trusted()) {
        return -EIO;
    }
    return dev_fill_read(e, buf, count, 1);
}

/** write of /dev/full: -ENOSPC, as on Linux. */
static int32_t dev_full_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return -ENOSPC;
}

/** poll of a device that is never waited for: readable and writable at
 * once, with no wait queue, though a transfer of a raw window may still
 * sleep in its disk request. */
static short dev_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    (void)e;
    if (wq) {
        *wq = NULL;
    }
    return (short)(events & (POLLIN | POLLOUT));
}

static int32_t dev_disk_rescan(fd_entry_t *e);
static int32_t dev_disk_eject(fd_entry_t *e, uint32_t request, uintptr_t arg);
static int32_t dev_disk_discard(fd_entry_t *e, uint32_t request, uintptr_t arg);
static int32_t dev_getgeo(fd_entry_t *e, uintptr_t arg);
static int32_t dev_sector_size(fd_entry_t *e, uintptr_t arg);
static int32_t dev_block_info(fd_entry_t *e, uint32_t request, uintptr_t arg);

/**
 * The ioctls of a device: the block device requests, which a device with no
 * size (`devfs_fd_raw_size`) answers with -ENOTTY; every other request is
 * -ENOTTY. A checker asks a block device its size before it reads it:
 * `BLKGETSIZE64` is `_IOR(0x12, 114, size_t)`, which is 0x80041272 with
 * musl's 32-bit `size_t` and 0x80081272 from a 64-bit header, and both take
 * eight bytes; `BLKGETSIZE` (0x1260) is the sector count in an unsigned
 * long, -EFBIG when it does not fit. `BLKSSZGET` (0x1268) and `BLKPBSZGET`
 * (0x127B) give the logical and the physical sector size, an int each,
 * which BusyBox's `mkfs.vfat` reads before it lays out a volume.
 * `BLKRRPART` (0x125F) rereads a whole disk's partition table, and
 * `HDIO_GETGEO` (0x0301) gives a geometry and the node's first sector
 * (`dev_getgeo`). `BLKROGET` (0x125E), `BLKRAGET` (0x1263) and `BLKBSZGET`
 * (`_IOR(0x12, 112, size_t)`) give whether the device is read-only, its
 * read-ahead in sectors and its block size, which util-linux's blockdev
 * reads for every device it reports. `BLKDISCARD` (0x1277), `BLKZEROOUT`
 * (0x127F) and `BLKSECDISCARD` (0x127D) discard or zero a range of a disk
 * node (`dev_disk_discard`), and `BLKDISCARDZEROES` (0x127C) answers 0, as
 * Linux has since 4.12. `CDROM_LOCKDOOR` (0x5329) and `CDROMEJECT` (0x5309)
 * let go of a stick (`dev_disk_eject`).
 */
static int32_t dev_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    uint64_t size;

    if (request == 0x125Eu || request == 0x1263u || request == 0x1265u || request == 0x80041270u ||
        request == 0x80081270u) {
        return dev_block_info(e, request, arg);
    }

    if (request == 0x80041272u || request == 0x80081272u) {
        if (!devfs_fd_raw_size(e, &size)) {
            return -ENOTTY;
        }
        return copy_to_user((void __user *)arg, &size, sizeof(size)) != 0 ? -EFAULT : 0;
    }
    if (request == 0x1268u || request == 0x127Bu) {
        return dev_sector_size(e, arg);
    }
    if (request == 0x125Fu) {
        return dev_disk_rescan(e);
    }
    if (request == 0x1277u || request == 0x127Fu || request == 0x127Du || request == 0x127Cu) {
        return dev_disk_discard(e, request, arg);
    }
    if (request == 0x5329u || request == 0x5309u) {
        return dev_disk_eject(e, request, arg);
    }
    if (request == 0x0301u) {
        return dev_getgeo(e, arg);
    }
    if (request == 0x1260u) {
        unsigned long sectors;

        if (!devfs_fd_raw_size(e, &size)) {
            return -ENOTTY;
        }
        sectors = (unsigned long)(size >> 9);
        if (sectors != size >> 9) {
            return -EFBIG;
        }
        return copy_to_user((void __user *)arg, &sectors, sizeof(sectors)) != 0 ? -EFAULT : 0;
    }
    return -ENOTTY;
}

/** ioctl of a device with no size and no request of its own, /dev/null, the
 * random devices and the logs among them: -ENOTTY for every request, which is
 * `dev_ioctl`'s answer, with no state read, as Linux's memory devices have no
 * ioctl (drivers/char/mem.c:649-688). */
static int32_t dev_notty_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    (void)e;
    (void)request;
    (void)arg;
    return -ENOTTY;
}

/*
 * A device of the table: its name under /dev, the major and minor numbers
 * stat reports for it, and the operations an open binds to a descriptor;
 * the table is below.
 */
struct devfs_entry {
    const char *name;
    uint16_t major;
    uint16_t minor;
    uint8_t lseek_zero; /* 1: an lseek returns 0 (`devfs_lseek_zero`) */
    uint16_t mode;      /* the nine permission bits, unless `devfs_setattr` gave others */
    const struct file_ops *ops;
};

/*
 * The static staging buffer, and the number of sectors one driver call has.
 *
 * A user pointer never goes to a driver: a controller is given the physical
 * address of a transfer's buffer, so the bytes must be where the kernel
 * knows that address. This array is in the kernel image's .bss, below
 * HARD_MEMORY_LIMIT, where its pages are contiguous and `virt_to_phys` gives
 * the address.
 *
 * One driver call moves up to a mebibyte, and fewer sectors on a device whose
 * requests are smaller (`block_max_sectors`) or on a machine of little memory
 * (`devfs_raw_batch_sectors`), where the program that writes needs that
 * mebibyte itself, as recovery's resize2fs does on a machine of 32 MiB. A
 * batch that large keeps a whole-disk reflash short: one sector per call would
 * make a 500 MiB write about a million driver calls, and as many cache flushes
 * on a SATA disk, whose drivers flush the drive's cache after every write.
 *
 * A transfer stages through pages of its own from the heap, so two of them
 * on two disks each sleep on their own device; this buffer, of
 * DEVFS_RAW_BATCH_STATIC_SECTORS, is the one taken in turn when the heap has
 * none or RAW_BATCH_POOL batches are out. Interrupts do still run, so no
 * interrupt path may touch it.
 */
#define RAW_BATCH_SHARE 64u /* of the memory, the most one batch takes */
static uint8_t raw_batch[DEVFS_RAW_BATCH_STATIC_SECTORS * BLOCK_SECTOR_SIZE]
    __attribute__((aligned(4096)));

/* The count of the driver calls and who has the staging buffers, which the
 * transfers of every raw window and loop device share. A leaf. */
static struct spinlock raw_lock = SPINLOCK_INIT_NAMED("devfs_raw");

/* The driver calls the raw windows have made (`devfs_raw_calls`). */
static uint64_t raw_calls;

/*
 * The pid of the process that has the static staging buffer, or -1 while it
 * is free. A window over a device that sleeps holds its buffer across the
 * sleep, and a second process filling the same buffer under the sleeper
 * would hand it the wrong sectors; so the static buffer is taken first and
 * given back after the copy, and a second process that also found the heap
 * empty sleeps until then.
 */
static int raw_batch_holder = -1;
static wait_queue_t raw_batch_wq;

/** The wait condition of `raw_batch_take`: the static buffer is free. */
static int raw_batch_free(void *arg)
{
    (void)arg;
    return *(const volatile int *)&raw_batch_holder == -1;
}

uint32_t devfs_raw_batch_sectors(void)
{
    size_t n = frame_total_count() / RAW_BATCH_SHARE * (PAGE_SIZE / BLOCK_SECTOR_SIZE);

    if (n < DEVFS_RAW_BATCH_STATIC_SECTORS) {
        return DEVFS_RAW_BATCH_STATIC_SECTORS;
    }
    return n < DEVFS_RAW_BATCH_SECTORS ? (uint32_t)n : DEVFS_RAW_BATCH_SECTORS;
}

/* How many heap batches may be out at once, 8 MiB at the most; a caller
 * past that takes the static buffer in turn, so that callers waiting for a
 * request do not hold the heap in staging. */
#define RAW_BATCH_POOL 8
static uint32_t raw_batches_out;

/**
 * A staging buffer for one transfer of `want` sectors to `device`: the
 * least of the call, the device's largest request and the batch's limit,
 * from the heap while fewer than RAW_BATCH_POOL are out; else the static
 * buffer, taken in turn. `*sectors` receives the buffer's size, which
 * `raw_batch_put` is given back. Waits for the static buffer while another
 * process has it, and a signal does not end the wait.
 */
static uint8_t *raw_batch_take(uint32_t *sectors, uint32_t want, block_device_t *device)
{
    uint32_t most = block_max_sectors(device), limit = devfs_raw_batch_sectors();
    uint32_t n = want < most ? want : most, flags;
    uint8_t *batch;
    int pooled, taken = 0;

    if (n > limit) {
        n = limit;
    }
    if (n == 0) {
        n = 1;
    }
    flags = spin_lock_irqsave(&raw_lock);
    pooled = raw_batches_out < RAW_BATCH_POOL;
    raw_batches_out += (uint32_t)pooled;
    spin_unlock_irqrestore(&raw_lock, flags);
    if (pooled) {
        batch = kalloc_pages_try((n * BLOCK_SECTOR_SIZE + PAGE_SIZE - 1) / PAGE_SIZE, 0);
        if (batch) {
            *sectors = n;
            return batch;
        }
        flags = spin_lock_irqsave(&raw_lock);
        raw_batches_out--;
        spin_unlock_irqrestore(&raw_lock, flags);
    }
    while (!taken) {
        flags = spin_lock_irqsave(&raw_lock);
        taken = raw_batch_holder == -1;
        if (taken) {
            raw_batch_holder = current_proc ? (int)current_proc->pid : 0;
        }
        spin_unlock_irqrestore(&raw_lock, flags);
        if (!taken) {
            wq_wait_event_nointr(&raw_batch_wq, raw_batch_free, 0);
        }
    }
    *sectors = DEVFS_RAW_BATCH_STATIC_SECTORS;
    return raw_batch;
}

/** Give back the staging buffer `batch` of `sectors` sectors that
 * `raw_batch_take` gave, and wake the waiters for the static one. */
static void raw_batch_put(uint8_t *batch, uint32_t sectors)
{
    int pooled = batch != raw_batch;
    uint32_t flags;

    if (pooled) {
        kfree_pages(batch, (sectors * BLOCK_SECTOR_SIZE + PAGE_SIZE - 1) / PAGE_SIZE);
    }
    flags = spin_lock_irqsave(&raw_lock);
    if (pooled) {
        raw_batches_out--;
    } else {
        raw_batch_holder = -1;
    }
    spin_unlock_irqrestore(&raw_lock, flags);
    if (!pooled) {
        wq_wake_all(&raw_batch_wq);
    }
}

/** Count a driver call of a raw window. */
static void raw_called(void)
{
    uint32_t flags = spin_lock_irqsave(&raw_lock);

    raw_calls++;
    spin_unlock_irqrestore(&raw_lock, flags);
}

uint64_t devfs_raw_calls(void)
{
    uint32_t flags = spin_lock_irqsave(&raw_lock);
    uint64_t calls = raw_calls;

    spin_unlock_irqrestore(&raw_lock, flags);
    return calls;
}

/*
 * /dev/bootpart: the GRUB disk's FAT boot partition as a bounded raw window,
 * published at boot when the boot disk's partition table qualifies its
 * first entry (`devfs_bootpart_publish`), and absent otherwise. Its
 * transfers are whole 512-byte sectors at offsets of whole sectors, staged
 * through a kernel buffer. A write is on the medium when it returns from an
 * ATA, AHCI or NVMe disk: the first two flush the drive's cache after each
 * write, and the NVMe driver writes with FUA. A USB stick may keep it in its
 * cache until a flush, which an fsync of the descriptor makes
 * (`devfs_fd_sync`), and each write of one open with O_DSYNC or O_SYNC.
 */
static struct disk_window bootpart;

/*
 * /dev/grubcore: the sectors of GRUB's BIOS core, as a bounded raw window, so
 * that updating the boot loader has a device; /dev/bootpart cannot be it,
 * since that one is relative to partition 1 and the core is not in it. On an
 * MBR disk the window is the post-MBR gap, LBA 1 through 2047, a constant of
 * the layout instead of anything the partition table says, so a damaged table
 * cannot widen it. On a GPT disk those sectors are the table's, and the window
 * is the BIOS boot partition, as the checked table gives it. Sector 0 is
 * outside either: it has the partition table, and a disk writes whole sectors.
 */
static struct disk_window grubcore;

/**
 * Read whole sectors from a bounded raw window at the description's
 * `raw_offset`, and move it past them. Returns the bytes read, 0 at or past
 * the end, -ENXIO while the window is not published, -EINVAL for a part of
 * a sector, or -EFAULT or the request's error when nothing was read.
 *
 * Offsets and counts must be whole sectors: a partial sector has no meaning to
 * a disk, and rounding one would either read a neighbour's bytes or write
 * them. The end is handled the way a regular file's is, with a short read,
 * not an error, because a reader walking a window to its end is ordinary.
 * Sectors are staged through a kernel buffer, since a driver is never given
 * a user pointer.
 */
static int32_t raw_window_read(struct disk_window *w, fd_entry_t *e, char __user *buf,
                               uint32_t count)
{
    block_device_t *part = &w->part.device;
    uint64_t off = e->ofd->raw_offset;
    uint64_t total = block_sectors(part);
    uint64_t lba;
    uint32_t want, done;
    uint8_t *batch;
    uint32_t batch_sectors;
    int rc = 0;

    if (!w->present) {
        return -ENXIO;
    }
    if ((off % BLOCK_SECTOR_SIZE) != 0 || (count % BLOCK_SECTOR_SIZE) != 0) {
        return -EINVAL;
    }
    lba = off / BLOCK_SECTOR_SIZE;
    if (lba >= total) {
        return 0;
    }
    want = count / BLOCK_SECTOR_SIZE;
    if ((uint64_t)want > total - lba) {
        want = (uint32_t)(total - lba);
    }
    done = 0;
    batch = raw_batch_take(&batch_sectors, want, part);
    while (done < want) {
        uint32_t chunk = want - done;

        if (chunk > batch_sectors) {
            chunk = batch_sectors;
        }
        raw_called();
        rc = block_request(part, 0, lba + done, chunk, batch);
        if (rc != 0) {
            break;
        }
        if (copy_to_user((void __user *)(buf + done * BLOCK_SECTOR_SIZE), batch,
                         chunk * BLOCK_SECTOR_SIZE) != 0) {
            if (done == 0) {
                raw_batch_put(batch, batch_sectors);
                return -EFAULT;
            }
            break;
        }
        done += chunk;
    }
    raw_batch_put(batch, batch_sectors);
    if (done == 0) {
        return rc;
    }
    e->ofd->raw_offset = off + (uint64_t)done * BLOCK_SECTOR_SIZE;
    return (int32_t)(done * BLOCK_SECTOR_SIZE);
}

static int block_direct_misaligned(const fd_entry_t *e, uintptr_t addr, uint32_t count,
                                   uint64_t off);

/**
 * Write whole sectors to a raw window at the description's `raw_offset`,
 * and move it past them. Returns the bytes written, -ENXIO while the window
 * is not published, -EPERM for a caller that is not privileged, -EINVAL for
 * a part of a sector, -ENOSPC for a write that starts at or crosses the end,
 * then -EINVAL under O_DIRECT for a buffer off a sector
 * (`block_direct_misaligned`), or -EFAULT or -EIO when nothing was written.
 * On a description with O_DSYNC, which O_SYNC includes, the device's cache is
 * flushed after the last sector, as Linux's `generic_write_sync` ends a write
 * of a block device, and -EIO answers a flush that failed, the offset moved.
 *
 * A boot window's whole request is judged before the first sector goes
 * down: a write that starts at or crosses the end writes nothing, because
 * these windows are fixed in size and a half-written boot loader or kernel
 * slot helps nobody. A disk node's write, `cut`, is judged as Linux's
 * `blkdev_write_iter` judges it: 0 for no bytes at any offset, -ENOSPC at
 * or past the end, and a write that crosses the end cut to the sectors
 * before it, all before the alignment. The range arithmetic subtracts
 * instead of adding, so a count near the 32-bit edge cannot wrap past the
 * check.
 *
 * A short return divides the request into three parts, and only the first is a
 * guarantee. The sectors it counts are written. The batch that failed begins at
 * the returned offset and its state is unknown: the block interface answers
 * with zero or an errno and cannot report a partial command, while the ATA
 * driver writes sector by sector inside one and can fail after several have
 * gone. That batch is at most `devfs_raw_batch_sectors` sectors, and fewer when
 * the device's own request limit is lower, when the static buffer was taken
 * because the heap or the pool was out, or when it was the last batch the
 * request had room for. Everything past it was never attempted. A caller
 * continues by writing again from the returned offset, which covers the
 * unknown batch as well as the rest. Narrowing that unknown range would take
 * a block interface that can say how much of a command completed, which this
 * one cannot.
 *
 * The effective uid is checked here, not trusted from the open. The
 * mode stops a non-root caller at open time and nothing else: the generic
 * credential check returns success the moment the uid is zero, so a process
 * can open this device while privileged, drop privilege, and keep the
 * descriptor. Checking at write time is what makes that useless.
 */
static int32_t raw_window_write(struct disk_window *w, fd_entry_t *e, const char __user *buf,
                                uint32_t count, int cut)
{
    block_device_t *part = &w->part.device;
    uint64_t off = e->ofd->raw_offset;
    uint64_t total = block_sectors(part);
    uint64_t lba;
    uint32_t want, done;
    uint8_t *batch;
    uint32_t batch_sectors;

    if (!w->present) {
        return -ENXIO;
    }
    if (!current_proc || !proc_privileged(current_proc)) {
        return -EPERM;
    }
    if (cut) {
        uint64_t size = total * BLOCK_SECTOR_SIZE;

        if (count == 0) {
            return 0;
        }
        if (off >= size) {
            return -ENOSPC;
        }
        if ((uint64_t)count > size - off) {
            count = (uint32_t)(size - off);
        }
    }
    if ((off % BLOCK_SECTOR_SIZE) != 0 || (count % BLOCK_SECTOR_SIZE) != 0) {
        return -EINVAL;
    }
    if (count == 0) {
        return 0;
    }
    lba = off / BLOCK_SECTOR_SIZE;
    want = count / BLOCK_SECTOR_SIZE;
    if (lba >= total || (uint64_t)want > total - lba) {
        return -ENOSPC;
    }
    if (block_direct_misaligned(e, (__force uintptr_t)buf, count, off)) {
        return -EINVAL;
    }
    done = 0;
    batch = raw_batch_take(&batch_sectors, want, part);
    while (done < want) {
        uint32_t chunk = want - done;

        if (chunk > batch_sectors) {
            chunk = batch_sectors;
        }
        if (copy_from_user(batch, (const void __user *)(buf + done * BLOCK_SECTOR_SIZE),
                           chunk * BLOCK_SECTOR_SIZE) != 0) {
            if (done == 0) {
                raw_batch_put(batch, batch_sectors);
                return -EFAULT;
            }
            break;
        }
        raw_called();
        if (block_request(part, 1, lba + done, chunk, batch) != 0) {
            break;
        }
        done += chunk;
    }
    raw_batch_put(batch, batch_sectors);
    if (done == 0) {
        return -EIO;
    }
    e->ofd->raw_offset = off + (uint64_t)done * BLOCK_SECTOR_SIZE;
    if ((e->ofd->status_flags & OFD_DSYNC) && block_flush(part) != 0) {
        return -EIO;
    }
    return (int32_t)(done * BLOCK_SECTOR_SIZE);
}

/** read of /dev/bootpart (`raw_window_read`). */
static int32_t dev_bootpart_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    return raw_window_read(&bootpart, e, buf, count);
}

/* A disk's nodes, the whole disk and each partition slot, and the minor
 * from which the nodes past disk 0's first five are numbered
 * (`disk_node_name`). */
#define DISK_NODE_WINDOWS (DISK_PARTS + 1)
#define DISK_MINOR_BASE   64

/* A node of a disk, one of the table of the disks (../block/disk.h), under
 * `disks_lock`. What a descriptor open on the node reads of it, its disk and
 * its part, never changes. */
struct disk_node {
    struct devfs_entry entry; /* first, so an entry pointer is the node */
    char name[DEVFS_DISK_NAME_MAX];
    struct disk *disk;
    int part; /* 0 for the whole disk, else the 1-based partition */
    /* Another device over the node's sectors whose transfers /proc/diskstats
     * counts as the node's: the kernel's own view of a boot root it mounted
     * (`devfs_window_alias`), or NULL. */
    const struct block_device *alias;
};

/* Each disk's nodes are together, the whole disk's first. */
static struct disk_node disk_nodes[DISK_MAX * DISK_NODE_WINDOWS];
static int disk_node_count;
#define DISK_NODES_CAP ((int)(sizeof(disk_nodes) / sizeof(disk_nodes[0])))

/*
 * A slot of the registry of nodes made at run time (devfs.h), from the
 * heap. The slot keeps its own copy of the node's name and numbers, since
 * a descriptor open on the node points at the slot's entry and outlives
 * the registration, so a slot is never freed; `node` is the registrant's
 * record while it is registered and NULL after. The slots form one list in
 * the order they were made, which is their index's; a new one is linked at
 * the tail only once it is filled, so a walk of the list needs no lock.
 * What a slot says, its name, its numbers and its node, changes under
 * `reg_making` and `reg_lock`, and is read whole under either.
 */
struct reg_slot {
    struct devfs_entry entry; /* first, so an entry pointer is the slot */
    char name[DEVFS_NODE_NAME_MAX];
    struct devfs_node *node;
    int alias;             /* the node's `alias`, kept for a walk with no lock */
    int opens;             /* the opens of its node under way, under `reg_lock` */
    struct reg_slot *next; /* the slot made after this one, or NULL */
    int index;             /* the slot's place in the list, from 0 */
};

/* A lookup carries every name a slot may hold. */
typedef char
    vpath_holds_node_name[sizeof(((struct vpath *)0)->name) == DEVFS_NODE_NAME_MAX ? 1 : -1];
static struct reg_slot *reg_head;              /* the first slot made, or NULL */
static struct reg_slot **reg_tail = &reg_head; /* where the next one is linked */
static int reg_slot_count;                     /* slots made */
/* Over what the slots say; `owned_lock` alone is taken under it. */
static struct spinlock reg_lock = SPINLOCK_INIT_NAMED("devfs_reg");
/* One registration or withdrawal at a time, from the look for a free name and
 * number to the slot's change, as Linux's `chrdevs_lock`. */
static struct mutex reg_making = {0,
                                  -1,
                                  0,
                                  {0}
#ifdef RACH2_LOCKDEP
                                  ,
                                  LOCKDEP_MAP_STATIC("devfs_making")
#endif
};
/* Where a withdrawal waits for the opens of its node under way. */
static wait_queue_t reg_opens_wq;

/*
 * The devices root gave an owner, group or mode (`devfs_setattr`), as udev
 * gives Linux's devtmpfs nodes theirs; every other device is root's with
 * its entry's mode. A record whose `dev` is NULL is free.
 */
struct devfs_owned {
    const struct devfs_entry *dev;
    uint32_t uid;
    uint32_t gid;
    uint16_t mode; /* the nine permission bits */
    struct posix_acl acl;
};

static struct devfs_owned owned[DEVFS_OWNED_MAX];
/* Protects every read and write of `owned`; it is taken last, inside every
 * other lock. */
static struct spinlock owned_lock = SPINLOCK_INIT_NAMED("devfs_owned_lock");

/** The record of `dev`, or NULL for a device that has none. The caller
 * holds `owned_lock` across the lookup and every read of the record. */
static struct devfs_owned *owned_of(const struct devfs_entry *dev)
{
    int i;

    for (i = 0; i < DEVFS_OWNED_MAX; i++) {
        if (owned[i].dev == dev) {
            return &owned[i];
        }
    }
    return NULL;
}

/** Find or reserve the ownership record of `dev`, with `owned_lock` held. */
static struct devfs_owned *owned_take(const struct devfs_entry *dev)
{
    struct devfs_owned *o = owned_of(dev);
    int i;

    if (o)
        return o;
    for (i = 0; i < DEVFS_OWNED_MAX; i++) {
        if (!owned[i].dev) {
            o = &owned[i];
            o->dev = dev;
            o->uid = 0;
            o->gid = 0;
            o->mode = dev->mode;
            return o;
        }
    }
    return NULL;
}

/** Drop the record of `dev`, which a node registered anew does not keep. */
static void owned_drop(const struct devfs_entry *dev)
{
    uint32_t flags = spin_lock_irqsave(&owned_lock);
    struct devfs_owned *o = owned_of(dev);
    struct posix_acl old = {0, NULL};

    if (o) {
        old = o->acl;
        o->acl.count = 0;
        o->acl.e = NULL;
        o->dev = NULL;
    }
    spin_unlock_irqrestore(&owned_lock, flags);
    posix_acl_free(&old);
}

/** The permission bits of `dev`: its record's, else its entry's. */
static uint32_t dev_mode(const struct devfs_entry *dev)
{
    uint32_t flags = spin_lock_irqsave(&owned_lock);
    const struct devfs_owned *o = owned_of(dev);
    uint32_t mode = o ? o->mode : dev->mode;

    spin_unlock_irqrestore(&owned_lock, flags);
    return mode;
}

static const struct file_ops diskwin_ops;

/** The disk node `dev` is, or NULL for a device of the table. */
static const struct disk_node *disk_node_of(const struct devfs_entry *dev)
{
    if (dev->ops != &diskwin_ops) {
        return 0;
    }
    return (const struct disk_node *)dev;
}

/** The node behind a descriptor open on a disk window, or NULL for a
 * descriptor open on anything else. `dev_ioctl` is reached by every device,
 * not only the windows, so the entry's operations say whether its record is
 * a node: a plain `devfs_entry` read as one reads past the table it is in. */
static const struct disk_node *disk_node_of_fd(const fd_entry_t *e)
{
    return e->dev ? disk_node_of(e->dev) : 0;
}

/**
 * The window a node names: the whole medium, or one of its partitions.
 *
 * `node` is the caller's to check; every caller of this that took it from a
 * descriptor answers `ENOTTY` or `EIO` for a descriptor that names no node.
 */
static struct disk_window *disk_node_window(const struct disk_node *node)
{
    if (node->part == 0) {
        return &node->disk->whole;
    }
    return &node->disk->views[node->part - 1];
}

static int32_t block_read_bytes(block_device_t *part, fd_entry_t *e, char __user *buf,
                                uint32_t count);

/**
 * Whether an O_DIRECT transfer through the block node's descriptor `e` of
 * `count` bytes at byte `off` of its device, from or into the user address
 * `addr`, breaks Linux's rule for a block device's direct I/O
 * (block/fops.c: `blkdev_dio_invalid`): the offset, the count and the
 * buffer each a multiple of the 512-byte logical block. A descriptor
 * without O_DIRECT and a transfer of no bytes are never misaligned. 1 or 0.
 */
static int block_direct_misaligned(const fd_entry_t *e, uintptr_t addr, uint32_t count,
                                   uint64_t off)
{
    return count != 0 && e->ofd && (e->ofd->status_flags & OFD_DIRECT) &&
           (((uint64_t)addr | count | off) & (BLOCK_SECTOR_SIZE - 1u)) != 0;
}

/**
 * Read the block device `dev` of a block node at its descriptor's byte
 * offset (`block_read_bytes`). Under O_DIRECT a read at or past the end is
 * 0 and one whose offset, buffer or count, cut at the end, is off a sector
 * is -EINVAL (`block_direct_misaligned`), in the order of Linux's
 * `blkdev_read_iter`, which cuts the count at the device's end and returns
 * there before it looks at the alignment.
 */
static int32_t block_node_read(block_device_t *dev, fd_entry_t *e, char __user *buf, uint32_t count)
{
    uint64_t off = e->ofd->raw_offset;
    uint64_t total = block_sectors(dev) * BLOCK_SECTOR_SIZE;

    if (off < total && (uint64_t)count > total - off) {
        count = (uint32_t)(total - off);
    }
    if (off < total && block_direct_misaligned(e, (__force uintptr_t)buf, count, off)) {
        return -EINVAL;
    }
    return block_read_bytes(dev, e, buf, count);
}

/**
 * Read a disk window at its descriptor's byte offset (`block_node_read`),
 * or -EIO for a descriptor of no node or a window not published.
 *
 * Reads accept arbitrary byte ranges. Writes require whole sectors and are
 * available only in recovery builds.
 */
static int32_t dev_disk_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    const struct disk_node *node = disk_node_of_fd(e);
    struct disk_window *w;

    if (!node) {
        return -EIO;
    }
    w = disk_node_window(node);
    if (!w->present) {
        return -EIO; /* a stick pulled out from under the reader */
    }
    return block_node_read(&w->part.device, e, buf, count);
}

/**
 * `BLKRRPART` on a whole-disk node: read the table again, for a table
 * rewritten through the node or on another machine, refused while a
 * partition is mounted or another descriptor is open on the disk
 * (`disk_rescan`). -ENOTTY for a descriptor that is not of a whole disk.
 */
static int32_t dev_disk_rescan(fd_entry_t *e)
{
    const struct disk_node *node = disk_node_of_fd(e);

    if (!node || node->part != 0) {
        return -ENOTTY;
    }
    return disk_rescan(node->disk);
}

/**
 * `CDROM_LOCKDOOR` and `CDROMEJECT` on the whole-disk node of a stick: the
 * two requests by which util-linux's `eject`, which UDisks2 runs for a file
 * manager's eject button, lets go of a disk whose volumes it has unmounted.
 *
 * No stick's door is ever locked, so the unlock, whose `arg` is 0, answers 0.
 * The eject puts what the stick holds in a cache of its own on the medium
 * (`block_flush`), and answers that flush's errno if it failed. The stick
 * is sent no eject command, so it keeps its nodes until it is pulled and may
 * be mounted again before that.
 * -ENXIO for a stick already pulled, and -ENOTTY for a request to lock, a
 * partition, a disk that is not removable and every other device.
 */
static int32_t dev_disk_eject(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    const struct disk_node *node = disk_node_of_fd(e);
    struct disk_window *w;

    if (!node || node->part != 0 || !node->disk->removable || (request == 0x5329u && arg != 0)) {
        return -ENOTTY;
    }
    w = disk_node_window(node);
    if (!w->present) {
        return -ENXIO;
    }
    return request == 0x5309u ? block_flush(&w->part.device) : 0;
}

/**
 * `BLKDISCARD`, `BLKZEROOUT` and `BLKSECDISCARD` on a disk node, whose
 * argument is a byte range, two 64-bit numbers, its start and its length,
 * and `BLKDISCARDZEROES`, which answers 0 in its int, as Linux's
 * `blk_ioctl_discard` and `blk_ioctl_zeroout` take them (block/ioctl.c):
 * -EBADF for a descriptor not open for writing; the range, of whole
 * sectors, not empty and within the node, else -EINVAL; a discard on a
 * device that cannot discard, and every secure discard, -EOPNOTSUPP; a
 * zeroing on a device that cannot write zeroes itself writes pages of them
 * (`block_discard`). Either alters the medium as a write does, so it has a
 * raw write's authority: a recovery build and a privileged caller, else
 * -EPERM, and the writer reservation the descriptor's open took, which no
 * mount's range is under. -ENOTTY for a descriptor of no disk node.
 */
static int32_t dev_disk_discard(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    const struct disk_node *node = disk_node_of_fd(e);
    int zero = 0;

    if (!node) {
        return -ENOTTY;
    }
    if (request == 0x127Cu) {
        return copy_to_user((void __user *)arg, &zero, sizeof(zero)) != 0 ? -EFAULT : 0;
    }
    if (!(e->flags & FD_FLAG_WRITE)) {
        return -EBADF;
    }
#ifndef RACH2_RECOVERY
    (void)arg;
    return -EPERM;
#else
    {
        struct disk_window *w = disk_node_window(node);
        uint64_t range[2], total;

        if (!current_proc || !proc_privileged(current_proc)) {
            return -EPERM;
        }
        if (!w->present) {
            return -ENXIO;
        }
        if (request == 0x127Du) {
            return -EOPNOTSUPP;
        }
        if (copy_from_user(range, (const void __user *)arg, sizeof(range)) != 0) {
            return -EFAULT;
        }
        total = block_sectors(&w->part.device) * BLOCK_SECTOR_SIZE;
        if (range[1] == 0 || ((range[0] | range[1]) & (BLOCK_SECTOR_SIZE - 1u)) != 0 ||
            range[0] > total || range[1] > total - range[0]) {
            return -EINVAL;
        }
        return block_discard(&w->part.device, range[0] / BLOCK_SECTOR_SIZE,
                             range[1] / BLOCK_SECTOR_SIZE, request == 0x127Fu);
    }
#endif
}

/**
 * Write whole sectors anywhere on a disk (`raw_window_write`), cut at its
 * end as Linux's `blkdev_write_iter` cuts it, in a recovery build only; -EIO
 * for a descriptor of no node.
 *
 * Such a write can overwrite any sector of the disk, the boot loader and
 * every file system among them, so which kernel has it is decided when the
 * kernel is built and not when it boots. An ordinary build compiles the
 * refusal, -EPERM, and has no path around it; a `-DRACH2_RECOVERY` build
 * compiles the body. Each has a banner naming which it is
 * (block/recovery.c), and `check_recovery.sh` reads it off the artifact in
 * both directions.
 */
#ifdef RACH2_RECOVERY
static int32_t dev_disk_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    const struct disk_node *node = disk_node_of_fd(e);

    if (!node) {
        return -EIO;
    }
    return raw_window_write(disk_node_window(node), e, buf, count, 1);
}
#else
static int32_t dev_disk_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return -EPERM;
}
#endif

/**
 * Read any byte range from the block device `part` of a disk or loop node.
 *
 * The boot windows take whole sectors only, because their readers are the
 * reflash tools and a partial sector there is a mistake. A disk's and a
 * loop device's nodes are read by `blkid`, whose probers ask for the size
 * of a superblock structure at whatever offset it is, and a block device
 * node on Linux answers that. So the covering sectors are read into the
 * staging buffer and the bytes asked for are copied out of it, one batch at
 * a time; the end is a short read, as a regular file's is. Returns the
 * bytes read, 0 at or past the end, or -EFAULT or the request's error when
 * nothing was read, and moves `raw_offset` past what was read.
 */
static int32_t block_read_bytes(block_device_t *part, fd_entry_t *e, char __user *buf,
                                uint32_t count)
{
    uint64_t off = e->ofd->raw_offset;
    uint64_t total = block_sectors(part) * BLOCK_SECTOR_SIZE;
    uint32_t done = 0;
    uint8_t *batch;
    uint32_t batch_sectors;
    int rc = 0;

    if (off >= total) {
        return 0;
    }
    if ((uint64_t)count > total - off) {
        count = (uint32_t)(total - off);
    }
    batch = raw_batch_take(&batch_sectors, count / BLOCK_SECTOR_SIZE, part);
    while (done < count) {
        uint64_t at = off + done;
        uint64_t lba = at / BLOCK_SECTOR_SIZE;
        uint32_t skip = (uint32_t)(at % BLOCK_SECTOR_SIZE);
        uint32_t left = count - done;
        uint32_t sectors = (skip + left + BLOCK_SECTOR_SIZE - 1u) / BLOCK_SECTOR_SIZE;
        uint32_t take;

        if (sectors > batch_sectors) {
            sectors = batch_sectors;
        }
        take = sectors * BLOCK_SECTOR_SIZE - skip;
        if (take > left) {
            take = left;
        }
        raw_called();
        rc = block_request(part, 0, lba, sectors, batch);
        if (rc != 0) {
            break;
        }
        if (copy_to_user((void __user *)(buf + done), batch + skip, take) != 0) {
            if (done == 0) {
                raw_batch_put(batch, batch_sectors);
                return -EFAULT;
            }
            break;
        }
        done += take;
    }
    raw_batch_put(batch, batch_sectors);
    if (done == 0) {
        return rc;
    }
    e->ofd->raw_offset = off + done;
    return (int32_t)done;
}

/** write of /dev/bootpart (`raw_window_write`). */
static int32_t dev_bootpart_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    return raw_window_write(&bootpart, e, buf, count, 0);
}

/** read of /dev/grubcore (`raw_window_read`). */
static int32_t dev_grubcore_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    return raw_window_read(&grubcore, e, buf, count);
}

/** write of /dev/grubcore (`raw_window_write`). */
static int32_t dev_grubcore_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    return raw_window_write(&grubcore, e, buf, count, 0);
}

/*
 * One open of /dev/grubcore at a time.
 *
 * Replacing the boot loader is a sequence: read which tail is in use, write the
 * other one, read it back, then rewrite the sector that selects between them.
 * Two of those running at once can each verify their own tail and then leave
 * the selector naming one image with the other one's length, and the machine
 * does not boot. Nothing recovers from that remotely, because GRUB is what
 * loads recovery, so the second open is refused, not serialized. The
 * flag clears when the last descriptor for the open file closes, which process
 * exit does, so a tool that dies mid-install does not lock the device out.
 * Under `disks_lock`.
 */
static int grubcore_held;

static void window_drop(const struct devfs_entry *dev, int write);

/** The last close of a raw window's description: what its open held goes back
 * (`window_drop`). */
static void raw_close(fd_entry_t *e)
{
    window_drop(e->dev, (e->flags & FD_FLAG_WRITE) != 0);
}

/*
 * /dev/loop0 to /dev/loop3, and the node that attaches and detaches them.
 *
 * The nodes are always there, as block devices with Linux's loop major, 7,
 * so that util-linux's losetup and mount find a free one and attach a file
 * to it with Linux's ioctls (`loop_node_ioctl`). A node reads any byte range
 * of its device and writes whole sectors, as a disk node does: blkid reads
 * it to learn the file system an image has, and mkfs writes one. A write is
 * refused while a file system is mounted on the device, since the cache may
 * hold its blocks.
 * The control node takes one line per write: `attach N /path`, `attach -
 * /path` for the first free device, `detach N`; `ro` after `attach`
 * attaches read-only.
 */
static int devfs_loop_index(const struct devfs_entry *dev);

/**
 * A read of a loop device's node of `count` bytes at the description's
 * `raw_offset`, any byte range, as a disk node reads (`block_node_read`).
 * Returns the bytes read, `loop_node_device`'s error, or what
 * `block_node_read` answers.
 */
static int32_t loop_node_read(fd_entry_t *entry, char __user *buffer, uint32_t count)
{
    int32_t err;
    block_device_t *dev = loop_node_device(devfs_loop_index(entry->dev), 0, &err);

    return dev ? block_node_read(dev, entry, buffer, count) : err;
}

/**
 * A write to a loop device's node from `out` of `count` bytes at the
 * description's `raw_offset`, which moves past them. Returns the bytes
 * written, `loop_node_device`'s error, -EPERM through a descriptor not open
 * for writing or by a caller that is not privileged, 0 for no bytes, -ENOSPC
 * at or past the end, then, with the count cut at the end, -EINVAL for a
 * part of a sector or, under O_DIRECT, a buffer off a sector
 * (`block_direct_misaligned`), in the order of Linux's `blkdev_write_iter`;
 * or -EFAULT or the request's error when nothing was written.
 */
static int32_t loop_node_write(fd_entry_t *e, const char __user *out, uint32_t count)
{
    int32_t err;
    block_device_t *dev = loop_node_device(devfs_loop_index(e->dev), 1, &err);
    uint64_t off = e->ofd->raw_offset, lba, size;
    uint32_t want, done = 0, chunk, sectors;
    uint8_t *batch;
    int rc = 0;

    if (!dev) {
        return err;
    }
    if (!(e->flags & FD_FLAG_WRITE) || !proc_privileged(current_proc)) {
        return -EPERM;
    }
    if (count == 0) {
        return 0;
    }
    size = block_sectors(dev) * BLOCK_SECTOR_SIZE;
    if (off >= size) {
        return -ENOSPC;
    }
    if ((uint64_t)count > size - off) {
        count = (uint32_t)(size - off);
    }
    if (off % BLOCK_SECTOR_SIZE != 0 || count % BLOCK_SECTOR_SIZE != 0 ||
        block_direct_misaligned(e, (__force uintptr_t)out, count, off)) {
        return -EINVAL;
    }
    lba = off / BLOCK_SECTOR_SIZE;
    want = count / BLOCK_SECTOR_SIZE;
    batch = raw_batch_take(&sectors, want, dev);
    while (done < want && rc == 0) {
        chunk = want - done < sectors ? want - done : sectors;
        if (copy_from_user(batch, (const void __user *)(out + done * BLOCK_SECTOR_SIZE),
                           chunk * BLOCK_SECTOR_SIZE) != 0) {
            rc = -EFAULT;
            break;
        }
        rc = block_request(dev, 1, lba + done, chunk, batch);
        if (rc == 0) {
            done += chunk;
        }
    }
    raw_batch_put(batch, sectors);
    if (done == 0) {
        return rc;
    }
    e->ofd->raw_offset = off + (uint64_t)done * BLOCK_SECTOR_SIZE;
    return (int32_t)(done * BLOCK_SECTOR_SIZE);
}

/**
 * Linux's loop ioctls on a device's node. LOOP_SET_FD and LOOP_CONFIGURE
 * attach the file a descriptor of the caller has open, by its description
 * (`loop_attach_file`), reported under the path `/proc/self/fd` gives it,
 * cut to LOOP_PATH_MAX, writable when both descriptors are open for
 * writing; the rest are `loop_ioctl`'s, and a request that is not a loop
 * one is the disk ioctls' of every device node. The two are -EPERM for a
 * caller that is not privileged, -EFAULT, -EINVAL for a block size or a
 * flag they do not take, -EBADF for a descriptor not open on a file,
 * -ENOMEM without memory for the path, or `loop_attach_file`'s error.
 */
static int32_t loop_node_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    uint8_t config[LOOP_CONFIG_SIZE];
    char path[LOOP_PATH_MAX];
    uint32_t fd = (uint32_t)arg, flags = 0, block_size = 0;
    fd_entry_t file;
    int32_t rc;
    int len;

    if (request != LOOP_SET_FD && request != LOOP_CONFIGURE) {
        rc = loop_ioctl(devfs_loop_index(e->dev), proc_privileged(current_proc), request, arg);
        if (rc == -ENOTTY) {
            return dev_ioctl(e, request, arg);
        }
        sysfs_dev_sync(); /* a detach's remove before the call returns */
        return rc;
    }
    if (!proc_privileged(current_proc)) {
        return -EPERM;
    }
    if (request == LOOP_CONFIGURE) {
        if (copy_from_user(config, (const void __user *)arg, LOOP_CONFIG_SIZE) != 0) {
            return -EFAULT;
        }
        k_memcpy(&fd, config, 4);
        k_memcpy(&block_size, config + 4, 4);
        if ((block_size != 0 && block_size != BLOCK_SECTOR_SIZE) ||
            loop_info_flags(config + LOOP_CONFIG_INFO, &flags) != 0) {
            return -EINVAL;
        }
    }
    if (fd_peek_hold(current_proc, (int)fd, &file) != 0) {
        return -EBADF;
    }
    rc = file.type == FD_TYPE_FILE && file.ofd ? 0 : -EBADF;
    len =
        rc == 0 ? procfs_readlink_fd((int)current_proc->pid, (int)fd, path, (int)sizeof(path)) : 0;
    if (len < 0) {
        rc = len == -ENOMEM ? len : rc;
        len = 0; /* the name is only reported; the file is the description's */
    }
    path[len < (int)sizeof(path) ? len : (int)sizeof(path) - 1] = '\0';
    if (rc == 0) {
        rc = loop_attach_file(devfs_loop_index(e->dev), file.ofd, path,
                              (file.flags & FD_FLAG_WRITE) && (e->flags & FD_FLAG_WRITE), flags);
    }
    fd_peek_drop(&file);
    sysfs_dev_sync(); /* the device's add before the call returns */
    return rc;
}

/** The last reference of a description of a loop device's node closed. */
static void loop_node_close(fd_entry_t *e)
{
    loop_node_closed(devfs_loop_index(e->dev));
    sysfs_dev_kick(); /* an autoclear detaches it */
}

/** write of /dev/loop-control: one line of the commands above
 * (`loop_control_write`). Returns the whole count, -EINVAL for an empty
 * write or one too long for a line, -EFAULT, or the command's error. */
static int32_t loopctl_write(fd_entry_t *entry, const char __user *buffer, uint32_t count)
{
    char line[LOOP_PATH_MAX + 16];
    int rc;

    (void)entry;
    if (count == 0 || count >= sizeof(line)) {
        return -EINVAL;
    }
    if (copy_from_user(line, buffer, count) != 0) {
        return -EFAULT;
    }
    rc = loop_control_write(line, count);
    sysfs_dev_sync(); /* an attach's add or a detach's remove before the call returns */
    return rc < 0 ? (int32_t)rc : (int32_t)count;
}

/* A loop device's node. For it, as for a disk's window below, a transfer holds
 * its description, which has the offset, the block layer has locks of its own,
 * and what a node says and who holds it is under the lock of the disks' table
 * or of the loop devices. */
static const struct file_ops loop_ops = {
    loop_node_read, loop_node_write, dev_poll, loop_node_ioctl, loop_node_close, NULL, NULL, 0};

/** write of /dev/framefail: the count its first 16 bytes begin with arms
 * the test switch of the frame allocator (`paging_framefail_arm`). Returns
 * the count, cut to 16, -EFAULT, -EINVAL for a write that does not begin
 * with a digit, or -EPERM unless `rach2.framefail` is on the boot line. */
static int32_t framefail_write(fd_entry_t *entry, const char __user *buffer, uint32_t count)
{
    char digits[16];
    uint32_t n = 0, i;

    (void)entry;
    if (count > sizeof(digits)) {
        count = sizeof(digits);
    }
    if (copy_from_user(digits, buffer, count) != 0) {
        return -EFAULT;
    }
    for (i = 0; i < count && digits[i] >= '0' && digits[i] <= '9'; i++) {
        n = n * 10u + (uint32_t)(digits[i] - '0');
    }
    if (i == 0) {
        return -EINVAL;
    }
    if (paging_framefail_arm(n) != 0) {
        return -EPERM;
    }
    return (int32_t)count;
}

static const struct file_ops framefail_ops = {
    dev_eof_read, framefail_write, dev_poll, dev_notty_ioctl, NULL, NULL, NULL, 0};

/** LOOP_CTL_GET_FREE, LOOP_CTL_ADD and LOOP_CTL_REMOVE, which losetup and
 * mount make before they attach a file (`loop_control_ioctl`); -ENOTTY for
 * another request. */
static int32_t loopctl_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    (void)e;
    return loop_control_ioctl(request, arg);
}

static const struct file_ops loopctl_ops = {dev_eof_read, loopctl_write, dev_poll, loopctl_ioctl,
                                            NULL,         NULL,          NULL,     0};

/* /dev/mem's size: the physical addresses 32 bits reach; and the first
 * megabyte, which it reaches whoever owns it, firmware's tables among it. */
#define DEVMEM_SIZE 0x100000000ull
#define DEVMEM_LOW  0x100000u

/**
 * Read /dev/mem into `to`, or with `from` not NULL write it from `from`, at
 * the description's `raw_offset`, which moves past what was moved. /dev/mem
 * is the physical address space as a raw device of 4 GiB, which a caller
 * holding CAP_SYS_RAWIO reads and writes as Linux's with STRICT_DEVMEM:
 * firmware's frames, a device's and those past the top of memory are the
 * caller's (`paging_frame_is_device`), and so is the first megabyte, which
 * the kernel loaded above it leaves to firmware. A transfer stops at 4 GiB
 * and at another frame of RAM, which the allocator owns. Returns the bytes
 * moved, -EPERM for a caller without CAP_SYS_RAWIO or a first frame of the
 * allocator's, or -EFAULT or -ENOMEM when nothing was moved.
 *
 * The bytes pass through a buffer on the stack, so the temporary mapping is
 * not held across a copy from or to the caller, which may fault.
 */
static int32_t dev_mem_rw(fd_entry_t *e, char __user *to, const char __user *from, uint32_t count)
{
    uint8_t bounce[256];
    uint64_t off = e->ofd->raw_offset;
    uint32_t done = 0;
    int write = from != NULL;

    if (!proc_capable(current_proc, CAP_SYS_RAWIO)) {
        return -EPERM;
    }
    while (done < count && off + done < DEVMEM_SIZE) {
        uintptr_t at = (uintptr_t)(off + done);
        uint32_t chunk = count - done;
        uint32_t room = PAGE_SIZE - (uint32_t)(at & (PAGE_SIZE - 1u));
        uint8_t *map;

        chunk = chunk < room ? chunk : room;
        chunk = chunk < sizeof(bounce) ? chunk : (uint32_t)sizeof(bounce);
        if (!paging_frame_is_device(at) && at >= DEVMEM_LOW) {
            if (done == 0) {
                return -EPERM;
            }
            break;
        }
        if (write && copy_from_user(bounce, from + done, chunk) != 0) {
            return done > 0 ? (int32_t)done : -EFAULT;
        }
        map = kmap_temp(at & ~(uintptr_t)(PAGE_SIZE - 1u));
        if (!map) {
            return done > 0 ? (int32_t)done : -ENOMEM;
        }
        if (write) {
            k_memcpy(map + (at & (PAGE_SIZE - 1u)), bounce, chunk);
        } else {
            k_memcpy(bounce, map + (at & (PAGE_SIZE - 1u)), chunk);
        }
        kunmap_temp(map);
        if (!write && copy_to_user(to + done, bounce, chunk) != 0) {
            return done > 0 ? (int32_t)done : -EFAULT;
        }
        done += chunk;
    }
    e->ofd->raw_offset = off + done;
    return (int32_t)done;
}

/** read of /dev/mem (`dev_mem_rw`). */
static int32_t dev_mem_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    return dev_mem_rw(e, buf, NULL, count);
}

/** write of /dev/mem (`dev_mem_rw`). */
static int32_t dev_mem_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    return dev_mem_rw(e, NULL, buf, count);
}

/** The `page` of a /dev/mem mapping: page `pgoff` is the frame of that
 * number, which `dev_mem_mmap` allowed. */
static int dev_mem_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    (void)obj;
    *phys = (uintptr_t)pgoff * PAGE_SIZE;
    return 0;
}

/** The `put` of a /dev/mem mapping: the mapping holds no object. */
static void dev_mem_put(void *obj)
{
    (void)obj;
}

static const struct vm_device_ops dev_mem_vm_ops = {dev_mem_page, dev_mem_put, NULL, 0, NULL};

/**
 * mmap of /dev/mem: a shared mapping of the frames from the page offset,
 * uncached, for a caller holding CAP_SYS_RAWIO, of the frames `dev_mem_rw`
 * reaches, all of them below 4 GiB. Its pages are mapped as they are touched.
 * EINVAL for a private mapping, EPERM for another caller or another frame,
 * ENOMEM with no memory for the region's record.
 */
static int32_t dev_mem_mmap(fd_entry_t *e, struct vma *vma)
{
    uintptr_t pages = (vma->end - vma->start) / PAGE_SIZE;
    uintptr_t i;

    (void)e;
    if (vma->type != VM_SHARED) {
        return -EINVAL;
    }
    if (!proc_capable(current_proc, CAP_SYS_RAWIO) || pages > DEVMEM_SIZE / PAGE_SIZE ||
        vma->pgoff > DEVMEM_SIZE / PAGE_SIZE - pages) {
        return -EPERM;
    }
    for (i = 0; i < pages; i++) {
        uintptr_t at = ((uintptr_t)vma->pgoff + i) * PAGE_SIZE;

        if (at >= DEVMEM_LOW && !paging_frame_is_device(at)) {
            return -EPERM;
        }
    }
    return vm_device_map(vma, &dev_mem_vm_ops, NULL, VM_PROT_UC);
}

static const struct file_ops mem_ops = {dev_mem_read, dev_mem_write, dev_poll, dev_ioctl,
                                        NULL,         dev_mem_mmap,  NULL,     0};

/* /dev/null, /dev/zero and /dev/full read, write, poll and answer an ioctl
 * from no state but the caller's buffer, and /dev/random and /dev/urandom
 * read the generator under its own lock (lib/krandom.c), as Linux's
 * drivers/char/mem.c takes no lock for the first and random.c the generator's
 * alone for the others. */
static const struct file_ops null_ops = {dev_eof_read, dev_sink_write, dev_poll, dev_notty_ioctl,
                                         NULL,         NULL,           NULL,     0};
static const struct file_ops zero_ops = {dev_zero_read, dev_sink_write, dev_poll, dev_notty_ioctl,
                                         NULL,          NULL,           NULL,     0};
static const struct file_ops full_ops = {dev_zero_read, dev_full_write, dev_poll, dev_notty_ioctl,
                                         NULL,          NULL,           NULL,     0};
static const struct file_ops rand_ops = {dev_rand_read, dev_sink_write, dev_poll, dev_notty_ioctl,
                                         NULL,          NULL,           NULL,     FILE_OPS_ASYNC};

/**
 * read of /dev/bootlog: the kernel's records in its ring, from the boot and
 * from whatever the machine has said since, and not the debug shell's own
 * output. It lets a question about a boot be asked after that boot, over
 * the network, by somebody who arranged nothing in advance: the screen
 * scrolls the log past in under a second, netconsole reaches only a capture
 * that was already running when the power came on, and holding the screen
 * helps only a person at the machine.
 *
 * The description's offset counts from the oldest record the ring still
 * holds, which is what `klog_read` takes, and an offset past 4 GiB is the
 * end. Records may be evicted between chunk copies, even within one read, so
 * the bytes returned are not a snapshot. A fault after some bytes were
 * copied is a short read: those bytes are returned and the offset moves past
 * them; a fault before any is -EFAULT.
 */
static int32_t dev_bootlog_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    char chunk[256];
    uint32_t done = 0;

    if (e->ofd->offset > 0xFFFFFFFFu) {
        return 0;
    }
    klog_sync();
    while (done < count) {
        uint32_t want = count - done;
        uint32_t n;

        if (want > sizeof(chunk)) {
            want = (uint32_t)sizeof(chunk);
        }
        n = klog_read(chunk, want, (uint32_t)e->ofd->offset + done);
        if (n == 0) {
            break;
        }
        if (copy_to_user((void __user *)(buf + done), chunk, n) != 0) {
            e->ofd->offset += done;
            return (done > 0) ? (int32_t)done : -EFAULT;
        }
        done += n;
    }
    e->ofd->offset += done;
    return (int32_t)done;
}

/**
 * read of /dev/screenlog, which says how much of the kernel's record the
 * screen shows: the level as one digit and a newline, from the description's
 * offset. A write of one digit sets it. The ring, the serial port and
 * netconsole are not affected, so nothing a later reader wants is lost by
 * turning the screen down. It exists because the screen is shared: a
 * program that is talking to a person, `rach2-install` above all, has no
 * other way to stop the kernel's routine notes arriving in the middle of its
 * questions.
 */
static int32_t dev_screenlog_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    char text[2];

    text[0] = (char)('0' + klog_screen_level());
    text[1] = '\n';
    if (e->ofd->offset >= (int32_t)sizeof(text)) {
        return 0;
    }
    if (count > sizeof(text) - (uint32_t)e->ofd->offset) {
        count = (uint32_t)sizeof(text) - (uint32_t)e->ofd->offset;
    }
    if (copy_to_user((void __user *)buf, text + e->ofd->offset, count) != 0) {
        return -EFAULT;
    }
    e->ofd->offset += (int32_t)count;
    return (int32_t)count;
}

/** write of /dev/screenlog: its first byte, a digit, sets the level, and the
 * whole write is taken, so that a caller that wrote "4\n" is not asked to
 * write the newline again. -EINVAL for a byte that is not a digit, or
 * -EFAULT. */
static int32_t dev_screenlog_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    char digit;

    (void)e;
    if (count == 0) {
        return 0;
    }
    if (copy_from_user(&digit, buf, 1) != 0) {
        return -EFAULT;
    }
    if (digit < '0' || digit > '9') {
        return -EINVAL;
    }
    klog_set_screen_level(digit - '0');
    return (int32_t)count;
}

static const struct file_ops screenlog_ops = {
    dev_screenlog_read, dev_screenlog_write, dev_poll, dev_notty_ioctl, NULL, NULL, NULL, 0};

/*
 * /dev/rtc0: the CMOS clock, which `hwclock` reads and sets through Linux's
 * two ioctls, RTC_RD_TIME and RTC_SET_TIME, with a `struct rtc_time` of nine
 * ints: second, minute, hour, day of the month, month from 0, years since
 * 1900, day of the week, day of the year and the daylight flag. The clock
 * keeps UTC, as the boot reads it. Setting it is root's, -EACCES for anyone
 * else as Linux answers; a time outside 2000 to 2099, which the clock's two
 * year digits cannot hold, is -EINVAL.
 *
 * Its alarm, which `rtcwake` sets, is a date and time, as Linux's rtc core
 * keeps it, which the clock, holding a time of day, raises IRQ 8 at:
 * RTC_WKALM_SET and RTC_WKALM_RD set and read the date and time with
 * whether the alarm is enabled in a `struct rtc_wkalrm`; RTC_ALM_SET sets
 * a time of day for the next day it falls on, disabled, and RTC_ALM_READ
 * reads the date and time; RTC_AIE_ON and RTC_AIE_OFF enable and disable
 * the alarm. An enabled alarm must lie within a day ahead, as on Linux
 * without a day alarm; one not after now comes at once. An alarm comes
 * once, which disables it and keeps its time. A read waits for an alarm and
 * gives an unsigned long, as Linux's: the alarms since the last read, which
 * a set does not clear, in the bits above the low eight, with RTC_AF and
 * RTC_IRQF. An alarm is a wake event of a suspend to idle (`suspend_wake`).
 * The clock's update and periodic interrupts are not given: RTC_UIE_ON is
 * -ENOTTY.
 */
#define RTC_AIE_ON    0x7001u
#define RTC_AIE_OFF   0x7002u
#define RTC_ALM_SET   0x40247007u
#define RTC_ALM_READ  0x80247008u
#define RTC_RD_TIME   0x80247009u
#define RTC_SET_TIME  0x4024700Au
#define RTC_WKALM_SET 0x4028700Fu
#define RTC_WKALM_RD  0x80287010u
#define RTC_AF        0x20u
#define RTC_IRQF      0x80u

/* The alarm's state, as Linux's aie_timer keeps it: the date and time it is
 * for, which a set changes and nothing else, so that RTC_WKALM_RD and
 * RTC_ALM_READ give it back after it has come; whether it is enabled, set
 * and not yet come; and the interrupts since the last read. Until the
 * first use takes the clock's own alarm (`rtc_wake_ready`), the time is
 * none. */
static wait_queue_t rtc_wq;
static volatile uint32_t rtc_alarms;
static rtc_time_t rtc_wake;
static volatile int rtc_wake_on;
static int rtc_wake_ready;
static int rtc_irq_ready; /* the clock's interrupt has its handler */
/* Held over each set, enable, disable and reading of the alarm, whole, as
 * Linux's rtc->ops_lock: two sets at once would leave the time of one enabled
 * for the other. Protects `rtc_wake` and the two words after it, and is taken
 * before `rtc_alarm_lock`; a read(2) and a poll need none of it. */
static struct mutex rtc_ops_lock = MUTEX_INIT_NAMED("rtc_ops_lock");
/* Protects `rtc_alarms` and `rtc_wake_on` against the alarm interrupt, which
 * may come on another processor. */
static struct spinlock rtc_alarm_lock = SPINLOCK_INIT_NAMED("rtc_alarm_lock");

/* How `rtc_alarm_came` judges an alarm: due by the clock, whatever its state;
 * due by the clock and still enabled; or raised by the clock's interrupt,
 * whose status C must show the alarm's flag. */
#define RTC_CAME_DUE    0
#define RTC_CAME_ARMED  1
#define RTC_CAME_RAISED 2

/** Count an alarm that has come, which ends it, wake its readers and end
 * a suspend to idle. The alarm is one-shot, as Linux's aie_timer, whose
 * expiry disables it and keeps its time (drivers/rtc/interface.c:951-955),
 * and the clock's driver turns the interrupt off at the first alarm
 * (rtc-cmos.c:731-733). With RTC_CAME_ARMED or RTC_CAME_RAISED, only an
 * alarm still enabled comes, as Linux's rtc_timer_do_work expires only a
 * timer still queued (interface.c:947-955), so that the interrupt and a
 * second reading of the clock that both find it due count it once. The
 * interrupt reads status C inside `rtc_alarm_lock`, so that no set or
 * disable on another processor comes between that read and the test of the
 * alarm's state: a flag left by an alarm that a set has since replaced is
 * cleared by the set's own read of status C, or read here before the set
 * begins, and never counts as the new alarm. Any context. */
static void rtc_alarm_came(int how)
{
    uint32_t flags = spin_lock_irqsave(&rtc_alarm_lock);
    int came = how == RTC_CAME_RAISED ? rtc_alarm_ack() : 1;

    if (!came || (how != RTC_CAME_DUE && !rtc_wake_on)) {
        spin_unlock_irqrestore(&rtc_alarm_lock, flags);
        return;
    }
    rtc_alarm_interrupts(0);
    rtc_wake_on = 0;
    rtc_alarms++;
    spin_unlock_irqrestore(&rtc_alarm_lock, flags);
    wq_wake(&rtc_wq, WQ_DATA);
    suspend_wake();
}

/** The clock's alarm interrupt: an alarm that may have come. */
static void rtc_alarm_irq(isr_params_t *params)
{
    (void)params;
    rtc_alarm_came(RTC_CAME_RAISED);
}

/**
 * Take the clock's alarm as the alarm's time on the first use, as Linux
 * does when it registers the clock: the clock's time of day, a field the
 * clock does not hold taken from now, with today's date, or tomorrow's when
 * it is not after now (drivers/rtc/interface.c:292-340), and disabled, its
 * interrupt off (rtc-cmos.c:1066). 0, or -EIO when the clock cannot be
 * read. The caller holds `rtc_ops_lock`, here and in the functions below that
 * name the lock.
 */
static int32_t rtc_wake_setup(void)
{
    rtc_time_t now, t;

    if (rtc_wake_ready) {
        return 0;
    }
    if (rtc_read_clock(&now) != 0) {
        return -EIO;
    }
    t = now;
    rtc_alarm_read(&t);
    if (t.second < 0 || t.second > 59) {
        t.second = now.second;
    }
    if (t.minute < 0 || t.minute > 59) {
        t.minute = now.minute;
    }
    if (t.hour < 0 || t.hour > 23) {
        t.hour = now.hour;
    }
    if (rtc_seconds_of(&t) <= rtc_seconds_of(&now)) {
        rtc_time_of_seconds(rtc_seconds_of(&t) + 86400, &t);
    }
    rtc_alarm_interrupts(0);
    rtc_wake = t;
    rtc_wake_on = 0;
    rtc_wake_ready = 1;
    return 0;
}

/** Disable the alarm, its interrupt off, keeping its time, as Linux's
 * rtc_timer_remove of the last timer (drivers/rtc/interface.c:897-907).
 * `rtc_ops_lock` is held. */
static void rtc_wake_disable(void)
{
    uint32_t flags = spin_lock_irqsave(&rtc_alarm_lock);

    rtc_alarm_interrupts(0);
    rtc_wake_on = 0;
    spin_unlock_irqrestore(&rtc_alarm_lock, flags);
}

/**
 * Enable the alarm for its time, as Linux's rtc_timer_enqueue does: a time
 * not after now raises it at once (drivers/rtc/interface.c:428-429 and
 * 858-861), and one more than a day less a second ahead, which the CMOS
 * clock without a day alarm cannot hold, is -EINVAL and leaves it disabled
 * (rtc-cmos.c:413-423, interface.c:862-866). An alarm due within a second
 * reads the clock again once it is armed, as Linux's __rtc_set_alarm
 * (interface.c:459-466), since the clock may have reached it between the
 * first reading and the write, and then the CMOS alarm would match only a
 * day later; one that has become due comes. The alarms not yet read are
 * kept, as Linux clears them only at open and read (drivers/rtc/dev.c:34,
 * 158-159). The clock's interrupt is taken before the first alarm is armed.
 * 0, -EINVAL, or -EIO when the clock cannot be read, which leaves the alarm
 * disabled (interface.c:862-866). `rtc_ops_lock` is held.
 */
static int32_t rtc_wake_enable(void)
{
    rtc_time_t now;
    int64_t at = rtc_seconds_of(&rtc_wake), now_s;
    uint32_t flags;

    if (rtc_read_clock(&now) != 0) {
        return -EIO;
    }
    now_s = rtc_seconds_of(&now);
    if (at <= now_s) {
        rtc_alarm_came(RTC_CAME_DUE);
        return 0;
    }
    if (at - now_s > 86400 - 1) {
        rtc_wake_disable();
        return -EINVAL;
    }
    if (!rtc_irq_ready) {
        rtc_alarm_attach(rtc_alarm_irq);
        rtc_irq_ready = 1;
    }
    flags = spin_lock_irqsave(&rtc_alarm_lock);
    rtc_alarm_interrupts(0);
    rtc_alarm_write(&rtc_wake);
    rtc_wake_on = 1;
    rtc_alarm_interrupts(1);
    spin_unlock_irqrestore(&rtc_alarm_lock, flags);
    if (at - now_s <= 1) {
        if (rtc_read_clock(&now) != 0) {
            rtc_wake_disable();
            return -EIO;
        }
        if (rtc_seconds_of(&now) >= at) {
            rtc_alarm_came(RTC_CAME_ARMED);
        }
    }
    return 0;
}

/**
 * Set the alarm to `t`, a valid date and time, enabled or not, as Linux's
 * rtc_set_alarm: an enabled alarm is disabled first, the time is kept
 * whatever comes of enabling it, and then it is enabled when `enabled`
 * says (drivers/rtc/interface.c:494-508). 0, or the error of
 * `rtc_wake_enable`. Takes `rtc_ops_lock` for all of it.
 */
static int32_t rtc_wake_set(const rtc_time_t *t, int enabled)
{
    int32_t rc = 0;

    mutex_lock(&rtc_ops_lock);
    rtc_wake_disable();
    rtc_wake = *t;
    rtc_wake_ready = 1;
    if (enabled) {
        rc = rtc_wake_enable();
    }
    mutex_unlock(&rtc_ops_lock);
    return rc;
}

/** The alarm's date and time in `*t` and whether it is enabled in `*on`, both
 * of one moment, as Linux's rtc_read_alarm: 0, or -EIO when the clock cannot
 * be read. */
static int32_t rtc_wake_get(rtc_time_t *t, int *on)
{
    int32_t rc;

    mutex_lock(&rtc_ops_lock);
    rc = rtc_wake_setup();
    *t = rtc_wake;
    *on = rtc_wake_on;
    mutex_unlock(&rtc_ops_lock);
    return rc;
}

/** Enable the alarm for its time when `on` is set and it is not enabled yet,
 * or disable it, as Linux's rtc_alarm_irq_enable
 * (drivers/rtc/interface.c:541-568). 0, -EIO when the clock cannot be read, or
 * the error of `rtc_wake_enable`. */
static int32_t rtc_wake_switch(int on)
{
    int32_t rc;

    mutex_lock(&rtc_ops_lock);
    rc = rtc_wake_setup();
    if (rc == 0 && !on) {
        rtc_wake_disable();
    } else if (rc == 0 && !rtc_wake_on) {
        rc = rtc_wake_enable();
    }
    mutex_unlock(&rtc_ops_lock);
    return rc;
}

/** The wait condition of a read: an alarm has come since the last read. */
static int rtc_alarm_pending(void *arg)
{
    (void)arg;
    return rtc_alarms != 0;
}

/**
 * read(2) of /dev/rtc0: wait for the alarm and give the alarms since the
 * last read above the low eight bits, with RTC_AF and RTC_IRQF, as Linux's
 * `rtc_dev_read` gives them: four bytes to a read of exactly four, and an
 * unsigned long, eight bytes on x86-64, to one of that size or more. Of two
 * readers one takes the alarms and the other waits on, since each takes and
 * clears the count in one hold of `rtc_alarm_lock`.
 * Returns the bytes given, -EINVAL for another size, -EAGAIN, -EINTR or
 * -EFAULT.
 */
static int32_t dev_rtc_read(fd_entry_t *e, char __user *buf, uint32_t count)
{
    unsigned long data;
    uint32_t word, came, flags;

    if (count != sizeof(word) && count < sizeof(data)) {
        return -EINVAL;
    }
    for (;;) {
        flags = spin_lock_irqsave(&rtc_alarm_lock);
        came = rtc_alarms;
        rtc_alarms = 0;
        spin_unlock_irqrestore(&rtc_alarm_lock, flags);
        if (came != 0) {
            break;
        }
        if (e->ofd->status_flags & OFD_NONBLOCK) {
            return -EAGAIN;
        }
        if (wq_wait_event(&rtc_wq, rtc_alarm_pending, NULL) < 0) {
            return -EINTR;
        }
    }
    data = (unsigned long)came << 8 | RTC_AF | RTC_IRQF;
    if (count == sizeof(word)) {
        word = (uint32_t)data;
        return copy_to_user(buf, &word, sizeof(word)) != 0 ? -EFAULT : (int32_t)sizeof(word);
    }
    return copy_to_user(buf, &data, sizeof(data)) != 0 ? -EFAULT : (int32_t)sizeof(data);
}

/** poll of /dev/rtc0: POLLIN among `events` while an alarm has come since
 * the last read, and the alarm's wait queue. */
static short dev_rtc_poll(fd_entry_t *e, short events, struct wait_queue **wq)
{
    (void)e;
    *wq = &rtc_wq;
    return (short)(events & (rtc_alarms ? POLLIN : 0));
}

int64_t devfs_rtc_wakealarm(void)
{
    int64_t at;

    mutex_lock(&rtc_ops_lock);
    at = rtc_wake_on ? rtc_seconds_of(&rtc_wake) : -1;
    mutex_unlock(&rtc_ops_lock);
    return at;
}

int32_t devfs_rtc_set_wakealarm(int64_t at)
{
    rtc_time_t now, t;

    if (at < 0) {
        /* Linux's wakealarm_store disables the alarm with a time five
         * minutes ahead (drivers/rtc/sysfs.c:203-209). */
        if (rtc_read_clock(&now) != 0) {
            return -EIO;
        }
        rtc_time_of_seconds(rtc_seconds_of(&now) + 300, &t);
        return rtc_wake_set(&t, 0);
    }
    if (rtc_time_of_seconds(at, &t) != 0) {
        return -EINVAL; /* a year rtc_valid_tm refuses (drivers/rtc/lib.c:163-164) */
    }
    return rtc_wake_set(&t, 1);
}

/** Whether the Linux `struct rtc_time` `tm` is a valid date and time from
 * 1970, as Linux's rtc_valid_tm decides (drivers/rtc/lib.c:161-172), which
 * every alarm set passes before it changes anything. */
static int rtc_tm_valid(const int32_t *tm)
{
    if (tm[5] < 70 || tm[5] > 0x7fffffffL - 1900 || (uint32_t)tm[4] >= 12 || tm[3] < 1 ||
        tm[3] > rtc_days_in_month(tm[5] + 1900, tm[4] + 1) || (uint32_t)tm[2] >= 24 ||
        (uint32_t)tm[1] >= 60 || (uint32_t)tm[0] >= 60) {
        return 0;
    }
    return 1;
}

/** The Linux `struct rtc_time` `tm`, a valid one (`rtc_tm_valid`), as a
 * time of the clock's calendar. */
static void rtc_from_tm(const int32_t *tm, rtc_time_t *t)
{
    t->second = tm[0];
    t->minute = tm[1];
    t->hour = tm[2];
    t->day = tm[3];
    t->month = tm[4] + 1;
    t->year = tm[5] + 1900;
}

/** The clock's time `t` as a Linux `struct rtc_time` into `tm`. */
static void rtc_to_tm(const rtc_time_t *t, int32_t *tm)
{
    tm[0] = t->second;
    tm[1] = t->minute;
    tm[2] = t->hour;
    tm[3] = t->day;
    tm[4] = t->month - 1;
    tm[5] = t->year - 1900;
    rtc_week_and_year_day(t, &tm[6], &tm[7]);
    tm[8] = 0;
}

/** RTC_WKALM_SET and RTC_WKALM_RD's `struct rtc_wkalrm` at `arg`: whether
 * the alarm is enabled, `pending`, which a read gives as 0, and its date and
 * time, which a read gives back after the alarm has come, as Linux's
 * rtc_read_alarm (drivers/rtc/interface.c:398-401). A set is
 * -EACCES for a caller that is not privileged and -EINVAL for a date and
 * time `rtc_tm_valid` refuses, which leaves the alarm as it was. 0,
 * -EFAULT, -EIO when the clock cannot be read, or the error of
 * `rtc_wake_set`. */
static int32_t dev_rtc_wkalarm(uint32_t request, uintptr_t arg)
{
    uint8_t w[40];
    rtc_time_t t;
    int32_t tm[9], rc;
    int on;

    if (request == RTC_WKALM_RD) {
        rc = rtc_wake_get(&t, &on);
        if (rc != 0) {
            return rc;
        }
        k_memset(w, 0, sizeof(w));
        w[0] = (uint8_t)(on != 0);
        rtc_to_tm(&t, tm);
        k_memcpy(w + 4, tm, sizeof(tm));
        return copy_to_user((void __user *)arg, w, sizeof(w)) != 0 ? -EFAULT : 0;
    }
    if (!proc_privileged(current_proc)) {
        return -EACCES;
    }
    if (copy_from_user(w, (const void __user *)arg, sizeof(w)) != 0) {
        return -EFAULT;
    }
    k_memcpy(tm, w + 4, sizeof(tm));
    if (!rtc_tm_valid(tm)) {
        return -EINVAL;
    }
    rtc_from_tm(tm, &t);
    return rtc_wake_set(&t, w[0] != 0);
}

/** write of /dev/rtc0: -EINVAL, as Linux's has no write. */
static int32_t dev_rtc_write(fd_entry_t *e, const char __user *buf, uint32_t count)
{
    (void)e;
    (void)buf;
    (void)count;
    return -EINVAL;
}

/**
 * RTC_ALM_READ, RTC_ALM_SET, RTC_AIE_ON and RTC_AIE_OFF, as Linux's
 * rtc_dev_ioctl: a read gives the alarm's date and time; a set takes a time
 * of day for today, or tomorrow when it is before now, and leaves the alarm
 * disabled (drivers/rtc/dev.c:268-318); RTC_AIE_ON enables the alarm, which
 * comes at once when its time is not after now (dev.c:347-349,
 * interface.c:557-559), and RTC_AIE_OFF disables it. The last three are a
 * privileged caller's. 0, -EIO when the clock cannot be read, -EACCES,
 * -EFAULT, -EINVAL for a time of day out of range, or the error of
 * `rtc_wake_enable`.
 */
static int32_t dev_rtc_alarm(uint32_t request, uintptr_t arg)
{
    int32_t tm[9], rc;
    rtc_time_t now, t;
    int on;

    if (request == RTC_ALM_READ) {
        rc = rtc_wake_get(&t, &on);
        if (rc != 0) {
            return rc;
        }
        rtc_to_tm(&t, tm);
        return copy_to_user((void __user *)arg, tm, sizeof(tm)) != 0 ? -EFAULT : 0;
    }
    if (!proc_privileged(current_proc)) {
        return -EACCES;
    }
    if (request == RTC_AIE_ON || request == RTC_AIE_OFF) {
        return rtc_wake_switch(request == RTC_AIE_ON);
    }
    if (copy_from_user(tm, (const void __user *)arg, sizeof(tm)) != 0) {
        return -EFAULT;
    }
    if (rtc_read_clock(&now) != 0) {
        return -EIO;
    }
    tm[3] = now.day;
    tm[4] = now.month - 1;
    tm[5] = now.year - 1900;
    if (!rtc_tm_valid(tm)) {
        return -EINVAL;
    }
    rtc_from_tm(tm, &t);
    if (rtc_seconds_of(&t) < rtc_seconds_of(&now)) {
        rtc_time_of_seconds(rtc_seconds_of(&now) + 86400, &now);
        t.day = now.day;
        t.month = now.month;
        t.year = now.year;
    }
    return rtc_wake_set(&t, 0);
}

/** The ioctls of /dev/rtc0 named before its request numbers; -ENOTTY for
 * another. RTC_RD_TIME is -EIO when the clock cannot be read, and
 * RTC_SET_TIME -EACCES for a caller without CAP_SYS_TIME and -EINVAL for a
 * month out of range, a year outside 2000 to 2099 or a time the clock
 * refuses. */
static int32_t dev_rtc_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    int32_t tm[9];
    rtc_time_t t;

    (void)e;
    if (request == RTC_RD_TIME) {
        if (rtc_read_clock(&t) != 0) {
            return -EIO;
        }
        rtc_to_tm(&t, tm);
        return copy_to_user((void __user *)arg, tm, sizeof(tm)) != 0 ? -EFAULT : 0;
    }
    if (request == RTC_WKALM_SET || request == RTC_WKALM_RD) {
        return dev_rtc_wkalarm(request, arg);
    }
    if (request == RTC_ALM_READ || request == RTC_ALM_SET || request == RTC_AIE_ON ||
        request == RTC_AIE_OFF) {
        return dev_rtc_alarm(request, arg);
    }
    if (request == RTC_SET_TIME) {
        if (!proc_capable(current_proc, CAP_SYS_TIME)) {
            return -EACCES;
        }
        if (copy_from_user(tm, (const void __user *)arg, sizeof(tm)) != 0) {
            return -EFAULT;
        }
        if (tm[4] < 0 || tm[4] > 11 || tm[5] < 100 || tm[5] > 199) {
            return -EINVAL;
        }
        t.second = tm[0];
        t.minute = tm[1];
        t.hour = tm[2];
        t.day = tm[3];
        t.month = tm[4] + 1;
        t.year = tm[5] + 1900;
        return rtc_write_clock(&t) != 0 ? -EINVAL : 0;
    }
    return -ENOTTY;
}

static const struct file_ops rtc_ops = {dev_rtc_read, dev_rtc_write, dev_rtc_poll, dev_rtc_ioctl,
                                        NULL,         NULL,          NULL,         FILE_OPS_ASYNC};

/* The event devices' operations are evdev.c's, under its locks alone, the
 * mixer's mixer.c's and the audio device's dsp.c's. */
static const struct file_ops evdev_ops = {evdev_read,  evdev_write, evdev_poll, evdev_ioctl,
                                          evdev_close, NULL,        NULL,       FILE_OPS_ASYNC};
/* /dev/wsim: the medium of a software radio (wsim(4)). */
static const struct file_ops wsim_ops = {wsim_read,  wsim_write, wsim_poll, wsim_ioctl,
                                         wsim_close, NULL,       NULL,      0};
static const struct file_ops mixer_ops = {NULL, NULL, dev_poll, mixer_ioctl, NULL, NULL, NULL, 0};
/* A poll for input starts the capture, which may sleep. */
static const struct file_ops dsp_ops = {dspdev_read,  dspdev_write, dspdev_poll, dspdev_ioctl,
                                        dspdev_close, NULL,         NULL,        0};
/* /dev/rfkill's are rfkill.c's. */
static const struct file_ops rfkill_ops = {rfkill_read,  rfkill_write, rfkill_poll, rfkill_ioctl,
                                           rfkill_close, NULL,         NULL,        0};

static const struct file_ops grubcore_ops = {
    dev_grubcore_read, dev_grubcore_write, dev_poll, dev_ioctl, raw_close, NULL, NULL, 0};
static const struct file_ops bootpart_ops = {
    dev_bootpart_read, dev_bootpart_write, dev_poll, dev_ioctl, raw_close, NULL, NULL, 0};
/* /dev/kmsg's are kmsg.c's. */
static const struct file_ops kmsg_ops = {kmsg_read,  kmsg_write, kmsg_poll,   kmsg_ioctl,
                                         kmsg_close, NULL,       kmsg_llseek, 0};
static const struct file_ops bootlog_ops = {
    dev_bootlog_read, dev_sink_write, dev_poll, dev_notty_ioctl, NULL, NULL, NULL, 0};
static const struct file_ops diskwin_ops = {dev_disk_read, dev_disk_write, dev_poll, dev_ioctl,
                                            raw_close,     NULL,           NULL,     0};

/** Whether `dev` is a raw window a write may reach, for the writer
 * reservation: the whole disks and the two boot windows in every build, the
 * partitions in the recovery build. */
static int raw_write_window(const struct devfs_entry *dev)
{
    const struct disk_node *node = disk_node_of(dev);

    if (node) {
        return node->part == 0 ? 1 : recovery_publishes_disk();
    }
    return dev->ops == &bootpart_ops || dev->ops == &grubcore_ops;
}

/** The raw window of `dev`, a disk's or one of the two boot windows, or
 * NULL. */
static struct disk_window *raw_window_of(const struct devfs_entry *dev)
{
    const struct disk_node *node = disk_node_of(dev);

    if (node) {
        return disk_node_window(node);
    }
    if (dev->ops == &bootpart_ops) {
        return &bootpart;
    }
    if (dev->ops == &grubcore_ops) {
        return &grubcore;
    }
    return 0;
}

/** The disk the raw window `dev` is on, for its writer reservation, or NULL
 * for a device that is no window. A boot window keeps its device when it is
 * withdrawn, so that a close finds the disk its open found. Under
 * `disks_lock`. */
static struct disk *window_disk(const struct devfs_entry *dev)
{
    const struct disk_node *node = disk_node_of(dev);
    struct disk_window *w;

    if (node) {
        return node->disk;
    }
    w = raw_window_of(dev);
    return w ? disk_of(w->part.backing) : 0;
}

/*
 * The table of devices. The memory devices have Linux's numbers (major 1),
 * the terminals theirs (major 5), the loop devices theirs (major 7) and
 * loop-control, the radio switches and the sound devices theirs (majors 10
 * and 14), so stat reports a faithful rdev and kueventd puts each in its
 * class (sysfs_dev.h); the rest are in the block Linux leaves for local
 * use, majors 240 and 254. A device with nothing to release has a
 * NULL close, and a descriptor's `dev` points at its entry, which fstat
 * reads. `mode` is the nine permission bits stat reports and open enforces,
 * the owner of every device being root:root: /dev/null, /dev/zero,
 * /dev/full, the random devices and the terminals are 0666, as on Linux, and
 * every other device is root's, with group access to /dev/mem and the loop
 * devices. /dev/mixer and /dev/dsp are 0666 so that the console's user sets
 * the volume and plays sound, as a desktop's ACL gives them on Linux, the
 * event devices of /dev/input are root's, and /dev/rfkill, at Linux's 10:242,
 * is 0644, as udev makes it, so that anyone reads the radio switches and
 * root changes them. `bootpart` and `grubcore` are
 * present only while published, the mixer while an audio driver offers its
 * volume, dsp while it offers streams, and an event device while its input
 * device is registered, as the disk nodes after the table are, which is why
 * the listing goes through `devfs_dirent` and skips an absent device instead
 * of stopping at it: a machine that has a later one and not an earlier one
 * would otherwise have a device it could open and could not list.
 *
 * An entry with NULL operations is a terminal, which `devfs_open` opens
 * itself: console and tty give an FD_TYPE_CONSOLE descriptor, tty a pty's
 * when the caller's session is on one, and ptmx a new pty pair. A virtio
 * console's nodes, /dev/hvcN and /dev/vportNpM, are registered by its
 * driver (virtio/Readme.md).
 */
static const struct devfs_entry dev_table[] = {{"mem", 1, 1, 0, 0640, &mem_ops},
                                               {"null", 1, 3, 1, 0666, &null_ops},
                                               {"zero", 1, 5, 1, 0666, &zero_ops},
                                               {"full", 1, 7, 1, 0666, &full_ops},
                                               {"random", 1, 8, 0, 0666, &rand_ops},
                                               {"urandom", 1, 9, 0, 0666, &rand_ops},
                                               {"kmsg", 1, 11, 0, 0644, &kmsg_ops},
                                               {"console", 5, 1, 0, 0666, NULL},
                                               {"tty", 5, 0, 0, 0666, NULL},
                                               {"ptmx", 5, 2, 0, 0666, NULL},
                                               {"bootpart", 240, 0, 0, 0600, &bootpart_ops},
                                               {"bootlog", 240, 2, 0, 0400, &bootlog_ops},
                                               {"grubcore", 240, 3, 0, 0600, &grubcore_ops},
                                               {"loop0", 7, 0, 0, 0660, &loop_ops},
                                               {"loop1", 7, 1, 0, 0660, &loop_ops},
                                               {"loop2", 7, 2, 0, 0660, &loop_ops},
                                               {"loop3", 7, 3, 0, 0660, &loop_ops},
                                               {"loop-control", 10, 237, 0, 0600, &loopctl_ops},
                                               {"framefail", 240, 37, 0, 0600, &framefail_ops},
                                               {"screenlog", 240, 38, 0, 0600, &screenlog_ops},
                                               {"wsim", 240, 39, 0, 0600, &wsim_ops},
                                               {"rtc0", 254, 0, 0, 0600, &rtc_ops},
                                               {"mixer", 14, 0, 0, 0666, &mixer_ops},
                                               {"dsp", 14, 3, 0, 0666, &dsp_ops},
                                               {"rfkill", 10, 242, 0, 0644, &rfkill_ops},
                                               {"input/event0", 13, 64, 0, 0600, &evdev_ops},
                                               {"input/event1", 13, 65, 0, 0600, &evdev_ops},
                                               {"input/event2", 13, 66, 0, 0600, &evdev_ops},
                                               {"input/event3", 13, 67, 0, 0600, &evdev_ops},
                                               {"input/event4", 13, 68, 0, 0600, &evdev_ops},
                                               {"input/event5", 13, 69, 0, 0600, &evdev_ops},
                                               {"input/event6", 13, 70, 0, 0600, &evdev_ops},
                                               {"input/event7", 13, 71, 0, 0600, &evdev_ops},
                                               {"input/event8", 13, 72, 0, 0600, &evdev_ops},
                                               {"input/event9", 13, 73, 0, 0600, &evdev_ops},
                                               {"input/event10", 13, 74, 0, 0600, &evdev_ops},
                                               {"input/event11", 13, 75, 0, 0600, &evdev_ops},
                                               {"input/event12", 13, 76, 0, 0600, &evdev_ops},
                                               {"input/event13", 13, 77, 0, 0600, &evdev_ops},
                                               {"input/event14", 13, 78, 0, 0600, &evdev_ops},
                                               {"input/event15", 13, 79, 0, 0600, &evdev_ops},
                                               {"input/event16", 13, 80, 0, 0600, &evdev_ops},
                                               {"input/event17", 13, 81, 0, 0600, &evdev_ops},
                                               {"input/event18", 13, 82, 0, 0600, &evdev_ops},
                                               {"input/event19", 13, 83, 0, 0600, &evdev_ops},
                                               {"input/event20", 13, 84, 0, 0600, &evdev_ops},
                                               {"input/event21", 13, 85, 0, 0600, &evdev_ops},
                                               {"input/event22", 13, 86, 0, 0600, &evdev_ops},
                                               {"input/event23", 13, 87, 0, 0600, &evdev_ops},
                                               {"input/event24", 13, 88, 0, 0600, &evdev_ops},
                                               {"input/event25", 13, 89, 0, 0600, &evdev_ops},
                                               {"input/event26", 13, 90, 0, 0600, &evdev_ops},
                                               {"input/event27", 13, 91, 0, 0600, &evdev_ops},
                                               {"input/event28", 13, 92, 0, 0600, &evdev_ops},
                                               {"input/event29", 13, 93, 0, 0600, &evdev_ops},
                                               {"input/event30", 13, 94, 0, 0600, &evdev_ops},
                                               {"input/event31", 13, 95, 0, 0600, &evdev_ops}};

#define DEVFS_NDEV ((int)(sizeof(dev_table) / sizeof(dev_table[0])))

/** The registry's slot `dev` is, or NULL for an entry of the table or a
 * disk node. Every entry is one of the three, and a slot's operations are
 * its driver's, so its address says. */
static const struct reg_slot *reg_slot_of(const struct devfs_entry *dev)
{
    uintptr_t off = (uintptr_t)dev - (uintptr_t)dev_table;

    return off < sizeof(dev_table) || disk_node_of(dev) ? 0 : (const struct reg_slot *)dev;
}

/** The loop device an entry names, or -1 for an entry that is not one. */
static int devfs_loop_index(const struct devfs_entry *dev)
{
    if (dev->ops != &loop_ops) {
        return -1;
    }
    return (int)dev->minor;
}

/** Whether `dev`, an entry of the table or a slot of the registry, is
 * present now: a slot while its node is registered; bootpart and grubcore
 * only while published; the mixer, dsp and an event device only while
 * `mixer_present`, `dspdev_present` and `evdev_present` say; and every
 * other entry always. */
static int devfs_entry_present(const struct devfs_entry *dev)
{
    if (reg_slot_of(dev)) {
        return reg_slot_of(dev)->node != 0;
    }
    if (dev->ops == &evdev_ops) {
        return evdev_present(dev->minor - EVDEV_MINOR_BASE);
    }
    if (dev->ops == &mixer_ops) {
        return mixer_present();
    }
    if (dev->ops == &dsp_ops) {
        return dspdev_present();
    }
    if (dev->ops == &bootpart_ops) {
        return bootpart.present;
    }
    if (dev->ops == &grubcore_ops) {
        return grubcore.present;
    }
    return 1;
}

/**
 * The type bits `stat` reports for an entry.
 *
 * The disk nodes and the loop devices are block devices and everything
 * else here is a character device. The difference matters: `blkid`, `findfs`
 * and `mount LABEL=` walk `/dev` and look at nothing that is not a block
 * device, so a volume reported as a character device cannot be found by
 * its label.
 */
static uint32_t devfs_type_bits(const struct devfs_entry *dev)
{
    return dev->ops == &diskwin_ops || dev->ops == &loop_ops ? 0060000u
                                                             : 0020000u; /* S_IFBLK, S_IFCHR */
}

/* Stable inode namespace for /dev: the directory itself, then one per
 * entry of the table and disk node, then the registry's slots apart from
 * them (devfs.h). */
#define DEVFS_INO_DIR   2u
#define DEVFS_INO_BASE  16u
#define DEVFS_INO(idx)  (DEVFS_INO_BASE + (uint32_t)(idx))
/* The most slots the registry makes: their inodes end below devtree's. */
#define DEVFS_SLOTS_MAX ((int)(DEVTREE_INO_BASE - DEVFS_INO_SLOT_BASE))

/* The table's and the disk nodes' inodes end below /dev/cpu's, 0xF00. */
typedef char devfs_ino_fixed_fits[DEVFS_INO(DEVFS_NDEV + DISK_NODES_CAP) <= 0xF00u ? 1 : -1];

/** Whether the strings `a` and `b` are equal. */
static int name_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** Whether disk node `j` exists right now: its window is published. Under
 * `disks_lock`. */
static int disk_node_present(int j)
{
    return j >= 0 && j < disk_node_count && disk_nodes[j].disk->present &&
           disk_node_window(&disk_nodes[j])->present;
}

/** The entry of the table named `name`, whether or not its device is present,
 * or NULL. */
static const struct devfs_entry *table_find(const char *name)
{
    int i;

    for (i = 0; i < DEVFS_NDEV; i++) {
        if (name_eq(dev_table[i].name, name)) {
            return &dev_table[i];
        }
    }
    return NULL;
}

/** The entry of the table that is loop device `j`, or NULL for none. */
static const struct devfs_entry *loop_entry(int j)
{
    int k;

    for (k = 0; j >= 0 && k < DEVFS_NDEV; k++) {
        if (devfs_loop_index(&dev_table[k]) == j) {
            return &dev_table[k];
        }
    }
    return NULL;
}

/** Whether `name` is the `len` bytes at `text`. */
static int name_is(const char *name, const char *text, int len)
{
    int k;

    for (k = 0; k < len && name[k] == text[k]; k++) {
    }
    return k == len && name[k] == '\0';
}

/** Whether disk node `i` has a row now and is one of those `of` asks for, as
 * `devfs_disk_find` says. A whole disk has a row while the disk is there,
 * whether or not its window is published. Under `disks_lock`. */
static int disk_node_among(int i, int of)
{
    const struct disk_node *node = &disk_nodes[i];

    if (node->part == 0 ? !node->disk->present : !disk_node_present(i)) {
        return 0;
    }
    if (of < 0) {
        return of == DEVFS_DISKS_ALL || node->part == 0;
    }
    return node->part != 0 && devfs_disk_whole(i) == of;
}

/** Loop device `j`'s row, with the window and the requests of a disk that does
 * not rotate, since its flags have no BLOCK_ROTATES: 1, or 0 with nothing
 * attached to it. */
static int loop_disk_row(int j, struct devfs_disk_row *row)
{
    const struct devfs_entry *dev = loop_entry(j);

    if (!dev || !loop_counts(j, &row->sectors, &row->stats)) {
        return 0;
    }
    k_strncpy(row->name, dev->name, sizeof(row->name) - 1);
    row->major = dev->major;
    row->minor = dev->minor;
    row->whole = DISK_NODES_CAP + j;
    row->request_sectors = BLOCK_AHEAD_SECTORS;
    row->ahead_sectors = BLOCK_AHEAD_SECTORS;
    return 1;
}

/** Add to `sum` the transfers `more` counts. */
static void stats_add(struct block_stats *sum, const struct block_stats *more)
{
    sum->reads += more->reads;
    sum->read_sectors += more->read_sectors;
    sum->read_ms += more->read_ms;
    sum->writes += more->writes;
    sum->write_sectors += more->write_sectors;
    sum->write_ms += more->write_ms;
    sum->in_flight += more->in_flight;
    sum->busy_ms += more->busy_ms;
}

/** The most bytes one discard gives disk `d`'s device, as `block_discard`
 * splits a range: 0 when the device takes none, as a polled one does not. */
static uint64_t disk_discard_bytes(struct disk *d)
{
    block_device_t *s = d->backing ? block_submitter(d->backing) : 0;

    if (!s || !s->submit || (s->flags & BLOCK_FAULT_SAFE)) {
        return 0;
    }
    return (uint64_t)s->max_discard * BLOCK_SECTOR_SIZE;
}

/** The row of disk node `i`, which has one now, into `row`. Under
 * `disks_lock`. */
static void disk_node_row(int i, struct devfs_disk_row *row)
{
    const struct disk_node *node = &disk_nodes[i];
    const struct disk *d = node->disk;
    const struct disk_window *view = node->part != 0 ? disk_node_window(node) : NULL;
    const struct block_device *dev = view ? &view->part.device : d->dev;
    const char *p;

    k_memcpy(row->name, node->name, sizeof(row->name));
    row->major = node->entry.major;
    row->minor = node->entry.minor;
    row->whole = devfs_disk_whole(i);
    for (p = node->name; view && *p; p++) {
        row->partno = *p >= '0' && *p <= '9' ? row->partno * 10 + (*p - '0') : 0;
    }
    row->start = view ? view->part.start_lba : 0;
    row->sectors = block_sectors(dev);
    row->removable = d->removable;
    k_memcpy(row->model, d->model, sizeof(row->model));
    k_memcpy(row->serial, d->serial, sizeof(row->serial));
    row->discard_bytes = disk_discard_bytes(node->disk);
    if (d->backing) {
        row->request_sectors = block_max_sectors(d->backing);
        row->ahead_sectors = block_ahead_sectors(d->backing);
        row->rotates = (block_flags(d->backing) & BLOCK_ROTATES) != 0;
    }
    row->stats = dev->stats;
    if (node->alias) {
        stats_add(&row->stats, &node->alias->stats);
    }
}

int devfs_disk_row(int i, struct devfs_disk_row *row)
{
    uint32_t flags;
    int there;

    if (i < 0 || i >= DISK_NODES_CAP + LOOP_DEVICES) {
        return -1;
    }
    k_memset(row, 0, sizeof(*row));
    if (i >= DISK_NODES_CAP) {
        return loop_disk_row(i - DISK_NODES_CAP, row);
    }
    flags = disks_lock();
    there = i < disk_node_count && disk_node_among(i, DEVFS_DISKS_ALL);
    if (there) {
        disk_node_row(i, row);
    }
    disks_unlock(flags);
    return there;
}

int devfs_disk_nth(int of, int n, struct devfs_disk_row *row)
{
    uint32_t flags;
    int i, found = -1;

    k_memset(row, 0, sizeof(*row));
    flags = disks_lock();
    for (i = 0; found < 0 && i < disk_node_count; i++) {
        if (disk_node_among(i, of) && n-- == 0) {
            disk_node_row(i, row);
            found = i;
        }
    }
    disks_unlock(flags);
    for (i = 0; found < 0 && of < 0 && i < LOOP_DEVICES; i++) {
        if (loop_attached_at(i) && n-- == 0 && loop_disk_row(i, row)) {
            found = DISK_NODES_CAP + i;
        }
    }
    return found;
}

int devfs_disk_find(const char *name, int len, int of)
{
    const struct devfs_entry *dev;
    uint32_t flags = disks_lock();
    int i, found = -1;

    for (i = 0; found < 0 && i < disk_node_count; i++) {
        if (name_is(disk_nodes[i].name, name, len) && disk_node_among(i, of)) {
            found = i;
        }
    }
    disks_unlock(flags);
    for (i = 0; found < 0 && of < 0 && i < LOOP_DEVICES; i++) {
        dev = loop_attached_at(i) ? loop_entry(i) : NULL;
        if (dev && name_is(dev->name, name, len)) {
            found = DISK_NODES_CAP + i;
        }
    }
    return found;
}

int devfs_disk_numbered(uint32_t major, uint32_t minor)
{
    const struct devfs_entry *dev;
    uint32_t flags = disks_lock();
    int i, found = -1;

    for (i = 0; found < 0 && i < disk_node_count; i++) {
        dev = &disk_nodes[i].entry;
        if (dev->major == major && dev->minor == minor && disk_node_among(i, DEVFS_DISKS_ALL)) {
            found = i;
        }
    }
    disks_unlock(flags);
    for (i = 0; found < 0 && i < LOOP_DEVICES; i++) {
        dev = loop_attached_at(i) ? loop_entry(i) : NULL;
        if (dev && dev->major == major && dev->minor == minor) {
            found = DISK_NODES_CAP + i;
        }
    }
    return found;
}

int devfs_disk_whole(int i)
{
    if (i >= 0 && i < *(volatile int *)&disk_node_count) {
        return i - i % DISK_NODE_WINDOWS;
    }
    return devfs_disk_loop(i) >= 0 ? i : -1;
}

void devfs_disk_name(int i, char name[DEVFS_DISK_NAME_MAX])
{
    const struct devfs_entry *loop = loop_entry(devfs_disk_loop(i));
    uint32_t flags;

    k_memset(name, 0, DEVFS_DISK_NAME_MAX);
    if (loop) {
        k_strncpy(name, loop->name, DEVFS_DISK_NAME_MAX - 1);
        return;
    }
    flags = disks_lock();
    if (i >= 0 && i < disk_node_count) {
        k_memcpy(name, disk_nodes[i].name, DEVFS_DISK_NAME_MAX);
    }
    disks_unlock(flags);
}

int devfs_disk_loop(int i)
{
    int j = i - DISK_NODES_CAP;

    return j >= 0 && j < LOOP_DEVICES ? j : -1;
}

/** The numbers of the disk node `name` in /dev, present now, into `*major` and
 * `*minor`: 1; or 0, also for a name of another device. */
static int disk_name_numbers(const char *name, uint32_t *major, uint32_t *minor)
{
    uint32_t flags = disks_lock();
    int i, there = 0;

    for (i = 0; !there && i < disk_node_count; i++) {
        if (name_eq(disk_nodes[i].name, name) && disk_node_present(i)) {
            *major = disk_nodes[i].entry.major;
            *minor = disk_nodes[i].entry.minor;
            there = 1;
        }
    }
    disks_unlock(flags);
    return there;
}

/** `disk_name_numbers`, of a node a driver has registered. */
static int reg_name_numbers(const char *name, uint32_t *major, uint32_t *minor)
{
    uint32_t flags = spin_lock_irqsave(&reg_lock);
    const struct reg_slot *slot;

    for (slot = reg_head; slot; slot = slot->next) {
        if (slot->node && name_eq(slot->name, name)) {
            *major = slot->entry.major;
            *minor = slot->entry.minor;
            break;
        }
    }
    spin_unlock_irqrestore(&reg_lock, flags);
    return slot != NULL;
}

int devfs_numbers(const char *path, uint32_t *major, uint32_t *minor)
{
    const struct devfs_entry *dev;

    if (path[0] != '/' || path[1] != 'd' || path[2] != 'e' || path[3] != 'v' || path[4] != '/') {
        return 0;
    }
    dev = table_find(path + 5);
    if (!dev) {
        return disk_name_numbers(path + 5, major, minor) ||
               reg_name_numbers(path + 5, major, minor);
    }
    if (!devfs_entry_present(dev)) {
        return 0;
    }
    *major = dev->major;
    *minor = dev->minor;
    return 1;
}

void devfs_each_char(void (*fn)(const char *name, uint32_t major, uint32_t minor, void *arg),
                     void *arg)
{
    const struct reg_slot *slot;
    char name[DEVFS_NODE_NAME_MAX];
    uint32_t major, minor, flags;
    int i, there;

    for (i = 0; i < DEVFS_NDEV; i++) {
        if (devfs_type_bits(&dev_table[i]) == 0020000u && devfs_entry_present(&dev_table[i])) {
            fn(dev_table[i].name, dev_table[i].major, dev_table[i].minor, arg);
        }
    }
    for (slot = reg_head; slot; slot = slot->next) {
        flags = spin_lock_irqsave(&reg_lock);
        there = slot->node && !slot->alias;
        major = slot->entry.major;
        minor = slot->entry.minor;
        k_memcpy(name, slot->name, sizeof(name));
        spin_unlock_irqrestore(&reg_lock, flags);
        if (there) {
            fn(name, major, minor, arg);
        }
    }
}

void devfs_owner_forget(const char *name)
{
    const struct reg_slot *slot;
    uint32_t flags;
    int i, same;

    for (i = 0; i < DEVFS_NDEV; i++) {
        if (name_eq(dev_table[i].name, name)) {
            owned_drop(&dev_table[i]);
        }
    }
    for (i = 0; i < DISK_NODES_CAP; i++) {
        flags = disks_lock();
        same = i < disk_node_count && name_eq(disk_nodes[i].name, name);
        disks_unlock(flags);
        if (same) {
            owned_drop(&disk_nodes[i].entry);
        }
    }
    for (slot = reg_head; slot; slot = slot->next) {
        flags = spin_lock_irqsave(&reg_lock);
        same = name_eq(slot->name, name);
        spin_unlock_irqrestore(&reg_lock, flags);
        if (same) {
            owned_drop(&slot->entry);
        }
    }
}

void devfs_window_alias(const struct block_device *view, const struct block_device *alias)
{
    uint32_t flags = disks_lock();
    int i;

    for (i = 0; i < disk_node_count; i++) {
        if (disk_node_present(i) && &disk_node_window(&disk_nodes[i])->part.device == view) {
            disk_nodes[i].alias = alias;
        }
    }
    disks_unlock(flags);
}

/** The inode `stat` and the listing agree on: the table's entries first,
 * then the disk nodes in the order the disks were registered, and the
 * registry's slots from DEVFS_INO_SLOT_BASE, apart from /dev's other
 * inodes however many slots there are. */
static uint32_t entry_ino(const struct devfs_entry *dev)
{
    const struct disk_node *node = disk_node_of(dev);
    const struct reg_slot *slot = reg_slot_of(dev);

    if (node) {
        return DEVFS_INO(DEVFS_NDEV + (int)(node - disk_nodes));
    }
    if (slot) {
        return DEVFS_INO_SLOT_BASE + (uint32_t)slot->index;
    }
    return DEVFS_INO(dev - dev_table);
}

/* A device of /dev found by its name, with the lock held under which what its
 * entry says, and whether it is there, changes. */
struct dev_found {
    const struct devfs_entry *dev; /* NULL for none, with no lock held */
    enum { DEV_TABLE, DEV_DISK, DEV_REG } lock;
    uint32_t flags;        /* the interrupt state the lock saved */
    struct reg_slot *slot; /* the registry's, for DEV_REG */
};

/** Let go of the lock `f` holds. */
static void dev_found_end(struct dev_found *f)
{
    if (f->dev && f->lock == DEV_DISK) {
        disks_unlock(f->flags);
    } else if (f->dev && f->lock == DEV_REG) {
        spin_unlock_irqrestore(&reg_lock, f->flags);
    }
    f->dev = NULL;
}

/** Find the disk node named `name` whether or not it is there: 1 with
 * `disks_lock` held for `f`, whose `dev` is NULL for one that is not there; 0
 * for none, with no lock held. */
static int disk_named(const char *name, struct dev_found *f)
{
    int i;

    f->lock = DEV_DISK;
    f->flags = disks_lock();
    for (i = 0; i < disk_node_count && !name_eq(disk_nodes[i].name, name); i++) {
    }
    if (i < disk_node_count && disk_node_present(i)) {
        f->dev = &disk_nodes[i].entry;
        return 1;
    }
    disks_unlock(f->flags);
    return i < disk_node_count;
}

/**
 * Find the device named `name` that is present now, an entry of the table, a
 * disk node or a slot of the registry, into `f`: 1, with a lock held that keeps
 * what a disk node or a slot says, for `dev_found_end`; or 0 with none. The
 * caller does not sleep before that, and takes `owned_lock` alone.
 */
static int dev_find(const char *name, struct dev_found *f)
{
    const struct devfs_entry *dev = table_find(name);
    struct reg_slot *slot;

    f->dev = NULL;
    f->lock = DEV_TABLE;
    if (dev) {
        f->dev = devfs_entry_present(dev) ? dev : NULL;
        return f->dev != NULL;
    }
    if (disk_named(name, f)) {
        return f->dev != NULL;
    }
    f->lock = DEV_REG;
    f->flags = spin_lock_irqsave(&reg_lock);
    for (slot = reg_head; slot; slot = slot->next) {
        if (slot->node && name_eq(slot->name, name)) {
            f->dev = &slot->entry;
            f->slot = slot;
            return 1;
        }
    }
    spin_unlock_irqrestore(&reg_lock, f->flags);
    return 0;
}

/** The device number of `major` and `minor` as Linux's new_encode_dev
 * makes it, which stat gives and `open_device` reads: the minor's low
 * byte, the major's 12 bits above it and the rest of the minor above
 * those, so that a minor past 255 keeps its own number. */
static uint32_t devno(uint32_t major, uint32_t minor)
{
    return (minor & 0xFFu) | (major << 8) | ((minor & 0xFFF00u) << 12);
}

/** Whether `dev` has the number `rdev` and is a block device or not, as `block`
 * says. */
static int dev_numbered(const struct devfs_entry *dev, int block, uint32_t rdev)
{
    return devno(dev->major, dev->minor) == rdev &&
           (devfs_type_bits(dev) == 0060000u) == (block != 0);
}

/** `dev_find` by the number `rdev`, of a block device or not as `block` says,
 * among the devices that are no alias of another. */
static int dev_find_number(int block, uint32_t rdev, struct dev_found *f)
{
    struct reg_slot *slot;
    int i;

    for (i = 0; i < DEVFS_NDEV; i++) {
        if (dev_numbered(&dev_table[i], block, rdev) && devfs_entry_present(&dev_table[i])) {
            f->lock = DEV_TABLE;
            f->dev = &dev_table[i];
            return 1;
        }
    }
    f->lock = DEV_REG;
    f->flags = spin_lock_irqsave(&reg_lock);
    for (slot = reg_head; slot; slot = slot->next) {
        if (slot->node && !slot->alias && dev_numbered(&slot->entry, block, rdev)) {
            f->dev = &slot->entry;
            f->slot = slot;
            return 1;
        }
    }
    spin_unlock_irqrestore(&reg_lock, f->flags);
    f->lock = DEV_DISK;
    f->flags = disks_lock();
    for (i = 0; i < disk_node_count; i++) {
        if (disk_node_present(i) && dev_numbered(&disk_nodes[i].entry, block, rdev)) {
            f->dev = &disk_nodes[i].entry;
            return 1;
        }
    }
    disks_unlock(f->flags);
    f->dev = NULL;
    return 0;
}

/** The device the descriptor `e` is open on, into `f` as `dev_find` gives one,
 * whether or not it is still there: 1, or 0 for a descriptor of no device. A
 * slot whose node has gone may say what the next one does. */
static int dev_of_fd(const fd_entry_t *e, struct dev_found *f)
{
    f->dev = e && e->type == FD_TYPE_DEVICE ? e->dev : NULL;
    if (!f->dev) {
        return 0;
    }
    f->lock = reg_slot_of(f->dev) ? DEV_REG : DEV_TABLE;
    if (f->lock == DEV_REG) {
        f->flags = spin_lock_irqsave(&reg_lock);
    }
    return 1;
}

/** Append the decimal `v` at `*n` in `out`, which has `cap` bytes. */
static void put_decimal(char *out, int *n, int cap, int v)
{
    char digits[12];
    int k = 0;

    do {
        digits[k++] = (char)('0' + v % 10);
        v /= 10;
    } while (v > 0);
    while (k > 0 && *n < cap - 1) {
        out[(*n)++] = digits[--k];
    }
    out[*n] = '\0';
}

/** Name a node `diskN` or `diskNpM`, with the minor the pair has. */
static void disk_node_name(struct disk_node *node, int number, int m)
{
    int n = 0;

    node->name[n++] = 'd';
    node->name[n++] = 'i';
    node->name[n++] = 's';
    node->name[n++] = 'k';
    put_decimal(node->name, &n, (int)sizeof(node->name), number);
    if (m > 0) {
        node->name[n++] = 'p';
        put_decimal(node->name, &n, (int)sizeof(node->name), m);
    }
    if (number == 0 && m == 0) {
        node->entry.minor = 1;
    } else if (number == 0 && m <= 4) {
        node->entry.minor = (uint16_t)(3 + m);
    } else {
        node->entry.minor = (uint16_t)(DISK_MINOR_BASE + number * 16 + m);
    }
}

void devfs_disk_nodes(struct disk *d)
{
    uint32_t flags;
    int k;

    if (disk_node_count + DISK_NODE_WINDOWS > DISK_NODES_CAP) {
        klog(KLOG_WARN, "devfs", "disk%d: no nodes: the table is full", d->number);
        return;
    }
    vfs_seq_begin_as(WALK_TABLES);
    flags = disks_lock();
    for (k = 0; k < DISK_NODE_WINDOWS; k++) {
        struct disk_node *node = &disk_nodes[disk_node_count++];

        node->disk = d;
        node->part = k;
        disk_node_name(node, d->number, k);
        node->entry.name = node->name;
        node->entry.major = 240;
        node->entry.lseek_zero = 0;
        node->entry.mode = 0400;
        node->entry.ops = &diskwin_ops;
    }
    disks_unlock(flags);
    vfs_seq_end_as(WALK_TABLES);
}

void devfs_disk_part_nodes(struct disk *d)
{
    uint32_t flags;
    int j, k;

    vfs_seq_begin_as(WALK_TABLES);
    flags = disks_lock();
    for (j = 0; j < disk_node_count; j++) {
        struct disk_node *node = &disk_nodes[j];

        if (node->disk != d || node->part == 0) {
            continue;
        }
        k = node->part - 1;
        disk_node_name(node, d->number, k < d->table.count ? d->table.parts[k].number : node->part);
    }
    disks_unlock(flags);
    vfs_seq_end_as(WALK_TABLES);
}

/*
 * Claims: a mounted volume's sector range on the physical disk. Two ranges
 * are compared on the device `block_physical` reaches, never on the view
 * they were named through, because /dev/bootpart, /dev/disk0p1 and
 * /dev/disk0 can all describe one range, and under the lag device the
 * partition views and the whole-disk window are on different wrappers of
 * one disk. While a range is claimed a second overlapping mount answers
 * EBUSY, and so does a write-capable open of a raw window over it; while
 * such a descriptor is open, a claim on its range answers EBUSY. The table
 * and the single-writer rule below both decide who may write a range of
 * sectors. It is a part of the table of the disks (../block/disk.h): a window
 * is found and claimed in one hold of `disks_lock`, and so a scan, which
 * looks for a claim in the hold that takes the views out of use, never moves
 * a view between the two.
 */
struct claim {
    int used;
    block_device_t *backing;
    uint64_t first;
    uint64_t last;
};

#define DEVFS_CLAIMS 8

static struct claim claims[DEVFS_CLAIMS];

/** Whether a claim meets the sectors `first` to `last` of `backing`. Under
 * `disks_lock`. */
static int claimed(block_device_t *backing, uint64_t first, uint64_t last)
{
    int i;

    for (i = 0; i < DEVFS_CLAIMS; i++) {
        if (claims[i].used && claims[i].backing == backing && first <= claims[i].last &&
            claims[i].first <= last) {
            return 1;
        }
    }
    return 0;
}

/** The range of the raw window `w` on the physical device under it, for the
 * claim rules. Under `disks_lock`. */
static void window_range(const struct disk_window *w, block_device_t **backing, uint64_t *first,
                         uint64_t *last)
{
    *backing = block_physical(w->part.backing);
    *first = w->part.start_lba;
    *last = w->part.start_lba + block_sectors(&w->part.device) - 1;
}

/** Claim the sectors of the window `w`: the claim's index, -EBUSY while an
 * overlapping claim or the writer reservation of a raw descriptor over the
 * range exists, or -ENOMEM when every claim is taken. Under `disks_lock`. */
static int window_claim(const struct disk_window *w)
{
    const struct disk *d;
    struct claim c;
    int i;

    c.used = 1;
    window_range(w, &c.backing, &c.first, &c.last);
    d = disk_of(c.backing);
    if ((d && d->writer_held && c.first <= d->writer_last && d->writer_first <= c.last) ||
        claimed(c.backing, c.first, c.last)) {
        return -EBUSY;
    }
    for (i = 0; i < DEVFS_CLAIMS; i++) {
        if (!claims[i].used) {
            claims[i] = c;
            return i;
        }
    }
    return -ENOMEM;
}

/** Give back the claim of index `claim`, -1 for none. */
static void claim_release(int claim)
{
    uint32_t flags;

    if (claim >= 0 && claim < DEVFS_CLAIMS) {
        flags = disks_lock();
        claims[claim].used = 0;
        disks_unlock(flags);
    }
}

int devfs_disk_claims(const struct disk *d)
{
    int i, n = 0;

    for (i = 0; i < DEVFS_CLAIMS; i++) {
        n += claims[i].used && claims[i].backing == d->dev;
    }
    return n;
}

/**
 * Claim the window that `f` found, whose lock this lets go of, for a mount or
 * an area of swap: `devfs_window_claim`. The disk nodes are found under
 * `disks_lock`, which is kept to the claim; a boot window, an entry of the
 * table, is asked again under it whether it is published.
 */
static int found_claim(struct dev_found *f, struct block_device **view, int *claim)
{
    const struct devfs_entry *dev = f->dev;
    int locked = f->lock == DEV_DISK, rc;
    struct disk_window *w;
    uint32_t flags = f->flags;

    if (!locked) {
        dev_found_end(f);
        if (dev->ops == &loop_ops) {
            *view = loop_mount_hold(devfs_loop_index(dev));
            return *view ? 0 : -ENXIO;
        }
        if (dev->ops != &bootpart_ops) {
            return -EINVAL;
        }
        flags = disks_lock();
    }
    w = raw_window_of(dev);
    rc = w->present ? window_claim(w) : -ENOENT;
    if (rc >= 0) {
        *view = &w->part.device;
        *claim = rc;
        rc = 0;
    }
    disks_unlock(flags);
    return rc;
}

/**
 * A file has no sectors on a disk to claim, so a loop device is its own
 * identity, and only one mount can be placed on it. The whole disk is a
 * mount's source when it holds one volume and no table, as a stick
 * formatted without one does; the claim rules keep a whole-disk mount and a
 * partition's from overlapping.
 */
int devfs_window_claim(const char *path, struct block_device **view, int *claim)
{
    struct dev_found f;

    *view = NULL;
    *claim = -1;
    if (path[0] != '/' || path[1] != 'd' || path[2] != 'e' || path[3] != 'v' || path[4] != '/') {
        return -EINVAL;
    }
    return dev_find(path + 5, &f) ? found_claim(&f, view, claim) : -ENOENT;
}

int devfs_number_claim(uint32_t rdev, struct block_device **view, int *claim)
{
    struct dev_found f;

    *view = NULL;
    *claim = -1;
    return dev_find_number(1, rdev, &f) ? found_claim(&f, view, claim) : -ENOENT;
}

const struct block_device *devfs_number_view(uint32_t rdev)
{
    const struct block_device *view = NULL;
    struct dev_found f;

    if (dev_find_number(1, rdev, &f)) {
        if (f.lock == DEV_DISK) {
            view = &raw_window_of(f.dev)->part.device;
        }
        dev_found_end(&f);
    }
    return view;
}

void devfs_window_release(struct block_device *view, int claim)
{
    claim_release(claim);
    if (view) {
        loop_mount_drop(view);
    }
}

/*
 * One writer at a time across every raw window on the disk.
 *
 * A reflash is a sequence of writes at an offset each descriptor keeps for
 * itself. Two of them at once, over ranges that overlap, each write their whole
 * declared length and each report success, and what is on the platter
 * afterwards is neither image. Nothing detects that: the bytes are a mixture,
 * and a hash taken by either writer disagrees with what it sent.
 *
 * The three windows are not three disks. `/dev/disk0` is the whole drive,
 * `/dev/bootpart` is a partition inside it and `/dev/grubcore` is the gap
 * before the first one, so a whole-disk write and a kernel install address the
 * same sectors by different names. One reservation covers all three, and the
 * second writer gets EBUSY rather than a turn. Readers are not counted: a read
 * alongside a write may return a torn region, and a repair hashes the region
 * after its write has completed.
 */

/**
 * Hold for an open of the raw window `dev` with the open flags `flags` what
 * the open needs of the table of the disks, in one hold of its lock: the GRUB
 * core image, which one description has at a time; for a window opened for
 * writing its disk's reservation, which no other writer has and over whose
 * range no volume is claimed; and one more open of a disk node's disk, which a
 * scan asked for by `BLKRRPART` looks at (`disk_rescan`). `rdev` is the number
 * the device was found with. Returns 0, for the last close to undo
 * (`window_drop`); -EBUSY while another has one of them; or -ENXIO for a window
 * that has gone, or a node that names another partition by now. A device that
 * is no window holds nothing.
 */
static int window_hold(const struct devfs_entry *dev, uint32_t rdev, int flags)
{
    const struct disk_node *node = disk_node_of(dev);
    const struct disk_window *w = raw_window_of(dev);
    int writes = (flags & 3) != 0 && raw_write_window(dev), rc = 0;
    block_device_t *backing;
    uint64_t first = 0, last = 0;
    struct disk *d;
    uint32_t irq;

    if (!w) {
        return 0;
    }
    irq = disks_lock();
    d = window_disk(dev);
    if (!w->present || (node && !d->present) || devno(dev->major, dev->minor) != rdev) {
        rc = -ENXIO;
    } else {
        window_range(w, &backing, &first, &last);
        if ((dev->ops == &grubcore_ops && grubcore_held) ||
            (writes && ((d && d->writer_held) || claimed(backing, first, last)))) {
            rc = -EBUSY;
        }
    }
    if (rc == 0) {
        grubcore_held |= dev->ops == &grubcore_ops;
        if (writes && (flags & 3) != 3 && d) {
            d->writer_held = 1;
            d->writer_first = first;
            d->writer_last = last;
        }
        if (node) {
            node->disk->opens++;
        }
    }
    disks_unlock(irq);
    return rc;
}

/** Give back what the open of the raw window `dev`, for writing or not as
 * `write` says, held (`window_hold`). */
static void window_drop(const struct devfs_entry *dev, int write)
{
    const struct disk_node *node = disk_node_of(dev);
    uint32_t irq = disks_lock();
    struct disk *d = write && raw_write_window(dev) ? window_disk(dev) : 0;

    if (dev->ops == &grubcore_ops) {
        grubcore_held = 0;
    }
    if (d) {
        d->writer_held = 0;
    }
    if (node) {
        node->disk->opens--;
    }
    disks_unlock(irq);
}

/**
 * Give the descriptor e of the device dev the state of its own open: the
 * sound device's, the log's, an event device's, the radio simulator's, the
 * radio switches' or a registered node's (`devfs_node.open`). Returns 0, at
 * once for a device with no such state, the open's negative errno, or -ENXIO
 * for a node that is being withdrawn, whose withdrawal waits for the opens
 * under way (`open_found`).
 */
static int32_t devfs_open_state(const struct devfs_entry *dev, fd_entry_t *e, int flags)
{
    if (dev->ops == &dsp_ops) {
        return dspdev_open(e, flags);
    }
    if (dev->ops == &kmsg_ops) {
        return kmsg_open(e, flags);
    }
    if (dev->ops == &wsim_ops) {
        return wsim_open(e);
    }
    if (dev->ops == &rfkill_ops) {
        return rfkill_open(e);
    }
    if (dev->ops == &evdev_ops) {
        return evdev_open(e, dev->minor - EVDEV_MINOR_BASE);
    }
    if (reg_slot_of(dev)) {
        struct devfs_node *node = *(struct devfs_node *const volatile *)&reg_slot_of(dev)->node;

        e->priv = NULL;
        return !node ? -ENXIO : node->open ? node->open(node, e, flags) : 0;
    }
    return 0;
}

/* The device policy (`devfs_set_policy`), or NULL for none. */
static devfs_policy_fn devfs_policy;

int devfs_set_policy(devfs_policy_fn fn)
{
    if (devfs_policy) {
        return -EBUSY;
    }
    devfs_policy = fn;
    return 0;
}

int devfs_check(int block, uint32_t major, uint32_t minor, unsigned access)
{
    return devfs_policy ? devfs_policy(block, major, minor, access) : 0;
}

/** Ask the device policy about an open of `dev` with the open flags
 * `flags`: read for O_RDONLY, write for O_WRONLY, and both for O_RDWR and
 * the access mode 3, as Linux's ACC_MODE asks (include/linux/fs.h). */
static int devfs_open_check(const struct devfs_entry *dev, int flags)
{
    static const unsigned acc_mode[4] = {DEVFS_ACC_READ, DEVFS_ACC_WRITE,
                                         DEVFS_ACC_READ | DEVFS_ACC_WRITE,
                                         DEVFS_ACC_READ | DEVFS_ACC_WRITE};

    return devfs_check(devfs_type_bits(dev) == 0060000u, dev->major, dev->minor,
                       acc_mode[flags & 3]);
}

/**
 * /dev/tty follows POSIX: the console when the caller is in the console's
 * session, else the pty slave that has the caller's session, a slave
 * whose master the kernel holds by its own node (pty.h), else ENXIO,
 * which a caller that left its terminal by TIOCNOTTY gets too
 * (`tty_detached` in tgroup.h),
 * which is also what dropbear's probe after setsid expects. A job-control
 * shell over a pty opens /dev/tty to set its foreground process group, and
 * given the console instead it would never see itself in the foreground and
 * would stop on SIGTTIN. O_CREAT|O_EXCL is refused before a descriptor or a
 * pty pair is made, and so is what the device policy refuses.
 *
 * The device is found before the descriptor is reserved, which may sleep, and
 * an open that consumes a walk's classification checks the walk's stamp after
 * the reservation (`vfs_consume_still`): VFS_AGAIN when a registration or
 * another change of what paths name came meanwhile, so that the device's own
 * open never runs on an entry the walk did not find. `dev` is not to be taken
 * over by another node meanwhile (`open_found`). `rdev` is the number it was
 * found with, by which a raw window's hold tells that its node names another
 * partition since (`window_hold`); of the two steps of an open that can fail
 * after the reservation, the hold and the device's own state, a device has one
 * at most.
 */
static int open_dev(const struct devfs_entry *dev, uint32_t rdev, int flags)
{
    const char *name = dev->name;
    fd_entry_t *e;
    int fd, refused;

    if ((flags & DEVFS_O_CREAT) && (flags & DEVFS_O_EXCL)) {
        return -EEXIST;
    }
    if (flags & DEVFS_O_DIRECTORY) {
        return -ENOTDIR;
    }
    refused = devfs_open_check(dev, flags);
    if (refused != 0) {
        return refused;
    }
    if (name_eq(name, "ptmx")) {
        return pty_open_master(0, flags);
    }

    if (dev->ops == NULL && name_eq(name, "tty")) {
        int sid = current_proc && !current_proc->tg->tty_detached ? (int)current_proc->sid : 0;
        if (console_tty.sid == 0 || console_tty.sid != sid) {
            const char *held = pty_session_node(sid);

            return held ? devfs_open(held, flags) : pty_open_session_slave(sid, flags);
        }
    }

    fd = fd_alloc(current_proc->fds);
    if (fd < 0) {
        return fd;
    }
    if (!vfs_consume_still()) {
        fd_free(current_proc->fds, fd);
        return VFS_AGAIN;
    }

    e = fd_slot(current_proc->fds, fd);
    e->sock = NULL;
    e->ofd->offset = 0;
    {
        int32_t rc = window_hold(dev, rdev, flags);

        rc = rc != 0 ? rc : devfs_open_state(dev, e, flags);
        if (rc != 0) {
            fd_free(current_proc->fds, fd);
            return rc;
        }
    }
    if (dev->ops) {
        e->type = FD_TYPE_DEVICE;
        e->ops = dev->ops;
        e->dev = dev;
    } else {
        e->type = FD_TYPE_CONSOLE;
        e->ops = NULL;
        e->priv = NULL;
        e->ofd->tty_hangups = console_tty.vhangups;
        e->ofd->tty_console = name_eq(name, "console");
    }

    if ((flags & 3) == 1) {
        e->flags = FD_FLAG_WRITE;
    } else if ((flags & 3) == 2) {
        e->flags = FD_FLAG_READ | FD_FLAG_WRITE;
    } else {
        e->flags = FD_FLAG_READ;
    }
    if (flags & DEVFS_O_CLOEXEC) {
        e->flags |= FD_FLAG_CLOEXEC;
    }
    if (e->ofd) {
        e->ofd->status_flags |= OFD_OPEN_STATUS(flags) | ((uint32_t)flags & OFD_DIRECT);
    }
    if (dev->ops == &loop_ops) {
        loop_node_opened(devfs_loop_index(dev));
    }
    fd_install(current_proc->fds, fd);
    return fd;
}

/**
 * Open the device `f`, found by its name or its number, whose lock is let go
 * of: `open_dev`. A slot of the registry counts the open while it lasts, so
 * that a withdrawal of its node waits for it (`devfs_node_unregister`), as
 * Linux's kernfs_drain waits for the calls under way, and no other node takes
 * the slot.
 */
static int open_found(struct dev_found *f, int flags)
{
    const struct devfs_entry *dev = f->dev;
    struct reg_slot *slot = f->lock == DEV_REG ? f->slot : NULL;
    uint32_t irq, rdev = devno(dev->major, dev->minor);
    int fd, last;

    if (slot) {
        slot->opens++;
    }
    dev_found_end(f);
    fd = open_dev(dev, rdev, flags);
    if (slot) {
        irq = spin_lock_irqsave(&reg_lock);
        last = --slot->opens == 0 && !slot->node;
        spin_unlock_irqrestore(&reg_lock, irq);
        if (last) {
            wq_wake_all(&reg_opens_wq);
        }
    }
    return fd;
}

int devfs_open(const char *name, int flags)
{
    struct dev_found f;

    return dev_find(name, &f) ? open_found(&f, flags) : -ENOENT;
}

int devfs_open_number(int block, uint32_t rdev, int flags)
{
    struct dev_found f;

    return dev_find_number(block, rdev, &f) ? open_found(&f, flags) : -ENXIO;
}

int devfs_stat(const char *name, uint32_t *mode, uint32_t *rdev, uint32_t *ino)
{
    struct dev_found f;

    if (name[0] == '\0') {
        if (mode) {
            *mode = 0040000u | 0755u; /* S_IFDIR */
        }
        if (rdev) {
            *rdev = 0;
        }
        if (ino) {
            *ino = DEVFS_INO_DIR;
        }
        return 0;
    }

    if (!dev_find(name, &f)) {
        return -1;
    }
    if (mode) {
        *mode = devfs_type_bits(f.dev) | dev_mode(f.dev);
    }
    if (rdev) {
        *rdev = devno(f.dev->major, f.dev->minor);
    }
    if (ino) {
        *ino = entry_ino(f.dev);
    }
    dev_found_end(&f);
    return 0;
}

/** Copy `from`, a device's name, into `to` with its NUL. */
static void name_copy(char to[DEVFS_NODE_NAME_MAX], const char *from)
{
    k_memcpy(to, from, k_strlen(from) + 1);
}

int devfs_name_of(int block, uint32_t rdev, char name[DEVFS_NODE_NAME_MAX])
{
    struct dev_found f;

    if (!dev_find_number(block, rdev, &f)) {
        return 0;
    }
    if (name) {
        name_copy(name, f.dev->name);
    }
    dev_found_end(&f);
    return 1;
}

uint32_t devfs_rdev(struct fd_entry *e)
{
    struct dev_found f;
    uint32_t rdev = 0;

    if (dev_of_fd(e, &f)) {
        rdev = devno(f.dev->major, f.dev->minor);
        dev_found_end(&f);
    }
    return rdev;
}

uint32_t devfs_fd_ino(struct fd_entry *e)
{
    const struct devfs_entry *dev;

    if (!e || e->type != FD_TYPE_DEVICE || !e->dev) {
        return 0;
    }
    dev = e->dev;
    return entry_ino(dev);
}

int devfs_lseek_zero(struct fd_entry *e)
{
    const struct devfs_entry *dev;

    if (!e || e->type != FD_TYPE_DEVICE || !e->dev) {
        return 0;
    }
    dev = e->dev;
    return dev->lseek_zero ? 1 : 0;
}

const char *devfs_fd_name(const struct fd_entry *e)
{
    const struct devfs_entry *dev;

    if (!e || e->type != FD_TYPE_DEVICE || !e->dev) {
        return "?";
    }
    dev = e->dev;
    return dev->name;
}

/** Whether `name` names a node in a directory of /dev, "input/event0" or
 * "dri/card0", and not one in /dev itself. */
static int in_subdir(const char *name)
{
    while (*name && *name != '/') {
        name++;
    }
    return *name == '/';
}

/** The entry `n`, from 0, of the slots of the registry present now whose names
 * `in_dir` accepts with `dir`: 1 with its name, past the first `skip` bytes, in
 * `name` and its inode in `*ino`, 0 past the last. */
static int reg_nth(int n, const char *dir, int (*in_dir)(const char *, const char *), uint32_t skip,
                   char name[DEVFS_NODE_NAME_MAX], uint32_t *ino)
{
    uint32_t flags = spin_lock_irqsave(&reg_lock);
    const struct reg_slot *slot;

    for (slot = reg_head; slot; slot = slot->next) {
        if (slot->node && in_dir(slot->name, dir) && n-- == 0) {
            name_copy(name, slot->name + skip);
            *ino = entry_ino(&slot->entry);
            break;
        }
    }
    spin_unlock_irqrestore(&reg_lock, flags);
    return slot != NULL;
}

/** Entry `*n`, from 0, of the disk nodes present now, as `reg_nth` gives one;
 * for 0 `*n` is less by their number. */
static int disk_nth(int *n, char name[DEVFS_NODE_NAME_MAX], uint32_t *ino)
{
    uint32_t flags = disks_lock();
    int i, found = 0;

    for (i = 0; !found && i < disk_node_count; i++) {
        if (disk_node_present(i) && (*n)-- == 0) {
            name_copy(name, disk_nodes[i].name);
            *ino = DEVFS_INO(DEVFS_NDEV + i);
            found = 1;
        }
    }
    disks_unlock(flags);
    return found;
}

/** Whether `name` is in /dev itself; `dir` is unused. */
static int in_root(const char *name, const char *dir)
{
    (void)dir;
    return !in_subdir(name);
}

/** Whether `name` is "DIR/LEAF" for the directory `dir`, one level down. */
static int in_named_dir(const char *name, const char *dir)
{
    while (*dir && *dir == *name) {
        dir++;
        name++;
    }
    return *dir == '\0' && *name == '/' && name[1] != '\0' && !in_subdir(name + 1);
}

int devfs_dirent(int n, char name[DEVFS_NODE_NAME_MAX], uint32_t *ino)
{
    int i;

    if (n < 0) {
        return 0;
    }
    for (i = 0; i < DEVFS_NDEV; i++) {
        if (!devfs_entry_present(&dev_table[i]) || in_subdir(dev_table[i].name)) {
            continue;
        }
        if (n == 0) {
            name_copy(name, dev_table[i].name);
            /* The table index, as stat reports it; ttyname compares the two. */
            *ino = DEVFS_INO(i);
            return 1;
        }
        n--;
    }
    return disk_nth(&n, name, ino) || reg_nth(n, "", in_root, 0, name, ino);
}

int devfs_subdir_dirent(const char *dir, int n, char name[DEVFS_NODE_NAME_MAX], uint32_t *ino)
{
    uint32_t skip = (uint32_t)k_strlen(dir) + 1;
    int i;

    if (n < 0) {
        return 0;
    }
    for (i = 0; i < DEVFS_NDEV; i++) {
        if (devfs_entry_present(&dev_table[i]) && in_named_dir(dev_table[i].name, dir) &&
            n-- == 0) {
            name_copy(name, dev_table[i].name + skip);
            *ino = DEVFS_INO(i);
            return 1;
        }
    }
    return reg_nth(n, dir, in_named_dir, skip, name, ino);
}

int devfs_subdir_present(int row)
{
    const struct synth_dev_dir *d = synth_dev_dir_at(row);
    char name[DEVFS_NODE_NAME_MAX];
    uint32_t ino;
    int i;

    if (!d) {
        return 0;
    }
    if (d->always || devfs_subdir_dirent(d->name, 0, name, &ino)) {
        return 1;
    }
    for (i = 0; i < synth_dev_dir_count(); i++) {
        if (synth_dev_dir_at(i)->parent == row && devfs_subdir_present(i)) {
            return 1;
        }
    }
    return 0;
}

/** Whether `name` may name a registered node: not empty, short enough for a
 * slot, and either a name of /dev itself or one name in a directory of
 * /dev's table, "cpu/0/msr" in "cpu/0" among them (`synth_dev_dir_find`),
 * with no empty part. */
static int reg_name_ok(const char *name)
{
    int len = (int)k_strlen(name);
    int slash = -1, i;

    if (len == 0 || len >= DEVFS_NODE_NAME_MAX) {
        return 0;
    }
    for (i = 0; i < len; i++) {
        if (name[i] == '/') {
            slash = i;
        }
    }
    if (slash < 0) {
        return 1;
    }
    return slash > 0 && slash < len - 1 && synth_dev_dir_find(name, slash) >= 0;
}

/** Whether a node of the table, a disk or the registry already has `name`,
 * present or not, or, unless `alias`, a present character device has
 * `major` and `minor`. Under `reg_making`. */
static int reg_taken(const char *name, uint16_t major, uint16_t minor, int alias)
{
    const struct reg_slot *slot;
    struct dev_found f = {NULL, DEV_TABLE, 0, NULL};

    if (table_find(name)) {
        return 1;
    }
    if (disk_named(name, &f)) {
        dev_found_end(&f);
        return 1;
    }
    for (slot = reg_head; slot; slot = slot->next) {
        if (slot->node && name_eq(slot->name, name)) {
            return 1;
        }
    }
    return !alias && devfs_name_of(0, devno(major, minor), NULL);
}

/**
 * The slot a node named `name` takes: a free one of that name, else, while
 * fewer than DEVFS_SLOTS_SPARE are free, a new one, else the first free one;
 * or NULL when none is free and the heap has no room, which is waited for
 * (`sysfs_memory`), or DEVFS_SLOTS_MAX slots are made. A slot is free once its
 * node is gone and no open of that is under way. A new slot is linked at the
 * list's tail, its index and mark set, before it is returned. Under
 * `reg_making`.
 */
static struct reg_slot *reg_slot_take(const char *name)
{
    struct reg_slot *slot, *spare = NULL;
    int spares = 0;

    for (slot = reg_head; slot; slot = slot->next) {
        if (slot->node || *(const volatile int *)&slot->opens != 0) {
            continue;
        }
        if (name_eq(slot->name, name)) {
            return slot;
        }
        spare = spare ? spare : slot;
        spares++;
    }
    if (spares >= DEVFS_SLOTS_SPARE) {
        return spare;
    }
    slot = reg_slot_count < DEVFS_SLOTS_MAX ? sysfs_memory(sizeof(*slot)) : NULL;
    if (!slot) {
        return spare;
    }
    slot->entry.name = slot->name;
    slot->index = reg_slot_count++;
    rcu_assign_pointer(*reg_tail, slot);
    reg_tail = &slot->next;
    return slot;
}

/** `devfs_node_register` of a node whose name a directory of /dev takes, under
 * `reg_making`. */
static int32_t reg_node_add(struct devfs_node *node)
{
    struct reg_slot *slot;
    uint32_t flags;

    if (reg_taken(node->name, node->major, node->minor, node->alias)) {
        return -EEXIST;
    }
    slot = reg_slot_take(node->name);
    if (!slot) {
        return reg_slot_count < DEVFS_SLOTS_MAX ? -ENOMEM : -ENOSPC;
    }
    vfs_seq_begin_as(WALK_TABLES);
    flags = spin_lock_irqsave(&reg_lock);
    k_strncpy(slot->name, node->name, sizeof(slot->name) - 1);
    slot->name[sizeof(slot->name) - 1] = '\0';
    slot->entry.name = slot->name;
    slot->entry.major = node->major;
    slot->entry.minor = node->minor;
    slot->entry.lseek_zero = 0;
    slot->entry.mode = (uint16_t)(node->mode & 0777u);
    slot->entry.ops = node->ops;
    slot->alias = node->alias;
    slot->node = node;
    spin_unlock_irqrestore(&reg_lock, flags);
    vfs_seq_end_as(WALK_TABLES);
    return 0;
}

int32_t devfs_node_register(struct devfs_node *node)
{
    int32_t rc;

    if (!node->name || !reg_name_ok(node->name)) {
        return -EINVAL;
    }
    mutex_lock(&reg_making);
    rc = reg_node_add(node);
    mutex_unlock(&reg_making);
    if (rc == 0) {
        sysfs_dev_kick();
    }
    return rc;
}

/** Whether no open of the slot `arg`, whose node is gone, is under way. */
static int reg_opens_ended(void *arg)
{
    return *(const volatile int *)&((const struct reg_slot *)arg)->opens == 0;
}

void devfs_node_unregister(struct devfs_node *node)
{
    struct reg_slot *slot;
    uint32_t flags;

    mutex_lock(&reg_making);
    for (slot = reg_head; slot && slot->node != node; slot = slot->next) {
    }
    if (slot) {
        vfs_seq_begin_as(WALK_TABLES);
        flags = spin_lock_irqsave(&reg_lock);
        slot->node = NULL;
        spin_unlock_irqrestore(&reg_lock, flags);
        owned_drop(&slot->entry);
        vfs_seq_end_as(WALK_TABLES);
    }
    mutex_unlock(&reg_making);
    if (slot && !reg_opens_ended(slot)) {
        (void)wq_wait_event_nointr(&reg_opens_wq, reg_opens_ended, slot);
    }
    sysfs_dev_kick();
}

uint32_t devfs_fd_mode(struct fd_entry *e)
{
    struct dev_found f;
    uint32_t mode = 0;

    if (dev_of_fd(e, &f)) {
        mode = devfs_type_bits(f.dev) | dev_mode(f.dev);
        dev_found_end(&f);
    }
    return mode;
}

/** The owner and group of `dev` into `*uid` and `*gid`. */
static void dev_owner(const struct devfs_entry *dev, uint32_t *uid, uint32_t *gid)
{
    uint32_t flags = spin_lock_irqsave(&owned_lock);
    const struct devfs_owned *o = owned_of(dev);

    *uid = o ? o->uid : 0;
    *gid = o ? o->gid : 0;
    spin_unlock_irqrestore(&owned_lock, flags);
}

int devfs_owner(const char *name, uint32_t *uid, uint32_t *gid)
{
    struct dev_found f;

    *uid = 0;
    *gid = 0;
    if (name[0] == '\0') {
        return 0;
    }
    if (!dev_find(name, &f)) {
        return -1;
    }
    dev_owner(f.dev, uid, gid);
    dev_found_end(&f);
    return 0;
}

void devfs_fd_owner(struct fd_entry *e, uint32_t *uid, uint32_t *gid)
{
    *uid = 0;
    *gid = 0;
    if (e && e->type == FD_TYPE_DEVICE && e->dev) {
        dev_owner(e->dev, uid, gid);
    }
}

int devfs_node_acl(const char *name, int want, int real)
{
    const struct devfs_owned *o;
    struct dev_found f;
    uint32_t flags;
    int rc;

    if (!dev_find(name, &f))
        return -ENOENT;
    flags = spin_lock_irqsave(&owned_lock);
    o = owned_of(f.dev);
    rc = o && o->acl.count ? posix_acl_permission(o->uid, o->gid, &o->acl, (uint32_t)want, real)
                           : -EAGAIN;
    spin_unlock_irqrestore(&owned_lock, flags);
    dev_found_end(&f);
    return rc;
}

/** Read the access ACL of `dev` or list its name, under `owned_lock`. */
static int devfs_acl_read(const struct devfs_entry *dev, int index, struct vfs_xattr *arg)
{
    const struct devfs_owned *o = owned_of(dev);
    uint32_t len = sizeof(POSIX_ACL_ACCESS_NAME);

    if (arg->op == VFS_XATTR_GET)
        return index == POSIX_ACL_ACCESS && o && o->acl.count
                   ? posix_acl_to_xattr(&o->acl, arg->value, arg->size)
                   : -ENODATA;
    if (!o || !o->acl.count)
        return 0;
    if (arg->size && arg->size < len)
        return -ERANGE;
    if (arg->size)
        k_memcpy(arg->value, POSIX_ACL_ACCESS_NAME, len);
    return (int)len;
}

/* A device, and the permission bits, the owner and the group by which a
 * caller's right to change them was judged. */
struct dev_was {
    const struct devfs_entry *dev;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
};

/** `dev` with its bits, owner and group as one change left them, into `*was`,
 * with `owned_lock` held. */
static void dev_was_get(const struct devfs_entry *dev, struct dev_was *was)
{
    const struct devfs_owned *o = owned_of(dev);

    was->dev = dev;
    was->mode = o ? o->mode : dev->mode;
    was->uid = o ? o->uid : 0;
    was->gid = o ? o->gid : 0;
}

/**
 * Store the ACL `next`, or none, and the permission bits `mode` of the device
 * `name`, in one step, when it is still the one `was` says, by which both were
 * made; with `set` a device that has no record gets one. The ACL it
 * had goes into `*old`. 0; -EAGAIN when another change came between; -ENOENT
 * for a device that is gone; or -ENOSPC. On an error `next` is still the
 * caller's.
 */
static int dev_acl_put(const char *name, const struct dev_was *was, const struct posix_acl *next,
                       uint32_t mode, int set, struct posix_acl *old)
{
    struct dev_found f;
    struct dev_was now;
    struct devfs_owned *o;
    uint32_t flags;
    int rc = 0;

    if (!dev_find(name, &f) || f.dev != was->dev) {
        dev_found_end(&f);
        return -ENOENT;
    }
    flags = spin_lock_irqsave(&owned_lock);
    dev_was_get(f.dev, &now);
    if (now.mode != was->mode || now.uid != was->uid || now.gid != was->gid) {
        rc = -EAGAIN;
    } else {
        o = set ? owned_take(f.dev) : owned_of(f.dev);
        if (o) {
            *old = o->acl;
            o->acl = *next;
            o->mode = (uint16_t)(mode & 0777u);
        } else if (set) {
            rc = -ENOSPC;
        }
    }
    spin_unlock_irqrestore(&owned_lock, flags);
    dev_found_end(&f);
    return rc;
}

/**
 * Replace or remove the ACL of the device `name`, with mode and ACL published
 * together. The ACL is decoded and the caller's right judged, which may sleep,
 * between two looks at the device, and once more when its bits or owner changed
 * between them, where Linux holds the inode's lock over both. -ENOENT when it
 * is gone by the second. Freeing of an ACL runs outside the locks.
 */
static int devfs_acl_write(const char *name, int index, const struct vfs_xattr *arg)
{
    struct posix_acl next, old;
    struct dev_found f;
    struct dev_was was;
    uint32_t mode, flags;
    int rc;
    int set = arg->op == VFS_XATTR_SET && arg->size != 0;

    do {
        k_memset(&old, 0, sizeof(old));
        if (!dev_find(name, &f))
            return -ENOENT;
        flags = spin_lock_irqsave(&owned_lock);
        dev_was_get(f.dev, &was);
        spin_unlock_irqrestore(&owned_lock, flags);
        mode = devfs_type_bits(f.dev) | was.mode;
        dev_found_end(&f);
        rc = posix_acl_take(arg, index, 1, mode, was.uid, &next);
        if (!rc && next.count)
            rc = posix_acl_update_mode(&next, was.uid, was.gid, &mode);
        if (rc) {
            posix_acl_free(&next);
            return rc == 1 ? 0 : rc;
        }
        rc = dev_acl_put(name, &was, &next, mode, set, &old);
        posix_acl_free(rc ? &next : &old);
    } while (rc == -EAGAIN);
    return rc;
}

int devfs_node_xattr(const char *name, struct vfs_xattr *arg)
{
    int index = posix_acl_index(arg->name);
    struct dev_found f;
    uint32_t flags;
    int rc;

    if (!dev_find(name, &f))
        return -ENOENT;
    if ((!index && arg->op != VFS_XATTR_LIST) || arg->op >= VFS_XATTR_SET) {
        dev_found_end(&f);
        return index ? devfs_acl_write(name, index, arg) : -EOPNOTSUPP;
    }
    flags = spin_lock_irqsave(&owned_lock);
    rc = devfs_acl_read(f.dev, index, arg);
    spin_unlock_irqrestore(&owned_lock, flags);
    dev_found_end(&f);
    return rc;
}

int32_t devfs_setattr(const char *name, uint32_t ouid, uint32_t ogid, uint32_t mode, uint32_t uid,
                      uint32_t gid)
{
    struct devfs_owned *o;
    struct dev_found f;
    struct dev_was now;
    uint32_t flags;
    int rc = 0;

    if (name[0] == '\0' || !dev_find(name, &f)) {
        return -ENOENT;
    }
    flags = spin_lock_irqsave(&owned_lock);
    dev_was_get(f.dev, &now);
    if (now.uid != ouid || now.gid != ogid) {
        spin_unlock_irqrestore(&owned_lock, flags);
        dev_found_end(&f);
        return -EAGAIN;
    }
    o = owned_take(f.dev);
    if (o) {
        if (mode != (uint32_t)-1) {
            if (o->acl.count)
                rc = posix_acl_chmod_masq(&o->acl, mode);
            if (!rc)
                o->mode = (uint16_t)(mode & 0777u);
        }
        if (uid != (uint32_t)-1) {
            o->uid = uid;
        }
        if (gid != (uint32_t)-1) {
            o->gid = gid;
        }
    }
    spin_unlock_irqrestore(&owned_lock, flags);
    dev_found_end(&f);
    return o ? rc : -ENOSPC;
}

void devfs_disk_withdraw(void)
{
    uint32_t flags = disks_lock();
    struct disk *d;
    int i;

    for (i = 0; i < disk_count(); i++) {
        d = disk_at(i);
        if (d) { /* a released slot is still counted and has no record */
            d->whole.present = 0;
        }
    }
    disks_unlock(flags);
    sysfs_dev_kick();
}

/**
 * The whole node is published whatever the table said, because a medium with
 * no table at all is a volume in its own right and is mounted through that
 * node; one with a table is read through it as well, which is how a partition
 * table is inspected without mounting anything. The partition windows are
 * published apart from it (`disk_scan`). On a disk whose size may
 * change, the window is cut and marked present under the driver's
 * `size_lock`, which a change of size holds while it reads `present` and
 * moves the window, so that no change falls between the two.
 */
void devfs_disk_publish(struct disk *d)
{
    uint32_t flags = 0, table;

    if (!d || block_sectors(d->dev) == 0) {
        klog(KLOG_DEBUG, "devfs", "no whole-disk window to publish");
        return;
    }
    if (d->size_lock) {
        flags = spin_lock_irqsave(d->size_lock);
    }
    table = disks_lock();
    block_partition_init(&d->whole.part, d->dev, 0, block_sectors(d->dev));
    d->whole.present = 1;
    disks_unlock(table);
    if (d->size_lock) {
        spin_unlock_irqrestore(d->size_lock, flags);
    }
    sysfs_dev_kick();
}

/**
 * The log seeks like a file whose size is what it holds now, so SEEK_END and
 * a plain `cat` both behave. Its size is 32 bits, which a ring of kilobytes
 * does not outgrow.
 */
int devfs_fd_log_size(struct fd_entry *e, uint32_t *size)
{
    const struct devfs_entry *dev;

    if (!e || e->type != FD_TYPE_DEVICE || !e->dev) {
        return 0;
    }
    dev = e->dev;
    if (dev->ops == &bootlog_ops) {
        if (size) {
            *size = klog_len();
        }
        return 1;
    }
    return 0;
}

int devfs_fd_moves_offset(struct fd_entry *e)
{
    if (devfs_fd_is_raw(e) || devfs_fd_log_size(e, NULL)) {
        return 1;
    }
    return e && e->type == FD_TYPE_DEVICE && e->dev && e->dev->ops == &screenlog_ops;
}

/** Publish the boot window `w` over the `count` sectors of `backing` from
 * `first`. */
static void window_publish(struct disk_window *w, struct block_device *backing, uint64_t first,
                           uint64_t count)
{
    uint32_t flags = disks_lock();

    block_partition_init(&w->part, backing, first, count);
    w->present = 1;
    disks_unlock(flags);
}

/** Withdraw the boot window `w`: whether it was published. */
static int window_withdraw(struct disk_window *w)
{
    uint32_t flags = disks_lock();
    int was = w->present;

    w->present = 0;
    disks_unlock(flags);
    return was;
}

/**
 * The window is bounded below 2 GiB so the 32-bit lseek can name every byte
 * of it; the wider windows are what _llseek is for. The image tools make the
 * partition tens of mebibytes, so one past the bound is a misbuilt disk, and
 * the device stays absent with a warning.
 */
void devfs_bootpart_publish(struct block_device *backing, uint32_t start_lba, uint32_t sector_count)
{
    if (sector_count == 0 || sector_count >= (0x80000000u / BLOCK_SECTOR_SIZE)) {
        klog(KLOG_WARN, "devfs", "boot partition too large; /dev/bootpart absent");
        return;
    }
    window_publish(&bootpart, backing, start_lba, sector_count);
}

/**
 * Discovery publishes the device before any root is chosen, judging entry 0
 * against the whole partition table. One fact is only knowable after the
 * mount: which entry has the root. Entry 0 can be FAT-typed and still be the
 * entry the root was found in, and a boot partition over the root is not one
 * this machine should offer. The callers have different reasons, so the
 * caller logs its own.
 */
int devfs_bootpart_withdraw(void)
{
    return window_withdraw(&bootpart);
}

/**
 * The window names a backing device, and a driver that is initialised again
 * clears the state that device reads through. Anything that resets a
 * controller takes the window down first and publishes it again afterwards.
 */
void devfs_grubcore_withdraw(void)
{
    (void)window_withdraw(&grubcore);
}

/**
 * Sector 0 is outside the window because that sector has the partition
 * table and a disk writes whole sectors, so there is no way to touch the
 * eight bytes of boot code that point at the core image without rewriting
 * the table beside them. A device too small for the gap has no window, and
 * a warning says so.
 */
void devfs_grubcore_publish(struct block_device *backing)
{
    if (!backing || block_sectors(backing) < (uint64_t)MBR_GAP_END_LBA) {
        klog(KLOG_WARN, "devfs", "no room for the boot loader gap; /dev/grubcore absent");
        return;
    }
    window_publish(&grubcore, backing, MBR_GAP_FIRST_LBA, MBR_GAP_END_LBA - MBR_GAP_FIRST_LBA);
}

/**
 * `t` is from the primary header or, when that one failed its checks, the
 * backup. The partition is found by `part_bios_boot`, and one that runs past
 * the end of `backing` has no window. Sector 0 is outside the window, so the
 * protective MBR's pointer to the core's first sector stays as the disk was
 * built.
 */
void devfs_grubcore_publish_gpt(struct block_device *backing, const struct part_table *t)
{
    uint64_t first, count, size;
    int number;

    if (!backing || part_bios_boot(t, &first, &count, &number) != 0) {
        klog(KLOG_INFO, "devfs",
             "no one BIOS boot partition clear of the GUID table; /dev/grubcore absent");
        return;
    }
    size = block_sectors(backing);
    if (count > size || first > size - count) {
        klog(KLOG_WARN, "devfs", "the BIOS boot partition is past the disk; /dev/grubcore absent");
        return;
    }
    window_publish(&grubcore, backing, first, count);
    klog(KLOG_INFO, "devfs", "/dev/grubcore: BIOS boot partition %d, %lu sectors at LBA %lu",
         number, (unsigned long)count, (unsigned long)first);
}

/**
 * HDIO_GETGEO: the `struct hd_geometry` of a raw window, 255 heads and 63
 * sectors a track, as Linux makes up for a disk without one, the cylinders
 * those give, cut to 16 bits as Linux cuts them, and the window's first
 * sector, 0 for a whole disk. BusyBox's `fdisk -l` reads the start to tell a
 * whole disk, whose name here ends in a digit, from a partition. 0,
 * -ENOTTY for a device that is no raw window or one not published, or
 * -EFAULT.
 */
static int32_t dev_getgeo(fd_entry_t *e, uintptr_t arg)
{
    struct {
        uint8_t heads;
        uint8_t sectors;
        uint16_t cylinders;
        unsigned long start;
    } geo; /* Linux's struct hd_geometry */
    struct disk_window *w = e->dev ? raw_window_of(e->dev) : NULL;
    uint64_t sectors;

    if (!w || !w->present) {
        return -ENOTTY;
    }
    sectors = block_sectors(&w->part.device);
    /* The padding after `cylinders`, 4 bytes on x86-64, is copied out too. */
    k_memset(&geo, 0, sizeof(geo));
    geo.heads = 255;
    geo.sectors = 63;
    geo.cylinders =
        (uint16_t)((sectors > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)sectors) / (255u * 63u));
    geo.start = (unsigned long)w->part.start_lba;
    return copy_to_user((void __user *)arg, &geo, sizeof(geo)) != 0 ? -EFAULT : 0;
}

/** BLKROGET, BLKRAGET, BLKFRAGET and BLKBSZGET of a disk or loop node:
 * read-only only for a loop device attached so, the sectors a file on the disk
 * has read ahead (`block_ahead_sectors`), for the device and for its files
 * alike as on Linux, and 4096-byte blocks; an int each, but the read-ahead,
 * which Linux gives as a long. 0, -ENOTTY for a device with no size or
 * /dev/mem, -EINVAL for the read-ahead into a null pointer, or -EFAULT. */
static int32_t dev_block_info(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    uint64_t size;
    const block_device_t *loop =
        e->dev && e->dev->ops == &loop_ops ? loop_attached_at(devfs_loop_index(e->dev)) : 0;
    int32_t v = request == 0x125Eu ? (loop && (loop->flags & BLOCK_READ_ONLY) ? 1 : 0) : 4096;
    struct disk_window *w = e->dev ? raw_window_of(e->dev) : NULL;
    long readahead = BLOCK_AHEAD_SECTORS;

    if (!devfs_fd_raw_size(e, &size) || e->dev->ops == &mem_ops) {
        return -ENOTTY;
    }
    if (request == 0x1263u || request == 0x1265u) {
        if (!arg) {
            return -EINVAL;
        }
        if (w && w->present) {
            readahead = (long)block_ahead_sectors(&w->part.device);
        }
        return copy_to_user((void __user *)arg, &readahead, sizeof(readahead)) != 0 ? -EFAULT : 0;
    }
    return copy_to_user((void __user *)arg, &v, sizeof(v)) != 0 ? -EFAULT : 0;
}

/** The sector size of a raw window or an attached loop device, 512 bytes,
 * as an int at `arg`: 0, -ENOTTY for another device, or -EFAULT. */
static int32_t dev_sector_size(fd_entry_t *e, uintptr_t arg)
{
    int32_t sector = 512;
    struct disk_window *w = e->dev ? raw_window_of(e->dev) : NULL;
    int loop = e->dev && e->dev->ops == &loop_ops && loop_attached_at(devfs_loop_index(e->dev));

    if (!loop && (!w || !w->present)) {
        return -ENOTTY;
    }
    return copy_to_user((void __user *)arg, &sector, sizeof(sector)) != 0 ? -EFAULT : 0;
}

int devfs_fd_is_raw(struct fd_entry *e)
{
    const struct devfs_entry *dev;

    if (!e || e->type != FD_TYPE_DEVICE || !e->dev) {
        return 0;
    }
    dev = e->dev;
    return dev->ops == &bootpart_ops || dev->ops == &grubcore_ops || dev->ops == &diskwin_ops ||
           dev->ops == &mem_ops || dev->ops == &loop_ops;
}

int devfs_fd_direct_misaligned(struct fd_entry *e, uintptr_t addr, uint32_t len, uint64_t off)
{
    return e && e->type == FD_TYPE_DEVICE && e->dev &&
           (e->dev->ops == &diskwin_ops || e->dev->ops == &loop_ops) &&
           block_direct_misaligned(e, addr, len, off);
}

int devfs_fd_sync(struct fd_entry *e)
{
    struct disk_window *w = e && e->type == FD_TYPE_DEVICE && e->dev ? raw_window_of(e->dev) : NULL;

    if (!w) {
        return 0;
    }
    return w->present && block_flush(&w->part.device) == 0 ? 0 : -EIO;
}

int devfs_fd_is_mem(struct fd_entry *e)
{
    return e && e->type == FD_TYPE_DEVICE && e->dev && e->dev->ops == &mem_ops;
}

int devfs_fd_raw_size(struct fd_entry *e, uint64_t *size)
{
    const struct devfs_entry *dev;
    struct disk_window *w;

    if (!e || e->type != FD_TYPE_DEVICE || !e->dev) {
        return 0;
    }
    dev = e->dev;
    if (dev->ops == &mem_ops) {
        if (size) {
            *size = DEVMEM_SIZE;
        }
        return 1;
    }
    if (dev->ops == &loop_ops) {
        const block_device_t *loop = loop_attached_at(devfs_loop_index(dev));

        if (loop && size) {
            *size = block_sectors(loop) * BLOCK_SECTOR_SIZE;
        }
        return loop != 0;
    }
    w = raw_window_of(dev);
    if (!w || !w->present) {
        return 0;
    }
    if (size) {
        *size = block_sectors(&w->part.device) * BLOCK_SECTOR_SIZE;
    }
    return 1;
}
