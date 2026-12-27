/**
 * bootslot.c: the boot partition's slots and environment block, over sector
 * I/O the caller supplies. The contracts are in bootslot.h.
 *
 * The shape follows dev-log/23-install/plan.md. No field of the volume is
 * used before it is checked: the BPB field by field with subtraction-based
 * bounds, the two FAT copies against each other, every chain the namespace
 * reaches under a visited bitmap (a cluster reached twice is a cross-link
 * and an error), a regular file's chain length against its directory size,
 * and /boot/kernel, /boot/fallback and /boot/grub/grubenv must exist as
 * short directory entries. Only then does an install write anything, in the
 * order the interruption matrix documents, so a power cut at any point
 * leaves a machine that boots. The one file that is made here, the menu's
 * spare, takes free clusters and a free directory entry in an order that a
 * power cut can end anywhere, too.
 */

#include "bootslot.h"

#include <string.h>

/* On-disk constants: FAT32, GRUB's environment block, and Multiboot. */
#define DIRENT_SIZE      32
#define ATTR_LFN         0x0F
#define ATTR_VOLUME      0x08
#define ATTR_DIR         0x10
#define FAT_ENTRY_MASK   0x0FFFFFFFu
#define FAT_EOC_MIN      0x0FFFFFF8u
#define ENV_BYTES        BOOTSLOT_ENV_BYTES
#define ENV_HEADER       "# GRUB Environment Block\n"
#define MULTIBOOT_MAGIC  0x1BADB002u
#define MULTIBOOT2_MAGIC 0xE85250D6u
#define MULTIBOOT_SEARCH 8192
#define DIR_DEPTH_MAX    4
#define SPARE_NAME       "BOOT    BAK"
#define CASE_LOWER       0x18 /* both parts of a short name shown in lower case */
#define FSINFO_LEAD      0x41615252u
#define FSINFO_FREE      0x61417272u

/* The banners diskcmd.c embeds, one per build, which name the disk policy a
 * kernel was compiled with. A machine's kernel must be the read-write build:
 * the read-only build issues no write command to a disk, so the mount of a
 * disk root fails and the boot stops with nothing mounted. */
#define POLICY_READ_WRITE "rach2: disk policy: read-write"
#define POLICY_READ_ONLY  "rach2: disk policy: read-only"

/**
 * Copy `msg` into the caller's error buffer, always NUL-terminated, and
 * return -1.
 */
static int fail(char *err, size_t errlen, const char *msg)
{
    size_t i;

    for (i = 0; msg[i] != '\0' && i + 1 < errlen; i++) {
        err[i] = msg[i];
    }
    if (errlen > 0) {
        err[i] = '\0';
    }
    return -1;
}

/** The little-endian 16-bit field at `p`. */
static uint32_t le16(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

/** The little-endian 32-bit field at `p`. */
static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** Store `v` at `p` as a little-endian 32-bit field. */
static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/** The FAT entry for `cluster`, from the copy held in memory. */
static uint32_t fat_entry(const struct bootslot *bs, uint32_t cluster)
{
    return le32(bs->fat + cluster * 4) & FAT_ENTRY_MASK;
}

/** Whether `cluster` names a legal data cluster on this volume. */
static int cluster_legal(const struct bootslot *bs, uint32_t cluster)
{
    return cluster >= 2 && cluster < bs->cluster_count + 2;
}

/** The first partition-relative sector of `cluster`. */
static uint32_t cluster_sector(const struct bootslot *bs, uint32_t cluster)
{
    return bs->data_start + (cluster - 2) * bs->cluster_sectors;
}

/** Mark `cluster` visited; -1 if it already was (a cross-linked chain). */
static int visit(struct bootslot *bs, uint32_t cluster)
{
    uint8_t bit = (uint8_t)(1u << (cluster % 8));

    if (bs->visited[cluster / 8] & bit) {
        return -1;
    }
    bs->visited[cluster / 8] |= bit;
    return 0;
}

/**
 * Walk the chain from `first` to its end mark, marking every cluster
 * visited.
 *
 * Record the clusters in `file` when it is non-NULL, and store the chain's
 * length in `len_out` when it is. Fails for a cluster outside the volume, one
 * already visited, a free or bad entry, a chain longer than `file` holds,
 * and a chain longer than the volume. That last bound is the volume's own
 * cluster count, so a loop that survives the visited bitmap still
 * terminates.
 */
static int walk_chain(struct bootslot *bs, uint32_t first, struct bootslot_file *file,
                      uint32_t *len_out, char *err, size_t errlen)
{
    uint32_t cluster = first;
    uint32_t steps = 0;
    uint32_t len = 0;

    if (file) {
        file->chain_len = 0;
    }
    while (1) {
        if (!cluster_legal(bs, cluster)) {
            return fail(err, errlen, "a chain leaves the volume");
        }
        if (visit(bs, cluster) != 0) {
            return fail(err, errlen, "two chains share a cluster");
        }
        len++;
        if (file) {
            if (file->chain_len >= BOOTSLOT_MAX_FILE_CLUSTERS) {
                return fail(err, errlen, "a chain is longer than the walk has");
            }
            file->chain[file->chain_len++] = cluster;
        }
        cluster = fat_entry(bs, cluster);
        if (cluster >= FAT_EOC_MIN) {
            if (len_out) {
                *len_out = len;
            }
            return 0;
        }
        if (cluster == 0 || cluster == 0x0FFFFFF7u) {
            return fail(err, errlen, "a chain runs into a free or bad entry");
        }
        if (++steps > bs->cluster_count) {
            return fail(err, errlen, "a chain does not terminate");
        }
    }
}

/* Two runs of the caller's I/O, for the copies and read-backs of a slot. */
static uint8_t run_a[BOOTSLOT_RUN_SECTORS * BOOTSLOT_SECTOR];
static uint8_t run_b[BOOTSLOT_RUN_SECTORS * BOOTSLOT_SECTOR];

/** The volume's sector, partition-relative, of the `n`-th sector of `file`. */
static uint32_t file_lba(const struct bootslot *bs, const struct bootslot_file *file, uint32_t n)
{
    return cluster_sector(bs, file->chain[n / bs->cluster_sectors]) + n % bs->cluster_sectors;
}

/**
 * Read or write `count` sectors of `file`'s chain from its `n`-th, at most
 * BOOTSLOT_RUN_SECTORS, in one call of the caller's I/O for each run of them
 * that lies in consecutive sectors of the volume, first to last. Returns 0,
 * or -1 at the first run that fails.
 */
static int file_io(struct bootslot *bs, const struct bootslot_file *file, uint32_t n,
                   uint32_t count, uint8_t *buf, int writing)
{
    uint32_t lba, k;

    while (count > 0) {
        lba = file_lba(bs, file, n);
        for (k = 1; k < count && file_lba(bs, file, n + k) == lba + k; k++) {
        }
        if ((writing ? bs->io.write(bs->io.ctx, lba, k, buf)
                     : bs->io.read(bs->io.ctx, lba, k, buf)) != 0) {
            return -1;
        }
        n += k;
        count -= k;
        buf += k * BOOTSLOT_SECTOR;
    }
    return 0;
}

/** Read the `n`-th sector of `file`'s chain. */
static int file_read_sector(struct bootslot *bs, const struct bootslot_file *file, uint32_t n,
                            uint8_t *buf)
{
    return file_io(bs, file, n, 1, buf, 0);
}

/** Write the `n`-th sector of `file`'s chain. */
static int file_write_sector(struct bootslot *bs, const struct bootslot_file *file, uint32_t n,
                             const uint8_t *buf)
{
    return file_io(bs, file, n, 1, (uint8_t *)buf, 1);
}

/** The sectors of a run from the `s`-th of `total`: BOOTSLOT_RUN_SECTORS, or
 *  the rest when fewer remain. */
static uint32_t run_length(uint32_t s, uint32_t total)
{
    return total - s < BOOTSLOT_RUN_SECTORS ? total - s : BOOTSLOT_RUN_SECTORS;
}

/** Match a directory entry's 11-byte padded name case-insensitively. */
static int name11_eq(const uint8_t *entry, const char *name11)
{
    int i;

    for (i = 0; i < 11; i++) {
        uint8_t a = entry[i];
        uint8_t b = (uint8_t)name11[i];

        if (a >= 'a' && a <= 'z') {
            a = (uint8_t)(a - 'a' + 'A');
        }
        if (b >= 'a' && b <= 'z') {
            b = (uint8_t)(b - 'a' + 'A');
        }
        if (a != b) {
            return 0;
        }
    }
    return 1;
}

/** The first cluster of the directory entry `e`. */
static uint32_t entry_cluster(const uint8_t *e)
{
    return (le16(e + 20) << 16) | le16(e + 26);
}

/** Make `cluster` the first of the directory entry `e`. */
static void entry_point(uint8_t *e, uint32_t cluster)
{
    e[20] = (uint8_t)(cluster >> 16);
    e[21] = (uint8_t)(cluster >> 24);
    e[26] = (uint8_t)cluster;
    e[27] = (uint8_t)(cluster >> 8);
}

/* The recursive scan's result: where the named files were found. */
struct scan_state {
    uint32_t kernel_cluster, kernel_size;
    uint32_t fallback_cluster, fallback_size;
    uint32_t grubenv_cluster, grubenv_size;
    uint32_t menu_cluster, menu_size;
    uint32_t spare_cluster, spare_size;
    uint32_t stub_cluster, stub_size;
    int have_kernel, have_fallback, have_grubenv, have_menu, have_stub;
    int have_spare;                /* also for an empty file and a directory of the spare's name */
    uint32_t menu_lba, menu_entry; /* where the menu's directory entry is, */
    uint32_t spare_lba, spare_entry; /* and its spare's: the sector and the byte */
};

/**
 * Whether a chain of `len` clusters is the one a file of `size` bytes has:
 * as many clusters as the bytes fill, the last one partly. The count is
 * compared, not the chain's bytes, which a cluster limit of 131072 and a
 * cluster of 64 KiB would carry past 32 bits.
 */
static int chain_fits(const struct bootslot *bs, uint32_t len, uint32_t size)
{
    uint32_t cluster_bytes = bs->cluster_sectors * BOOTSLOT_SECTOR;

    return len == size / cluster_bytes + (size % cluster_bytes != 0 ? 1u : 0u);
}

/* The chain of the directory each level of the scan reads, one for each
 * depth the walk allows. A chain has room for a slot's clusters, 128 KiB,
 * so it is static and not on the recursion's stack; a depth has one
 * directory open at a time. */
static struct bootslot_file scan_dirs[DIR_DEPTH_MAX + 1];

/** Remember the file of the directory entry `at` bytes into `sector`, which
 *  is the volume's sector `lba`, in `st` when it is one the walk looks for in
 *  the directory `path`, as `scan_dir` numbers them. */
static void remember_file(const uint8_t *sector, uint32_t lba, uint32_t at, int path,
                          struct scan_state *st)
{
    const uint8_t *e = sector + at;
    uint32_t cluster = entry_cluster(e), size = le32(e + 28);

    if (path == 1 && name11_eq(e, "KERNEL     ")) {
        st->kernel_cluster = cluster;
        st->kernel_size = size;
        st->have_kernel = 1;
    } else if (path == 1 && name11_eq(e, "FALLBACK   ")) {
        st->fallback_cluster = cluster;
        st->fallback_size = size;
        st->have_fallback = 1;
    } else if (path == 2 && name11_eq(e, "GRUBENV    ")) {
        st->grubenv_cluster = cluster;
        st->grubenv_size = size;
        st->have_grubenv = 1;
    } else if (path == 2 && name11_eq(e, "GRUB    CFG") && size > 0) {
        st->stub_cluster = cluster;
        st->stub_size = size;
        st->have_stub = 1;
    } else if (path == 1 && name11_eq(e, "BOOT    CFG")) {
        st->menu_cluster = cluster;
        st->menu_size = size;
        st->menu_lba = lba;
        st->menu_entry = at;
        st->have_menu = 1;
    } else if (path == 1 && name11_eq(e, SPARE_NAME)) {
        st->spare_cluster = cluster;
        st->spare_size = size;
        st->spare_lba = lba;
        st->spare_entry = at;
    }
}

/**
 * Scan one directory chain: mark every child chain visited (so disjointness
 * is proved across the whole reachable namespace), remember the named files
 * when this directory is their parent, and recurse into subdirectories.
 * `path` selects which names are expected here: 0 the root (BOOT), 1 /boot
 * (KERNEL, FALLBACK, BOOT.CFG, BOOT.BAK, GRUB), 2 /boot/grub (GRUBENV,
 * GRUB.CFG), 3 anything deeper. Returns 0, or -1 with `err` set. The sector
 * buffer is on the stack, not static, so the recursion does not clobber the
 * sector a frame is still reading; the depth bound keeps that to a few
 * sectors.
 */
static int scan_dir(struct bootslot *bs, uint32_t first_cluster, int path, int depth,
                    struct scan_state *st, char *err, size_t errlen)
{
    struct bootslot_file *dir;
    uint8_t sector[BOOTSLOT_SECTOR];
    uint32_t s;
    int i;

    if (depth > DIR_DEPTH_MAX) {
        return fail(err, errlen, "the directory tree is deeper than the walk");
    }
    dir = &scan_dirs[depth];
    if (walk_chain(bs, first_cluster, dir, NULL, err, errlen) != 0) {
        return -1;
    }
    for (s = 0; s < dir->chain_len * bs->cluster_sectors; s++) {
        if (file_read_sector(bs, dir, s, sector) != 0) {
            return fail(err, errlen, "a directory sector does not read");
        }
        for (i = 0; i < BOOTSLOT_SECTOR / DIRENT_SIZE; i++) {
            const uint8_t *e = sector + i * DIRENT_SIZE;
            uint32_t cluster, size;
            int is_dir;

            if (e[0] == 0x00) {
                return 0; /* end of the directory */
            }
            if (e[0] == 0xE5 || e[0] == '.') {
                continue; /* deleted, or . and .. */
            }
            if ((e[11] & ATTR_LFN) == ATTR_LFN || (e[11] & ATTR_VOLUME)) {
                continue; /* long-name or volume-label entries */
            }
            cluster = entry_cluster(e);
            size = le32(e + 28);
            is_dir = (e[11] & ATTR_DIR) != 0;
            st->have_spare |= path == 1 && name11_eq(e, SPARE_NAME);

            if (cluster == 0) {
                if (!is_dir && size == 0) {
                    continue; /* an empty file owns no chain */
                }
                return fail(err, errlen, "an entry names cluster zero");
            }

            if (path == 0 && name11_eq(e, "BOOT       ") && is_dir) {
                if (scan_dir(bs, cluster, 1, depth + 1, st, err, errlen) != 0) {
                    return -1;
                }
                continue;
            }
            if (path == 1 && name11_eq(e, "GRUB       ") && is_dir) {
                if (scan_dir(bs, cluster, 2, depth + 1, st, err, errlen) != 0) {
                    return -1;
                }
                continue;
            }
            if (!is_dir) {
                remember_file(sector, file_lba(bs, dir, s), (uint32_t)(i * DIRENT_SIZE), path, st);
            }

            if (is_dir) {
                if (scan_dir(bs, cluster, 3, depth + 1, st, err, errlen) != 0) {
                    return -1;
                }
            } else {
                uint32_t len;

                if (walk_chain(bs, cluster, NULL, &len, err, errlen) != 0) {
                    return -1;
                }
                if (!chain_fits(bs, len, size)) {
                    return fail(err, errlen, "a file's size does not match its chain");
                }
            }
        }
    }
    return 0;
}

/** Resolve one named file after the scan: walk its own chain into `file`
 *  (the scan marked it visited, so `bootslot_open` clears the bitmap before
 *  the files are resolved) and hold its chain to its directory size. `what`
 *  names the file and is not used. */
static int resolve_file(struct bootslot *bs, uint32_t first, uint32_t size,
                        struct bootslot_file *file, const char *what, char *err, size_t errlen)
{
    if (walk_chain(bs, first, file, NULL, err, errlen) != 0) {
        return -1;
    }
    file->size = size;
    if (!chain_fits(bs, file->chain_len, size)) {
        (void)what;
        return fail(err, errlen, "a file's size does not match its chain");
    }
    return 0;
}

/**
 * Resolve the files the scan found in `st` into `bs`, each by its own chain,
 * and judge the sizes of the menu slot and the environment block. Returns 0,
 * or -1 with `err` set, also for a volume that lacks a file it must have.
 */
static int resolve_named(struct bootslot *bs, const struct scan_state *st, char *err, size_t errlen)
{
    if (!st->have_kernel) {
        return fail(err, errlen, "no /boot/kernel on the volume");
    }
    if (!st->have_fallback) {
        return fail(err, errlen, "no /boot/fallback on the volume");
    }
    if (!st->have_grubenv) {
        return fail(err, errlen, "no /boot/grub/grubenv on the volume");
    }

    memset(bs->visited, 0, sizeof(bs->visited));
    if (resolve_file(bs, st->kernel_cluster, st->kernel_size, &bs->kernel, "kernel", err, errlen) !=
            0 ||
        resolve_file(bs, st->fallback_cluster, st->fallback_size, &bs->fallback, "fallback", err,
                     errlen) != 0 ||
        resolve_file(bs, st->grubenv_cluster, st->grubenv_size, &bs->grubenv, "grubenv", err,
                     errlen) != 0 ||
        (st->have_menu && resolve_file(bs, st->menu_cluster, st->menu_size, &bs->menu, "boot.cfg",
                                       err, errlen) != 0) ||
        (st->have_stub && resolve_file(bs, st->stub_cluster, st->stub_size, &bs->stub, "grub.cfg",
                                       err, errlen) != 0)) {
        return -1;
    }
    bs->have_stub = st->have_stub;
    bs->have_menu = st->have_menu;
    if (bs->have_menu && (bs->menu.size == 0 || (bs->menu.size % BOOTSLOT_SECTOR) != 0)) {
        return fail(err, errlen, "the menu slot is not a whole number of sectors");
    }
    bs->menu_dir = st->menu_lba;
    bs->menu_entry = st->menu_entry;
    bs->spare_entry = st->spare_entry;
    bs->have_spare = st->have_spare ? -1 : 0;
    if (st->have_menu && st->have_spare && st->spare_size == st->menu_size &&
        st->spare_lba == st->menu_lba) {
        if (resolve_file(bs, st->spare_cluster, st->spare_size, &bs->spare, "boot.bak", err,
                         errlen) != 0) {
            return -1;
        }
        bs->have_spare = 1;
    }
    if (bs->grubenv.size != ENV_BYTES) {
        return fail(err, errlen, "the environment block is not 1024 bytes");
    }
    return 0;
}

/**
 * Judge the sectors of the two FATs from the `s`-th on, `k` of them, the
 * second's at `second`. They are the same, but that one sector of the second
 * may have entries that the first has free, as `bootslot_make_spare` leaves
 * them when it is cut off. No chain that the walk takes has such an entry,
 * since the walk reads the first. Notes that sector in `bs->fat_ahead`.
 * Returns whether they pass.
 */
static int fats_agree(struct bootslot *bs, uint32_t s, uint32_t k, const uint8_t *second)
{
    const uint8_t *first = bs->fat + s * BOOTSLOT_SECTOR;
    uint32_t i, sector;

    if (memcmp(first, second, k * BOOTSLOT_SECTOR) == 0) {
        return 1;
    }
    for (i = 0; i < k * BOOTSLOT_SECTOR; i += 4) {
        if (memcmp(first + i, second + i, 4) == 0) {
            continue;
        }
        sector = s + i / BOOTSLOT_SECTOR;
        if ((le32(first + i) & FAT_ENTRY_MASK) != 0 ||
            (bs->fat_ahead != bs->fat_sectors && bs->fat_ahead != sector)) {
            return 0;
        }
        bs->fat_ahead = sector;
    }
    return 1;
}

/**
 * The BPB bounds admit the FAT32 boot partitions `tools/image/mkdisk_grub.sh`
 * builds, 40 MiB to 64 MiB at one or eight sectors per cluster, and still
 * admit the smaller volumes of an older disk, down to 16 MiB. They are
 * stated as bounds and not as a FAT-type threshold: a 16 MiB FAT32 volume
 * has fewer than the 65525 clusters that conventionally mark FAT32. The FATs
 * are read and compared a run at a time as the first is kept. The scan
 * marks every chain it reaches, so the bitmap is cleared before each named
 * file's chain is walked again alone; the scan has already proved them
 * disjoint. A menu slot that is empty or not a whole number of sectors is a
 * disk built wrong and cannot be rewritten whole, so it fails here, where
 * the volume is judged, and not later, where a write would half-succeed.
 */
int bootslot_open(struct bootslot *bs, const struct bootslot_io *io, char *err, size_t errlen)
{
    static uint8_t bpb[BOOTSLOT_SECTOR];
    struct scan_state st;
    uint32_t bytes_per_sector, reserved, nfats, total, fatsz, root_cluster;
    uint32_t s, k;

    memset(bs->visited, 0, sizeof(bs->visited));
    memset(&st, 0, sizeof(st));
    bs->io = *io;

    if (io->read(io->ctx, 0, 1, bpb) != 0) {
        return fail(err, errlen,
                    "the first sector does not read, so the device is gone "
                    "or failing");
    }
    if (bpb[510] != 0x55 || bpb[511] != 0xAA) {
        return fail(err, errlen,
                    "this is not a boot partition: its first sector has no "
                    "FAT signature");
    }
    bytes_per_sector = le16(bpb + 11);
    bs->cluster_sectors = bpb[13];
    reserved = le16(bpb + 14);
    nfats = bpb[16];
    total = le16(bpb + 19);
    if (total == 0) {
        total = le32(bpb + 32);
    }
    fatsz = le16(bpb + 22);
    if (fatsz == 0) {
        fatsz = le32(bpb + 36);
    }
    root_cluster = le32(bpb + 44);

    if (bytes_per_sector != BOOTSLOT_SECTOR) {
        return fail(err, errlen, "the volume's sector size is not 512");
    }
    if (nfats != 2) {
        return fail(err, errlen, "the volume does not carry two FATs");
    }
    if (bs->cluster_sectors == 0 || bs->cluster_sectors > 128 ||
        (bs->cluster_sectors & (bs->cluster_sectors - 1)) != 0) {
        return fail(err, errlen, "the cluster size is not a legal power of two");
    }
    if (reserved == 0 || fatsz == 0 || fatsz > BOOTSLOT_FAT_MAX_SECTORS) {
        return fail(err, errlen, "the reserved or FAT region is out of bounds");
    }
    if (total == 0 || reserved >= total || fatsz > (total - reserved) / 2) {
        return fail(err, errlen, "the FAT regions do not fit the volume");
    }
    bs->total_sectors = total;
    bs->fat_start = reserved;
    bs->fat_sectors = fatsz;
    bs->fat_ahead = fatsz;
    bs->fsinfo = le16(bpb + 48) < reserved ? le16(bpb + 48) : 0;
    bs->data_start = reserved + 2 * fatsz;
    bs->cluster_count = (total - bs->data_start) / bs->cluster_sectors;
    if (bs->cluster_count == 0) {
        return fail(err, errlen, "the volume has no data clusters");
    }
    if (bs->cluster_count + 2 > BOOTSLOT_MAX_CLUSTERS) {
        return fail(err, errlen, "the volume has more clusters than the walk");
    }
    if (fatsz * (BOOTSLOT_SECTOR / 4) < bs->cluster_count + 2) {
        return fail(err, errlen, "the FAT is too small for the data region");
    }
    if (!cluster_legal(bs, root_cluster)) {
        return fail(err, errlen, "the root cluster is out of range");
    }

    for (s = 0; s < fatsz; s += k) {
        k = run_length(s, fatsz);
        if (io->read(io->ctx, bs->fat_start + s, k, bs->fat + s * BOOTSLOT_SECTOR) != 0) {
            return fail(err, errlen, "the first FAT does not read");
        }
        if (io->read(io->ctx, bs->fat_start + fatsz + s, k, run_a) != 0) {
            return fail(err, errlen, "the second FAT does not read");
        }
        if (!fats_agree(bs, s, k, run_a)) {
            return fail(err, errlen, "the two FAT copies disagree");
        }
    }

    if (scan_dir(bs, root_cluster, 0, 0, &st, err, errlen) != 0) {
        return -1;
    }
    return resolve_named(bs, &st, err, errlen);
}

int bootslot_layout_current(const struct bootslot *bs, char *err, size_t errlen)
{
    if (bs->kernel.size < BOOTSLOT_SLOT_BYTES || bs->fallback.size < BOOTSLOT_SLOT_BYTES) {
        return fail(err, errlen,
                    "the kernel slots are smaller than this version's; "
                    "move the disk to them with rach2-install --slots DISK");
    }
    return 0;
}

/** Whether `needle` appears in the `size` bytes at `image`. */
static int image_carries(const uint8_t *image, uint32_t size, const char *needle)
{
    uint32_t n = (uint32_t)strlen(needle);
    uint32_t i;

    if (n == 0 || size < n) {
        return 0;
    }
    for (i = 0; i + n <= size; i++) {
        if (image[i] == (uint8_t)needle[0] && memcmp(image + i, needle, n) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Judge the disk policy an image names, when the whole image is in memory.
 *
 * A machine's kernel must be the read-write build. The read-only build
 * issues no write command to a disk, so its mount of a disk root fails and
 * the boot stops with nothing mounted; an image naming neither policy, or
 * both, fails as well, since nothing then says which build it is. An image
 * of which only a prefix is present, as when a slot already installed is
 * checked, passes unjudged, since its banner may lie past the prefix.
 * Returns 0, or -1 with `err` set.
 */
static int policy_judged(const uint8_t *image, uint32_t present, uint32_t size, char *err,
                         size_t errlen)
{
    int rw, ro;

    if (present < size) {
        return 0;
    }
    rw = image_carries(image, size, POLICY_READ_WRITE);
    ro = image_carries(image, size, POLICY_READ_ONLY);

    if (ro && !rw) {
        return fail(err, errlen,
                    "the image is the read-only disk build, which cannot mount a disk root");
    }
    if (!rw || ro) {
        return fail(err, errlen, "the image names no one disk policy");
    }
    return 0;
}

/**
 * The offset of the Multiboot header in the first 8192 bytes of the
 * `present` bytes at `image`, four-byte aligned with a checksum that sums to
 * zero, or -1 when there is none.
 */
static long multiboot_header(const uint8_t *image, uint32_t present)
{
    uint32_t limit = present < MULTIBOOT_SEARCH ? present : MULTIBOOT_SEARCH;
    uint32_t off;

    for (off = 0; off + 12 <= limit; off += 4) {
        if (le32(image + off) == MULTIBOOT_MAGIC &&
            le32(image + off) + le32(image + off + 4) + le32(image + off + 8) == 0) {
            return (long)off;
        }
    }
    return -1;
}

/**
 * Judge the program headers of an ELF32 i386 kernel, which a Multiboot
 * loader follows: each load's file range must fit `size` and its memory
 * range the 32-bit space at or above 1 MiB, its physical address must equal
 * its virtual one, and the entry must lie in a load's file-backed bytes.
 * The program headers must lie in the first `present` bytes. Returns 0, or
 * -1 with `err` set.
 */
static int elf32_loads(const uint8_t *image, uint32_t present, uint32_t size, char *err,
                       size_t errlen)
{
    uint32_t e_entry = le32(image + 24);
    uint32_t e_phoff = le32(image + 28);
    uint32_t e_phnum = le16(image + 44);
    uint32_t nload = 0, i;
    int entry_in_load = 0;

    if (le16(image + 42) != 32 || e_phnum == 0 || e_phnum > 16) {
        return fail(err, errlen, "the program-header table is not a loader's");
    }
    if (e_phoff > present || e_phnum * 32 > present - e_phoff) {
        return fail(err, errlen, "the program headers are not in the bytes read");
    }
    for (i = 0; i < e_phnum; i++) {
        const uint8_t *ph = image + e_phoff + i * 32;
        uint32_t p_offset = le32(ph + 4);
        uint32_t p_vaddr = le32(ph + 8);
        uint32_t p_filesz = le32(ph + 16);
        uint32_t p_memsz = le32(ph + 20);

        if (le32(ph) != 1) {
            continue; /* only PT_LOAD is judged */
        }
        nload++;
        if (p_filesz > p_memsz) {
            return fail(err, errlen, "a load's file size exceeds its memory size");
        }
        if (p_offset > size || p_filesz > size - p_offset) {
            return fail(err, errlen, "a load leaves the file");
        }
        if (p_vaddr < 0x100000u) {
            return fail(err, errlen, "a load sits below the megabyte");
        }
        if (p_memsz > 0xFFFFFFFFu - p_vaddr) {
            return fail(err, errlen, "a load leaves the 32-bit address space");
        }
        if (le32(ph + 12) != p_vaddr) {
            return fail(err, errlen, "a load's physical address differs from its virtual");
        }
        if (e_entry >= p_vaddr && e_entry - p_vaddr < p_filesz) {
            entry_in_load = 1;
        }
    }
    if (nload == 0) {
        return fail(err, errlen, "no loadable segment");
    }
    if (!entry_in_load) {
        return fail(err, errlen, "the entry point is outside every load");
    }
    return 0;
}

/**
 * The addresses of a load given in place of program headers: where the
 * multiboot header is to be loaded, where the copy starts and ends, where
 * the zeroed memory ends, and the entry point, all physical.
 */
struct load_addresses {
    uint32_t header_addr, load_addr, load_end, bss_end, entry;
};

/**
 * Judge a load given by addresses in place of program headers, as the a.out
 * kludge of a Multiboot header and the address and entry tags of a
 * multiboot2 one give it: the file from the header's offset `off` less the
 * distance from `load_addr` to `header_addr` is copied to `load_addr`, up
 * to `load_end`, the memory up to `bss_end` is zeroed, and the loader jumps
 * to `entry`. The copy must start at or above 1 MiB and lie in the file's
 * `size` bytes, the zeroed memory must not end below the copy, and the
 * entry must lie in the copied bytes. Every address is 32 bits wide, so
 * every end is representable.
 *
 * A `load_end` of 0 copies to the end of the file, which the slot pads to
 * its own size, so the copy would be judged against one length and loaded
 * at another; such a load fails the check. Returns 0, or -1 with `err` set.
 */
static int address_load(const struct load_addresses *a, uint32_t off, uint32_t size, char *err,
                        size_t errlen)
{
    uint32_t load_addr = a->load_addr, load_end = a->load_end;
    uint32_t file_start, copied;

    if (load_addr < 0x100000u) {
        return fail(err, errlen, "the load sits below the megabyte");
    }
    if (a->header_addr < load_addr || a->header_addr - load_addr > off) {
        return fail(err, errlen, "the multiboot header lies outside its load");
    }
    file_start = off - (a->header_addr - load_addr);
    if (load_end == 0) {
        return fail(err, errlen, "the load runs to the end of the file, which the slot pads");
    }
    if (load_end <= load_addr || load_end - load_addr > size - file_start) {
        return fail(err, errlen, "the load leaves the file");
    }
    copied = load_end - load_addr;
    if (a->bss_end != 0 && a->bss_end < load_addr + copied) {
        return fail(err, errlen, "the zeroed memory ends inside the load");
    }
    if (a->entry < load_addr || a->entry - load_addr >= copied) {
        return fail(err, errlen, "the entry point is outside the load");
    }
    return 0;
}

/** Judge the load an x86-64 kernel's Multiboot header at `off` describes
 * with the a.out kludge (`address_load`). */
static int kludge_load(const uint8_t *image, uint32_t off, uint32_t size, char *err, size_t errlen)
{
    struct load_addresses a;

    a.header_addr = le32(image + off + 12);
    a.load_addr = le32(image + off + 16);
    a.load_end = le32(image + off + 20);
    a.bss_end = le32(image + off + 24);
    a.entry = le32(image + off + 28);
    return address_load(&a, off, size, err, errlen);
}

/**
 * The offset of the multiboot2 header in the first `present` bytes, at most
 * MULTIBOOT_SEARCH, or -1: the magic on an 8-byte boundary, architecture 0
 * (i386 protected mode), a length that holds the 16-byte header and ends
 * in those bytes, and a checksum that makes the four words sum to zero.
 */
static long multiboot2_header(const uint8_t *image, uint32_t present)
{
    uint32_t limit = present < MULTIBOOT_SEARCH ? present : MULTIBOOT_SEARCH;
    uint32_t off;

    for (off = 0; off + 16 <= limit; off += 8) {
        uint32_t len = le32(image + off + 8);

        if (le32(image + off) == MULTIBOOT2_MAGIC && le32(image + off + 4) == 0 && len >= 16 &&
            len <= limit - off &&
            le32(image + off) + le32(image + off + 4) + len + le32(image + off + 12) == 0) {
            return (long)off;
        }
    }
    return -1;
}

/**
 * Judge the tags of the multiboot2 header at `off`, which GRUB's multiboot2
 * command reads: each starts on an 8-byte boundary, has at least 8 bytes
 * and ends inside the header, up to the end tag (type 0). An address tag
 * (type 2) places the file as the a.out kludge does, judged by
 * `address_load`, and needs an entry tag (type 3) with it; an x86-64 kernel
 * needs both, since its ELF entry is an address in the top 2 GiB, which the
 * loader cannot jump to. The console (4) and framebuffer (5) tags change
 * only the display the loader sets up; another tag the loader must honour
 * (flags bit 0 clear) changes what it does with the image and fails the
 * check. Returns 0, or -1 with `err` set.
 */
static int multiboot2_tags(const uint8_t *image, uint32_t off, uint32_t size, int x86_64, char *err,
                           size_t errlen)
{
    const uint8_t *h = image + off;
    uint32_t len = le32(h + 8), at = 16, address = 0, entry = 0;
    struct load_addresses a;

    for (;;) {
        uint32_t type, tag_size;

        if (at > len || len - at < 8) {
            return fail(err, errlen, "the multiboot2 tags have no end tag");
        }
        type = le16(h + at);
        tag_size = le32(h + at + 4);
        if (tag_size < 8 || tag_size > len - at) {
            return fail(err, errlen, "a multiboot2 tag leaves its header");
        }
        if (type == 0) {
            break;
        }
        if (type == 2 && tag_size >= 24) {
            address = at;
        } else if (type == 3 && tag_size >= 12) {
            entry = at;
        } else if (type != 4 && type != 5 && (le16(h + at + 2) & 1u) == 0) {
            return fail(err, errlen, "a multiboot2 tag changes how the loader reads the image");
        }
        at += (tag_size + 7u) & ~7u;
    }
    if ((address != 0) != (entry != 0)) {
        return fail(err, errlen, "the multiboot2 header has one of its address and entry tags");
    }
    if (x86_64 && address == 0) {
        return fail(err, errlen,
                    "the multiboot2 header lacks the address tag an x86-64 kernel needs");
    }
    if (address == 0) {
        return 0;
    }
    a.header_addr = le32(h + address + 8);
    a.load_addr = le32(h + address + 12);
    a.load_end = le32(h + address + 16);
    a.bss_end = le32(h + address + 20);
    a.entry = le32(h + entry + 8);
    return address_load(&a, off, size, err, errlen);
}

/**
 * Judge the ELF header of a kernel in the first `present` bytes: the
 * signature, class and byte order, and an executable for the machine its
 * class implies. Returns 1 for an ELF64 x86-64 kernel, 0 for an ELF32 i386
 * one, or -1 with `err` set.
 */
static int kernel_elf_class(const uint8_t *image, uint32_t present, char *err, size_t errlen)
{
    int x86_64;

    if (present < 52) {
        return fail(err, errlen, "the image is smaller than an ELF header");
    }
    if (image[0] != 0x7F || image[1] != 'E' || image[2] != 'L' || image[3] != 'F') {
        return fail(err, errlen, "the image is not an ELF");
    }
    x86_64 = image[4] == 2;
    if ((image[4] != 1 && !x86_64) || image[5] != 1) {
        return fail(err, errlen, "the image is not a little-endian ELF32 or ELF64");
    }
    if (x86_64 && present < 64) {
        return fail(err, errlen, "the image is smaller than an ELF header");
    }
    if (le16(image + 16) != 2 || le16(image + 18) != (x86_64 ? 62u : 3u)) {
        return fail(err, errlen,
                    x86_64 ? "the image is not an x86-64 executable"
                           : "the image is not an i386 executable");
    }
    return x86_64;
}

/**
 * The headers must be in the first 8192 bytes because those are what the
 * checks of an installed slot read. The Multiboot header is QEMU's and an
 * ISO's; flags other than the ones required change how the loader reads
 * the image. The multiboot2 header is the disk menus'.
 */
int bootslot_validate_kernel(const uint8_t *image, uint32_t present, uint32_t size, char *err,
                             size_t errlen)
{
    long off, off2;
    uint32_t search;
    int x86_64;

    if (present > size) {
        present = size;
    }
    x86_64 = kernel_elf_class(image, present, err, errlen);
    if (x86_64 < 0) {
        return -1;
    }
    search = present < MULTIBOOT_SEARCH ? present : MULTIBOOT_SEARCH;
    off = multiboot_header(image, present);
    if (off < 0 || (x86_64 && (uint32_t)off + 32 > search)) {
        return fail(err, errlen, "no multiboot header in the first 8192 bytes");
    }
    if (le32(image + off + 4) != (x86_64 ? 0x10003u : 3u)) {
        return fail(err, errlen,
                    x86_64 ? "the multiboot flags are not ALIGN|MEMINFO|AOUT_KLUDGE"
                           : "the multiboot flags are not ALIGN|MEMINFO");
    }
    if ((x86_64 ? kludge_load(image, (uint32_t)off, size, err, errlen)
                : elf32_loads(image, present, size, err, errlen)) != 0) {
        return -1;
    }
    off2 = multiboot2_header(image, present);
    if (off2 < 0) {
        return fail(err, errlen, "no multiboot2 header in the first 8192 bytes");
    }
    if (multiboot2_tags(image, (uint32_t)off2, size, x86_64, err, errlen) != 0) {
        return -1;
    }
    return policy_judged(image, present, size, err, errlen);
}

/** Whether the line of `len` bytes at `line` sets one of the `n` keys of
 *  `changes`. */
static int env_line_changed(const uint8_t *line, uint32_t len,
                            const struct bootslot_env_change *changes, int n)
{
    size_t keylen;
    int c;

    for (c = 0; c < n; c++) {
        keylen = strlen(changes[c].key);
        if (len > keylen && memcmp(line, changes[c].key, keylen) == 0 && line[keylen] == '=') {
            return 1;
        }
    }
    return 0;
}

/**
 * Read the 1024 bytes, require GRUB's header line, leave out every line that
 * sets a key of `changes`, append a line for each change that has a value,
 * pad with '#', write both sectors back in order, and read them back. GRUB's
 * own save_env edits the same block the same way; neither writer moves or
 * resizes the file.
 *
 * The block is newline-terminated lines, comments and variables, followed by
 * a '#' pad with no newline in it, so everything up to the last newline is
 * the line region. A line is added only where the first sector has room for
 * it, so the second is all '#' and the write of the first is the change.
 */
int bootslot_env_edit(struct bootslot *bs, const struct bootslot_env_change *changes, int count,
                      char *err, size_t errlen)
{
    static uint8_t env[ENV_BYTES];
    static uint8_t out[ENV_BYTES];
    uint32_t n = 0, i, s, end = 0, start;
    size_t keylen, len;
    int c;

    if (bootslot_read_env(bs, env, err, errlen) != 0) {
        return -1;
    }
    if (memcmp(env, ENV_HEADER, sizeof(ENV_HEADER) - 1) != 0) {
        return fail(err, errlen, "the environment block header is not GRUB's");
    }

    for (i = 0; i < ENV_BYTES; i++) {
        if (env[i] == '\n') {
            end = i + 1;
        }
    }
    if (end == 0) {
        return fail(err, errlen, "the environment block has no lines");
    }
    for (i = 0; i < end;) {
        start = i;
        while (env[i] != '\n') {
            i++;
        }
        i++;
        if (env_line_changed(env + start, i - start, changes, count)) {
            continue;
        }
        memcpy(out + n, env + start, i - start);
        n += i - start;
    }
    for (c = 0; c < count; c++) {
        if (changes[c].value == NULL) {
            continue;
        }
        keylen = strlen(changes[c].key);
        len = strlen(changes[c].value);
        if (n + keylen + 1 + len + 1 > BOOTSLOT_SECTOR) {
            return fail(err, errlen, "the environment block's first sector has no room for it");
        }
        memcpy(out + n, changes[c].key, keylen);
        n += (uint32_t)keylen;
        out[n++] = '=';
        memcpy(out + n, changes[c].value, len);
        n += (uint32_t)len;
        out[n++] = '\n';
    }
    memset(out + n, '#', ENV_BYTES - n);

    for (s = 0; s < ENV_BYTES / BOOTSLOT_SECTOR; s++) {
        if (file_write_sector(bs, &bs->grubenv, s, out + s * BOOTSLOT_SECTOR) != 0) {
            return fail(err, errlen, "the environment block does not write");
        }
    }
    if (bootslot_read_env(bs, env, err, errlen) != 0) {
        return -1;
    }
    if (memcmp(env, out, ENV_BYTES) != 0) {
        return fail(err, errlen, "the environment block did not read back as written");
    }
    return 0;
}

/** Set `set_key=set_val`, unless `set_key` is NULL, and remove `drop_key`,
 *  unless it is NULL, in one write, as `bootslot_env_edit` says. */
static int env_edit(struct bootslot *bs, const char *set_key, const char *set_val,
                    const char *drop_key, char *err, size_t errlen)
{
    struct bootslot_env_change changes[2];
    int n = 0;

    if (set_key != NULL) {
        changes[n].key = set_key;
        changes[n++].value = set_val;
    }
    if (drop_key != NULL) {
        changes[n].key = drop_key;
        changes[n++].value = NULL;
    }
    return bootslot_env_edit(bs, changes, n, err, errlen);
}

/** Fill `out` with sector `n` of a menu slot that holds the `size` bytes at
 *  `text`: the text's bytes there, and `#` past its end. */
static void menu_sector(const uint8_t *text, uint32_t size, uint32_t n, uint8_t *out)
{
    uint32_t from = n * BOOTSLOT_SECTOR, have;

    have = from >= size ? 0 : size - from < BOOTSLOT_SECTOR ? size - from : BOOTSLOT_SECTOR;
    if (have > 0) {
        memcpy(out, text + from, have);
    }
    memset(out + have, '#', BOOTSLOT_SECTOR - have);
}

/** Write the volume's sector `lba` and read it back. Returns 0, or -1 when it
 *  does not write or does not read back as written. */
static int sector_put(struct bootslot *bs, uint32_t lba, const uint8_t *want)
{
    static uint8_t back[BOOTSLOT_SECTOR];

    return bs->io.write(bs->io.ctx, lba, 1, want) != 0 ||
                   bs->io.read(bs->io.ctx, lba, 1, back) != 0 ||
                   memcmp(back, want, BOOTSLOT_SECTOR) != 0
               ? -1
               : 0;
}

int bootslot_settle(struct bootslot *bs, char *err, size_t errlen)
{
    if (bs->fat_ahead == bs->fat_sectors) {
        return 0;
    }
    if (sector_put(bs, bs->fat_start + bs->fat_sectors + bs->fat_ahead,
                   bs->fat + bs->fat_ahead * BOOTSLOT_SECTOR) != 0) {
        return fail(err, errlen, "the second FAT did not read back what was written");
    }
    bs->fat_ahead = bs->fat_sectors;
    return 0;
}

/** Make sector `n` of `file`, the menu slot or its spare, the bytes at `want`,
 *  and read it back; one that has them already is not written. Returns 0, or
 *  -1 with `err` set. */
static int menu_put(struct bootslot *bs, const struct bootslot_file *file, uint32_t n,
                    const uint8_t *want, char *err, size_t errlen)
{
    static uint8_t now[BOOTSLOT_SECTOR];

    if (file_read_sector(bs, file, n, now) != 0) {
        return fail(err, errlen, "the menu slot does not read");
    }
    if (memcmp(now, want, BOOTSLOT_SECTOR) == 0) {
        return 0;
    }
    if (sector_put(bs, file_lba(bs, file, n), want) != 0) {
        return fail(err, errlen, "the menu slot did not read back what was written");
    }
    return 0;
}

/**
 * Write the menu slot in place. GRUB runs each command of the slot as it reads
 * it, and an `if` once it has read its `fi`. So the end of a block without its
 * `if` is run at every start, its `boot` too, while a menu cut short anywhere
 * runs nothing of the block it is cut in. The old menu is therefore cut short
 * first, from its end back to the first sector that changes, and the new one
 * then written from there on. Returns 0, or -1 with `err` set.
 */
static int menu_overwrite(struct bootslot *bs, const uint8_t *text, uint32_t size, char *err,
                          size_t errlen)
{
    static uint8_t sector[BOOTSLOT_SECTOR];
    static uint8_t now[BOOTSLOT_SECTOR];
    uint32_t sectors = bs->menu.size / BOOTSLOT_SECTOR;
    uint32_t first, n;

    for (first = 0; first < sectors; first++) {
        if (file_read_sector(bs, &bs->menu, first, now) != 0) {
            return fail(err, errlen, "the menu slot does not read");
        }
        menu_sector(text, size, first, sector);
        if (memcmp(now, sector, BOOTSLOT_SECTOR) != 0) {
            break;
        }
    }
    memset(sector, '#', sizeof(sector));
    for (n = sectors; n > first + 1; n--) {
        if (menu_put(bs, &bs->menu, n - 1, sector, err, errlen) != 0) {
            return -1;
        }
    }
    for (n = first; n < sectors; n++) {
        menu_sector(text, size, n, sector);
        if (menu_put(bs, &bs->menu, n, sector, err, errlen) != 0) {
            return -1;
        }
    }
    return 0;
}

/* The first sector of the spare while the others are written, padded with `#`.
 * It is a comment to GRUB, which reads the spare only when a person renames
 * it. */
static const char SPARE_CUT[] = "# bootctl: a loss of power cut the write of this copy\n";

/** Whether `file`, the menu slot or its spare, has the menu of `size` bytes at
 *  `text`: 1 or 0, or -1 with `err` set when it does not read. */
static int menu_holds(struct bootslot *bs, const struct bootslot_file *file, const uint8_t *text,
                      uint32_t size, char *err, size_t errlen)
{
    static uint8_t now[BOOTSLOT_SECTOR], want[BOOTSLOT_SECTOR];
    uint32_t n;

    for (n = 0; n < file->size / BOOTSLOT_SECTOR; n++) {
        if (file_read_sector(bs, file, n, now) != 0) {
            return fail(err, errlen, "the menu slot does not read");
        }
        menu_sector(text, size, n, want);
        if (memcmp(now, want, BOOTSLOT_SECTOR) != 0) {
            return 0;
        }
    }
    return 1;
}

/** Make the spare a copy of the menu of `size` bytes at `text`. Its first
 *  sector says that it is not whole until the others are. Returns 0, or -1
 *  with `err` set. */
static int spare_write(struct bootslot *bs, const uint8_t *text, uint32_t size, char *err,
                       size_t errlen)
{
    static uint8_t sector[BOOTSLOT_SECTOR];
    uint32_t n;
    int holds = menu_holds(bs, &bs->spare, text, size, err, errlen);

    if (holds != 0) {
        return holds < 0 ? -1 : 0;
    }
    menu_sector((const uint8_t *)SPARE_CUT, sizeof(SPARE_CUT) - 1, 0, sector);
    if (menu_put(bs, &bs->spare, 0, sector, err, errlen) != 0) {
        return -1;
    }
    for (n = bs->spare.size / BOOTSLOT_SECTOR; n > 0; n--) {
        menu_sector(text, size, n - 1, sector);
        if (menu_put(bs, &bs->spare, n - 1, sector, err, errlen) != 0) {
            return -1;
        }
    }
    return 0;
}

/** Make the menu slot and its spare change places, by one write of the sector
 *  that has both directory entries. Returns 0, or -1 with `err` set. */
static int spare_swap(struct bootslot *bs, char *err, size_t errlen)
{
    static uint8_t dir[BOOTSLOT_SECTOR];
    uint32_t i, was;

    if (bs->io.read(bs->io.ctx, bs->menu_dir, 1, dir) != 0) {
        return fail(err, errlen, "a directory sector does not read");
    }
    entry_point(dir + bs->menu_entry, bs->spare.chain[0]);
    entry_point(dir + bs->spare_entry, bs->menu.chain[0]);
    if (sector_put(bs, bs->menu_dir, dir) != 0) {
        bs->have_menu = 0;
        return fail(err, errlen, "the menu's directory did not read back what was written");
    }
    for (i = 0; i < bs->menu.chain_len; i++) {
        was = bs->menu.chain[i];
        bs->menu.chain[i] = bs->spare.chain[i];
        bs->spare.chain[i] = was;
    }
    return 0;
}

int bootslot_write_menu(struct bootslot *bs, const uint8_t *text, uint32_t size, char *err,
                        size_t errlen)
{
    int holds;

    if (!bs->have_menu) {
        return fail(err, errlen, "this disk has no menu slot");
    }
    if (size > bs->menu.size) {
        return fail(err, errlen, "the menu does not fit the slot");
    }
    if (bs->have_spare != 1) {
        return menu_overwrite(bs, text, size, err, errlen);
    }
    holds = menu_holds(bs, &bs->menu, text, size, err, errlen);
    if (holds < 0 || (holds == 0 && (spare_write(bs, text, size, err, errlen) != 0 ||
                                     spare_swap(bs, err, errlen) != 0))) {
        return -1;
    }
    return spare_write(bs, text, size, err, errlen);
}

int bootslot_read_spare(struct bootslot *bs, uint8_t *out, char *err, size_t errlen)
{
    uint32_t s;

    if (!bs->have_menu || bs->have_spare != 1) {
        return 0;
    }
    for (s = 0; s < bs->spare.size / BOOTSLOT_SECTOR; s++) {
        if (file_read_sector(bs, &bs->spare, s, out + s * BOOTSLOT_SECTOR) != 0) {
            return fail(err, errlen, "the menu's copy does not read");
        }
    }
    return memcmp(out, SPARE_CUT, sizeof(SPARE_CUT) - 1) != 0;
}

/**
 * A free place for an entry in the directory sector `dir`, as its byte offset,
 * or BOOTSLOT_SECTOR for a sector with none. The entry behind the one that
 * ends the directory becomes its end, and must be in the same sector, whose
 * one write then makes both.
 */
static uint32_t entry_place(uint8_t *dir)
{
    uint32_t at;

    for (at = 0; at < BOOTSLOT_SECTOR; at += DIRENT_SIZE) {
        if (dir[at] == 0xE5) {
            return at;
        }
        if (dir[at] == 0x00) {
            if (at + DIRENT_SIZE == BOOTSLOT_SECTOR) {
                break;
            }
            memset(dir + at + DIRENT_SIZE, 0, DIRENT_SIZE);
            return at;
        }
    }
    return BOOTSLOT_SECTOR;
}

/** Fill the spare's chain with as many free clusters as the menu slot has,
 *  all with their entries in one sector of the FAT. Returns that sector, or
 *  `bs->fat_sectors` when no sector has so many. */
static uint32_t spare_room(struct bootslot *bs)
{
    uint32_t each = BOOTSLOT_SECTOR / 4, s, c, n;

    for (s = 0; s < bs->fat_sectors; s++) {
        for (c = s * each, n = 0; c < (s + 1) * each && n < bs->menu.chain_len; c++) {
            if (cluster_legal(bs, c) && fat_entry(bs, c) == 0) {
                bs->spare.chain[n++] = c;
            }
        }
        if (n == bs->menu.chain_len) {
            break;
        }
    }
    return s;
}

/** Take the spare's clusters off the count of free ones that the FSInfo sector
 *  keeps, unless it keeps none. Returns 0, or -1 when the sector does not read
 *  or write. */
static int fsinfo_take(struct bootslot *bs)
{
    static uint8_t info[BOOTSLOT_SECTOR];
    uint32_t count;

    if (bs->fsinfo == 0) {
        return 0;
    }
    if (bs->io.read(bs->io.ctx, bs->fsinfo, 1, info) != 0) {
        return -1;
    }
    count = le32(info + 488);
    if (le32(info) != FSINFO_LEAD || le32(info + 484) != FSINFO_FREE || count > bs->cluster_count ||
        count < bs->spare.chain_len) {
        return 0;
    }
    put_le32(info + 488, count - bs->spare.chain_len);
    return sector_put(bs, bs->fsinfo, info);
}

int bootslot_make_spare(struct bootslot *bs, char *err, size_t errlen)
{
    static uint8_t dir[BOOTSLOT_SECTOR], sector[BOOTSLOT_SECTOR];
    uint32_t at, s, n, next, *chain = bs->spare.chain;
    uint8_t *entry;

    if (!bs->have_menu || bs->have_spare != 0) {
        return 0;
    }
    if (bootslot_settle(bs, err, errlen) != 0) {
        return -1;
    }
    if (bs->io.read(bs->io.ctx, bs->menu_dir, 1, dir) != 0) {
        return fail(err, errlen, "a directory sector does not read");
    }
    at = entry_place(dir);
    s = spare_room(bs);
    if (at == BOOTSLOT_SECTOR || s == bs->fat_sectors) {
        return 0;
    }
    bs->spare.size = bs->menu.size;
    bs->spare.chain_len = bs->menu.chain_len;
    for (n = 0; n < bs->menu.size / BOOTSLOT_SECTOR; n++) {
        if (file_read_sector(bs, &bs->menu, n, sector) != 0) {
            return fail(err, errlen, "the menu slot does not read");
        }
        if (menu_put(bs, &bs->spare, n, sector, err, errlen) != 0) {
            return -1;
        }
    }

    for (n = 0; n < bs->spare.chain_len; n++) {
        entry = bs->fat + chain[n] * 4;
        next = n + 1 < bs->spare.chain_len ? chain[n + 1] : FAT_ENTRY_MASK;
        put_le32(entry, (le32(entry) & ~FAT_ENTRY_MASK) | next);
    }
    if (sector_put(bs, bs->fat_start + bs->fat_sectors + s, bs->fat + s * BOOTSLOT_SECTOR) != 0 ||
        sector_put(bs, bs->fat_start + s, bs->fat + s * BOOTSLOT_SECTOR) != 0) {
        return fail(err, errlen, "a FAT did not read back what was written");
    }
    if (fsinfo_take(bs) != 0) {
        return fail(err, errlen, "the count of free clusters did not write");
    }
    memcpy(dir + at, dir + bs->menu_entry, DIRENT_SIZE);
    memcpy(dir + at, SPARE_NAME, 11);
    dir[at + 12] = CASE_LOWER;
    entry_point(dir + at, chain[0]);
    if (sector_put(bs, bs->menu_dir, dir) != 0) {
        return fail(err, errlen, "the menu's directory did not read back what was written");
    }
    bs->spare_entry = at;
    bs->have_spare = 1;
    return 0;
}

int bootslot_env_set(struct bootslot *bs, const char *key, const char *value, char *err,
                     size_t errlen)
{
    return env_edit(bs, key, value, NULL, err, errlen);
}

int bootslot_env_drop(struct bootslot *bs, const char *key, char *err, size_t errlen)
{
    return env_edit(bs, NULL, NULL, key, err, errlen);
}

int bootslot_read_menu(struct bootslot *bs, uint8_t *out, char *err, size_t errlen)
{
    uint32_t s;

    if (!bs->have_menu) {
        return fail(err, errlen, "this disk has no menu slot");
    }
    for (s = 0; s < bs->menu.size / BOOTSLOT_SECTOR; s++) {
        if (file_read_sector(bs, &bs->menu, s, out + s * BOOTSLOT_SECTOR) != 0) {
            return fail(err, errlen, "the menu slot does not read");
        }
    }
    return 0;
}

/** The file is read two sectors at a time, the second becoming the first, so
 *  that text across a boundary is found. */
int bootslot_stub_has(struct bootslot *bs, const char *needle, char *err, size_t errlen)
{
    static uint8_t two[2 * BOOTSLOT_SECTOR];
    size_t n = strlen(needle);
    uint32_t s, i, have;

    if (!bs->have_stub) {
        return 0;
    }
    memset(two, 0, sizeof(two));
    for (s = 0; s * BOOTSLOT_SECTOR < bs->stub.size; s++) {
        memcpy(two, two + BOOTSLOT_SECTOR, BOOTSLOT_SECTOR);
        if (file_read_sector(bs, &bs->stub, s, two + BOOTSLOT_SECTOR) != 0) {
            return fail(err, errlen, "the fixed menu does not read");
        }
        have = bs->stub.size - s * BOOTSLOT_SECTOR;
        if (have < BOOTSLOT_SECTOR) {
            memset(two + BOOTSLOT_SECTOR + have, 0, BOOTSLOT_SECTOR - have);
        }
        for (i = 0; i + n <= sizeof(two); i++) {
            if (memcmp(two + i, needle, n) == 0) {
                return 1;
            }
        }
    }
    return 0;
}

int bootslot_read_env(struct bootslot *bs, uint8_t *out, char *err, size_t errlen)
{
    uint32_t s;

    for (s = 0; s < ENV_BYTES / BOOTSLOT_SECTOR; s++) {
        if (file_read_sector(bs, &bs->grubenv, s, out + s * BOOTSLOT_SECTOR) != 0) {
            return fail(err, errlen, "the environment block does not read");
        }
    }
    return 0;
}

/** Fill `out` with the `k` sectors of a slot holding `image`, `size` bytes,
 *  from its `s`-th: the image's bytes there, and zeros past its end. */
static void slot_run(const uint8_t *image, uint32_t size, uint32_t s, uint32_t k, uint8_t *out)
{
    uint32_t from = s * BOOTSLOT_SECTOR, bytes = k * BOOTSLOT_SECTOR, have;

    have = from >= size ? 0 : size - from < bytes ? size - from : bytes;
    if (have > 0) {
        memcpy(out, image + from, have);
    }
    memset(out + have, 0, bytes - have);
}

/**
 * The fallback must check as a bootable kernel before the saved default is
 * pointed at it, so a machine whose fallback does not check gets no install
 * at all; its first 8192 bytes hold everything that check reads. The write
 * that moves the saved default to the fallback also drops any stale
 * `next_entry` from an earlier install, so a retry cannot leave a
 * half-written slot armed. The slot is read back whole, since the header
 * checks alone would pass a slot missing a load sector away from the
 * headers.
 */
int bootslot_install(struct bootslot *bs, const uint8_t *image, uint32_t size, char *err,
                     size_t errlen)
{
    static uint8_t head[MULTIBOOT_SEARCH];
    uint32_t slot_bytes = bs->kernel.size;
    uint32_t nsectors = slot_bytes / BOOTSLOT_SECTOR;
    uint32_t s, k, want;

    if (slot_bytes % BOOTSLOT_SECTOR != 0) {
        return fail(err, errlen, "the candidate slot is not sector-sized");
    }
    if (bootslot_validate_kernel(image, size, size, err, errlen) != 0) {
        return -1;
    }
    if (size > slot_bytes) {
        return fail(err, errlen, "the kernel does not fit the candidate slot");
    }

    want = bs->fallback.size < MULTIBOOT_SEARCH ? bs->fallback.size : MULTIBOOT_SEARCH;
    if (want > 0 && file_io(bs, &bs->fallback, 0, (want + BOOTSLOT_SECTOR - 1) / BOOTSLOT_SECTOR,
                            head, 0) != 0) {
        return fail(err, errlen, "the fallback file does not read");
    }
    if (bootslot_validate_kernel(head, want, bs->fallback.size, err, errlen) != 0) {
        return fail(err, errlen, "the fallback file is not a bootable kernel");
    }

    if (env_edit(bs, "saved_entry", "fallback", "next_entry", err, errlen) != 0) {
        return -1;
    }

    for (s = 0; s < nsectors; s += k) {
        k = run_length(s, nsectors);
        slot_run(image, size, s, k, run_a);
        if (file_io(bs, &bs->kernel, s, k, run_a, 1) != 0) {
            return fail(err, errlen, "the candidate slot does not write");
        }
    }

    for (s = 0; s < nsectors; s += k) {
        k = run_length(s, nsectors);
        if (file_io(bs, &bs->kernel, s, k, run_a, 0) != 0) {
            return fail(err, errlen, "the candidate slot does not read back");
        }
        slot_run(image, size, s, k, run_b);
        if (memcmp(run_a, run_b, k * BOOTSLOT_SECTOR) != 0) {
            return fail(err, errlen, "the slot's bytes do not match what was written");
        }
    }

    return env_edit(bs, "next_entry", "candidate", NULL, err, errlen);
}

/**
 * Whether the environment block names `id` as its saved default.
 *
 * `want` is the caller's scratch buffer, filled with the line the block must
 * hold, so this allocates nothing.
 */
static int env_names_default(const uint8_t *env, const char *id, char *want, size_t want_size)
{
    uint32_t i, n = 13;

    memcpy(want, "\nsaved_entry=", 13);
    for (i = 0; id[i] != '\0' && n + 2 < want_size; i++) {
        want[n++] = id[i];
    }
    want[n++] = '\n';
    want[n] = '\0';
    for (i = 0; i + n <= ENV_BYTES; i++) {
        if (memcmp(env + i, want, n) == 0) {
            return 1;
        }
    }
    return 0;
}

/**
 * Whether the environment block has a nonempty `next_entry`: a trial armed
 * and not yet taken by GRUB.
 */
static int env_trial_armed(const uint8_t *env)
{
    uint32_t i;

    for (i = 0; i + 13 <= ENV_BYTES; i++) {
        if (memcmp(env + i, "\nnext_entry=", 12) == 0 && env[i + 12] != '\n') {
            return 1;
        }
    }
    return 0;
}

int bootslot_fallback(struct bootslot *bs, char *err, size_t errlen)
{
    static uint8_t env[ENV_BYTES];
    static uint8_t sector[BOOTSLOT_SECTOR];
    static uint8_t back[BOOTSLOT_SECTOR];
    static uint8_t head[MULTIBOOT_SEARCH];
    char want[BOOTSLOT_ENTRY_MAX + 16];
    const char *id = "candidate";
    uint32_t nsectors = bs->kernel.size / BOOTSLOT_SECTOR;
    uint32_t present, s, k;
    int committed = 0;

    if (bs->kernel.size % BOOTSLOT_SECTOR != 0 || bs->fallback.size % BOOTSLOT_SECTOR != 0) {
        return fail(err, errlen, "a slot is not sector-sized");
    }
    if (bs->fallback.size < bs->kernel.size) {
        return fail(err, errlen,
                    "the fallback file is shorter than the candidate slot: a disk built "
                    "before the fallback was rewritable");
    }
    if (bootslot_read_env(bs, env, err, errlen) != 0) {
        return -1;
    }
    committed = env_names_default(env, id, want, sizeof(want));
    if (env_trial_armed(env)) {
        return fail(err, errlen,
                    "a trial is armed: the candidate slot is not the kernel "
                    "that was committed");
    }
    if (!committed) {
        return fail(err, errlen,
                    "the candidate is not the saved default; boot and commit it "
                    "before it becomes the fallback");
    }
    present = bs->kernel.size < MULTIBOOT_SEARCH ? bs->kernel.size : MULTIBOOT_SEARCH;
    if (present > 0 && file_io(bs, &bs->kernel, 0,
                               (present + BOOTSLOT_SECTOR - 1) / BOOTSLOT_SECTOR, head, 0) != 0) {
        return fail(err, errlen, "the candidate slot does not read");
    }
    if (bootslot_validate_kernel(head, present, bs->kernel.size, err, errlen) != 0) {
        return -1;
    }
    memset(sector, 0, sizeof(sector));
    if (file_write_sector(bs, &bs->fallback, 0, sector) != 0) {
        return fail(err, errlen, "the fallback file does not write");
    }
    for (s = 1; s < nsectors; s += k) {
        k = run_length(s, nsectors);
        if (file_io(bs, &bs->kernel, s, k, run_a, 0) != 0) {
            return fail(err, errlen, "the candidate slot does not read");
        }
        if (file_io(bs, &bs->fallback, s, k, run_a, 1) != 0) {
            return fail(err, errlen, "the fallback file does not write");
        }
    }
    for (s = 1; s < nsectors; s += k) {
        k = run_length(s, nsectors);
        if (file_io(bs, &bs->kernel, s, k, run_a, 0) != 0 ||
            file_io(bs, &bs->fallback, s, k, run_b, 0) != 0) {
            return fail(err, errlen, "the fallback file does not read back");
        }
        if (memcmp(run_a, run_b, k * BOOTSLOT_SECTOR) != 0) {
            return fail(err, errlen, "the fallback's bytes do not match the candidate's");
        }
    }
    if (file_write_sector(bs, &bs->fallback, 0, head) != 0) {
        return fail(err, errlen, "the fallback file does not write");
    }
    if (file_read_sector(bs, &bs->fallback, 0, back) != 0) {
        return fail(err, errlen, "the fallback file does not read back");
    }
    if (memcmp(head, back, BOOTSLOT_SECTOR) != 0) {
        return fail(err, errlen, "the fallback's bytes do not match the candidate's");
    }
    return 0;
}

int bootslot_commit(struct bootslot *bs, char *err, size_t errlen)
{
    static uint8_t env[ENV_BYTES];
    uint32_t i;

    int consumed = 0;

    if (bootslot_read_env(bs, env, err, errlen) != 0) {
        return -1;
    }
    for (i = 0; i + 13 <= ENV_BYTES; i++) {
        if (memcmp(env + i, "\nnext_entry=", 12) != 0) {
            continue;
        }
        if (env[i + 12] == '\n') {
            consumed = 1;
        } else {
            return fail(err, errlen,
                        "an installed candidate has not booted; boot it "
                        "before committing");
        }
    }
    if (!consumed) {
        return fail(err, errlen,
                    "no consumed trial in the environment block; install and "
                    "boot a candidate before committing");
    }
    return env_edit(bs, "saved_entry", "candidate", NULL, err, errlen);
}
