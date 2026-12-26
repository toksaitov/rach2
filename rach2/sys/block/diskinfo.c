/*
 * diskinfo.c: disk 0's identity and the registry's disks, rendered as the
 * text of /proc/disk.
 *
 * The format is fixed keys, one per line, decimal where a number will be
 * given to `dd skip=` and hexadecimal where the references print
 * hexadecimal, since `awk` and `grep` read it on the machine.
 */

#include "../klog.h"
#include "diskinfo.h"
#include "block.h"
#include "diskcmd.h"
#include "../fs/bcache.h"
#include "../fs/devfs.h"
#include "../serial.h"

static struct diskinfo info;

/* Set by diskinfo_record_identify before a probe takes the device, so the
 * identity is kept even when the probe itself published block0. */
static int identify_seen;

void diskinfo_ata_string(char *out, int chars, const volatile uint16_t *id, int first_word)
{
    int i, last = -1;

    for (i = 0; i < chars; i++) {
        uint16_t w = id[first_word + (i / 2)];
        uint8_t c = (i & 1) ? (uint8_t)(w & 0xFF) : (uint8_t)(w >> 8);

        if (c < 0x20 || c > 0x7E) {
            c = (uint8_t)'?';
        }
        out[i] = (char)c;
        if (c != ' ') {
            last = i;
        }
    }
    out[last + 1] = '\0';
}

/**
 * Long division by 10,000 while the number exceeds 32 bits: the remainder of
 * each part is folded into the next 16 bits, so no intermediate exceeds 32
 * bits, and each pass gives four digits; the rest is divided by ten.
 */
int diskinfo_u64_dec(char *out, int cap, uint64_t v)
{
    char tmp[24];
    uint32_t hi = (uint32_t)(v >> 32), lo = (uint32_t)v;
    int n = 0, i;

    if (cap <= 0) {
        return 0;
    }
    while (hi != 0) {
        uint32_t part = ((hi % 10000u) << 16) | (lo >> 16);
        uint32_t upper = part / 10000u;

        part = ((part % 10000u) << 16) | (lo & 0xFFFFu);
        hi /= 10000u;
        lo = (upper << 16) | (part / 10000u);
        part %= 10000u;
        for (i = 0; i < 4; i++) {
            tmp[n++] = (char)('0' + part % 10u);
            part /= 10u;
        }
    }
    do {
        tmp[n++] = (char)('0' + lo % 10u);
        lo /= 10u;
    } while (lo != 0);
    if (n + 1 > cap) {
        out[0] = '\0';
        return 0;
    }
    for (i = 0; i < n; i++) {
        out[i] = tmp[n - 1 - i];
    }
    out[n] = '\0';
    return n;
}

/** Append `s` to `buf` at `*n`, stopping at `cap - 1`. */
static void put(char *buf, int *n, int cap, const char *s)
{
    while (*s != '\0' && *n < cap - 1) {
        buf[(*n)++] = *s++;
    }
}

/** Append `v` as decimal, as `put` does. */
static void put_dec(char *buf, int *n, int cap, uint64_t v)
{
    char tmp[24];

    if (diskinfo_u64_dec(tmp, (int)sizeof(tmp), v) > 0) {
        put(buf, n, cap, tmp);
    }
}

/** Append `v` as `width` hexadecimal digits, lowercase. */
static void put_hex(char *buf, int *n, int cap, uint32_t v, int width)
{
    static const char digits[] = "0123456789abcdef";
    int i;

    for (i = width - 1; i >= 0; i--) {
        if (*n < cap - 1) {
            buf[(*n)++] = digits[(v >> (i * 4)) & 0xFu];
        }
    }
}

/**
 * Append the counters of /proc/disk at `*n`: the drivers' totals first, then
 * the cache's: reads served from a buffer, reads that filled one, waits for a
 * buffer another process held, and the buffers its walks of its own lists
 * read; then its buffers, the most it makes, and the buckets of its index.
 */
static void put_counters(char *buf, int *n, int cap)
{
    uint64_t queued, beside, errors;
    uint32_t most;

    block_queued_counts(&queued, &beside, &most, &errors);
    put(buf, n, cap, "disk-commands ");
    put_dec(buf, n, cap, block_commands());
    put(buf, n, cap, "\ndisk-flushes ");
    put_dec(buf, n, cap, block_flushes());
    put(buf, n, cap, "\ndisk-polls ");
    put_dec(buf, n, cap, block_polls());
    put(buf, n, cap, "\ndisk-wait-ticks ");
    put_dec(buf, n, cap, block_wait_ticks());
    put(buf, n, cap, "\ndisk-in-flight ");
    put_dec(buf, n, cap, block_in_flight());
    put(buf, n, cap, "\ndisk-overlaps ");
    put_dec(buf, n, cap, block_overlaps());
    put(buf, n, cap, "\ndisk-drains ");
    put_dec(buf, n, cap, block_drains());
    put(buf, n, cap, "\ndisk-queued ");
    put_dec(buf, n, cap, queued);
    put(buf, n, cap, "\ndisk-queued-beside ");
    put_dec(buf, n, cap, beside);
    put(buf, n, cap, "\ndisk-queued-most ");
    put_dec(buf, n, cap, most);
    put(buf, n, cap, "\ndisk-queued-errors ");
    put_dec(buf, n, cap, errors);
    put(buf, n, cap, "\ndisk-quarantines ");
    put_dec(buf, n, cap, block_quarantines());
    put(buf, n, cap, "\ndisk-releases ");
    put_dec(buf, n, cap, block_releases());
    put(buf, n, cap, "\ndisk-release-tick ");
    put_dec(buf, n, cap, block_release_tick());
    put(buf, n, cap, "\nlag-completions ");
    put_dec(buf, n, cap, block_lag_completions());
    put(buf, n, cap, "\ncache-hits ");
    put_dec(buf, n, cap, bcache_stat_hits());
    put(buf, n, cap, "\ncache-fills ");
    put_dec(buf, n, cap, bcache_stat_fills());
    put(buf, n, cap, "\ncache-waits ");
    put_dec(buf, n, cap, bcache_stat_waits());
    put(buf, n, cap, "\ncache-visits ");
    put_dec(buf, n, cap, bcache_stat_visits());
    put(buf, n, cap, "\ncache-buffers ");
    put_dec(buf, n, cap, bcache_resident());
    put(buf, n, cap, "\ncache-limit ");
    put_dec(buf, n, cap, bcache_capacity());
    put(buf, n, cap, "\ncache-buckets ");
    put_dec(buf, n, cap, bcache_buckets());
    put(buf, n, cap, "\n");
}

/**
 * The probe state, the driver and the policy come first, then the counters
 * (`put_counters`), and disk 0's record only when a disk is present.
 */
int diskinfo_format(const struct diskinfo *d, char *buf, int cap)
{
    int n = 0;
    int i;

    if (cap <= 0) {
        return 0;
    }
    put(buf, &n, cap, "state ");
    if (d->state == DISKINFO_PRESENT) {
        put(buf, &n, cap, "present\n");
    } else if (d->state == DISKINFO_NO_DEVICE) {
        put(buf, &n, cap, "no-device\n");
    } else {
        put(buf, &n, cap, "not-asked\n");
    }
    put(buf, &n, cap, "driver ");
    put(buf, &n, cap, d->driver ? d->driver : "none");
    put(buf, &n, cap, "\npolicy ");
    put(buf, &n, cap, diskcmd_policy() == DISKCMD_READ_ONLY ? "read-only\n" : "read-write\n");
    put_counters(buf, &n, cap);

    if (d->state != DISKINFO_PRESENT) {
        buf[n] = '\0';
        return n;
    }

    put(buf, &n, cap, "port ");
    if (d->port < 0) {
        put(buf, &n, cap, "none");
    } else {
        put_dec(buf, &n, cap, (uint64_t)d->port);
    }
    put(buf, &n, cap, "\nmounted ");
    put(buf, &n, cap, d->mounted ? "1\n" : "0\n");
    put(buf, &n, cap, "model ");
    put(buf, &n, cap, d->model);
    put(buf, &n, cap, "\nserial ");
    put(buf, &n, cap, d->serial);
    put(buf, &n, cap, "\nfirmware ");
    put(buf, &n, cap, d->firmware);
    put(buf, &n, cap, "\nsector-size ");
    put_dec(buf, &n, cap, (uint64_t)d->sector_size);
    put(buf, &n, cap, "\nsectors ");
    put_dec(buf, &n, cap, d->sectors);
    put(buf, &n, cap, "\nraw-batch-sectors ");
    put_dec(buf, &n, cap, (uint64_t)devfs_raw_batch_sectors());
    put(buf, &n, cap, "\nraw-driver-calls ");
    put_dec(buf, &n, cap, devfs_raw_calls());
    put(buf, &n, cap, "\nmbr-signature ");
    if (d->mbr_state == DISKINFO_MBR_OK) {
        put(buf, &n, cap, "ok");
    } else if (d->mbr_state == DISKINFO_MBR_NONE) {
        put(buf, &n, cap, "none");
    } else {
        put(buf, &n, cap, "unread");
    }
    put(buf, &n, cap, "\nmbr-id ");
    put_hex(buf, &n, cap, d->mbr_id, 8);
    put(buf, &n, cap, "\n");

    for (i = 0; i < MBR_PART_COUNT; i++) {
        put(buf, &n, cap, "part");
        put_dec(buf, &n, cap, (uint64_t)(i + 1));
        put(buf, &n, cap, " ");
        put_hex(buf, &n, cap, (uint32_t)d->parts[i].type, 2);
        put(buf, &n, cap, " ");
        put_dec(buf, &n, cap, (uint64_t)d->parts[i].start_lba);
        put(buf, &n, cap, " ");
        put_dec(buf, &n, cap, (uint64_t)d->parts[i].sector_count);
        put(buf, &n, cap, "\n");
    }
    buf[n] = '\0';
    return n;
}

void diskinfo_record_identify(const char *driver, int port, const volatile uint16_t *id,
                              uint64_t sectors)
{
    info.driver = driver;
    info.port = port;
    info.sectors = sectors;
    diskinfo_ata_string(info.serial, DISKINFO_SERIAL_CHARS, id, 10);
    diskinfo_ata_string(info.firmware, DISKINFO_FIRMWARE_CHARS, id, 23);
    diskinfo_ata_string(info.model, DISKINFO_MODEL_CHARS, id, 27);
    identify_seen = 1;
}

/** The 32-bit disk signature at offset 440 of the first sector. */
static uint32_t mbr_disk_id(const uint8_t *sector)
{
    return (uint32_t)sector[440] | ((uint32_t)sector[441] << 8) | ((uint32_t)sector[442] << 16) |
           ((uint32_t)sector[443] << 24);
}

int diskinfo_probe(int mounted)
{
    static uint8_t sector[BLOCK_SECTOR_SIZE];
    char count[24];
    int i;

    info.mounted = mounted;
    if (!block0 && block_ready() != 0) {
        info.state = DISKINFO_NO_DEVICE;
        info.driver = "none";
        return -1;
    }
    if (!block0) {
        info.state = DISKINFO_NO_DEVICE;
        info.driver = "none";
        return -1;
    }

    info.state = DISKINFO_PRESENT;
    if (!identify_seen) {
        info.driver = "unknown";
        info.port = -1;
        info.sectors = block0->sector_count;
    }
    info.sector_size = block0->sector_size;

    for (i = 0; i < MBR_PART_COUNT; i++) {
        info.parts[i].type = 0;
        info.parts[i].start_lba = 0;
        info.parts[i].sector_count = 0;
    }
    if (block0->read(block0, 0, 1, sector) != 0) {
        info.mbr_state = DISKINFO_MBR_UNREAD;
    } else if (mbr_parse(sector, info.parts) != 0) {
        info.mbr_state = DISKINFO_MBR_NONE;
        info.mbr_id = mbr_disk_id(sector);
    } else {
        info.mbr_state = DISKINFO_MBR_OK;
        info.mbr_id = mbr_disk_id(sector);
    }

    diskinfo_publish();
    (void)diskinfo_u64_dec(count, (int)sizeof(count), info.sectors);
    klog(KLOG_INFO, "disk", "%s: %s sectors, model %s", info.driver, count, info.model);
    return 0;
}

void diskinfo_publish(void)
{
    int i;

    for (i = 0; i < disk_count(); i++) {
        struct disk *d = disk_at(i);

        if (d) {
            devfs_disk_publish(d);
        }
    }
}

void diskinfo_get(struct diskinfo *out)
{
    uint32_t flags = disks_lock();

    *out = info;
    disks_unlock(flags);
}

/**
 * Append the lines of the disk `d` at `*n` in `buf`, of `cap` bytes.
 *
 * The `identity` line is what a program choosing a disk to write reads: the
 * unit the disk counts in, whether it can be pulled out, whether a mount
 * claims any range of it, and the drive's serial. The serial is last on its
 * line and the model last on the other, since either may contain a space.
 * They are written in one hold of `disks_lock`, so that all are of one disk.
 */
static void put_disk(char *buf, int *n, int cap, const struct disk *d)
{
    char guid[37];
    int k;

    put(buf, n, cap, "disk ");
    put_dec(buf, n, cap, (uint64_t)d->number);
    put(buf, n, cap, " ");
    put(buf, n, cap, d->transport);
    put(buf, n, cap, " ");
    put_dec(buf, n, cap, (uint64_t)d->location);
    put(buf, n, cap, " ");
    put_dec(buf, n, cap, block_sectors(d->dev));
    put(buf, n, cap,
        d->table.kind == PART_MBR       ? " mbr "
        : d->table.kind == PART_GPT     ? " gpt "
        : d->table.kind == PART_GPT_BAD ? " gpt-bad "
        : d->table.kind == PART_NONE    ? " none "
                                        : " unread ");
    put(buf, n, cap, d->model);
    put(buf, n, cap, "\nidentity ");
    put_dec(buf, n, cap, (uint64_t)d->number);
    put(buf, n, cap, " ");
    put_dec(buf, n, cap, (uint64_t)d->dev->sector_size);
    put(buf, n, cap, d->removable ? " removable" : " fixed");
    put(buf, n, cap, devfs_disk_claims(d) != 0 ? " mounted " : " free ");
    put(buf, n, cap, d->serial);
    put(buf, n, cap, "\n");
    for (k = 0; k < d->table.count; k++) {
        const struct part_entry *e = &d->table.parts[k];

        put(buf, n, cap, "part ");
        put_dec(buf, n, cap, (uint64_t)d->number);
        put(buf, n, cap, " ");
        put_dec(buf, n, cap, (uint64_t)e->number);
        put(buf, n, cap, " ");
        put_dec(buf, n, cap, e->start_lba);
        put(buf, n, cap, " ");
        put_dec(buf, n, cap, e->sector_count);
        put(buf, n, cap, " ");
        if (d->table.kind == PART_GPT) {
            part_guid_text(e->guid, guid);
            put(buf, n, cap, guid);
        } else {
            put(buf, n, cap, "mbr:");
            put_hex(buf, n, cap, (uint32_t)e->mbr_type, 2);
        }
        put(buf, n, cap, " ");
        put(buf, n, cap, e->label);
        put(buf, n, cap, "\n");
    }
}

int diskinfo_format_disks(char *buf, int cap)
{
    const struct disk *d;
    uint32_t flags;
    int n = 0, i;

    if (cap <= 0) {
        return 0;
    }
    for (i = 0; i < DISK_MAX; i++) {
        flags = disks_lock();
        d = disk_at(i);
        if (d && d->present) {
            put_disk(buf, &n, cap, d);
        }
        disks_unlock(flags);
    }
    buf[n] = '\0';
    return n;
}
