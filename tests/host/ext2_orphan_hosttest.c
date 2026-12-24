/*
 * ext2_orphan_hosttest.c: the orphans of rach2/sys/fs/ext2_orphan.c, on the
 * list and in the orphan file, at work and at a mount, under the ext2 driver on
 * volumes of ext3 that the host's mke2fs makes.
 *
 * host-tools: mke2fs debugfs e2fsck
 * host-deps: tests/host/compat/command_host.c tests/host/compat/fixdir_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/ext2xattr.c rach2/sys/fs/posixacl.c
 * host-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * host-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * host-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * host-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * host-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * host-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * host-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * host-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * host-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * host-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * host-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c rach2/sys/fs/fatcommon.c
 * host-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * host-deps: tests/host/compat/buffer_kernel.c
 * host-deps: tests/host/compat/blockmax_host.c
 * host-deps: tests/host/compat/pressure_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/frames_host.c tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/kirq_on.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/fsize_none.c tests/host/compat/spin_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/dcache_none.c tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/filemap_none.c
 * host-deps: tests/host/compat/jbd2_abort_host.c
 *
 * The test has a model of the journal in place of ext2_tx.c: a handle counts
 * the blocks it changes against the room it asked for, and its end is a moment
 * at which the machine may stop, since a commit holds whole handles. At each
 * such moment the volume is copied. A reader of the test's own, which shares no
 * code with the driver, says which orphans the copy names, and they must be
 * those the test expects. A copy is then mounted, its orphans are ended, with a
 * stop after each handle there too, and `e2fsck -fn` must find nothing to say.
 * e2fsck also ends the orphans of some copies itself, as the judge of the
 * format.
 *
 * The groups run alone with --NAME-only: work, cuts, full, sums, list, file and
 * faults.
 * The test includes no hosted header, as ext2_hosttest.c does not.
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/proc/tgroup.h"
#include "command_host.h"
#include "fixdir_host.h"

extern int printf(const char *fmt, ...);
extern int snprintf(char *s, unsigned long n, const char *fmt, ...);
extern int vsnprintf(char *s, unsigned long n, const char *fmt, __builtin_va_list ap);
extern int mkdir(const char *path, unsigned mode);
extern int symlink(const char *target, const char *path);
extern int remove(const char *path);
extern int setenv(const char *name, const char *value, int overwrite);
extern void exit(int status);
extern void *fopen(const char *path, const char *mode);
extern int fseek(void *f, long off, int whence);
extern long ftell(void *f);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);
extern char *strstr(const char *s, const char *needle);
extern unsigned long strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern int strncmp(const char *a, const char *b, unsigned long n);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);
extern void *malloc(unsigned long n);
extern void *calloc(unsigned long n, unsigned long size);
extern void free(void *p);

static int fails;

/** Count and print a failed row. */
static void check(int ok, const char *fmt, ...)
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
static process_t proc = {.tg = &group, .cred = &root_cred};
struct percpu cpu_table[NR_CPUS] = {{.current = &proc}};

/* The records since a row last emptied them. */
static char records[4096];

/** Print the panic's message and exit with status 3. */
void k_panic(const char *s)
{
    printf("ext2_orphan_hosttest: panic: %s\nrecords:\n%s", s, records);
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

/* The allocations that may still succeed, or -1 for all, and those asked. */
static long heap_left = -1, heap_asked;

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

void vfs_given(struct vfs_mount *m)
{
    (void)m;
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

void filemap_evict_unlinked(struct vfs_mount *m, uint64_t ino, void *node)
{
    (void)m;
    (void)ino;
    (void)node;
}

int vm_prefault_range(uintptr_t addr, uintptr_t len, int write)
{
    (void)addr;
    (void)len;
    (void)write;
    return 1;
}

void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = 1000000000;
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

void mem_balance(void)
{}

uint32_t mem_reclaim_room(size_t frames)
{
    (void)frames;
    return 0;
}

/* ---- the volume ---- */

/* The device's bytes, and the reads of it that may still succeed, -1 for all,
 * and those made. */
static uint8_t *disk;
static uint64_t disk_bytes;
static long reads_left = -1, reads_made;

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
    if ((lba + count) * 512 > disk_bytes) {
        return -EIO;
    }
    memcpy(buf, disk + lba * 512, (unsigned long)count * 512);
    return 0;
}

/** Write to the volume in memory. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    (void)d;
    if ((lba + count) * 512 > disk_bytes) {
        return -EIO;
    }
    memcpy(disk + lba * 512, buf, (unsigned long)count * 512);
    return 0;
}

static block_device_t dev = {
    .sector_size = 512, .flags = BLOCK_FAULT_SAFE, .read = disk_read, .write = disk_write};

int block_request(block_device_t *d, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? d->write(d, lba, count, data) : d->read(d, lba, count, data);
}

#define SB          1024 /* the superblock's place on the volume */
#define HAS_JOURNAL 4    /* the bit of its compatible features, at 92 */

/* A volume at a moment the machine may stop. */
struct shot {
    uint8_t *bytes;
};

/** Memory that a test cannot go on without. */
static void *memory(unsigned long bytes)
{
    void *p = malloc(bytes);

    if (!p) {
        printf("ext2_orphan_hosttest: no memory\n");
        exit(1);
    }
    return p;
}

/** The mounted volume as a stop now would leave it, from malloc. */
static uint8_t *disk_copy(void)
{
    uint8_t *v = memory(disk_bytes);

    bcache_sync(&dev);
    memcpy(v, disk, disk_bytes);
    v[SB + 92] |= HAS_JOURNAL;
    return v;
}

/* ---- the journal's model, in place of ext2_tx.c ---- */

#define TX_BLOCKS 256

/* The caller's handle: how deep it is joined, the blocks and the releases it
 * asked room for, and the blocks it changed and the number it released. */
static struct {
    int depth;
    uint32_t room, used, revokes, forgot;
    uint64_t blocks[TX_BLOCKS];
} tx;

/* The handles ended that changed a block, since a row last set it to 0; those
 * that asked for too little room, and the changes made in none; the rounds of a
 * release refused to a handle that is shared; the copies made at the ends of
 * handles, of one in `shots_of`, or of none for 0. */
static int tx_ended, tx_short, tx_none, tx_refused;
static int tx_forgot; /* the blocks released as metadata */
static int shots_of, shot_count;
#define SHOTS 512
static struct shot shots[SHOTS];

static struct ext2_mount *em; /* the mounted volume */

/** The end of a handle: what is changed by now is whole. */
static void tx_end_all(void)
{
    int changed = tx.used != 0;

    tx.used = tx.forgot = 0;
    tx_ended += changed;
    if (changed && shots_of && tx_ended % shots_of == 0 && shot_count < SHOTS) {
        shots[shot_count++].bytes = disk_copy();
    }
}

/** Forget the copies. */
static void shots_clear(void)
{
    while (shot_count > 0) {
        free(shots[--shot_count].bytes);
    }
}

int ext2_tx_begin(struct ext2_mount *em, struct ext2_tx *t, uint32_t blocks, uint32_t revokes)
{
    t->em = 0;
    if (!em->journal) {
        return 0;
    }
    if (tx.depth++ == 0) {
        tx.room = blocks;
        tx.revokes = revokes;
    }
    t->em = em;
    return 0;
}

int ext2_tx_more(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    (void)em;
    tx.room += blocks;
    tx.revokes += revokes;
    return 0;
}

/** Whether a block of the volume may change in no handle: the superblock's, for
 * the report of damage that a mount meets, which the driver makes at once. */
static int tx_outside(uint64_t blk)
{
    return blk == 1024 / em->block_size;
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

/* The files whose tails were given to a commit. */
static int data_told;

int ext2_tx_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    (void)n;
    (void)from;
    data_told += em->journal && len > 0;
    return 0;
}

void ext2_tx_note(struct ext2_mount *em, struct ext2_node *n, int data)
{
    (void)em;
    (void)n;
    (void)data;
}

int ext2_tx_wait(struct ext2_mount *em, uint32_t tid)
{
    (void)em;
    (void)tid;
    return 0;
}

/* ---- a reader of its own ---- */

/** The 16 bits at `p`. */
static uint32_t rd16(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

/** The 32 bits at `p`. */
static uint32_t rd32(const uint8_t *p)
{
    return rd16(p) | rd16(p + 2) << 16;
}

/** Store `v` in the 32 bits at `p`. */
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/** The block size of the volume `v`. */
static uint32_t v_block(const uint8_t *v)
{
    return 1024u << rd32(v + SB + 24);
}

/** The slot of inode `ino` in the volume `v`. */
static uint8_t *v_inode(uint8_t *v, uint32_t ino)
{
    uint32_t bs = v_block(v), ipg = rd32(v + SB + 40), g = (ino - 1) / ipg;
    const uint8_t *gd = v + (uint64_t)(rd32(v + SB + 20) + 1) * bs + g * 32;

    return v + (uint64_t)rd32(gd + 8) * bs + (uint64_t)((ino - 1) % ipg) * rd16(v + SB + 88);
}

/** Whether inode `ino` is taken in its bitmap; with `clear` it is freed
 * there. */
static int v_taken(uint8_t *v, uint32_t ino, int clear)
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

/** The place in the volume `v` where the pointer to block `i` of the inode in
 * `slot` stands, in the slot or in its first indirect block. */
static uint8_t *v_pointer(uint8_t *v, uint8_t *slot, uint32_t i)
{
    return i < 12 ? slot + 40 + i * 4
                  : v + (uint64_t)rd32(slot + 40 + 48) * v_block(v) + (i - 12) * 4;
}

/** The blocks of the orphan file of `v`, or 0 without one. */
static uint32_t v_file_blocks(uint8_t *v)
{
    return rd32(v + SB + 92) & 0x1000 ? rd32(v_inode(v, rd32(v + SB + 640)) + 4) / v_block(v) : 0;
}

/** Block `i` of the orphan file of `v`. */
static uint8_t *v_file_block(uint8_t *v, uint32_t i)
{
    uint8_t *slot = v_inode(v, rd32(v + SB + 640));

    return v + (uint64_t)rd32(v_pointer(v, slot, i)) * v_block(v);
}

/** The orphans the volume `v` names, each once: `listed` of them from the list
 * into `out` in its order, then those of the file. Their count, or -1 for a
 * list or a file that is not whole. */
static int v_orphans(uint8_t *v, uint32_t *out, int cap, int *listed)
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
static uint8_t *file_read(const char *path, uint64_t *bytes)
{
    void *f = fopen(path, "rb");
    uint8_t *p;

    if (!f || fseek(f, 0, 2) != 0) {
        printf("ext2_orphan_hosttest: %s did not open\n", path);
        exit(1);
    }
    *bytes = (uint64_t)ftell(f);
    p = memory(*bytes);
    if (fseek(f, 0, 0) != 0 || fread(p, 1, *bytes, f) != *bytes) {
        printf("ext2_orphan_hosttest: %s was not read\n", path);
        exit(1);
    }
    fclose(f);
    return p;
}

/** Write `v` to `path`, its blocks of zeros as holes. */
static void file_write(const char *path, const uint8_t *v, uint64_t bytes)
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
        printf("ext2_orphan_hosttest: %s was not written\n", path);
        exit(1);
    }
}

/** Run e2fsck with `flags` on the volume `v` and have its words in `said`: its
 * exit status. With `back` the volume it leaves is read back into `v`. */
static int fsck(uint8_t *v, const char *flags, char *said, unsigned long size, int back)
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

/** Whether e2fsck finds nothing wrong with the volume `v`. */
static int sound(uint8_t *v, const char *what)
{
    char said[4096];
    int rc = fsck(v, "-fn", said, sizeof(said), 0);
    const char *last = strstr(said, "Pass 5: Checking group summary information\n");

    check(rc == 0, "%s: e2fsck -fn says %d: %.180s", what, rc, last ? last + 43 : said);
    return rc == 0;
}

/* The files of the tree: small ones, one with an indirect block, a hole. And
 * the pieces of the wide one, 4 MiB apart, each with a pointer block to itself
 * for blocks of 1 KiB and of 4 KiB. */
#define FILES  24
#define PIECES 60

/** Make the wide file of the tree. */
static void tree_wide(void)
{
    void *f = fopen(fix_path("tree/wide"), "wb");
    int i, ok = f != 0;

    for (i = 0; ok && i < PIECES; i++) {
        ok = fseek(f, i * 4194304L, 0) == 0 && fwrite("piece", 1, 5, f) == 5;
    }
    if (!ok || fclose(f) != 0) {
        printf("ext2_orphan_hosttest: the wide file was not made\n");
        exit(1);
    }
}

/** Make the tree the volumes hold: FILES files and the wide one, `many` empty
 * ones, a link that fits its inode and a long one, a directory. */
static void tree_make(int many)
{
    static char bytes[200000];
    char path[256], target[200];
    int i;

    mkdir(fix_path("tree"), 0755);
    for (i = 0; i < (int)sizeof(bytes); i++) {
        bytes[i] = (char)('a' + i % 23);
    }
    for (i = 0; i < FILES + many; i++) {
        void *f;
        unsigned long size = i >= FILES ? 0 : i % 4 == 0 ? 5000 + i * 7 : i % 4 == 1 ? 100000 : i;

        snprintf(path, sizeof(path), "%s/%s%d", fix_path("tree"), i < FILES ? "f" : "m",
                 i < FILES ? i : i - FILES);
        f = fopen(path, "wb");
        if (!f || (i % 8 == 3 && i < FILES && fseek(f, 150000, 0) != 0) ||
            fwrite(bytes, 1, size, f) != size || fclose(f) != 0) {
            printf("ext2_orphan_hosttest: the tree was not made\n");
            exit(1);
        }
    }
    tree_wide();
    memset(target, 'x', sizeof(target));
    target[sizeof(target) - 1] = 0;
    snprintf(path, sizeof(path), "%s/slow", fix_path("tree"));
    i = symlink(target, path);
    snprintf(path, sizeof(path), "%s/fast", fix_path("tree"));
    i |= symlink("f0", path);
    snprintf(path, sizeof(path), "%s/dir", fix_path("tree"));
    if (i != 0 || mkdir(path, 0755) != 0) {
        printf("ext2_orphan_hosttest: the tree was not made\n");
        exit(1);
    }
}

static int group_blocks; /* of the next volume made, or 0 for all it can have */

/** A volume of `mib` MiB of the tree, with blocks of `block` bytes, the
 * features `features` beside ext3's and an orphan file of `file` blocks. It
 * becomes the size of the disk. */
static uint8_t *volume_make(int block, const char *features, int file, int mib)
{
    const char *path = fix_path("made.img");
    char bs[16], size[16], ext[64], per[16], out[2048];
    const char *argv[] = {host_tool_path("mke2fs"),
                          "-q",
                          "-F",
                          "-t",
                          "ext3",
                          "-b",
                          bs,
                          "-I",
                          "256",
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
    snprintf(size, sizeof(size), "%dM", mib);
    snprintf(per, sizeof(per), "%d", group_blocks ? group_blocks : block * 8);
    snprintf(ext, sizeof(ext), "orphan_file_size=%dk", (file ? file : 1) * block / 1024);
    remove(path);
    if (host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        printf("ext2_orphan_hosttest: mke2fs failed: %s\n", out);
        exit(1);
    }
    v = file_read(path, &disk_bytes);
    free(disk);
    disk = memory(disk_bytes);
    dev.sector_count = disk_bytes / 512;
    return v;
}

/* ---- a mount ---- */

/** The CRC-32C of `len` bytes at `p` from `crc`, a bit at a time. */
static uint32_t slow_crc(uint32_t crc, const uint8_t *p, uint32_t len)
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

static struct vfs_mount mnt;
static struct jbd2 journal; /* its address alone counts here */

#define OPS (vfs_ext2_type.ops)

/* The allocations and the reads that succeed in the two calls below before one
 * fails, or -1 for all. */
static long fault_heap = -1, fault_read = -1;

/** Mount the volume `v`, which was not unmounted, as its journal has left it.
 * Its orphans are read, and with `end` ended. What the two calls answer. */
static int volume_mount(const uint8_t *v, int end)
{
    int rc;

    records[0] = 0;
    memcpy(disk, v, disk_bytes);
    disk[SB + 58] |= 1;                     /* a journal's volume is not checked */
    disk[SB + 92] &= (uint8_t)~HAS_JOURNAL; /* the journal here is the model */
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    memset(&mnt, 0, sizeof(mnt));
    memset(&tx, 0, sizeof(tx));
    mnt.type = &vfs_ext2_type;
    mnt.dev = &dev;
    rc = vfs_ext2_type.mount(&mnt, &dev, 0, "errors=continue");
    if (rc != 0) {
        printf("ext2_orphan_hosttest: a volume did not mount: %d\n%s", rc, records);
        exit(1);
    }
    em = mnt.priv;
    if (em->mode != EXT2_MODE_RW) {
        em->mode = EXT2_MODE_RW; /* blocks of 1 KiB, and checksums */
        mnt.flags &= ~VFS_MS_RDONLY;
    }
    if (rd32(v + SB + 100) & 0x400) {
        em->csum.on = 1;
        em->csum.seed = slow_crc(~0u, v + SB + 104, 16); /* the volume's UUID */
    }
    em->journal = &journal;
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

/** Unmount, all files closed, and leave the volume in `disk`. */
static void volume_unmount(void)
{
    ext2_orphan_close(em);
    em->journal = 0;
    (void)OPS->prepare_unmount(&mnt);
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
    bcache_sync(&dev);
    disk[SB + 92] |= HAS_JOURNAL;
    em = 0;
}

/** Whether no regular file of the volume `v` has a byte that is not 0 past its
 * end in its last block, which a growth would read back. */
static int tails_zero(uint8_t *v)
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

/** Mount the copy `v` after a stop, end its orphans, and judge what is left: no
 * orphan named, nothing in memory, no old byte past a file's end, a sound
 * volume. */
static void recovered(const uint8_t *v, const char *what)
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

/* ---- the files of a mounted volume ---- */

/* What a file is: as made, cut in half, or without a name and open. */
#define F_WHOLE 0
#define F_HALF  1
#define F_GONE  2
#define F_FREED 3

struct file {
    char name[16];
    struct ext2_node *n;
    int is;
};

/** Hold the file `name` of the root. */
static void file_hold(struct file *f, const char *name)
{
    void *node = 0;
    int rc = OPS->lookup(&mnt, mnt.root, name, &node);

    snprintf(f->name, sizeof(f->name), "%s", name);
    f->n = node;
    f->is = F_WHOLE;
    if (rc != 0) {
        printf("ext2_orphan_hosttest: %s was not found: %d\n", name, rc);
        exit(1);
    }
}

/** `ext2_orphan_add` of the file, whose table block the handle has or not: the
 * blocks it takes beside that one are at most EXT2_ORPHAN_ROOM. */
static int file_note(struct file *f)
{
    uint32_t used = tx.used;
    int rc = ext2_orphan_add(em, f->n);

    check(tx.used <= used + 1 + EXT2_ORPHAN_ROOM, "a note takes %u blocks", tx.used - used);
    return rc;
}

/** Take the last name of the open file, in one handle with its note, as
 * unlink(2) does. 0 or -errno. */
static int file_unlink(struct file *f)
{
    struct ext2_tx t;
    int rc;

    (void)ext2_tx_begin(em, &t, 40, 0);
    ext2_node_lock(mnt.root);
    rc = OPS->unlink(&mnt, mnt.root, f->name);
    ext2_node_unlock(mnt.root);
    ext2_node_lock(f->n);
    if (rc == 0) {
        rc = file_note(f);
        if (ext2_inode_store(em, f->n) != 0) {
            rc = -EIO;
        }
    }
    ext2_node_unlock(f->n);
    ext2_tx_end(&t);
    f->is = F_GONE;
    return rc;
}

/** Begin the truncation of a file to a third: its size and its note, in one
 * handle, its blocks as they are. 0 or -errno. */
static int file_halve(struct file *f)
{
    struct ext2_tx t;
    int rc;

    (void)ext2_tx_begin(em, &t, 4, 0);
    ext2_node_lock(f->n);
    rc = file_note(f);
    if (rc == 0) {
        ext2_node_size_set(f->n, f->n->size / 3);
        f->is = F_HALF;
    }
    if (ext2_inode_store(em, f->n) != 0) {
        rc = -EIO;
    }
    ext2_node_unlock(f->n);
    ext2_tx_end(&t);
    return rc;
}

/** Finish that truncation. 0 or -errno. */
static int file_cut(struct file *f)
{
    int rc;

    ext2_node_lock(f->n);
    rc = ext2_orphan_cut(em, f->n);
    ext2_node_unlock(f->n);
    f->is = rc == 0 && f->is == F_HALF ? F_WHOLE : f->is;
    return rc;
}

/** Store the inode, as a change of its times does. */
static int file_touch(struct file *f)
{
    struct ext2_tx t;
    int rc;

    (void)ext2_tx_begin(em, &t, 2, 0);
    ext2_node_lock(f->n);
    ext2_stamp(f->n, T_ATIME);
    rc = ext2_inode_store(em, f->n);
    ext2_node_unlock(f->n);
    ext2_tx_end(&t);
    return rc;
}

/** Close the file, which frees one without a name. */
static void file_close(struct file *f)
{
    ext2_put(&mnt, f->n);
    f->n = 0;
    f->is = f->is == F_GONE ? F_FREED : f->is;
}

/** Whether the volume in the cache names as orphans the `count` files' halved
 * and nameless ones, and no other; how many of them are listed goes to
 * `*listed`. */
static int named_right(struct file *files, int count, int *listed)
{
    static uint32_t out[600];
    int n, i, k, want = 0;

    bcache_sync(&dev);
    n = v_orphans(disk, out, 600, listed);
    for (i = 0; i < count; i++) {
        if (files[i].is != F_HALF && files[i].is != F_GONE) {
            continue;
        }
        want++;
        for (k = 0; k < n && out[k] != files[i].n->ino; k++) {
        }
        if (k == n) {
            return 0;
        }
    }
    return n == want && em->orphans.noted == (uint32_t)want;
}

/* ---- the groups ---- */

static uint32_t dice = 1;

/** The next number below `n` of a fixed series. */
static uint32_t roll(uint32_t n)
{
    dice = dice * 1103515245u + 12345u;
    return (dice >> 16) % n;
}

/** One random life of the files of `made`: notes made and taken back in any
 * order, the volume read after each step, and `judged` of the copies ended and
 * judged. */
static void work_run(const uint8_t *made, uint32_t seed, int judged, const char *what)
{
    struct file files[FILES];
    char name[16];
    int i, step, listed = 0, most = 0, rc;

    dice = seed;
    rc = volume_mount(made, 1);
    check(rc == 0 && em->orphans.noted == 0, "%s: a new volume has orphans", what);
    for (i = 0; i < FILES; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        file_hold(&files[i], name);
    }
    shots_of = 29;
    for (step = 0; step < 150; step++) {
        struct file *f = &files[roll(FILES)];
        uint32_t act = roll(8);

        rc = 0;
        if (f->is == F_FREED) {
            continue;
        }
        if (act < 2 && f->is != F_GONE) {
            rc = file_unlink(f);
        } else if (act < 4 && f->is == F_WHOLE) {
            rc = file_halve(f);
        } else if (act == 4 && f->is == F_HALF) {
            rc = file_cut(f);
        } else if (act == 5 && f->is == F_GONE) {
            file_close(f);
        } else {
            rc = file_touch(f);
        }
        check(rc == 0, "%s: step %d, act %d: %d", what, step, (int)act, rc);
        check(named_right(files, FILES, &listed), "%s: step %d, act %d: the volume names others",
              what, step, (int)act);
        most = listed > most ? listed : most;
    }
    shots_of = 0;
    check(rd32(disk + SB + 92) & 0x1000 ? most == 0 : most > 3, "%s: %d were listed at most", what,
          most);
    for (i = 0; i < FILES; i++) {
        if (files[i].is != F_FREED) {
            file_close(&files[i]);
        }
    }
    check(named_right(files, 0, &listed) == (em->orphans.noted == 0), "%s: at the end", what);
    volume_unmount();
    for (i = 0; i < judged && shot_count > 0; i++) {
        uint8_t *v = shots[roll((uint32_t)shot_count)].bytes;

        snprintf(records, sizeof(records), "%s", what);
        recovered(v, what);
    }
    shots_clear();
}

/** Notes made and taken back at work, on the list and in the file. */
static void work_rows(void)
{
    uint8_t *list = volume_make(4096, "^orphan_file", 0, 12), *file;
    uint32_t seed;

    for (seed = 1; seed <= 12; seed++) {
        work_run(list, seed, 5, "the list, 4 KiB");
    }
    free(list);
    file = volume_make(4096, "orphan_file", 2, 12);
    for (seed = 1; seed <= 12; seed++) {
        work_run(file, seed, 5, "the file, 4 KiB");
    }
    free(file);
    list = volume_make(1024, "^orphan_file", 0, 8);
    for (seed = 21; seed <= 24; seed++) {
        work_run(list, seed, 5, "the list, 1 KiB");
    }
    free(list);
    file = volume_make(1024, "orphan_file", 3, 8);
    for (seed = 21; seed <= 24; seed++) {
        work_run(file, seed, 5, "the file, 1 KiB");
    }
    free(file);
    check(data_told > 0, "no zeroed tail was given to a commit");
}

/** A copy of the volume `made` as a stop leaves it with a third of its files
 * without a name, a third cut in half, and the long link without a name. */
static uint8_t *volume_stopped(const uint8_t *made)
{
    struct file files[FILES + 1];
    char name[16];
    uint8_t *v;
    int i, listed, rc = volume_mount(made, 1);

    for (i = 0; i <= FILES; i++) {
        snprintf(name, sizeof(name), i < FILES ? "f%d" : "slow", i);
        file_hold(&files[i], name);
        if (i % 3 == 0) {
            rc |= file_unlink(&files[i]);
        } else if (i % 3 == 1) {
            rc |= file_halve(&files[i]);
        }
    }
    check(rc == 0 && named_right(files, FILES + 1, &listed), "a stopped volume was not made");
    v = disk_copy();
    for (i = 0; i <= FILES; i++) {
        file_close(&files[i]);
    }
    volume_unmount();
    return v;
}

/** The times `needle` is in `text`. */
static int count_of(const char *text, const char *needle)
{
    int n = 0;

    while ((text = strstr(text, needle)) != 0) {
        text += strlen(needle);
        n++;
    }
    return n;
}

/** The handles that end the orphans of the volume `v` as in `after`: one for
 * each, and another for a file with blocks to free. */
static int handles_of(uint8_t *v, uint8_t *after)
{
    uint32_t last = rd32(v + SB), ino;
    int n = 9 + 8;

    for (ino = 11; ino <= last; ino++) {
        n += v_taken(v, ino, 0) && rd32(v_inode(v, ino) + 28) != rd32(v_inode(after, ino) + 28);
    }
    return n;
}

/** The end of a truncation in a handle that its caller shares and that has no
 * room for it: refused, with nothing committed before the caller's own end, and
 * done by the next call. */
static void shared_row(const uint8_t *made)
{
    struct ext2_tx t;
    struct file f;
    int rc = volume_mount(made, 1), listed;

    file_hold(&f, "f7");
    (void)ext2_tx_begin(em, &t, 8, 2);
    rc |= file_halve(&f);
    tx_ended = tx_refused = 0;
    check(rc == 0 && file_cut(&f) == -EIO && tx_refused == 1 && tx_ended == 0,
          "a truncation in too small a handle: %d refused, %d ended", tx_refused, tx_ended);
    ext2_tx_end(&t);
    check(tx_ended == 1 && named_right(&f, 1, &listed), "its file lost its note");
    check(file_cut(&f) == 0 && named_right(&f, 1, &listed) && em->orphans.noted == 0,
          "the truncation again");
    file_close(&f);
    volume_unmount();
    (void)sound(disk, "a truncation in a shared handle");
}

/** Take a free block of the volume `v`, in its bitmap alone, for e2fsck to
 * count: its number. It is in the group `g` places before the last one. */
static uint32_t block_take(uint8_t *v, uint32_t g)
{
    uint32_t bs = v_block(v), first = rd32(v + SB + 20), per = rd32(v + SB + 32), i;
    uint8_t *map;

    g = (rd32(v + SB + 4) - first) / per - 1 - g;
    map = v + (uint64_t)rd32(v + (uint64_t)(first + 1) * bs + g * 32) * bs;
    for (i = 0; i < per && (map[i / 8] >> (i % 8) & 1); i++) {
    }
    if (i == per) {
        printf("ext2_orphan_hosttest: group %u is full\n", (unsigned)g);
        exit(1);
    }
    map[i / 8] |= (uint8_t)(1u << (i % 8));
    return first + g * per + i;
}

/** Spread the blocks of the file in `slot` over the last 30 groups of `v`, one
 * after the other, and give it the attribute block `b`, or none for 0. */
static void scatter(uint8_t *v, uint8_t *slot, uint32_t b)
{
    uint32_t bs = v_block(v), i, n = (rd32(slot + 4) + bs - 1) / bs;

    for (i = 0; i < n; i++) {
        uint32_t to = block_take(v, i % 30);

        memcpy(v + (uint64_t)to * bs, v + (uint64_t)rd32(v_pointer(v, slot, i)) * bs, bs);
        wr32(v_pointer(v, slot, i), to);
    }
    wr32(slot + 104, b);
}

/** An empty block of attributes that `refs` files share: its number. */
static uint32_t attributes(uint8_t *v, uint32_t refs)
{
    uint32_t b = block_take(v, 30);
    uint8_t *at = v + (uint64_t)b * v_block(v);

    memset(at, 0, v_block(v));
    wr32(at, 0xEA020000u);
    wr32(at + 4, refs);
    wr32(at + 8, 1);
    return b;
}

/** Files whose release takes more than one handle: the wide one, for its
 * pointer blocks, and with `spread`, on a volume of many groups, two whose
 * blocks lie in all of them, with a block of attributes each, one of these
 * shared with a third. Cut in half and freed, by a mount and at work, with a
 * stop after each handle. `metadata` is the number of pointer, attribute and
 * link blocks the two passes release. */
static void long_run(const char *features, int spread, const int metadata[2], const char *what)
{
    static const char *const names[] = {"wide", "f1", "f5", "f9", "slow"};
    static char said[16384];
    struct file f[5];
    uint8_t *made, *v;
    int i, listed, pass, rc, ended;

    group_blocks = spread ? 256 : 0;
    made = volume_make(spread ? 1024 : 4096, features, 2, 12);
    group_blocks = 0;
    if (spread) {
        uint32_t two = attributes(made, 2);

        for (i = 1; i <= 3; i++) {
            uint32_t ino;

            (void)volume_mount(made, 1);
            file_hold(&f[i], names[i]);
            ino = f[i].n->ino;
            file_close(&f[i]);
            volume_unmount();
            scatter(made, v_inode(made, ino), i == 1 ? attributes(made, 1) : two);
        }
        rc = fsck(made, "-fy", said, sizeof(said), 1);
        check(rc <= 1 && sound(made, what), "%s: the volume was not made: %d", what, rc);
    }
    for (pass = 0; pass < 2; pass++) {
        rc = volume_mount(made, 1);
        for (i = 0; i < 5; i++) {
            file_hold(&f[i], names[i]);
        }
        rc |= pass ? file_unlink(&f[0]) : file_halve(&f[0]);
        rc |= file_unlink(&f[1]) | file_halve(&f[2]) | file_unlink(&f[3]) | file_unlink(&f[4]);
        check(rc == 0 && named_right(f, 5, &listed), "%s: the notes", what);
        v = disk_copy();
        tx_ended = tx_forgot = 0;
        shots_of = 1;
        rc = pass ? 0 : file_cut(&f[0]);
        rc |= file_cut(&f[2]);
        for (i = 0; i < 5; i++) {
            file_close(&f[i]);
        }
        check(rc == 0 && em->orphans.noted == 0, "%s: the end at work: %d", what, rc);
        check(tx_ended > 2 * 5 && tx_forgot == metadata[pass],
              "%s: %d handles and %d blocks forgotten at work", what, tx_ended, tx_forgot);
        ended = tx_ended;
        volume_unmount();
        (void)sound(disk, what);
        recovered(v, what);
        shots_of = 0;
        check(tx_ended == 2 * ended && tx_forgot == 2 * metadata[pass],
              "%s: %d handles and %d blocks forgotten with the mount's", what, tx_ended, tx_forgot);
        for (i = 0; i < shot_count; i++) {
            recovered(shots[i].bytes, what);
        }
        shots_clear();
        free(v);
    }
    free(made);
}

/** The same files freed on a volume without a journal, where a release has no
 * handles and keeps some bits for later. */
static void plain_row(void)
{
    static const char *const names[] = {"wide", "f1", "f3", "f4", "slow"};
    uint8_t *made = volume_make(4096, "^orphan_file", 0, 12);
    struct file f[5];
    int i, rc = volume_mount(made, 1);

    em->journal = 0;
    for (i = 0; i < 5; i++) {
        file_hold(&f[i], names[i]);
        rc |= file_unlink(&f[i]);
    }
    for (i = 0; i < 5; i++) {
        file_close(&f[i]);
    }
    volume_unmount();
    check(rc == 0 && sound(disk, "without a journal"), "a release without a journal: %d", rc);
    free(made);
}

/** Releases longer than a handle. */
static void long_rows(void)
{
    static const int one[] = {43, 64}, many[] = {46, 68};

    long_run("^orphan_file", 0, one, "long, the list");
    long_run("orphan_file,^resize_inode", 1, many, "long, the file");
    plain_row();
}

/** A stop after each handle that ends the orphans, and e2fsck's own end of the
 * same ones beside ours. */
static void cuts_rows(void)
{
    static const struct {
        int block, mib;
        const char *features, *what;
    } forms[] = {{4096, 12, "^orphan_file", "the list, 4 KiB"},
                 {4096, 12, "orphan_file", "the file, 4 KiB"},
                 {1024, 8, "^orphan_file", "the list, 1 KiB"},
                 {1024, 8, "orphan_file", "the file, 1 KiB"}};
    static char said[16384];
    int k, i;

    for (k = 0; k < 4; k++) {
        uint8_t *made = volume_make(forms[k].block, forms[k].features, 2, forms[k].mib);
        uint8_t *v = volume_stopped(made), *own;
        uint32_t left[4];
        int rc, listed;

        shots_of = 1;
        recovered(v, forms[k].what);
        shots_of = 0;
        check(strstr(records, "orphans: 9 removed, 8 cut to their size, 0 bad") != 0,
              "%s: the record: %.160s", forms[k].what, records);
        i = handles_of(v, disk);
        check(shot_count == i, "%s: %d handles, not %d", forms[k].what, shot_count, i);
        for (i = 0; i < shot_count; i++) {
            recovered(shots[i].bytes, "a stop at the end of the orphans");
        }
        shots_clear();
        shared_row(made);
        own = memory(disk_bytes);
        memcpy(own, v, disk_bytes);
        if (k & 1) {
            own[SB + 102] |= 1; /* orphan_present, the mount's to set */
        }
        rc = fsck(own, "-fy", said, sizeof(said), 1);
        check(rc <= 1 && count_of(said, "Clearing orphaned inode") == 9 &&
                  count_of(said, "Truncating orphaned inode") == 8 && !strstr(said, "UNEXPECTED") &&
                  !strstr(said, "llegal"),
              "%s: e2fsck ends the same orphans: %d: %.200s", forms[k].what, rc, said);
        check(v_orphans(own, left, 4, &listed) == 0, "%s: e2fsck leaves orphans", forms[k].what);
        free(own);
        free(v);
        free(made);
    }
}

/** An orphan file that fills up, with the list beside it. */
static void full_rows(void)
{
    static struct file files[300];
    uint8_t *made = volume_make(1024, "orphan_file", 1, 8), *v;
    char name[16];
    int i, listed, rc = volume_mount(made, 1);

    check(rc == 0 && em->orphans.count == 1 && em->orphans.per == 254, "a file of one block");
    for (i = 0; i < 300; i++) {
        snprintf(name, sizeof(name), "m%d", i);
        file_hold(&files[i], name);
        rc |= file_unlink(&files[i]);
    }
    check(rc == 0 && named_right(files, 300, &listed) && listed == 46,
          "300 orphans, of which %d are listed", listed);
    for (i = 10; i < 20; i++) {
        file_close(&files[i]);
        file_close(&files[i + 250]);
    }
    check(named_right(files, 300, &listed) && listed == 36, "20 went: %d are listed", listed);
    file_hold(&files[10], "f1");
    file_hold(&files[11], "f2");
    rc = file_unlink(&files[10]) | file_halve(&files[11]);
    check(rc == 0 && named_right(files, 300, &listed) && listed == 36,
          "a place given back is taken again: %d are listed", listed);
    v = disk_copy();
    for (i = 0; i < 300; i++) {
        if (files[i].is != F_FREED) {
            file_close(&files[i]);
        }
    }
    volume_unmount();
    recovered(v, "a full file and a list");
    check(strstr(records, "orphans: 281 removed, 1 cut to their size, 0 bad") != 0,
          "the record of both forms: %.160s", records);
    free(v);
    free(made);
}

/** The checksums of the orphan file's blocks: mke2fs's accepted, a wrong one
 * refused, and ours accepted by e2fsck. */
static void sums_rows(void)
{
    uint8_t *made = volume_make(4096, "orphan_file,metadata_csum", 2, 12);
    uint8_t *v;
    static char said[16384];
    struct ext2_tx t;
    struct file f;
    int rc, listed;

    rc = volume_mount(made, 1);
    check(rc == 0 && em->orphans.count == 2, "mke2fs's checksums: %d: %s", rc, records);
    file_hold(&f, "f1");
    (void)ext2_tx_begin(em, &t, 2, 0);
    rc = file_note(&f);
    ext2_tx_end(&t);
    f.is = F_HALF;
    check(rc == 0 && named_right(&f, 1, &listed) && listed == 0, "a note with a checksum: %d", rc);
    v = disk_copy();
    file_close(&f);
    volume_unmount();

    rc = volume_mount(v, 0);
    check(rc == 0 && !ext2_orphan_file_empty(em), "our own checksum: %d: %s", rc, records);
    volume_unmount();

    v[SB + 102] |= 1; /* orphan_present */
    v[SB + 58] = made[SB + 58];
    wr32(v + SB + 1020, slow_crc(~0u, v + SB, 1020));
    memcpy(disk, v, disk_bytes);
    rc = fsck(disk, "-fy", said, sizeof(said), 1);
    check(rc <= 1 && count_of(said, "Truncating orphaned inode") == 1 &&
              !strstr(said, "rphan file"),
          "e2fsck reads our checksum: %d: %.300s", rc, said);

    v_file_block(v, 1)[100] ^= 1;
    rc = volume_mount(v, 0);
    check(rc == -EIO && strstr(records, "bad checksum") != 0 && (em->state & EXT2_ERROR_FS),
          "a wrong checksum: %d: %s", rc, records);
    volume_unmount();
    free(v);
    free(made);
}

/** The inode number of the file `name` in the volume `made`. */
static uint32_t inode_named(const uint8_t *made, const char *name)
{
    struct file f;
    uint32_t ino;

    (void)volume_mount(made, 1);
    file_hold(&f, name);
    ino = f.n->ino;
    file_close(&f);
    volume_unmount();
    return ino;
}

/** Whether each inode that the volume `before` has, and names as no orphan, is
 * as it was in the volume `after`. The root changes with every mount. */
static int others_whole(uint8_t *before, uint8_t *after)
{
    static uint32_t o[600];
    uint32_t ino, last = rd32(before + SB);
    int listed, n = v_orphans(before, o, 600, &listed), i;

    for (ino = 11; ino <= last; ino++) {
        for (i = 0; i < n && o[i] != ino; i++) {
        }
        if (i == n && v_taken(before, ino, 0) &&
            (!v_taken(after, ino, 0) ||
             memcmp(v_inode(before, ino), v_inode(after, ino), 128) != 0)) {
            return 0;
        }
    }
    return n >= 0;
}

/** Whether e2fsck makes the volume in `disk` whole after a mount that met a
 * fault. */
static void repaired(const char *what)
{
    static char said[16384];
    int rc = fsck(disk, "-fy", said, sizeof(said), 1);

    check(rc <= 1, "%s: e2fsck: %d: %.200s", what, rc, said);
    (void)sound(disk, what);
}

/** `repaired`, and the files that are no orphans of `before` are as they
 * were. */
static void mended(uint8_t *before, const char *what)
{
    check(others_whole(before, disk), "%s: another file changed", what);
    repaired(what);
}

/** End the orphans of the volume `v`, which is `before` with some damage: the
 * calls return 0 and report it as `says`, with the orphans ended that `ended`
 * counts, the list is empty, and `stay` places of the file are left. */
static void damaged(uint8_t *before, const uint8_t *v, const char *says, const char *ended,
                    int stay, const char *what)
{
    uint32_t i, left = 0;
    int rc = volume_mount(v, 1);

    check(rc == 0, "%s: %d", what, rc);
    check(count_of(records, says) == 1, "%s: not reported once: %.200s", what, records);
    check(strstr(records, "orphans: ") && strstr(strstr(records, "orphans: "), ended),
          "%s: ended: %.200s", what, records);
    check((em->state & EXT2_ERROR_FS) && em->orphans.head == 0 && em->orphans.noted == 0,
          "%s: the state after it", what);
    for (i = 0; i < em->orphans.count; i++) {
        left += em->orphans.per - em->orphans.room[i];
    }
    check(left == (uint32_t)stay && ext2_orphan_file_empty(em) == (stay == 0),
          "%s: %u places are left", what, (unsigned)left);
    volume_unmount();
    check(rd32(disk + SB + 232) == 0, "%s: the list has a head", what);
    mended(before, what);
}

#define FRESH()   memcpy(v, stopped, disk_bytes)
#define NEXT(ino) (v_inode(v, (ino)) + 20)

/** Lists no driver writes. */
static void list_rows(void)
{
    uint8_t *made = volume_make(4096, "^orphan_file", 0, 12);
    uint8_t *stopped = volume_stopped(made), *v = memory(disk_bytes);
    uint32_t o[40], fast = inode_named(made, "fast"), whole = inode_named(made, "f2");
    uint32_t dir = inode_named(made, "dir");
    int n, listed;

    /* In the list's order the first is without a name, the second cut in half,
     * and so on by turns. */
    n = v_orphans(stopped, o, 40, &listed);
    check(n == 17 && listed == 17, "a list of 17: %d", n);
    FRESH();
    wr32(NEXT(o[5]), o[2]);
    damaged(stopped, v, "free in its bitmap", "3 removed, 3 cut", 0,
            "a list that comes back to a freed file");
    FRESH();
    wr32(NEXT(o[0]), o[0]);
    damaged(stopped, v, "free in its bitmap", "1 removed, 0 cut", 0, "a file that names itself");
    FRESH();
    wr32(NEXT(o[1]), 0xFFFFFFFFu);
    damaged(stopped, v, "past the count", "1 removed, 0 cut", 0, "a next one past the count");
    FRESH();
    wr32(NEXT(o[1]), rd32(v + SB) + 1);
    damaged(stopped, v, "past the count", "1 removed, 0 cut", 0,
            "a next one that is the count and one");
    FRESH();
    wr32(v + SB + 232, 0xFFFFFFFFu);
    damaged(stopped, v, "not a file's number", "0 removed, 0 cut", 0, "a head past the count");
    FRESH();
    wr32(v + SB + 232, 2);
    damaged(stopped, v, "not a file's number", "0 removed, 0 cut", 0, "the root as the head");
    FRESH();
    wr32(v + SB + 232, 8);
    damaged(stopped, v, "not a file's number", "0 removed, 0 cut", 0, "the journal as the head");
    FRESH();
    (void)v_taken(v, o[1], 1);
    damaged(stopped, v, "free in its bitmap", "1 removed, 0 cut", 0, "an inode that is free");
    FRESH();
    wr32(NEXT(o[0]), fast);
    damaged(stopped, v, "nothing to cut", "1 removed, 0 cut", 0, "a link that has no block");
    FRESH();
    memset(v_inode(v, o[2]), 0, 2);
    damaged(stopped, v, "is no file", "1 removed, 1 cut", 0, "an inode without a mode");

    FRESH();
    wr32(NEXT(o[4]), o[1]);
    n = volume_mount(v, 1);
    check(n == 0 && em->orphans.head == 0 && !(em->state & EXT2_ERROR_FS) &&
              strstr(records, "orphans: 3 removed, 3 cut") != 0,
          "a list that comes back to a cut file ends there: %d: %.200s", n, records);
    volume_unmount();
    mended(stopped, "a list that comes back to a cut file");
    FRESH();
    wr32(NEXT(o[1]), dir);
    n = volume_mount(v, 1);
    check(n == 0 && strstr(records, "orphans: 1 removed, 2 cut to their size, 0 bad") != 0,
          "a directory on the list is cut to its size: %.160s", records);
    volume_unmount();
    mended(stopped, "a directory on the list");
    FRESH();
    wr32(v + SB + 224, whole);
    wr32(v + SB + 232, whole);
    n = volume_mount(v, 1);
    check(n == 0 && strstr(records, "not a file's number") != 0, "a journal in a file: %.160s",
          records);
    volume_unmount();
    check(others_whole(stopped, disk), "a journal in a file was changed");
    FRESH();
    v[SB + 58] |= 2;
    n = volume_mount(v, 1);
    check(n == 0 && strstr(records, "left to e2fsck") != 0 && em->orphans.head == 0,
          "a volume with errors: %d: %.160s", n, records);
    volume_unmount();
    check(v_taken(disk, o[0], 0) && rd32(disk + SB + 232) == 0, "a volume with errors was changed");
    mended(stopped, "a volume with errors");
    free(v);
    free(stopped);
    free(made);
}

/** Mount the volume `v`, whose orphan file is damaged: it is refused as `says`,
 * and nothing is written but the superblock's state. */
static void refused(uint8_t *v, const char *says, const char *what)
{
    int rc = volume_mount(v, 1);

    check(rc == -EIO && strstr(records, says) != 0, "%s: %d: %.200s", what, rc, records);
    check((em->state & EXT2_ERROR_FS) && em->orphans.count == 0 && em->orphans.head == 0,
          "%s: the state after it", what);
    volume_unmount();
    check(memcmp(disk + 4096, v + 4096, disk_bytes - 4096) == 0, "%s: a block changed", what);
}

/** Orphan files no driver writes. */
static void file_rows(void)
{
    uint8_t *made = volume_make(4096, "orphan_file", 2, 12), *most;
    uint8_t *stopped = volume_stopped(made), *v = memory(disk_bytes), *slot;
    uint32_t o[40], fast = inode_named(made, "fast"), dir = inode_named(made, "dir"), i, ino;
    int n, listed;

    n = v_orphans(stopped, o, 40, &listed);
    check(n == 17 && listed == 0, "a file of 17: %d", n);
    ino = rd32(stopped + SB + 640);
    FRESH();
    slot = v_inode(v, ino);
    wr32(v_file_block(v, 1) + 4088, 0);
    refused(v, "bad magic", "a block without its magic");
    FRESH();
    wr32(slot + 44, 0);
    refused(v, "is not there", "a hole");
    FRESH();
    wr32(slot + 44, rd32(slot + 40));
    refused(v, "in it twice", "a block that is there twice");
    FRESH();
    wr32(slot + 44, 1);
    refused(v, "out of range", "the descriptors as a block");
    FRESH();
    wr32(slot + 44, 0xFFFFFFFFu);
    refused(v, "out of range", "a block past the volume");
    FRESH();
    wr32(slot + 4, 8193);
    refused(v, "is not one", "a part of a block");
    FRESH();
    wr32(slot + 4, 513 * 4096);
    refused(v, "is not one", "513 blocks");
    FRESH();
    wr32(slot + 108, 1);
    refused(v, "is not one", "4 GiB and two blocks");
    FRESH();
    wr32(v + SB + 640, 0);
    refused(v, "past the count", "no inode");
    FRESH();
    wr32(v + SB + 640, 0xFFFFFFFFu);
    refused(v, "past the count", "an inode past the count");
    FRESH();
    wr32(v + SB + 640, dir);
    refused(v, "is not one", "a directory");
    FRESH();
    wr32(v + SB + 640, rd32(v + SB));
    refused(v, "is not one", "an inode nobody has");

    FRESH();
    wr32(v_file_block(v, 0) + 4 * 100, 0xFFFFFFFFu);
    damaged(stopped, v, "not a file's number", "9 removed, 8 cut", 1, "a number past the count");
    FRESH();
    wr32(v_file_block(v, 1) + 4 * 1021, 2);
    damaged(stopped, v, "not a file's number", "9 removed, 8 cut", 1, "the root in the last place");
    FRESH();
    wr32(v_file_block(v, 1), ino);
    damaged(stopped, v, "not a file's number", "9 removed, 8 cut", 1, "the orphan file itself");
    FRESH();
    wr32(v_file_block(v, 1), fast);
    damaged(stopped, v, "nothing to cut", "9 removed, 8 cut", 1, "a link that has no block");
    FRESH();
    wr32(v_file_block(v, 1), o[0]);
    damaged(stopped, v, "free in its bitmap", "9 removed, 8 cut", 1, "a file that is there twice");
    FRESH();
    wr32(v + SB + 232, o[0]);
    damaged(stopped, v, "free in its bitmap", "9 removed, 8 cut", 1,
            "a file that is on the list too");
    FRESH();
    for (i = 0; i < 1022; i++) {
        wr32(v_file_block(v, 1) + 4 * i, 0x80000000u + i);
    }
    damaged(stopped, v, "orphan inode", "9 removed, 8 cut", 1022, "a block full of numbers");
    free(v);
    free(stopped);
    free(made);

    most = volume_make(4096, "orphan_file", 512, 16);
    n = volume_mount(most, 1);
    check(n == 0 && em->orphans.count == 512 && ext2_orphan_file_empty(em),
          "a file of 512 blocks: %d: %.160s", n, records);
    volume_unmount();
    free(most);
}

/** End the orphans of the volume `v` with the `at`th allocation or read of the
 * two calls refused: they return, nothing stays in memory, and a further mount
 * or e2fsck makes the volume whole. Whether there was such a one. */
static int fault_end(uint8_t *v, int heap, int at, const char *what)
{
    char line[96];
    int rc, met;

    snprintf(line, sizeof(line), "%s, %s %d", what, heap ? "allocation" : "read", at);
    *(heap ? &fault_heap : &fault_read) = at;
    rc = volume_mount(v, 1);
    fault_heap = fault_read = -1;
    met = (heap ? heap_asked : reads_made) > at;
    check(rc == 0 || rc == -ENOMEM || rc == -EIO, "%s: %d", line, rc);
    check(!heap || !strstr(records, "is no file"), "%s: taken for damage: %.120s", line, records);
    check(em->orphans.noted == 0, "%s: %u are noted", line, (unsigned)em->orphans.noted);
    check(rc != 0 || em->orphans.head == 0, "%s: the list has a head", line);
    if (!(em->state & EXT2_ERROR_FS)) {
        uint8_t *next = memory(disk_bytes);

        volume_unmount();
        memcpy(next, disk, disk_bytes);
        recovered(next, line);
        free(next);
    } else {
        volume_unmount();
        mended(v, line);
    }
    return met;
}

/** Whether a note taken back from the list, and one that failed after it had
 * changed the file's `i_dtime`, leave the node marked for its store. The noted
 * file `f` is noted again at the end. */
static int marks_right(const struct file *f)
{
    struct ext2_tx t;
    int gone, failed;

    (void)ext2_tx_begin(em, &t, 4, 0);
    (void)ext2_inode_store(em, f->n);
    gone = f->n->unstored == 0 && ext2_orphan_del(em, f->n) == 0 && f->n->unstored != 0;
    (void)ext2_inode_store(em, f->n);
    bcache_sync(&dev);
    (void)bcache_invalidate(&dev);
    reads_left = 1; /* the table block is read, and the superblock is not */
    failed = ext2_orphan_add(em, f->n) == -EIO && f->n->unstored != 0;
    reads_left = -1;
    (void)ext2_orphan_add(em, f->n);
    (void)ext2_inode_store(em, f->n);
    ext2_tx_end(&t);
    return gone && failed;
}

/** Memory and reads that fail while the orphans are ended, and at work. */
static void faults_rows(void)
{
    int form, i;

    for (form = 0; form < 2; form++) {
        const char *what = form ? "the file" : "the list";
        uint8_t *made = volume_make(4096, form ? "orphan_file" : "^orphan_file", 2, 12);
        uint8_t *v = volume_stopped(made);
        struct file files[3];
        int rc, listed;

        for (i = 0; fault_end(v, 1, i, what); i++) {
        }
        check(i > 17, "%s: %d allocations", what, i);
        for (i = 0; fault_end(v, 0, i, what); i++) {
        }
        check(i > 3, "%s: %d reads", what, i);

        (void)volume_mount(made, 1);
        file_hold(&files[0], "f1");
        file_hold(&files[1], "f5");
        file_hold(&files[2], "f9");
        heap_left = 0;
        check(ext2_orphan_add(em, files[0].n) == -ENOMEM && named_right(files, 3, &listed),
              "%s: a note without memory", what);
        heap_left = -1;
        rc = file_halve(&files[0]);
        check(form || marks_right(&files[0]), "%s: a note that leaves its node unmarked", what);
        rc |= file_halve(&files[1]);
        check(rc == 0 && named_right(files, 3, &listed), "%s: two notes: %d", what, rc);
        for (i = 0; i < 6; i++) {
            bcache_sync(&dev);
            (void)bcache_invalidate(&dev);
            reads_left = i;
            rc = file_halve(&files[2]);
            reads_left = -1;
            check(named_right(files, 3, &listed), "%s: a note with read %d lost: %d", what, i, rc);
            check(i != 0 || rc == -EIO, "%s: a note without its block: %d", what, rc);
            rc = rc == 0 ? 0 : file_halve(&files[2]);
            bcache_sync(&dev);
            (void)bcache_invalidate(&dev);
            reads_left = i;
            rc |= file_cut(&files[1]);
            reads_left = -1;
            check(named_right(files, 3, &listed), "%s: a cut with read %d lost: %d", what, i, rc);
            rc = files[1].is == F_WHOLE ? 0 : file_cut(&files[1]);
            check(rc == 0 && named_right(files, 3, &listed), "%s: the cut again: %d", what, rc);
            rc = file_cut(&files[2]) | file_halve(&files[1]);
            check(rc == 0 && named_right(files, 3, &listed), "%s: and back: %d", what, rc);
        }
        rc = file_cut(&files[0]) | file_cut(&files[1]);
        check(rc == 0 && em->orphans.noted == 0, "%s: none is left: %d", what, rc);

        em->journal = 0;
        ext2_node_lock(files[0].n);
        rc = ext2_orphan_add(em, files[0].n) | ext2_orphan_del(em, files[0].n);
        ext2_node_unlock(files[0].n);
        check(rc == 0 && em->orphans.noted == 0 && ext2_orphan_end(em) == 0 &&
                  !ext2_orphan_ending(em, files[0].n->ino),
              "%s: without a journal nothing is noted", what);
        em->journal = &journal;
        for (i = 0; i < 3; i++) {
            file_close(&files[i]);
        }
        /* A cut that could not read a bitmap reports it and leaves the blocks
         * taken, for e2fsck. */
        rc = em->state & EXT2_ERROR_FS;
        volume_unmount();
        if (rc) {
            repaired(what);
        } else {
            (void)sound(disk, what);
        }
        free(v);
        free(made);
    }
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*rows)(void);
    } groups[] = {{"work", work_rows}, {"cuts", cuts_rows},    {"long", long_rows},
                  {"full", full_rows}, {"sums", sums_rows},    {"list", list_rows},
                  {"file", file_rows}, {"faults", faults_rows}};
    char flag[32];
    unsigned i;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    tree_make(300);
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        snprintf(flag, sizeof(flag), "--%s-only", groups[i].name);
        if (argc < 2 || strcmp(argv[1], flag) == 0) {
            groups[i].rows();
        }
    }
    free(disk);
    check(tx_short == 0, "%d handles had too little room", tx_short);
    check(tx_none == 0, "%d changes in no handle", tx_none);
    if (fails) {
        printf("ext2_orphan_hosttest: %d rows failed\n", fails);
        return 1;
    }
    fix_passed();
    printf("ext2_orphan_hosttest: pass\n");
    return 0;
}
