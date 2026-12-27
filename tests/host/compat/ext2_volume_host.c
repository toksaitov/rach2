/*
 * ext2_volume_host.c: the kernel, the disk, the journal's model, the reader and
 * the judge that ext2_volume_host.h describes.
 */
#include "ext2_volume_host.h"
#include "../../../rach2/sys/proc/tgroup.h"
#include "command_host.h"
#include "fixdir_host.h"

int fails;

void check(int ok, const char *fmt, ...)
{
    __builtin_va_list ap;
    char text[256];

    if (ok) {
        return;
    }
    __builtin_va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    __builtin_va_end(ap);
    if (++fails <= 40) {
        printf("FAIL: %s\n", text);
    }
}

/* ---- the kernel around the driver ---- */

static struct tgroup group;
static const struct cred root_cred = {.refs = 1, .id = 1};
static struct fs_struct proc_fs; /* a creation takes its umask, 0 */
static process_t proc = {.tg = &group, .cred = &root_cred, .fs = &proc_fs};
struct percpu cpu_table[NR_CPUS] = {{.current = &proc}};

char records[RECORDS];

/** Print the panic's message and exit with status 3. */
void k_panic(const char *s)
{
    printf("ext2_volume_host: panic: %s\nrecords:\n%s", s, records);
    exit(3);
}

/** Keep the record, a line each, as many as fit. */
void klog(int level, const char *sys, const char *fmt, ...)
{
    __builtin_va_list ap;
    unsigned long used = strlen(records);

    (void)level;
    (void)sys;
    if (used + 200 < sizeof(records)) {
        __builtin_va_start(ap, fmt);
        vsnprintf(records + used, 198, fmt, ap);
        __builtin_va_end(ap);
        used += strlen(records + used);
        records[used] = '\n';
        records[used + 1] = 0;
    }
}

void klog_boot_progress_tick(void)
{}

long heap_left = -1, heap_asked;

/** Whether the next allocation is refused. */
static int heap_refuses(void)
{
    heap_asked++;
    if (heap_left == 0) {
        return 1;
    }
    heap_left -= heap_left > 0;
    return 0;
}

void *kmalloc(size_t size)
{
    return heap_refuses() ? 0 : malloc(size);
}

void *kzalloc(size_t size)
{
    return heap_refuses() ? 0 : calloc(1, size);
}

void kfree(void *p)
{
    free(p);
}

void *kalloc_pages(uint32_t count, uintptr_t *phys)
{
    if (phys) {
        *phys = 0;
    }
    return heap_refuses() ? 0 : malloc(4096ul * count);
}

void *kalloc_pages_try(uint32_t count, uintptr_t *phys)
{
    return kalloc_pages(count, phys);
}

/** The cache's own pages, which no row refuses. */
void *kalloc_cache_page(void)
{
    return malloc(4096);
}

void kfree_pages(void *p, uint32_t count)
{
    (void)count;
    free(p);
}

uint32_t kheap_region_pages(void)
{
    return KHEAP_FLOOR / 4096u;
}

uint32_t kheap_lacks(uint32_t share)
{
    (void)share;
    return 0;
}

void wait_queue_init(wait_queue_t *wq)
{
    memset(wq, 0, sizeof(*wq));
}

void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 0;
}

void wq_wake_all_deferred(wait_queue_t *wq, uint64_t *cpus)
{
    (void)wq;
    (void)cpus;
}

void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

/** A wait, which is a defect unless its condition holds: nobody else runs. */
int wq_wait_event(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    if (!cond(arg)) {
        k_panic("a wait that nothing ends");
    }
    return 0;
}

int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    return wq_wait_event(wq, cond, arg);
}

int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event(wq, cond, arg);
}

int vfs_ns_held_by_caller(void)
{
    return 0;
}

void vfs_ns_lock(struct vfs_mount *m)
{
    (void)m;
}

void vfs_ns_unlock(struct vfs_mount *m)
{
    (void)m;
}

void vfs_device_failed(block_device_t *d, uint64_t lba, int rc)
{
    (void)d;
    (void)lba;
    (void)rc;
}

void vfs_mount_flags_set(struct vfs_mount *m, uint32_t mask, uint32_t flags)
{
    m->flags = (m->flags & ~mask) | (flags & mask);
}

int vfs_mount_stop(struct vfs_mount *m, int error)
{
    int wrote = !(m->flags & VFS_MS_RDONLY);

    m->flags |= VFS_MS_RDONLY;
    m->write_error = m->write_error ? m->write_error : error;
    return wrote;
}

void vfs_wb_err_set(struct vfs_mount *m, int rc)
{
    (void)m;
    (void)rc;
}

void vfs_ino_err_set(struct vfs_mount *m, uint64_t ino, int rc)
{
    (void)m;
    (void)ino;
    (void)rc;
}

void vfs_given(struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    (void)ino;
}

int vfs_mount_gone(const struct vfs_mount *m)
{
    (void)m;
    return 0;
}

void vfs_ino_forget(struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    (void)ino;
}

int last_puts, last_puts_counted;

/** Count a last put of a removed inode, which nobody watches. */
void inotify_gone(struct vfs_mount *m, uint64_t ino)
{
    (void)ino;
    last_puts++;
    last_puts_counted += ext2_em_of(m)->writers != 0;
}

void filemap_evict_unlinked(struct vfs_mount *m, uint64_t ino, void *node)
{
    (void)m;
    (void)ino;
    (void)node;
}

int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
{
    (void)addr;
    (void)len;
    (void)write;
    return 1;
}

int64_t clock_now = 1000000000;

void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = clock_now;
    *nanoseconds = 0;
}

uint64_t tick_count(void)
{
    static uint64_t ticks = 0;

    return ++ticks;
}

uint32_t timer_now_us(void)
{
    return 0;
}

uint64_t arch_cycles(void)
{
    return 0;
}

uint64_t timer_cycles_us(uint64_t cycles)
{
    return cycles;
}

int timer_cycles_agree(void)
{
    return 1;
}

void sched_service_point(void)
{}

void sched_give_way(void)
{}

/** A reclaim finds memory: what `heap_left` refuses ends. */
void mem_balance(void)
{
    heap_left = heap_left == 0 ? -1 : heap_left;
}

uint32_t mem_reclaim_room(size_t frames)
{
    (void)frames;
    return 0;
}

/* ---- the volume ---- */

uint8_t *disk;
uint64_t disk_bytes;
long reads_left = -1, reads_made;
uint64_t bad_block;
int shots_of, shots_written, shot_count, shots_waited;
struct shot shots[SHOTS];

/** Read from the volume in memory, unless a row has this read fail. */
static int disk_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    reads_made++;
    if (reads_left == 0) {
        reads_left = -1; /* one read fails, and the next ones do not */
        return -EIO;
    }
    reads_left -= reads_left > 0;
    if ((lba + count) * 512 > disk_bytes ||
        (bad_block != 0 && lba / 8 <= bad_block && (lba + count - 1) / 8 >= bad_block)) {
        return -EIO;
    }
    memcpy(buf, disk + lba * 512, (unsigned long)count * 512);
    return 0;
}

/** Write to the volume in memory, and copy it when a row asks for that. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    (void)d;
    if ((lba + count) * 512 > disk_bytes) {
        return -EIO;
    }
    memcpy(disk + lba * 512, buf, (unsigned long)count * 512);
    if (shots_written && shot_count < SHOTS) {
        shots[shot_count].used = count;
        shots[shot_count].bytes = memory(disk_bytes);
        memcpy(shots[shot_count++].bytes, disk, disk_bytes);
    }
    return 0;
}

block_device_t dev = {
    .sector_size = 512, .flags = BLOCK_FAULT_SAFE, .read = disk_read, .write = disk_write};

int block_request(block_device_t *d, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? d->write(d, lba, count, data) : d->read(d, lba, count, data);
}

void *memory(unsigned long bytes)
{
    void *p = malloc(bytes);

    if (!p) {
        printf("ext2_volume_host: no memory\n");
        exit(1);
    }
    return p;
}

uint8_t *disk_copy(void)
{
    uint8_t *v = memory(disk_bytes);

    bcache_sync(&dev);
    memcpy(v, disk, disk_bytes);
    v[SB + 92] |= HAS_JOURNAL;
    return v;
}

/* ---- the journal's model, in place of ext2_tx.c ---- */

struct tx_model tx;
long leaves_left = -1, leaves_asked;
int leaves_new, leaves_error = -ENOMEM;
int tx_ended, tx_short, tx_none, tx_refused, tx_forgot, data_told;
int tx_loose, tx_noted, tx_waits, tx_holds;
uint32_t tx_writers;
static uint32_t tx_serial; /* the handles ended, never set back */
uint8_t *tx_watch;
struct ext2_mount *em;

/** Whether a block of the volume may change in no handle: the superblock's, for
 * the report of damage that a mount meets, which the driver makes at once. */
static int tx_outside(uint64_t blk)
{
    return blk == 1024 / em->block_size;
}

/** Compare the volume with `tx_watch`, when a row has set it, and count in
 * `tx_loose` the blocks that changed and are not the handle's, the superblock's
 * aside; `tx_watch` is the volume as it is now from then on. */
static void tx_compare(void)
{
    uint32_t bs = em->block_size, i;
    uint64_t blk;

    if (!tx_watch) {
        return;
    }
    bcache_sync(&dev);
    for (blk = 0; blk < disk_bytes / bs; blk++) {
        if (memcmp(tx_watch + blk * bs, disk + blk * bs, bs) == 0) {
            continue;
        }
        for (i = 0; i < tx.used && tx.blocks[i] != blk; i++) {
        }
        tx_loose += i == tx.used && !tx_outside(blk);
        memcpy(tx_watch + blk * bs, disk + blk * bs, bs);
    }
}

/** The end of a handle: what is changed by now is whole. */
static void tx_end_all(void)
{
    uint32_t changed = tx.used;

    tx_compare();
    tx_serial++;
    tx.used = tx.forgot = 0;
    if (em && !tx_holds) {
        ext2_held_drop(em, tx_serial);
    }
    tx_ended += changed != 0;
    if (changed && shots_of && tx_ended % shots_of == 0 && shot_count < SHOTS) {
        shots[shot_count].used = changed;
        shots[shot_count++].bytes = disk_copy();
    }
}

void shots_clear(void)
{
    while (shot_count > 0) {
        free(shots[--shot_count].bytes);
    }
    shots_waited = 0;
}

int ext2_tx_begin(struct ext2_mount *em, struct ext2_tx *t, uint32_t blocks, uint32_t revokes)
{
    t->em = 0;
    if (!em->journal) {
        return 0;
    }
    if (tx.depth++ == 0) {
        tx_writers = em->writers;
        tx_compare();
        tx.room = blocks;
        tx.revokes = revokes;
    }
    t->em = em;
    return 0;
}

/** A handle has the room it asks for. */
int ext2_tx_holds(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    (void)em;
    (void)blocks;
    (void)revokes;
    return 1;
}

int ext2_tx_more(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    (void)em;
    tx.room += blocks;
    tx.revokes += revokes;
    return 0;
}

/** Room that the handle has not is never the transaction's to give, so that a
 * release has as many ends as it can. */
int ext2_tx_room(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    if (!em->journal || (tx.room - tx.used >= blocks && tx.revokes - tx.forgot >= revokes)) {
        return 0;
    }
    if (tx.depth != 1) {
        tx_refused++;
        return -EIO;
    }
    tx_end_all();
    tx.room = blocks;
    tx.revokes = revokes;
    return 1;
}

void ext2_tx_end(struct ext2_tx *t)
{
    if (t->em && --tx.depth == 0) {
        tx_end_all();
    }
    t->em = 0;
}

int ext2_tx_access(struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    uint64_t first = ((uint64_t)b->blk * BCACHE_BLOCK_BYTES + at) / em->block_size;
    uint32_t i;
    int rc;

    (void)fresh;
    if (!em->journal) {
        return 0;
    }
    if (tx.depth == 0) {
        rc = tx_outside(((uint64_t)b->blk * BCACHE_BLOCK_BYTES + at) / em->block_size) ? 0 : -EIO;
        tx_none += rc != 0;
        return rc;
    }
    for (i = 0; leaves_new && i < tx.used && tx.blocks[i] != first; i++) {
    }
    if (!leaves_new || i == tx.used) {
        leaves_asked++;
        if (leaves_left == 0) {
            leaves_left = -1;
            return leaves_error;
        }
        leaves_left -= leaves_left > 0;
    }
    for (; len > 0;) {
        uint32_t take = em->block_size - (at & (em->block_size - 1));
        uint64_t blk = ((uint64_t)b->blk * BCACHE_BLOCK_BYTES + at) / em->block_size;

        for (i = 0; i < tx.used && tx.blocks[i] != blk; i++) {
        }
        if (i == tx.used) {
            if (tx.used == TX_BLOCKS || tx.used == tx.room) {
                tx_short++;
                return -ENOSPC;
            }
            tx.blocks[tx.used++] = blk;
        }
        take = take > len ? len : take;
        at += take;
        len -= take;
    }
    return 0;
}

int ext2_tx_dirty(struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len)
{
    (void)at;
    (void)len;
    if (!em->journal) {
        return 0;
    }
    bcache_dirty(b);
    return 1;
}

int ext2_tx_forget(struct ext2_mount *em, ext2_blk_t blk)
{
    (void)blk;
    if (!em->journal) {
        return 0;
    }
    if (tx.depth == 0) {
        tx_none++;
        return -EIO;
    }
    if (tx.forgot == tx.revokes) {
        tx_short++;
        return -ENOSPC;
    }
    tx.forgot++;
    tx_forgot++;
    return 0;
}

int ext2_tx_untake(struct ext2_mount *em, ext2_blk_t blk)
{
    (void)blk;
    if (em->journal && tx.depth == 0) {
        tx_none++;
        return -EIO;
    }
    return 0;
}

int ext2_tx_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    (void)n;
    (void)from;
    data_told += em->journal && len > 0;
    return 0;
}

/** Drop nothing: a removed file's data goes to the disk like any other. */
void ext2_tx_data_drop(struct ext2_mount *em, const struct ext2_node *n)
{
    (void)em;
    (void)n;
}

/** Nor the data of blocks that a file gives up. */
void ext2_tx_data_cut(struct ext2_mount *em, const struct ext2_node *n, ext2_blk_t blk,
                      uint32_t count)
{
    (void)em;
    (void)n;
    (void)blk;
    (void)count;
}

void ext2_tx_note(struct ext2_mount *em, struct ext2_node *n, int data)
{
    if (em->journal && tx.depth > 0) {
        tx_noted++;
        n->sync_tid = tx_serial + 1;
        n->datasync_tid = data ? n->sync_tid : n->datasync_tid;
    }
}

/** A handle is a transaction of its own, whose number its end gives. */
uint32_t ext2_tx_tid(const struct ext2_mount *em)
{
    return em->journal ? tx_serial + 1 : 0;
}

/** A wait inside a handle would be for that handle's own end, and one for a
 * handle that is still to come for nothing. */
int ext2_tx_wait(struct ext2_mount *em, uint32_t tid)
{
    if (em->journal && (tx.depth > 0 || tid > tx_serial)) {
        k_panic("a wait for a commit that cannot come");
    }
    if (em->journal) {
        tx_waits++;
        shots_waited = shot_count;
        ext2_held_drop(em, tx_serial); /* every handle so far is in the commit */
    }
    return 0;
}

/* ---- a reader of its own ---- */

uint32_t rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

uint32_t rd32(const uint8_t *p)
{
    return rd16(p) | rd16(p + 2) << 16;
}

void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

uint32_t v_block(const uint8_t *v)
{
    return 1024u << rd32(v + SB + 24);
}

uint8_t *v_inode(uint8_t *v, uint32_t ino)
{
    uint32_t bs = v_block(v), ipg = rd32(v + SB + 40), g = (ino - 1) / ipg;
    const uint8_t *gd = v + (uint64_t)(rd32(v + SB + 20) + 1) * bs + g * 32;

    return v + (uint64_t)rd32(gd + 8) * bs + (uint64_t)((ino - 1) % ipg) * rd16(v + SB + 88);
}

int v_taken(uint8_t *v, uint32_t ino, int clear)
{
    uint32_t bs = v_block(v), ipg = rd32(v + SB + 40), g = (ino - 1) / ipg, i = (ino - 1) % ipg;
    const uint8_t *gd = v + (uint64_t)(rd32(v + SB + 20) + 1) * bs + g * 32;
    uint8_t *at = v + (uint64_t)rd32(gd + 4) * bs + i / 8;
    int taken = *at >> (i % 8) & 1;

    if (clear) {
        *at = (uint8_t)(*at & ~(1u << (i % 8)));
    }
    return taken;
}

uint8_t *v_pointer(uint8_t *v, uint8_t *slot, uint32_t i)
{
    return i < 12 ? slot + 40 + i * 4
                  : v + (uint64_t)rd32(slot + 40 + 48) * v_block(v) + (i - 12) * 4;
}

/** The blocks of the orphan file of `v`, or 0 without one. */
uint32_t v_file_blocks(uint8_t *v)
{
    return rd32(v + SB + 92) & 0x1000 ? rd32(v_inode(v, rd32(v + SB + 640)) + 4) / v_block(v) : 0;
}

uint8_t *v_file_block(uint8_t *v, uint32_t i)
{
    uint8_t *slot = v_inode(v, rd32(v + SB + 640));

    return v + (uint64_t)rd32(v_pointer(v, slot, i)) * v_block(v);
}

int v_orphans(uint8_t *v, uint32_t *out, int cap, int *listed)
{
    uint32_t ino = rd32(v + SB + 232), i, j, bs = v_block(v);
    int n = 0, k;

    while (ino != 0) {
        if (n == cap || ino > rd32(v + SB + 0) || !v_taken(v, ino, 0)) {
            return -1;
        }
        out[n++] = ino;
        ino = rd32(v_inode(v, ino) + 20);
    }
    *listed = n;
    for (i = 0; i < v_file_blocks(v); i++) {
        const uint8_t *block = v_file_block(v, i);

        if (rd32(block + bs - 8) != 0x0b10ca04) {
            return -1;
        }
        for (j = 0; j < (bs - 8) / 4; j++) {
            ino = rd32(block + j * 4);
            if (ino == 0) {
                continue;
            }
            if (n == cap || ino > rd32(v + SB + 0) || !v_taken(v, ino, 0) ||
                rd32(v_inode(v, ino) + 20) != 0) {
                return -1;
            }
            out[n++] = ino;
        }
    }
    for (k = 0; k < n; k++) {
        for (j = 0; j < (uint32_t)k; j++) {
            if (out[j] == out[k]) {
                return -1;
            }
        }
    }
    return n;
}

/* ---- volumes and their judge ---- */

/** Read the file `path` whole into new memory, its length into `*bytes`. */
uint8_t *file_read(const char *path, uint64_t *bytes)
{
    void *f = fopen(path, "rb");
    uint8_t *p;

    if (!f || fseek(f, 0, 2) != 0) {
        printf("ext2_volume_host: %s did not open\n", path);
        exit(1);
    }
    *bytes = (uint64_t)ftell(f);
    p = memory(*bytes);
    if (fseek(f, 0, 0) != 0 || fread(p, 1, *bytes, f) != *bytes) {
        printf("ext2_volume_host: %s was not read\n", path);
        exit(1);
    }
    fclose(f);
    return p;
}

/** Write `v` to `path`, its blocks of zeros as holes. */
void file_write(const char *path, const uint8_t *v, uint64_t bytes)
{
    static const uint8_t zero[4096];
    void *f = fopen(path, "wb");
    uint64_t at;
    int ok = f != 0;

    for (at = 0; ok && at < bytes; at += 4096) {
        if (at + 4096 == bytes || memcmp(v + at, zero, 4096) != 0) {
            ok = fseek(f, (long)at, 0) == 0 && fwrite(v + at, 1, 4096, f) == 4096;
        }
    }
    if (!f || fclose(f) != 0 || !ok) {
        printf("ext2_volume_host: %s was not written\n", path);
        exit(1);
    }
}

int fsck(uint8_t *v, const char *flags, char *said, unsigned long size, int back)
{
    const char *path = fix_path("judged.img");
    const char *argv[] = {host_tool_path("e2fsck"), flags, path, 0};
    int rc;

    file_write(path, v, disk_bytes);
    said[0] = 0;
    rc = host_command(argv, 0, "/dev/null", said, size);
    if (back) {
        uint64_t bytes;
        uint8_t *after = file_read(path, &bytes);

        memcpy(v, after, disk_bytes);
        free(after);
    }
    return rc;
}

int sound(uint8_t *v, const char *what)
{
    char said[4096];
    int rc = fsck(v, "-fn", said, sizeof(said), 0);
    const char *last = strstr(said, "Pass 5: Checking group summary information\n");
    const char *sums = strstr(said, "descriptor checksums are invalid");

    check(rc == 0, "%s: e2fsck -fn says %d: %.180s", what, rc, last ? last + 43 : said);
    check(!sums, "%s: e2fsck -fn says: %.180s", what, sums);
    return rc == 0 && !sums;
}

int group_blocks, inode_bytes = 256;

uint8_t *volume_make(int block, const char *features, int file, int mib)
{
    const char *path = fix_path("made.img");
    char bs[16], size[16], ext[64], per[16], slot[16], out[2048];
    const char *argv[] = {host_tool_path("mke2fs"),
                          "-q",
                          "-F",
                          "-t",
                          "ext3",
                          "-b",
                          bs,
                          "-I",
                          slot,
                          "-N",
                          "512",
                          "-g",
                          per,
                          "-J",
                          block == 1024 ? "size=1" : "size=4",
                          "-O",
                          features,
                          "-E",
                          ext,
                          "-d",
                          fix_path("tree"),
                          path,
                          size,
                          0};
    uint8_t *v;

    snprintf(bs, sizeof(bs), "%d", block);
    snprintf(slot, sizeof(slot), "%d", inode_bytes);
    snprintf(size, sizeof(size), "%dM", mib);
    snprintf(per, sizeof(per), "%d", group_blocks ? group_blocks : block * 8);
    snprintf(ext, sizeof(ext), "orphan_file_size=%dk", (file ? file : 1) * block / 1024);
    remove(path);
    if (host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        printf("ext2_volume_host: mke2fs failed: %s\n", out);
        exit(1);
    }
    v = file_read(path, &disk_bytes);
    free(disk);
    disk = memory(disk_bytes);
    dev.sector_count = disk_bytes / 512;
    return v;
}

/* ---- a mount ---- */

uint32_t slow_crc(uint32_t crc, const uint8_t *p, uint32_t len)
{
    int i;

    while (len-- > 0) {
        crc ^= *p++;
        for (i = 0; i < 8; i++) {
            crc = crc >> 1 ^ (crc & 1 ? 0x82f63b78u : 0);
        }
    }
    return crc;
}

/** The CRC-16 of `len` bytes at `p` from `crc`, of the polynomial 0x8005
 * reflected. */
static uint32_t slow_crc16(uint32_t crc, const uint8_t *p, uint32_t len)
{
    int i;

    while (len-- > 0) {
        crc ^= *p++;
        for (i = 0; i < 8; i++) {
            crc = crc >> 1 ^ (crc & 1 ? 0xa001u : 0);
        }
    }
    return crc;
}

uint32_t slow_desc_crc16(const uint8_t *v, uint32_t g, const uint8_t *gd, uint32_t bytes)
{
    uint8_t number[4];

    wr32(number, g);
    return slow_crc16(
        slow_crc16(slow_crc16(slow_crc16(0xffff, v + SB + 104, 16), number, 4), gd, 30), gd + 32,
        bytes - 32);
}

struct vfs_mount mnt;
struct jbd2 journal;
long fault_heap = -1, fault_read = -1;

/** Set or clear the volume's `has_journal`, with the superblock's checksum. */
static void journal_named(int has)
{
    disk[SB + 92] = (uint8_t)((disk[SB + 92] & ~HAS_JOURNAL) | (has ? HAS_JOURNAL : 0));
    if (rd32(disk + SB + 100) & 0x400) {
        wr32(disk + SB + 1020, slow_crc(~0u, disk + SB, 1020));
    }
}

int volume_mount(const uint8_t *v, int end)
{
    int rc;

    records[0] = 0;
    memcpy(disk, v, disk_bytes);
    disk[SB + 58] |= 1; /* a journal's volume is not checked */
    journal_named(0);   /* the journal here is the model */
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    memset(&mnt, 0, sizeof(mnt));
    memset(&tx, 0, sizeof(tx));
    mnt.type = &vfs_ext4_type;
    mnt.dev = &dev;
    rc = vfs_ext4_type.mount(&mnt, &dev, 0, "errors=continue");
    if (rc != 0) {
        printf("ext2_volume_host: a volume did not mount: %d\n%s", rc, records);
        exit(1);
    }
    em = mnt.priv;
    if (em->mode != EXT2_MODE_RW) {
        em->mode = EXT2_MODE_RW; /* ext4 without a journal is only read */
        mnt.flags &= ~VFS_MS_RDONLY;
    }
    ext2_journal_model(em, &journal);
    heap_left = fault_heap;
    heap_asked = 0;
    reads_left = fault_read;
    reads_made = 0;
    rc = ext2_orphan_open(em);
    if (rc == 0 && end) {
        rc = ext2_orphan_end(em);
    }
    heap_left = -1;
    reads_left = -1;
    return rc;
}

void volume_unmount(void)
{
    ext2_orphan_close(em);
    ext2_journal_model(em, 0);
    (void)OPS->prepare_unmount(&mnt);
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
    bcache_sync(&dev);
    journal_named(1);
    em = 0;
}

/** Whether no regular file of the volume `v` has a byte that is not 0 past its
 * end in its last block, which a growth would read back. */
int tails_zero(uint8_t *v)
{
    uint32_t ino, bs = v_block(v), last = rd32(v + SB), at;

    for (ino = 11; ino <= last; ino++) {
        uint8_t *slot = v_inode(v, ino);
        uint32_t size = rd32(slot + 4), i = size / bs, blk = 0;

        if (!v_taken(v, ino, 0) || (rd16(slot) & 0170000) != 0100000 || size % bs == 0 ||
            rd32(slot + 108) != 0) {
            continue;
        }
        if (i < 12 || (i < 12 + bs / 4 && rd32(slot + 40 + 48) != 0)) {
            blk = rd32(v_pointer(v, slot, i));
        }
        for (at = size % bs; blk != 0 && at < bs; at++) {
            if (v[(uint64_t)blk * bs + at] != 0) {
                return 0;
            }
        }
    }
    return 1;
}

void recovered(const uint8_t *v, const char *what)
{
    uint32_t left[4];
    int listed, rc = volume_mount(v, 1);

    check(rc == 0, "%s: the end of the orphans: %d: %.120s", what, rc, records);
    check(em->orphans.noted == 0 && em->orphans.head == 0 && ext2_orphan_file_empty(em),
          "%s: orphans are left in memory: %.120s", what, records);
    check(!(em->state & EXT2_ERROR_FS), "%s: damage was reported: %.160s", what, records);
    volume_unmount();
    check(v_orphans(disk, left, 4, &listed) == 0, "%s: orphans are left on the volume", what);
    check(tails_zero(disk), "%s: a file has old bytes past its end", what);
    (void)sound(disk, what);
}
