/*
 * swapfile.c: the swap areas, which swapon(2) adds from a partition or a
 * file of Linux's swap format and swapoff(2) takes away, and their rows
 * of /proc/swaps.
 */

#include "swapfile.h"

#include "commit.h"
#include "kheap.h"
#include "mm.h"
#include "swap.h"
#include "../arch/arch.h"
#include "../block/block.h"
#include "../cmdline.h"
#include "../fs/devfs.h"
#include "../fs/fd.h"
#include "../fs/vfs.h"
#include "../klog.h"
#include "../lib/aes.h"
#include "../lib/kerrno.h"
#include "../lib/krandom.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../proc/mutex.h"
#include "../proc/process.h"
#include "../rtc.h"

/* Linux's swap header (include/linux/swap.h, union swap_header): the
 * signature in the last ten bytes of the first page, and from byte 1024 the
 * version, the last page, the bad pages and their list. */
#define HDR_MAGIC     "SWAPSPACE2"
#define HDR_MAGIC_LEN 10u
#define HDR_INFO      1024u
#define HDR_VERSION   (HDR_INFO + 0u)
#define HDR_LAST_PAGE (HDR_INFO + 4u)
#define HDR_NR_BAD    (HDR_INFO + 8u)
#define HDR_BADPAGES  (HDR_INFO + 4u * 3u + 16u + 16u + 4u * 117u)
#define HDR_MAX_BAD   ((PAGE_SIZE - HDR_MAGIC_LEN - HDR_BADPAGES) / 4u)

/* The most pages an area uses: what its slots and its entries can name. */
#define AREA_MOST_PAGES                                            \
    ((uint32_t)(((~(pte_t)PTE_FLAGS) / PAGE_SIZE) < SWAP_PAGE_MASK \
                    ? (~(pte_t)PTE_FLAGS) / PAGE_SIZE              \
                    : SWAP_PAGE_MASK))

/* What holds an area's partition or file while it is on. */
struct swap_file {
    int used;
    int partition; /* 1 for a block device, 0 for a file */
    char path[SWAP_PATH_MAX];
    /* A partition: its view and the claim of its sectors (devfs.h). */
    struct block_device *view;
    int claim;
    /* A file: its mount, node and open, and the description that reserves
     * it against writes, as an exec does, and its mount against a remount
     * read-only, as a writer does (`fd_ofd_access`). */
    struct vfs_mount *mnt;
    void *node;
    void *handle;
    struct open_file *wres;
};

/* The areas' files and their order, as Linux's swapon_mutex: held for a swapon
 * and for the steps of a swapoff before and after it reads the pages back, so
 * that a swapon waits for no swapoff (mm/swapfile.c). */
static struct mutex _swapon_mutex = {0,
                                     -1,
                                     0,
                                     {0}
#ifdef RACH2_LOCKDEP
                                     ,
                                     LOCKDEP_MAP_STATIC("swapon_mutex")
#endif
};

/* The swapoffs, one at a time, since each marks the address spaces it has
 * searched (`swap_area_drain`) and asks whether what is committed fits without
 * its area. Taken before `_swapon_mutex`. */
static struct mutex _swapoff_mutex = {0,
                                      -1,
                                      0,
                                      {0}
#ifdef RACH2_LOCKDEP
                                      ,
                                      LOCKDEP_MAP_STATIC("swapoff_mutex")
#endif
};

/* The areas' files, under `_swapon_mutex`. A slot's `used` changes, and its
 * path and kind go, under `_rows_lock` too, for the rows of /proc/swaps, which
 * wait for no swapoff. */
static struct swap_file _files[SWAP_AREAS];
static struct spinlock _rows_lock = SPINLOCK_INIT_NAMED("swap_rows");
static int _least_prio = -1; /* the next default priority is one below */
static int _crypt;           /* 1 when the AES code answers right, -1 when not, 0 before asked */

/** Read a little-endian word of the header. */
static uint32_t hdr_word(const uint8_t *h, uint32_t at)
{
    return (uint32_t)h[at] | ((uint32_t)h[at + 1u] << 8) | ((uint32_t)h[at + 2u] << 16) |
           ((uint32_t)h[at + 3u] << 24);
}

/** Let go of what `sf` holds and clear it. */
static void file_release(struct swap_file *sf)
{
    uint32_t flags;

    if (sf->partition) {
        devfs_window_release(sf->view, sf->claim);
    }
    if (sf->wres) {
        fd_ofd_unref(sf->wres);
    }
    if (sf->mnt) {
        vfs_desc_close(sf->mnt, sf->node, sf->handle);
    }
    flags = spin_lock_irqsave(&_rows_lock);
    k_memset(sf, 0, sizeof(*sf));
    sf->claim = -1;
    spin_unlock_irqrestore(&_rows_lock, flags);
}

/**
 * Take the partition whose node `st` describes for `sf`: its window's view,
 * with its sectors claimed, so that no mount or writer of the raw node
 * meets them while swap is on. 0; -ENODEV for no such device; -EINVAL for
 * a device that is no window or a loop device, whose transfers go through
 * a file system; -EROFS for a medium that refuses writes; -EBUSY for a
 * range a mount or another area holds.
 */
static int take_partition(struct swap_file *sf, const struct vfs_stat *st)
{
    struct block_device *view;
    int claim, rc = devfs_number_claim(st->rdev, &view, &claim);

    if (rc != 0) {
        return rc == -ENOENT ? -ENODEV : rc;
    }
    if (claim < 0 || (view->flags & BLOCK_CALLER_SYNC)) {
        rc = -EINVAL;
    } else if (view->flags & BLOCK_READ_ONLY) {
        rc = -EROFS;
    }
    if (rc != 0) {
        devfs_window_release(view, claim);
        return rc;
    }
    sf->partition = 1;
    sf->view = view;
    sf->claim = claim;
    return 0;
}

/** Put the bytes of the file `ref`, open as `handle`, on its medium: 0, or an
 * errno, also for bytes that a write-back lost and no sync has reported yet. */
static int sync_file(const struct vfs_ref *ref, void *handle)
{
    uint32_t seen, fs_seen, own;
    struct vfs_stat st;
    int rc = vfs_getattr(ref->mnt, ref->node, &st), kept;

    if (rc != 0) {
        return rc;
    }
    vfs_wb_err_sample(ref->mnt, &seen, &fs_seen);
    own = vfs_ino_err_sample(ref->mnt, st.ino);
    rc = vfs_fsync(ref->mnt, handle, &seen);
    kept = vfs_ino_err_check(ref->mnt, st.ino, &own);
    return vfs_sync_told(rc, kept);
}

/**
 * Take the regular file `ref` holds, locked, for `sf`: open it, reserve it
 * against writes, which then answer ETXTBSY as Linux answers them for a
 * swap file, and write out what its file system holds of it dirty, so that
 * no write-back of the file system lands on a slot after swap has written
 * it. The reservation counts as a writer of the mount, so that the mount
 * cannot be made read-only while swap writes the file's blocks, as Linux's
 * swapon holds its file open for writing. The mount and the node stay held
 * until the area goes. 0, -EINVAL on a type with no map of its blocks,
 * -EROFS through a mount that is read-only or that a remount is making so,
 * -ETXTBSY for a file open for writing, or the open's or the sync's error;
 * `ref` is the caller's to unlock and release on an error, and is taken
 * over on success.
 */
static int take_file(struct swap_file *sf, struct vfs_ref *ref)
{
    void *handle = NULL;
    struct open_file *wres;
    const struct vfs_mount *base = vfs_mount_base(ref->mnt);
    int rc;

    if (!base->type->ops->bmap || !base->dev || (base->dev->flags & BLOCK_CALLER_SYNC)) {
        return -EINVAL;
    }
    wres = fd_ofd_new();
    if (!wres) {
        return -ENOMEM;
    }
    rc = fd_ofd_access(wres, ref, 3 /* swap */);
    if (rc == 0) {
        rc = vfs_open_node(ref->mnt, ref->node, 2 /* O_RDWR */, &handle);
    }
    if (rc == 0) {
        rc = sync_file(ref, handle);
        if (rc != 0) {
            vfs_release(ref->mnt, handle);
        }
    }
    if (rc != 0) {
        fd_ofd_unref(wres);
        return rc;
    }
    vfs_desc_open(ref->mnt);
    sf->partition = 0;
    sf->mnt = ref->mnt;
    sf->node = ref->node;
    sf->handle = handle;
    sf->wres = wres;
    return 0;
}

/** Read the first page of the area `sf` holds into `page`: 0; -ENOMEM when the
 * read found no memory, by which swapon waits and runs again; or -EIO. */
static int read_header(const struct swap_file *sf, uint8_t *page)
{
    int32_t got;

    if (sf->partition) {
        got = block_request(sf->view, 0, 0, PAGE_SIZE / BLOCK_SECTOR_SIZE, page);
        return got == 0 || got == -ENOMEM ? got : -EIO;
    }
    got = vfs_read(sf->mnt, sf->handle, page, PAGE_SIZE, 0);
    return got == (int32_t)PAGE_SIZE ? 0 : got == -ENOMEM ? -ENOMEM : -EIO;
}

/**
 * Check the header `h` as Linux's read_swap_header does and give the pages
 * the area uses, `*pages`, the header's among them: at most its last page
 * plus one, the size of the partition or file in pages, `have`, and what
 * an entry can name, AREA_MOST_PAGES. -EINVAL without the signature, of
 * another version, with a last page past `have`, with too many bad pages or
 * one out of range.
 */
static int check_header(const uint8_t *h, uint64_t have, uint32_t *pages)
{
    uint32_t last, bad, i;
    uint64_t most;

    for (i = 0; i < HDR_MAGIC_LEN; i++) {
        if (h[PAGE_SIZE - HDR_MAGIC_LEN + i] != (uint8_t)HDR_MAGIC[i]) {
            break;
        }
    }
    if (i < HDR_MAGIC_LEN) {
        klog(KLOG_ERR, "swap", "on: no swap-space signature");
        return -EINVAL;
    }
    if (hdr_word(h, HDR_VERSION) != 1u) {
        klog(KLOG_ERR, "swap", "on: version %u, not 1", (unsigned)hdr_word(h, HDR_VERSION));
        return -EINVAL;
    }
    last = hdr_word(h, HDR_LAST_PAGE);
    bad = hdr_word(h, HDR_NR_BAD);
    most = (uint64_t)last + 1u;
    if (most > have) {
        klog(KLOG_ERR, "swap", "on: area shorter than its signature says");
        return -EINVAL;
    }
    if (most > AREA_MOST_PAGES) {
        klog(KLOG_WARN, "swap", "on: only %u of %lu pages are used", (unsigned)AREA_MOST_PAGES,
             (unsigned long)most);
        most = AREA_MOST_PAGES;
    }
    if (most < 2u || bad > HDR_MAX_BAD) {
        return -EINVAL;
    }
    for (i = 0; i < bad; i++) {
        uint32_t b = hdr_word(h, HDR_BADPAGES + 4u * i);

        if (b == 0 || b > last) {
            return -EINVAL;
        }
    }
    *pages = (uint32_t)most;
    return 0;
}

/* The `bmap` of `vfs_ops`. */
typedef int (*bmap_fn)(struct vfs_mount *mnt, void *node, uint32_t index, uint64_t *block,
                       uint32_t *size);

/* A swap file's blocks, as `page_find` goes through them. */
struct file_blocks {
    bmap_fn bmap;
    struct vfs_mount *mnt;
    void *node;
    uint32_t bs;  /* a block's bytes, at most a page's */
    uint32_t at;  /* the file's next block */
    uint32_t end; /* the block behind its last */
};

/**
 * Find the next page of swap in the file `f`, from its block `at` on: blocks
 * in a row that begin at a multiple of a page on the device. The buffer cache
 * writes a page there whole, so a block of another file in the same one would
 * take old bytes over what swap has written past the cache. 0 with the first
 * sector in `*lba` and `at` behind the page; 1 when the file has no more;
 * -EINVAL for a hole; or `bmap`'s error.
 */
static int page_find(struct file_blocks *f, uint64_t *lba)
{
    uint32_t per = PAGE_SIZE / f->bs, got = 0;
    uint64_t first = 0, b = 0;

    while (got < per) {
        int rc;

        if (f->end - f->at < per) {
            return 1;
        }
        rc = f->bmap(f->mnt, f->node, f->at + got, &b, &f->bs);
        if (rc != 0 || b == 0) {
            return rc != 0 ? rc : -EINVAL;
        }
        if (got == 0 && (b & (per - 1u)) == 0) {
            first = b;
            got = 1;
        } else if (got != 0 && b == first + got) {
            got++;
        } else {
            f->at += got != 0 ? got : 1u;
            got = 0;
        }
    }
    f->at += per;
    *lba = first * (f->bs / BLOCK_SECTOR_SIZE);
    return 0;
}

/** Add page `page`, at sector `lba`, to the runs of `a`, which has room for
 * `*cap`: 0 or -ENOMEM. */
static int runs_add(struct swap_area *a, uint32_t *cap, uint32_t page, uint64_t lba)
{
    struct swap_extent *last = a->extent_count ? &a->extents[a->extent_count - 1u] : NULL;

    if (last && last->page + last->pages == page &&
        last->lba + (uint64_t)last->pages * (PAGE_SIZE / BLOCK_SECTOR_SIZE) == lba) {
        last->pages++;
        return 0;
    }
    if (a->extent_count == *cap) {
        uint32_t more = *cap ? *cap * 2u : 16u;
        struct swap_extent *runs = kmalloc(more * sizeof(*runs));

        if (!runs) {
            return -ENOMEM;
        }
        if (a->extents) {
            k_memcpy(runs, a->extents, a->extent_count * sizeof(*runs));
            kfree(a->extents);
        }
        a->extents = runs;
        *cap = more;
    }
    a->extents[a->extent_count].page = page;
    a->extents[a->extent_count].pages = 1;
    a->extents[a->extent_count].lba = lba;
    a->extent_count++;
    return 0;
}

/**
 * Map the pages of `a` to the sectors of the swap file `sf`, of `bytes` bytes,
 * through its file system's map of blocks (`bmap`), into the runs of `a`, as
 * Linux's generic_swapfile_activate does: each page takes the next blocks of
 * the file that serve (`page_find`), so that where some do not, a page lies
 * further on in the file than its number says. The first gets the place of the
 * header's page or one behind it, and is not used. The pages for which no
 * blocks are left are marked in `a->map`, and swap never uses them. 0, -EINVAL
 * for a file with a hole, or -ENOMEM; on an error the runs are the caller's to
 * free with the area.
 */
static int map_file(const struct swap_file *sf, struct swap_area *a, uint64_t bytes)
{
    struct file_blocks f = {0, 0, 0, 0, 0, 0};
    uint32_t cap = 0, page;
    uint64_t b, lba = 0, blocks;
    int rc;

    f.mnt = sf->mnt->bind_of ? sf->mnt->bind_of : sf->mnt;
    f.bmap = f.mnt->type->ops->bmap;
    f.node = sf->node;
    rc = f.bmap(f.mnt, f.node, 0, &b, &f.bs);
    if (rc != 0) {
        return rc;
    }
    if (f.bs < BLOCK_SECTOR_SIZE || f.bs > PAGE_SIZE || (f.bs & (f.bs - 1u)) != 0) {
        return -EINVAL;
    }
    blocks = bytes / PAGE_SIZE * (PAGE_SIZE / f.bs);
    f.end = blocks < 0xFFFFFFFFu ? (uint32_t)blocks : 0xFFFFFFFFu;
    for (page = 0; rc == 0 && page < a->pages; page++) {
        rc = page_find(&f, &lba);
        if (rc == -EINVAL) {
            klog(KLOG_ERR, "swap", "on: %s: the file has holes", sf->path);
        } else if (rc == 1) {
            a->map[page] = SWAP_MAP_BAD;
            rc = 0;
        } else if (rc == 0 && a->map[page] != SWAP_MAP_BAD) {
            rc = runs_add(a, &cap, page, lba);
        }
    }
    return rc;
}

/** Free the tables of `a`, and wipe and free its key. */
static void area_free(struct swap_area *a)
{
    uint32_t words = (uint32_t)(((size_t)a->pages * sizeof(uint16_t) + PAGE_SIZE - 1) / PAGE_SIZE);

    if (a->map) {
        kfree_pages(a->map, words);
    }
    if (a->group) {
        kfree_pages(a->group, words);
    }
    kfree(a->extents);
    if (a->xts) {
        aes_xts_wipe(a->xts);
        kfree(a->xts);
    }
    k_memset(a, 0, sizeof(*a));
}

/* Pages each code encrypts to time it: 1/4 MiB. */
#define SPEED_PAGES 64

/**
 * Time the AES code in use over `SPEED_PAGES` pages of `page`, encrypted
 * in place with the key `xts`. MiB/s, or 0 when the clock did not move or
 * the run took past four seconds.
 */
static uint32_t crypt_speed(const struct aes_xts *xts, uint8_t *page)
{
    int64_t t0, ns;
    uint32_t i;

    t0 = rtc_monotonic_ns();
    for (i = 0; i < SPEED_PAGES; i++) {
        aes_xts_encrypt(xts, i, page, page, PAGE_SIZE);
    }
    ns = rtc_monotonic_ns() - t0;
    if (ns <= 0 || ns > (int64_t)0xffffffffu) {
        return 0;
    }
    /* 1/4 MiB in ns nanoseconds is 10^9 / 4 / ns MiB/s */
    return 250000000u / (uint32_t)ns;
}

/**
 * Log the speed of the code in use, and of the portable code too when
 * AES-NI is in use, as Linux logs its RAID code's speed at boot: what
 * encryption costs a page that swap writes or reads. Logs nothing when no
 * memory is free. Under swapon's lock, before any area has a key, so that
 * switching the code for the portable code's run touches no page.
 */
static void crypt_log(void)
{
    struct aes_xts *xts;
    uint8_t *page;
    uint32_t ni, ct;

    xts = kmalloc(sizeof(*xts));
    page = kmalloc(PAGE_SIZE);
    if (xts && page) {
        k_memset(page, 0, PAGE_SIZE);
        aes_xts_setkey(xts, page);
        ct = crypt_speed(xts, page);
        if (aes_ni()) {
            ni = ct;
            (void)aes_use_ni(0);
            ct = crypt_speed(xts, page);
            (void)aes_use_ni(1);
            klog(KLOG_INFO, "swap",
                 "crypt: XTS-AES-256 by AES-NI, its known answers right, %u MiB/s; the "
                 "portable code %u MiB/s",
                 ni, ct);
        } else {
            klog(KLOG_INFO, "swap",
                 "crypt: XTS-AES-256 by the portable code, its known answers right, %u MiB/s", ct);
        }
    }
    kfree(page);
    kfree(xts);
}

/**
 * Choose the AES code at the first swapon that encrypts, and check it
 * against its known answers (`aes_selftest`): AES-NI where `arch_aes_ni`
 * allows it, otherwise, or when AES-NI answers wrong, the portable code.
 * 0, or -EIO when no code answers right, so that no area takes a page it
 * could not read back. Under swapon's lock.
 */
static int crypt_ready(void)
{
    int rc;

    if (_crypt != 0) {
        return _crypt > 0 ? 0 : -EIO;
    }
    if (aes_use_ni(arch_aes_ni())) {
        rc = aes_selftest();
        if (rc != 0) {
            klog(KLOG_ERR, "swap",
                 "crypt: AES-NI gives wrong answer %d; the portable code takes over", rc);
            (void)aes_use_ni(0);
        }
    }
    if (!aes_ni()) {
        rc = aes_selftest();
        if (rc != 0) {
            klog(KLOG_ERR, "swap", "crypt: the portable AES gives wrong answer %d; swap is refused",
                 rc);
            _crypt = -1;
            return -EIO;
        }
    }
    _crypt = 1;
    crypt_log();
    return 0;
}

/**
 * Give the area `a` a key of its own from the kernel's random generator,
 * which is kept nowhere else and dies with the area, unless
 * `rach2.noswapcrypt` is on the boot line. 0, -ENOMEM, or `crypt_ready`'s
 * -EIO. In swapon's system call, as `krandom` needs.
 */
static int area_key(struct swap_area *a)
{
    uint8_t key[AES_XTS_KEY_LEN];
    int rc;

    if (kcmdline_has("rach2.noswapcrypt")) {
        return 0;
    }
    rc = crypt_ready();
    if (rc != 0) {
        return rc;
    }
    a->xts = kmalloc(sizeof(*a->xts));
    if (!a->xts) {
        return -ENOMEM;
    }
    krandom_bytes(key, sizeof(key));
    aes_xts_setkey(a->xts, key);
    k_memset(key, 0, sizeof(key));
    if (!krandom_is_trusted()) {
        klog(KLOG_WARN, "swap", "on: the key comes from boot timing, not hardware entropy");
    }
    return 0;
}

/**
 * Make the tables of the area at `index` from the header `h` of the partition
 * or file `sf`, whose size is `bytes`: the map with the header's page and the
 * bad pages marked, the slots' memory groups, the runs of pages on the device,
 * and the key (`area_key`). 0, or -EINVAL, -ENOMEM, -EIO, or the map's error,
 * with nothing made.
 */
static int area_make(int index, const struct swap_file *sf, const uint8_t *h, uint64_t bytes,
                     int prio)
{
    struct swap_area a;
    uint32_t pages, i, bad = 0, map_pages;
    int rc;

    k_memset(&a, 0, sizeof(a));
    rc = check_header(h, bytes / PAGE_SIZE, &pages);
    if (rc != 0) {
        return rc;
    }
    map_pages = (uint32_t)(((size_t)pages * sizeof(uint16_t) + PAGE_SIZE - 1) / PAGE_SIZE);
    a.pages = pages;
    a.map = kalloc_pages(map_pages, NULL);
    if (!a.map) {
        return -ENOMEM;
    }
    a.group = kalloc_pages(map_pages, NULL);
    if (!a.group) {
        area_free(&a);
        return -ENOMEM;
    }
    k_memset(a.map, 0, (size_t)map_pages * PAGE_SIZE);
    k_memset(a.group, 0, (size_t)map_pages * PAGE_SIZE);
    a.map[0] = SWAP_MAP_BAD;
    for (i = 0; i < hdr_word(h, HDR_NR_BAD); i++) {
        uint32_t b = hdr_word(h, HDR_BADPAGES + 4u * i);

        if (b < pages) {
            a.map[b] = SWAP_MAP_BAD;
        }
    }
    if (sf->partition) {
        a.extents = kmalloc(sizeof(*a.extents));
        if (!a.extents) {
            area_free(&a);
            return -ENOMEM;
        }
        a.extents[0].page = 0;
        a.extents[0].pages = pages;
        a.extents[0].lba = 0;
        a.extent_count = 1;
        a.dev = sf->view;
    } else {
        rc = map_file(sf, &a, bytes);
        if (rc != 0) {
            area_free(&a);
            return rc;
        }
        a.dev = vfs_mount_base(sf->mnt)->dev;
    }
    for (i = 0; i < pages; i++) {
        bad += a.map[i] == SWAP_MAP_BAD;
    }
    a.usable = pages - bad;
    if (a.usable == 0) {
        area_free(&a);
        return -EINVAL;
    }
    a.cursor = 1;
    a.prio = prio;
    rc = area_key(&a);
    if (rc != 0) {
        area_free(&a);
        return rc;
    }
    swap_areas[index] = a;
    return 0;
}

/** Whether `ref` names what an area in use holds: its partition's device or
 * its file. The index, or -1. Under `_swapon_mutex`, which keeps an area and
 * with it the claim that keeps its view. */
static int area_of(const struct vfs_ref *ref, const struct vfs_stat *st)
{
    int i;

    for (i = 0; i < SWAP_AREAS; i++) {
        const struct swap_file *sf = &_files[i];

        if (!sf->used) {
            continue;
        }
        if (sf->partition && (st->mode & 0170000u) == 0060000u) {
            if (devfs_number_view(st->rdev) == sf->view) {
                return i;
            }
        } else if (!sf->partition && vfs_mount_base(ref->mnt) == vfs_mount_base(sf->mnt) &&
                   ref->node == sf->node) {
            return i;
        }
    }
    return -1;
}

/**
 * Take what `path` names for `sf`, a cleared record, unless an area has it, and
 * give its size in bytes in `*bytes`. 0 or `swap_on`'s errno, with what `sf`
 * took by then for `file_release`.
 */
static int take_path(struct swap_file *sf, const char *path, uint64_t *bytes)
{
    struct vfs_ref ref;
    struct vfs_stat st;
    int rc = vfs_resolve(0, path, 0, &ref, 0, 0);

    if (rc != 0) {
        return rc;
    }
    vfs_node_lock(&ref);
    rc = vfs_getattr(ref.mnt, ref.node, &st);
    if (rc == 0 && area_of(&ref, &st) >= 0) {
        rc = -EBUSY;
    }
    if (rc == 0 && (st.mode & 0170000u) == 0060000u) {
        rc = take_partition(sf, &st);
        if (rc == 0) {
            st.size = block_sectors(sf->view) * BLOCK_SECTOR_SIZE;
        }
    } else if (rc == 0 && (st.mode & 0170000u) != 0100000u) {
        rc = -EINVAL;
    } else if (rc == 0) {
        rc = take_file(sf, &ref);
        if (rc == 0) {
            vfs_leave(ref.mnt); /* the open keeps the mount; the node's hold moved to it */
            vfs_node_unlock(&ref);
            *bytes = st.size;
            return 0;
        }
    }
    vfs_node_unlock(&ref);
    vfs_ref_release(&ref);
    *bytes = st.size;
    return rc;
}

int swap_on(const char *path, int flags)
{
    struct swap_file *sf;
    uint8_t *page = NULL;
    uint64_t bytes = 0;
    uint32_t irq;
    int index, rc, prio;

    if (flags & ~(SWAP_FLAG_PREFER | SWAP_FLAG_PRIO_MASK | SWAP_FLAG_DISCARD |
                  SWAP_FLAG_DISCARD_ONCE | SWAP_FLAG_DISCARD_PAGES)) {
        return -EINVAL;
    }
    mutex_lock(&_swapon_mutex);
    rc = swap_setup();
    if (rc != 0) {
        mutex_unlock(&_swapon_mutex);
        return rc;
    }
    for (index = 0; index < SWAP_AREAS && _files[index].used; index++) {
    }
    if (index == SWAP_AREAS) {
        mutex_unlock(&_swapon_mutex);
        return -EPERM; /* Linux's answer once MAX_SWAPFILES are on */
    }
    sf = &_files[index];
    k_memset(sf, 0, sizeof(*sf));
    sf->claim = -1;
    k_strncpy(sf->path, path, sizeof(sf->path));
    sf->path[sizeof(sf->path) - 1] = '\0';
    rc = take_path(sf, path, &bytes);
    if (rc == 0) {
        page = kalloc_pages(1, NULL);
        rc = page ? read_header(sf, page) : -ENOMEM;
    }
    prio = (flags & SWAP_FLAG_PREFER) ? (flags & SWAP_FLAG_PRIO_MASK) : _least_prio - 1;
    if (rc == 0) {
        rc = area_make(index, sf, page, bytes, prio);
    }
    if (page) {
        kfree_pages(page, 1);
    }
    if (rc != 0) {
        file_release(sf);
        mutex_unlock(&_swapon_mutex);
        return rc;
    }
    if (!(flags & SWAP_FLAG_PREFER)) {
        _least_prio = prio;
    }
    irq = spin_lock_irqsave(&_rows_lock);
    sf->used = 1;
    spin_unlock_irqrestore(&_rows_lock, irq);
    swap_area_publish(index);
    klog(KLOG_INFO, "swap", "on: %s, %lu KiB, priority %d, %u runs, %s", sf->path,
         (unsigned long)swap_areas[index].usable * (PAGE_SIZE / 1024u), prio,
         (unsigned)swap_areas[index].extent_count,
         swap_areas[index].xts ? "encrypted" : "not encrypted");
    mutex_unlock(&_swapon_mutex);
    return 0;
}

/**
 * Find the area whose device or file `path` names, once what is committed fits
 * without it, as Linux's swapoff asks first (security_vm_enough_memory_mm),
 * which only overcommit 2 refuses: its index, or `swap_off`'s errno.
 */
static int off_find(const char *path)
{
    struct vfs_ref ref;
    struct vfs_stat st;
    int index = -1, rc;

    mutex_lock(&_swapon_mutex);
    rc = vfs_resolve(0, path, 0, &ref, 0, 0);
    if (rc == 0) {
        rc = vfs_getattr(ref.mnt, ref.node, &st);
        index = rc == 0 ? area_of(&ref, &st) : -1;
        vfs_ref_release(&ref);
    }
    if (rc == 0 && index < 0) {
        rc = -EINVAL;
    }
    if (rc == 0) {
        rc = commit_check(current_proc && current_proc->mm ? &current_proc->mm->vm : NULL,
                          swap_areas[index].usable, 0);
    }
    mutex_unlock(&_swapon_mutex);
    return rc ? rc : index;
}

int swap_off(const char *path)
{
    int index, rc;

    mutex_lock(&_swapoff_mutex);
    index = off_find(path);
    rc = index < 0 ? index : swap_area_drain(index);
    if (rc == 0) {
        struct swap_area a;

        mutex_lock(&_swapon_mutex);
        a = swap_areas[index];
        swap_area_forget(index);
        if (a.prio < 0) {
            _least_prio++;
        }
        area_free(&a);
        klog(KLOG_INFO, "swap", "off: %s", _files[index].path);
        file_release(&_files[index]);
        mutex_unlock(&_swapon_mutex);
    }
    mutex_unlock(&_swapoff_mutex);
    return rc;
}

int swap_area_row(int i, struct swap_row *row)
{
    const struct swap_area *a;
    uint32_t flags;
    int used;

    if (i < 0 || i >= SWAP_AREAS) {
        return 0;
    }
    a = &swap_areas[i];
    flags = spin_lock_irqsave(&_rows_lock);
    used = _files[i].used;
    if (used) {
        k_memcpy(row->path, _files[i].path, sizeof(row->path));
        row->partition = _files[i].partition;
        row->size_kib = (uint64_t)a->usable * (PAGE_SIZE / 1024u);
        row->used_kib = (uint64_t)a->inuse * (PAGE_SIZE / 1024u);
        row->prio = a->prio;
    }
    spin_unlock_irqrestore(&_rows_lock, flags);
    return used;
}
