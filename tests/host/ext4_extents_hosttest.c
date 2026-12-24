/*
 * ext4_extents_hosttest.c: the extent trees of rach2/sys/fs/ext4_extents.c
 * under the ext2 driver, on volumes of ext4 that the host's mke2fs makes.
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
 * The volume is a file mapped into the test, so that mke2fs, debugfs and e2fsck
 * work on the bytes the driver does. A reader of the test's own, which shares
 * no code with the driver, makes a plain table of each file's extents and
 * judges the form of the tree on the way; the driver must say of every block
 * what that table says. The mount is given a volume without the features it
 * does not know, and told of them afterwards.
 *
 * The groups run alone with --NAME-only: read, checks and kinds.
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
extern int remove(const char *path);
extern int setenv(const char *name, const char *value, int overwrite);
extern void exit(int status);
extern int open(const char *path, int flags, ...);
extern int close(int fd);
extern long lseek(int fd, long off, int whence);
extern void *mmap(void *at, unsigned long bytes, int prot, int flags, int fd, long off);
extern int munmap(void *at, unsigned long bytes);
extern void *fopen(const char *path, const char *mode);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);
extern char *strstr(const char *s, const char *needle);
extern unsigned long strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);
extern void *malloc(unsigned long n);
extern void *calloc(unsigned long n, unsigned long size);
extern void *realloc(void *p, unsigned long n);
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
    printf("ext4_extents_hosttest: panic: %s\nrecords:\n%s", s, records);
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

/* The device's bytes, a file mapped, and the reads of it that may still
 * succeed, -1 for all, and those made. */
static uint8_t *disk;
static uint64_t disk_bytes;
static long reads_left = -1, reads_made;

/** Read from the volume, unless a row has this read fail. */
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

/** Write to the volume. */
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

/** Memory that a test cannot go on without. */
static void *memory(void *p)
{
    if (!p) {
        printf("ext4_extents_hosttest: no memory\n");
        exit(1);
    }
    return p;
}

/** End the test, since `what` could not be done. */
static void stop(const char *what, const char *why)
{
    printf("ext4_extents_hosttest: %s: %s\n", what, why);
    exit(1);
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

/* The handles that asked for too little room, and the changes made in none. */
static int tx_short, tx_none;

int ext2_tx_begin(struct ext2_mount *em, struct ext2_tx *t, uint32_t blocks, uint32_t revokes)
{
    t->em = 0;
    if (!em->journal) {
        return 0;
    }
    if (tx.depth++ == 0) {
        tx.room = blocks;
        tx.revokes = revokes;
        tx.used = tx.forgot = 0;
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

/** Room that the handle has not is never the transaction's to give, so that a
 * release has as many ends as it can. */
int ext2_tx_room(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    if (!em->journal || (tx.room - tx.used >= blocks && tx.revokes - tx.forgot >= revokes)) {
        return 0;
    }
    if (tx.depth != 1) {
        return -EIO;
    }
    tx.used = tx.forgot = 0;
    tx.room = blocks;
    tx.revokes = revokes;
    return 1;
}

void ext2_tx_end(struct ext2_tx *t)
{
    tx.depth -= t->em != 0;
    t->em = 0;
}

int ext2_tx_access(struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    uint64_t blk = ((uint64_t)b->blk * BCACHE_BLOCK_BYTES + at) / em->block_size;
    uint64_t last = ((uint64_t)b->blk * BCACHE_BLOCK_BYTES + at + len - 1) / em->block_size;
    uint32_t i;

    (void)fresh;
    if (!em->journal) {
        return 0;
    }
    /* The superblock changes in no handle, for a report of damage. */
    if (tx.depth == 0) {
        tx_none += last != 1024 / em->block_size;
        return last != 1024 / em->block_size ? -EIO : 0;
    }
    for (; blk <= last; blk++) {
        for (i = 0; i < tx.used && tx.blocks[i] != blk; i++) {
        }
        if (i == tx.used) {
            if (tx.used == TX_BLOCKS || tx.used == tx.room) {
                tx_short++;
                return -ENOSPC;
            }
            tx.blocks[tx.used++] = blk;
        }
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
    tx_none += tx.depth == 0;
    tx_short += tx.forgot == tx.revokes;
    if (tx.depth == 0 || tx.forgot == tx.revokes) {
        return -EIO;
    }
    tx.forgot++;
    return 0;
}

int ext2_tx_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    (void)em;
    (void)n;
    (void)from;
    (void)len;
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

#define SB         1024 /* the superblock's place on the volume */
#define S_COMPAT   92
#define S_INCOMPAT 96
#define S_ROCOMPAT 100

#define EXTENTS   0x40 /* the features of the second and the third word */
#define BITS64    0x80
#define SUMS      0x400
#define TREE_FLAG 0x80000 /* an inode's */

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

/** Store `v` in the 16 bits at `p`. */
static void wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

/** Store `v` in the 32 bits at `p`. */
static void wr32(uint8_t *p, uint32_t v)
{
    wr16(p, v);
    wr16(p + 2, v >> 16);
}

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

/** The block size of the volume. */
static uint32_t v_block(void)
{
    return 1024u << rd32(disk + SB + 24);
}

/** The slot of inode `ino` in the volume. */
static uint8_t *v_inode(uint32_t ino)
{
    uint32_t bs = v_block(), ipg = rd32(disk + SB + 40), g = (ino - 1) / ipg;
    int wide = (rd32(disk + SB + S_INCOMPAT) & BITS64) != 0;
    const uint8_t *gd = disk + (uint64_t)(rd32(disk + SB + 20) + 1) * bs +
                        (uint64_t)g * (wide ? rd16(disk + SB + 254) : 32u);
    uint64_t table = rd32(gd + 8) | (wide ? (uint64_t)rd32(gd + 40) << 32 : 0);

    return disk + table * bs + (uint64_t)((ino - 1) % ipg) * rd16(disk + SB + 88);
}

/* An extent as this reader has it, and all those of a file in their order, with
 * the blocks of the tree and the levels under the root. */
struct ref_extent {
    uint32_t index, count;
    uint64_t phys;
    int unwritten;
};
struct ref {
    struct ref_extent *e;
    uint32_t n, room;
    uint32_t nodes, depth;
    uint64_t end;      /* the first block after the last extent */
    const char *fault; /* what is wrong with the tree's form, or NULL */
};

/** Set the fault of `r`, unless it has one. */
static void ref_fault(struct ref *r, int bad, const char *what)
{
    if (bad && !r->fault) {
        r->fault = what;
    }
}

/** Read the node `p` of `most` entries, `height` above the leaves, and all
 * below it into `r`. Its checksum begins with `seed`. */
static void ref_node(struct ref *r, const uint8_t *p, uint32_t most, uint32_t height, uint32_t seed)
{
    uint32_t bs = v_block(), count = rd16(p + 2), i;

    ref_fault(r, rd16(p) != 0xF30A || rd16(p + 4) != most || count > most, "header");
    ref_fault(r, rd16(p + 6) != height || (height > 0 && count == 0), "level");
    for (i = 0; i < count && !r->fault; i++) {
        const uint8_t *e = p + 12 + i * 12;
        uint32_t len = rd16(e + 4);
        struct ref_extent *x;

        if (height > 0) {
            uint64_t child = rd32(e + 4) | (uint64_t)rd16(e + 8) << 32;
            const uint8_t *c = disk + child * bs;

            ref_fault(r, child == 0 || (child + 1) * bs > disk_bytes, "child");
            if (r->fault) {
                return;
            }
            ref_fault(r, rd32(c + 12) != rd32(e), "a child's first block");
            ref_fault(r,
                      (rd32(disk + SB + S_ROCOMPAT) & SUMS) &&
                          slow_crc(seed, c, 12 + (bs - 12) / 12 * 12) !=
                              rd32(c + 12 + (bs - 12) / 12 * 12),
                      "checksum");
            r->nodes++;
            ref_node(r, c, (bs - 12) / 12, height - 1, seed);
            continue;
        }
        if (r->n == r->room) {
            r->room = r->room * 2 + 64;
            r->e = memory(realloc(r->e, r->room * sizeof(*r->e)));
        }
        x = &r->e[r->n++];
        x->index = rd32(e);
        x->unwritten = len > 0x8000;
        x->count = x->unwritten ? len - 0x8000 : len;
        x->phys = rd32(e + 8) | (uint64_t)rd16(e + 6) << 32;
        ref_fault(r, x->count == 0 || x->index < r->end, "order");
        ref_fault(r, x->phys == 0 || (x->phys + x->count) * bs > disk_bytes, "range");
        r->end = (uint64_t)x->index + x->count;
    }
}

/** Read the tree of inode `ino` into `r`, which `ref_free` gives back. */
static void ref_read(struct ref *r, uint32_t ino)
{
    const uint8_t *slot = v_inode(ino);
    uint8_t le[8];
    uint32_t seed = slow_crc(~0u, disk + SB + 104, 16); /* the volume's UUID */

    memset(r, 0, sizeof(*r));
    wr32(le, ino);
    memcpy(le + 4, slot + 100, 4); /* the generation */
    r->depth = rd16(slot + 40 + 6);
    ref_node(r, slot + 40, 4, r->depth, slow_crc(seed, le, 8));
}

/** Give back what `ref_read` took. */
static void ref_free(struct ref *r)
{
    free(r->e);
    memset(r, 0, sizeof(*r));
}

/** What the table `r` says of block `index`: the run it is in, from that block
 * to the run's end. */
static struct ext2_run ref_run(const struct ref *r, uint32_t index)
{
    struct ext2_run run = {0, 0xFFFFFFFFu - index, EXT2_RUN_HOLE};
    uint32_t low = 0, high = r->n;

    while (low < high) { /* the first extent that ends behind the block */
        uint32_t mid = low + (high - low) / 2;

        if ((uint64_t)r->e[mid].index + r->e[mid].count <= index) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    if (low < r->n && r->e[low].index > index) {
        run.count = r->e[low].index - index;
    } else if (low < r->n) {
        run.phys = r->e[low].phys + (index - r->e[low].index);
        run.count = r->e[low].count - (index - r->e[low].index);
        run.state = r->e[low].unwritten ? EXT2_RUN_UNWRITTEN : 0;
    }
    return run;
}

/** The inode of the name `name` of the root directory, which has a tree. */
static uint32_t v_find(const char *name)
{
    uint32_t bs = v_block(), i, at, len = (uint32_t)strlen(name), found = 0;
    struct ref r;

    ref_read(&r, 2);
    for (i = 0; i < r.end && !r.fault; i++) {
        const uint8_t *p = disk + ref_run(&r, i).phys * bs;

        for (at = 0; at + 8 <= bs && rd16(p + at + 4) >= 8; at += rd16(p + at + 4)) {
            if (rd32(p + at) != 0 && p[at + 6] == len && memcmp(p + at + 8, name, len) == 0) {
                found = rd32(p + at);
            }
        }
    }
    ref_free(&r);
    if (found == 0) {
        stop(name, "no such file on the volume");
    }
    return found;
}

/* ---- the files ---- */

/* The files of the volumes: a comb has data in every other block, so that each
 * is an extent of its own. */
static const struct source {
    const char *name;
    uint32_t blocks; /* of the volume's size */
    int comb;
} sources[] = {
    {"empty", 0, 0}, {"one", 1, 0},     {"run", 3000, 0},
    {"four", 7, 1},  {"comb", 6000, 1}, {"deep", 58000, 1},
};
#define SOURCES (sizeof(sources) / sizeof(sources[0]))

/** What byte `at` of the source `s` is, on a volume of blocks of `bs` bytes. */
static uint8_t source_byte(const struct source *s, uint32_t bs, uint64_t at)
{
    uint64_t i = at / bs;

    if (s->comb && i % 2 == 1) {
        return 0;
    }
    return (uint8_t)(1 + (i * 31 + at % bs / 4 + (uint64_t)s->name[0]) % 255);
}

/** The bytes of source `s`, whose last block is half full but for a comb's. */
static uint64_t source_bytes(const struct source *s, uint32_t bs)
{
    return (uint64_t)s->blocks * bs - (s->blocks != 0 && !s->comb ? bs / 2 : 0);
}

/** Make the tree the volumes with blocks of `bs` bytes hold. */
static void tree_make(uint32_t bs)
{
    static uint8_t block[4096];
    char path[256];
    unsigned i;

    mkdir(fix_path("tree"), 0755);
    for (i = 0; i < SOURCES; i++) {
        uint64_t at, bytes = source_bytes(&sources[i], bs);
        void *f;
        int ok;

        snprintf(path, sizeof(path), "%s/%s", fix_path("tree"), sources[i].name);
        remove(path);
        if (strcmp(sources[i].name, "deep") == 0 && bs != 1024) {
            continue; /* three levels are the small blocks' alone */
        }
        f = fopen(path, "wb");
        ok = f != 0;
        for (at = 0; ok && at < bytes; at += bs) {
            uint32_t k, take = bytes - at < bs ? (uint32_t)(bytes - at) : bs;

            for (k = 0; k < take; k++) {
                block[k] = source_byte(&sources[i], bs, at + k);
            }
            ok = fwrite(block, 1, take, f) == take;
        }
        if (!f || fclose(f) != 0 || !ok) {
            stop(path, "not written");
        }
    }
}

/** Take the volume's file into memory. */
static void volume_map(void)
{
    int fd = open(fix_path("volume.img"), 2 /* O_RDWR */);

    if (disk) {
        munmap(disk, disk_bytes);
    }
    disk_bytes = (uint64_t)lseek(fd, 0, 2);
    disk = mmap(0, disk_bytes, 3, 1, fd, 0); /* read and write, shared */
    if (fd < 0 || disk == (uint8_t *)-1) {
        stop("volume.img", "not mapped");
    }
    close(fd);
    dev.sector_count = disk_bytes / 512;
}

/** A volume of `mib` MiB of the tree, or of nothing, with blocks of `bs` bytes
 * and the features `features` beside extents. It is the disk. */
static void volume_make(uint32_t bs, const char *features, int mib, int tree)
{
    const char *path = fix_path("volume.img");
    char block[16], size[16], names[96], out[2048];
    const char *argv[] = {host_tool_path("mke2fs"),
                          "-q",
                          "-F",
                          "-t",
                          "ext4",
                          "-b",
                          block,
                          "-I",
                          "256",
                          "-N",
                          "512",
                          "-O",
                          names,
                          "-E",
                          "lazy_itable_init=0,root_owner=0:0",
                          path,
                          size,
                          tree ? "-d" : 0,
                          fix_path("tree"),
                          0};

    snprintf(block, sizeof(block), "%u", bs);
    snprintf(size, sizeof(size), "%dM", mib);
    snprintf(names, sizeof(names), "none,filetype,extent,has_journal,sparse_super,large_file%s",
             features);
    remove(path);
    if (host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        stop("mke2fs", out);
    }
    volume_map();
}

/** Run debugfs with the request `request`, which may write. */
static void debugfs(const char *request)
{
    char out[4096];
    const char *argv[] = {host_tool_path("debugfs"), "-w", "-R", request,
                          fix_path("volume.img"),    0};

    if (host_command(argv, 0, "/dev/null", out, sizeof(out)) != 0) {
        stop(request, out);
    }
}

/** Whether e2fsck finds nothing wrong with the volume. */
static int sound(const char *what)
{
    char said[4096];
    const char *argv[] = {host_tool_path("e2fsck"), "-fn", fix_path("volume.img"), 0};
    int rc = host_command(argv, 0, "/dev/null", said, sizeof(said));

    check(rc == 0, "%s: e2fsck -fn says %d: %.180s", what, rc, said);
    return rc == 0;
}

/* ---- a mount ---- */

static struct vfs_mount mnt;
static struct ext2_mount *em;
static struct jbd2 journal; /* its address alone counts here */

/** Mount the volume with a model of a journal. The features that the mount does
 * not know are taken off while it looks, and it is told of them after. */
static void volume_mount(void)
{
    uint32_t compat = rd32(disk + SB + S_COMPAT), incompat = rd32(disk + SB + S_INCOMPAT);
    uint32_t ro = rd32(disk + SB + S_ROCOMPAT);
    int rc;

    records[0] = 0;
    wr32(disk + SB + S_COMPAT, compat & ~4u);
    wr32(disk + SB + S_INCOMPAT, 2);
    wr32(disk + SB + S_ROCOMPAT, ro & 3);
    disk[SB + 58] |= 1; /* unmounted: a journal's volume is not checked */
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    memset(&mnt, 0, sizeof(mnt));
    memset(&tx, 0, sizeof(tx));
    mnt.type = &vfs_ext2_type;
    mnt.dev = &dev;
    rc = vfs_ext2_type.mount(&mnt, &dev, 0, "errors=continue");
    if (rc != 0) {
        stop("a volume did not mount", records);
    }
    em = mnt.priv;
    em->mode = EXT2_MODE_RW;
    mnt.flags &= ~VFS_MS_RDONLY;
    em->incompat = incompat;
    em->csum.on = (ro & SUMS) != 0;
    em->csum.seed = slow_crc(~0u, disk + SB + 104, 16);
    em->journal = &journal;
    bcache_sync(&dev);
    wr32(disk + SB + S_COMPAT, compat);
    wr32(disk + SB + S_INCOMPAT, incompat);
    wr32(disk + SB + S_ROCOMPAT, ro);
    records[0] = 0;
}

/** Unmount, all files closed. */
static void volume_unmount(void)
{
    uint8_t words[12];

    memcpy(words, disk + SB + S_COMPAT, sizeof(words));
    em->journal = 0;
    (void)vfs_ext2_type.ops->prepare_unmount(&mnt);
    vfs_ext2_type.ops->put(&mnt, mnt.root);
    vfs_ext2_type.ops->unmount(&mnt);
    bcache_sync(&dev);
    memcpy(disk + SB + S_COMPAT, words, sizeof(words));
    em = 0;
}

/** Hold inode `ino`, a file the volume has. */
static struct ext2_node *node_hold(uint32_t ino)
{
    int rc;
    struct ext2_node *n = ext2_node_for(em, ino, &rc);

    if (!n) {
        stop("an inode did not load", records);
    }
    return n;
}

/** Let go of a node. */
static void node_drop(struct ext2_node *n)
{
    vfs_ext2_type.ops->put(&mnt, n);
}

static uint32_t chance_state = 1;

/** A number below `below`, by a xorshift, the same on every run. */
static uint32_t chance(uint32_t below)
{
    chance_state ^= chance_state << 13;
    chance_state ^= chance_state >> 17;
    chance_state ^= chance_state << 5;
    return chance_state % below;
}

/* ---- reading ---- */

/** Whether the look-up of block `index`, with `most` blocks asked for, says
 * what the table `r` says. */
static int find_right(struct ext2_node *n, const struct ref *r, uint32_t index, uint32_t most)
{
    struct ext2_run run, want = ref_run(r, index);
    int rc = ext4_extent_find(em, n, index, most, &run);

    want.count = want.count < most ? want.count : most;
    return rc == 0 && run.phys == want.phys && run.count == want.count && run.state == want.state;
}

/** Judge the look-up in the file `n` by the table `r`: of each block in order,
 * and of blocks by chance, each with the last run forgotten or not. */
static void find_judge(struct ext2_node *n, const struct ref *r, const char *what)
{
    static const uint32_t far[] = {0x7FFFFFFFu, 0x80000000u, 0xFFFFFFF0u, 0xFFFFFFFEu};
    uint32_t end = (uint32_t)r->end + 3, i, wrong = 0;
    struct ext2_run run;

    for (i = 0; i < end; i++) {
        wrong += !find_right(n, r, i, ~0u);
    }
    for (i = 0; i < 20000; i++) {
        if (chance(2)) {
            n->extent.count = 0;
        }
        wrong += !find_right(n, r, chance(end), 1 + chance(40));
    }
    for (i = 0; i < 4; i++) {
        n->extent.count = 0;
        wrong += !find_right(n, r, far[i], ~0u);
    }
    check(wrong == 0, "%s: %u look-ups are wrong: %.120s", what, wrong, records);
    check(ext4_extent_find(em, n, 0xFFFFFFFFu, 1, &run) == -EFBIG, "%s: the block past all", what);
}

/** Judge the source `s` on the mounted volume: the look-up, and the bytes where
 * it says they are. */
static void source_judge(const struct source *s, uint32_t depth)
{
    uint32_t ino = v_find(s->name), bs = v_block(), i, k, wrong = 0;
    struct ext2_node *n = node_hold(ino);
    struct ext2_run run;
    struct ref r;

    ref_read(&r, ino);
    check(!r.fault, "%s: the test's reader finds a bad %s", s->name, r.fault ? r.fault : "");
    check(r.depth == depth, "%s: a tree of %u levels", s->name, r.depth);
    check(ext4_has_tree(em, n), "%s: no tree", s->name);
    find_judge(n, &r, s->name);
    for (i = 0; i < s->blocks; i++) {
        uint64_t bytes = source_bytes(s, bs);

        if (ext4_extent_find(em, n, i, 1, &run) != 0) {
            wrong++;
            continue;
        }
        for (k = 0; k < bs && (uint64_t)i * bs + k < bytes; k += 1 + k % 7) {
            uint8_t is =
                run.state & (EXT2_RUN_HOLE | EXT2_RUN_UNWRITTEN) ? 0 : disk[run.phys * bs + k];

            wrong += is != source_byte(s, bs, (uint64_t)i * bs + k);
        }
    }
    check(wrong == 0, "%s: %u bytes are not the file's", s->name, wrong);
    ref_free(&r);
    node_drop(n);
}

/** Read the source `s` by its name through the driver, in pieces of a length by
 * chance, and judge the bytes. */
static void bytes_judge(const struct source *s)
{
    static uint8_t got[70000];
    uint32_t bs = v_block(), k, wrong = 0;
    uint64_t at = 0, bytes = source_bytes(s, bs);
    void *node = 0;
    int rc;

    ext2_node_lock(mnt.root);
    rc = vfs_ext2_type.ops->lookup(&mnt, mnt.root, s->name, &node);
    ext2_node_unlock(mnt.root);
    check(rc == 0, "%s: not found by its name: %d", s->name, rc);
    while (rc == 0 && at <= bytes) {
        uint32_t want = 1 + chance(sizeof(got));
        int32_t read = ext2_read(&mnt, node, got, want, at);

        want = bytes - at < want ? (uint32_t)(bytes - at) : want;
        if (read != (int32_t)want) {
            check(0, "%s: a read of %u at %lu gives %d", s->name, want, (unsigned long)at, read);
            break;
        }
        for (k = 0; k < want; k++) {
            wrong += got[k] != source_byte(s, bs, at + k);
        }
        at += want + (want == 0);
    }
    check(wrong == 0, "%s: %u bytes read are not the file's", s->name, wrong);
    if (node) {
        node_drop(node);
    }
}

/** Look up a block of `n`, a comb with two levels, under a plan with an empty
 * cache: a block of the tree is asked for, not read, and the answer says
 * how far what is under it reaches. */
static void plan_judge(struct ext2_node *n)
{
    const uint8_t *root = (const uint8_t *)n->block;
    uint32_t end = rd16(root + 2) > 1 ? rd32(root + 24) : 0xFFFFFFFFu, i;
    struct ext2_run run;
    int rc = -EAGAIN;

    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    for (i = 0; i < 4 && rc == -EAGAIN; i++) {
        n->extent.count = 0;
        ext2_plan_begin(em, 0);
        reads_made = 0;
        rc = ext4_extent_find(em, n, 6, 1, &run);
        check(reads_made == 0, "a plan reads");
        check(i != 0 || (rc == -EAGAIN && run.count == end - 6),
              "a plan's first answer: %d with %u blocks", rc, run.count);
        ext2_volume_fetch(em, ext2_plan_end(em));
    }
    check(rc == 0 && i == rd16(root + 6) + 1, "a plan ends in %u rounds: %d", i, rc);
}

/** Files of mke2fs, with trees of no level to three, and those that debugfs
 * gave unwritten blocks, up to the last a file may have. */
static void read_rows(void)
{
    static const char *const features[] = {"", ",metadata_csum"};
    static const uint32_t sizes[] = {1024, 2048, 4096};
    unsigned f, b, i;

    for (b = 0; b < 3; b++) {
        tree_make(sizes[b]);
        for (f = 0; f < 2; f++) {
            uint32_t ino, bs = sizes[b];
            struct ext2_node *n;
            struct ref r;

            volume_make(bs, features[f], 96, 1);
            debugfs("fallocate comb 40 90");
            debugfs("fallocate one 4294967280 4294967294");
            (void)sound("as made");
            volume_mount();
            for (i = 0; i < SOURCES; i++) {
                if (strcmp(sources[i].name, "deep") != 0 || bs == 1024) {
                    source_judge(&sources[i], i < 4 ? 0 : i == 5 ? 3 : 2);
                    bytes_judge(&sources[i]);
                }
            }
            ino = v_find("comb");
            ref_read(&r, ino);
            check(ref_run(&r, 41).state == EXT2_RUN_UNWRITTEN, "debugfs left block 41 as it was");
            ref_free(&r);

            n = node_hold(ino);
            plan_judge(n);
            check(n->extent.count != 0 && ((struct ext2_node *)mnt.root)->extent.count == 0,
                  "a run is kept for a file, and none for a directory, whose readers share it");
            node_drop(n);
            check(!(em->state & EXT2_ERROR_FS), "damage was reported: %.120s", records);
            volume_unmount();
            (void)sound("as read");
        }
    }
}

/* ---- damage ---- */

/** The place on the volume of the node `level` levels under the root of inode
 * `ino`'s tree, by the first entry of each: the root's is in the inode. */
static uint8_t *v_node(uint32_t ino, int level)
{
    uint8_t *p = v_inode(ino) + 40;

    while (level-- > 0) {
        p = disk + (rd32(p + 16) | (uint64_t)rd16(p + 20) << 32) * v_block();
    }
    return p;
}

/** Give the block `p` of inode `ino`'s tree the checksum of what it holds. */
static void v_seal(uint8_t *p, uint32_t ino)
{
    uint32_t bs = v_block(), at = 12 + rd16(p + 4) * 12;
    uint8_t le[8];

    if (at + 4 <= bs) {
        wr32(le, ino);
        memcpy(le + 4, v_inode(ino) + 100, 4);
        wr32(p + at, slow_crc(slow_crc(slow_crc(~0u, disk + SB + 104, 16), le, 8), p, at));
    }
}

/* What is put in a node of a tree of two levels under its root, 16 bits at an
 * offset, and what the driver says of it. Entry 0 is at 12, entry 1 at 24. */
static const struct damage {
    int level;
    uint32_t at, value;
    const char *said;
} damages[] = {
    {0, 0, 0xF30B, "no magic number"},
    {0, 4, 0, "a room that is not its own"},
    {0, 4, 5, "a room that is not its own"},
    {0, 2, 5, "more entries than room"},
    {0, 6, 6, "too many levels"},
    {0, 2, 0, "no child"},
    {0, 6, 0, "a block out of range"}, /* the index's entry read as an extent's */
    {0, 6, 1, "a level that is not"},
    {0, 6, 3, "a level that is not"},
    {0, 16, 1, "a block out of range"}, /* the superblock's, or a descriptor's */
    {0, 20, 1, "a block out of range"}, /* a bit above the 32 */
    {1, 0, 0, "no magic number"},
    {1, 4, 0, "a room that is not its own"},
    {1, 4, 85, "a room that is not its own"},
    {1, 2, 85, "more entries than room"},
    {1, 2, 0, "no child"},
    {1, 6, 0, "a block out of range"},
    {1, 6, 2, "a level that is not"},
    {1, 6, 9, "too many levels"},
    {1, 24, 0, "entries out of order"},
    {1, 12, 1, "a first block that is not"},
    {1, 16, 2, "a block out of range"},
    {2, 0, 0xFFFF, "no magic number"},
    {2, 2, 85, "more entries than room"},
    {2, 6, 1, "a block out of range"}, /* an extent read as an index's entry */
    {2, 16, 0, "an extent of no block"},
    {2, 16, 3, "entries out of order"},
    {2, 16, 0x8000, "a block out of range"}, /* 32,768 blocks, over a group's end */
    {2, 16, 0x8003, "entries out of order"},
    {2, 24, 0, "entries out of order"},
    {2, 12, 1, "a first block that is not"},
    {2, 18, 0xFFFF, "a block out of range"},
    {2, 14, 0xFFFF, "entries out of order"},
};

/** Look up block 0 of inode `ino` on a mount that met none of it before: -EIO,
 * the damage reported, and the record that says `said`. */
static void refused(uint32_t ino, const char *said, int row)
{
    struct ext2_node *n;
    struct ext2_run run;
    int rc;

    volume_mount();
    n = node_hold(ino);
    rc = ext4_extent_find(em, n, 0, 1, &run);
    check(rc == -EIO && strstr(records, said), "damage %d: %d, not \"%s\": %.120s", row, rc, said,
          records);
    check(em->state & EXT2_ERROR_FS, "damage %d is not reported", row);
    check(n->extent.count == 0, "damage %d leaves a run", row);
    node_drop(n);
    volume_unmount();
}

/** Each check of a tree broken by hand, with the checksums right. */
static void checks_rows(void)
{
    uint32_t ino, i, bs = 1024;
    uint8_t *p, *kept;
    struct ref r;

    tree_make(bs);
    volume_make(bs, ",metadata_csum", 96, 1);
    ino = v_find("comb");
    kept = memory(malloc(disk_bytes));
    memcpy(kept, disk, disk_bytes);
    for (i = 0; i < sizeof(damages) / sizeof(damages[0]); i++) {
        const struct damage *d = &damages[i];

        p = v_node(ino, d->level);
        wr16(p + d->at, d->value);
        if (d->level > 0) {
            v_seal(p, ino);
        }
        refused(ino, d->said, (int)i);
        memcpy(disk, kept, disk_bytes);
    }

    p = v_node(ino, 1);
    p[bs - 4 - 12]++; /* in an entry not in use, or in the sum's reach */
    refused(ino, "a bad checksum", 100);
    memcpy(disk, kept, disk_bytes);

    /* The first leaf's last extent grown over the next leaf's first block. */
    p = v_node(ino, 2);
    ref_read(&r, ino);
    wr16(p + 12 + (rd16(p + 2) - 1) * 12 + 4, 3);
    v_seal(p, ino);
    refused(ino, "blocks that its neighbour maps", 101);
    ref_free(&r);
    memcpy(disk, kept, disk_bytes);

    /* An extent of the one block past the last a file may have. */
    p = v_inode(v_find("one")) + 40;
    wr16(p + 2, 2);
    memcpy(p + 24, p + 12, 12);
    wr32(p + 24, 0xFFFFFFFFu);
    refused(v_find("one"), "blocks past a file's end", 104);
    memcpy(disk, kept, disk_bytes);

    /* A block that names itself as its child: the walk ends by its levels. */
    p = v_node(ino, 1);
    wr32(p + 16, (uint32_t)((uint64_t)(p - disk) / bs));
    v_seal(p, ino);
    refused(ino, "a level that is not", 102);
    memcpy(disk, kept, disk_bytes);

    /* Another file's block: its checksum is not this one's. */
    p = v_inode(ino) + 40;
    wr32(p + 16, (uint32_t)((uint64_t)(v_node(v_find("deep"), 2) - disk) / bs));
    refused(ino, "a bad checksum", 103);
    memcpy(disk, kept, disk_bytes);
    free(kept);
}

/* ---- one block of two kinds ---- */

/** Take block `blk` as one that a file with pointers has, for its map. */
static int as_pointers(uint32_t blk)
{
    struct ext2_meta m;
    int rc = ext2_meta_get(em, META_POINTERS, 12, blk, META_READ, &m);

    if (rc == 0) {
        (void)ext2_meta_put(&m, 0);
    }
    return rc;
}

/** Take block `blk` as one of the tree of `n`. */
static int as_extents(const struct ext2_node *n, uint32_t blk)
{
    struct ext2_meta m;
    int rc = ext2_meta_get_node(em, META_EXTENT, n, blk, META_READ, &m);

    if (rc == 0) {
        (void)ext2_meta_put(&m, 0);
    }
    return rc;
}

/** One block in the map of a file with pointers and in the tree of another, as
 * damage may have it: whichever read it first, the tree's reader checks it. */
static void kinds_rows(void)
{
    static const uint8_t junk[2] = {0, 0};
    uint32_t ino, blk, bs, b;
    struct ext2_node *n;
    struct ext2_meta m;
    uint8_t *p;

    for (b = 0; b < 2; b++) {
        bs = b ? 4096 : 1024;
        tree_make(bs);
        volume_make(bs, ",metadata_csum", 96, 1);
        ino = v_find("comb");
        p = v_node(ino, 1);
        blk = (uint32_t)((uint64_t)(p - disk) / bs);

        volume_mount();
        n = node_hold(ino);
        check(as_pointers(blk) == 0 && as_extents(n, blk) == 0 && as_pointers(blk) == 0 &&
                  as_extents(n, blk) == 0,
              "a sound block of two kinds");
        check(as_pointers(blk + 1) == 0 && as_extents(n, blk) == 0, "and its neighbour");
        check(ext2_meta_get(em, META_EXTENT, ino, blk, META_READ, &m) == -EIO &&
                  strstr(records, "without its node"),
              "a tree's block without its node: %.120s", records);

        /* Written through another file's map, it is checked again. */
        em->journal = 0;
        check(ext2_write_bytes(em, (uint64_t)blk * bs, junk, 2, 0) == 0, "a write");
        em->journal = &journal;
        check(as_extents(n, blk) == -EUCLEAN, "a block written since its check");
        node_drop(n);
        volume_unmount();

        wr16(p, 0); /* on the volume now, too */
        volume_mount();
        n = node_hold(ino);
        check(as_pointers(blk) == 0 && as_extents(n, blk) == -EUCLEAN, "read as pointers first");
        node_drop(n);
        volume_unmount();
        volume_mount();
        n = node_hold(ino);
        check(as_extents(n, blk) == -EUCLEAN && as_pointers(blk) == 0 &&
                  as_extents(n, blk) == -EUCLEAN,
              "read as extents first");
        node_drop(n);
        volume_unmount();
    }
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*rows)(void);
    } groups[] = {{"read", read_rows}, {"checks", checks_rows}, {"kinds", kinds_rows}};
    char flag[32];
    unsigned i;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        snprintf(flag, sizeof(flag), "--%s-only", groups[i].name);
        if (argc < 2 || strcmp(argv[1], flag) == 0) {
            groups[i].rows();
        }
    }
    if (disk) {
        munmap(disk, disk_bytes);
    }
    check(tx_short == 0, "%d handles had too little room", tx_short);
    check(tx_none == 0, "%d changes in no handle", tx_none);
    if (fails) {
        printf("ext4_extents_hosttest: %d rows failed\n", fails);
        return 1;
    }
    fix_passed();
    printf("ext4_extents_hosttest: pass\n");
    return 0;
}
