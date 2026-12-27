/*
 * ext4_extents_hosttest.c: the extent trees of rach2/sys/fs/ext4_extents.c
 * under the ext2 driver, on volumes of ext4 that the host's mke2fs makes.
 *
 * host-tools: mke2fs debugfs e2fsck
 * host-deps: tests/host/compat/sparse_host.c
 * host-deps: tests/host/compat/command_host.c tests/host/compat/fixdir_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/ext2xattr.c rach2/sys/fs/posixacl.c
 * host-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * host-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * host-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * host-deps: rach2/sys/fs/ext2_fresh.c
 * host-deps: rach2/sys/fs/ext2_seek.c
 * host-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * host-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * host-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * host-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * host-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/jbd2_recover.c
 * host-deps: tests/host/compat/disks_one.c tests/host/compat/work_one.c
 * host-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * host-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/fs/ext2_refused.c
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
 * host-deps: tests/host/compat/filecache_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * The volume is a file mapped into the test, so that mke2fs, debugfs and e2fsck
 * work on the bytes the driver does. A reader of the test's own, which shares
 * no code with the driver, makes a plain table of each file's extents and
 * judges the form of the tree on the way; the driver must say of every block
 * what that table says. One volume has 20 TiB, in a file with holes.
 *
 * The changes run under a model of the journal's handles, which counts the
 * blocks each one changes against the room it asked for. The groups, which
 * `main` lists, run alone with --NAME-only.
 * The test includes no hosted header, as ext2_hosttest.c does not.
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/proc/tgroup.h"
#include "command_host.h"
#include "ext2_journal_model.h"
#include "fixdir_host.h"
#include "sparse_host.h"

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
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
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

extern uint32_t host_cache_target; /* the cache's limit in frames, of pressure_host.c */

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
static struct fs_struct proc_fs; /* a creation takes its umask, 0 */
static process_t proc = {.tg = &group, .cred = &root_cred, .fs = &proc_fs};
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

/* The allocations that may still succeed, or -1 for all, and those asked. Once
 * one has failed all do, until somebody waits for memory (`mem_balance`). */
static long heap_left = -1, heap_asked;
static int heap_failed; /* one has */

/** Whether the next allocation is refused. */
static int heap_refuses(void)
{
    heap_asked++;
    if (heap_left == 0) {
        heap_failed = 1;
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

/** Nothing: no file is watched. */
void inotify_gone(struct vfs_mount *m, uint64_t ino)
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

int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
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
{
    heap_left = heap_left == 0 ? -1 : heap_left; /* what a reclaim finds */
}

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

#define TX_BLOCKS 4096

/* The caller's handle: how deep it is joined, the blocks and the releases it
 * asked room for, and the blocks it changed and the number it released. */
static struct {
    int depth;
    uint32_t room, used, revokes, forgot;
    uint64_t blocks[TX_BLOCKS];
    struct bbuf *held[TX_BLOCKS]; /* the buffer of each, which stays in the cache */
    uint8_t fresh[TX_BLOCKS];     /* whether the handle took the block itself */
} tx;

/* The blocks given back as taken by a handle that had them as they were on the
 * volume: the journal would revoke such a block, or stop for want of room. */
static int tx_live;

/* The handles that asked for too little room, and the changes made in none. */
static int tx_short, tx_none;

/* The most blocks a handle changed, the releases of all, and the times that
 * room was asked for. The leaves that may still be given, those for a block
 * that is new to its handle, and the handles of a release that may still begin,
 * -1 for all; whether a leave was refused, and the changes stopped half way. */
static uint32_t tx_most, tx_forgets;
static long tx_left = -1, tx_first = -1, tx_ends = -1;
static uint32_t tx_rounds;
static int tx_refused, fenced_seen;

/* The leaves of a move that a handle still has room for, -1 for as many as its
 * share of the cache has: the transaction gives no more without a wait. */
static long tx_tight = -1;
static int tx_waits; /* a commit waits for the handle, so no more room is given */

/* Whether the machine is short of memory: at each leave the cache gives up all
 * that no handle keeps there. */
static int tx_poor;

/* Whether the blocks that a handle frees wait for a commit (`ext2_tx_wait`), as
 * on a volume in use; otherwise its end gives them back. */
static int tx_holds;

/* What a row does after each end of a handle, where a commit may find the
 * volume, or NULL. */
static void (*tx_seen)(void);

/** Let the cache have the buffers of a handle that ends. */
static void tx_let(void)
{
    while (tx.used > 0) {
        tx.held[--tx.used]->journal = 0;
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
        tx.used = tx.forgot = 0;
    }
    t->em = em;
    return 0;
}

/** A handle has as much room as the journal's share of the cache. */
int ext2_tx_holds(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    (void)revokes;
    return !em->journal || blocks <= host_cache_target / 2;
}

int ext2_tx_more(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    (void)em;
    if (tx_waits) {
        return 1;
    }
    if (tx_tight >= 0 && tx_tight-- == 0) {
        tx_tight = (long)(tx.used % 5);
        return 1;
    }
    if (tx.room + blocks > host_cache_target / 2) {
        return 1; /* as jbd2_extend, which leaves the cache room for the rest */
    }
    tx.room += blocks;
    tx.revokes += revokes;
    return 0;
}

/** Room that the handle has not is never the transaction's to give, so that a
 * release has as many ends as it can. */
int ext2_tx_room(struct ext2_mount *em, uint32_t blocks, uint32_t revokes)
{
    tx_rounds++;
    if (!em->journal || (tx.room - tx.used >= blocks && tx.revokes - tx.forgot >= revokes)) {
        return 0;
    }
    if (tx.depth != 1 || tx_ends == 0) {
        return -EIO;
    }
    tx_ends -= tx_ends > 0;
    tx_let();
    if (tx_seen) {
        tx_seen();
    }
    tx.forgot = 0;
    tx.room = blocks;
    tx.revokes = revokes;
    return 1;
}

void ext2_tx_end(struct ext2_tx *t)
{
    if (t->em && --tx.depth == 0 && !tx_holds) {
        ext2_held_drop(t->em, 1);
    }
    t->em = 0;
    if (tx.depth == 0) {
        tx_let();
        if (tx_seen) {
            tx_seen();
        }
    }
}

int ext2_tx_access(struct ext2_mount *em, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    uint64_t blk = ((uint64_t)b->blk * BCACHE_BLOCK_BYTES + at) / em->block_size;
    uint64_t last = ((uint64_t)b->blk * BCACHE_BLOCK_BYTES + at + len - 1) / em->block_size;
    uint32_t i, written;

    if (!em->journal) {
        return 0;
    }
    /* The superblock changes in no handle, for a report of damage. */
    if (tx.depth == 0) {
        tx_none += last != 1024 / em->block_size;
        return last != 1024 / em->block_size ? -EIO : 0;
    }
    if (tx_left >= 0 && tx_left-- == 0) {
        tx_refused = 1;
        return -EIO;
    }
    for (; blk <= last; blk++) {
        for (i = 0; i < tx.used && tx.blocks[i] != blk; i++) {
        }
        if (i == tx.used) {
            if (tx_first >= 0 && tx_first-- == 0) {
                tx_refused = 1;
                return -ENOMEM;
            }
            if (tx.used == TX_BLOCKS || tx.used == tx.room) {
                tx_short++;
                return -ENOSPC;
            }
            b->journal = &tx;
            tx.held[tx.used] = b;
            tx.fresh[tx.used] = fresh != 0;
            tx.blocks[tx.used++] = blk;
            tx_most = tx_most > tx.used ? tx_most : tx.used;
        }
    }
    if (tx_poor) {
        (void)bcache_shrink(~0u, 1, &written);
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
    tx_forgets++;
    return 0;
}

int ext2_tx_untake(struct ext2_mount *em, ext2_blk_t blk)
{
    uint32_t i;

    if (!em->journal) {
        return 0;
    }
    for (i = 0; i < tx.used; i++) {
        tx_live += tx.blocks[i] == blk && !tx.fresh[i];
    }
    tx_none += tx.depth == 0;
    return tx.depth == 0 ? -EIO : 0;
}

int ext2_tx_data(struct ext2_mount *em, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    (void)em;
    (void)n;
    (void)from;
    (void)len;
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
    (void)em;
    (void)n;
    (void)data;
}

/** Each handle's changes are whole at its end, so all have one number. */
uint32_t ext2_tx_tid(const struct ext2_mount *em)
{
    (void)em;
    return 1;
}

int ext2_tx_wait(struct ext2_mount *em, uint32_t tid)
{
    ext2_held_drop(em, tid > 1 ? tid : 1);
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

/* Where the reader counts the blocks of the trees it reads, a byte for each, or
 * NULL. */
static uint8_t *ref_seen;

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
            if (ref_seen) {
                ref_seen[child]++;
            }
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

/** The inode of the name `name` of the root directory, which has a tree, or
 * on a volume of ext2 one block. */
static uint32_t v_find(const char *name)
{
    uint32_t bs = v_block(), i, at, len = (uint32_t)strlen(name), found = 0;
    int tree = (rd32(disk + SB + S_INCOMPAT) & EXTENTS) != 0;
    struct ref r;

    ref_read(&r, 2);
    for (i = 0; tree ? i < r.end && !r.fault : i == 0; i++) {
        uint64_t blk = tree ? ref_run(&r, i).phys : rd32(v_inode(2) + 40);
        const uint8_t *p = disk + blk * bs;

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

/* The path of the volume's file when it is a sparse one, which is mapped from
 * its making on (`far_rows`). */
static char sparse_path[64];

/** The path of the volume's file. */
static const char *image(void)
{
    return sparse_path[0] ? sparse_path : fix_path("volume.img");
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
    const char *path = image();
    char block[16], size[16], names[160], out[2048];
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
                          sparse_path[0] ? "lazy_itable_init=1,root_owner=0:0"
                                         : "lazy_itable_init=0,root_owner=0:0",
                          tree ? "-d" : "-q",
                          tree ? fix_path("tree") : "-q",
                          path,
                          size,
                          0};

    snprintf(block, sizeof(block), "%u", bs);
    snprintf(size, sizeof(size), "%dM", mib);
    snprintf(names, sizeof(names), "none,filetype,extent,has_journal,sparse_super,large_file%s",
             features);
    if (!sparse_path[0]) {
        remove(path);
    }
    if (host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        stop("mke2fs", out);
    }
    if (!sparse_path[0]) {
        volume_map();
    }
}

/** Run debugfs with the request `request`, which may write. */
static void debugfs(const char *request)
{
    char out[4096];
    const char *argv[] = {host_tool_path("debugfs"), "-w", "-R", request, image(), 0};

    if (host_command(argv, 0, "/dev/null", out, sizeof(out)) != 0) {
        stop(request, out);
    }
}

/** Whether e2fsck finds nothing wrong with the volume. */
static int sound(const char *what)
{
    char said[4096];
    const char *argv[] = {host_tool_path("e2fsck"), "-fn", image(), 0};
    int rc = host_command(argv, 0, "/dev/null", said, sizeof(said));

    check(rc == 0, "%s: e2fsck -fn says %d: %.180s", what, rc, said);
    return rc == 0;
}

/** Make the checksum of the superblock right, on a volume with checksums. */
static void v_super_seal(void)
{
    if (rd32(disk + SB + S_ROCOMPAT) & SUMS) {
        wr32(disk + SB + 1020, slow_crc(~0u, disk + SB, 1020));
    }
}

/** Make the checksum of inode `ino` right, on a volume with checksums. */
static void v_inode_seal(uint32_t ino)
{
    uint8_t *slot = v_inode(ino), number[4];
    uint32_t sum = slow_crc(~0u, disk + SB + 104, 16);

    if (!(rd32(disk + SB + S_ROCOMPAT) & SUMS)) {
        return;
    }
    wr32(number, ino);
    wr16(slot + 124, 0);
    wr16(slot + 130, 0);
    sum = slow_crc(slow_crc(sum, number, 4), slot + 100, 4);
    sum = slow_crc(sum, slot, 256);
    wr16(slot + 124, sum);
    wr16(slot + 130, sum >> 16);
}

/* ---- a mount ---- */

/** Set or clear the volume's `has_journal`, when it has one. */
static void journal_named(int has)
{
    has = has && rd32(disk + SB + 224) != 0;
    wr32(disk + SB + S_COMPAT, (rd32(disk + SB + S_COMPAT) & ~4u) | (has ? 4u : 0));
    v_super_seal();
}

static struct vfs_mount mnt;
static struct ext2_mount *em;
static struct jbd2 journal; /* its address alone counts here */

/** Write the cache to the volume, whose superblock there hides the journal from
 * the mount: it names it again. */
static void volume_sync(void)
{
    bcache_sync(&dev);
    journal_named(1);
}

/** Mount the volume with a model of its journal, writable. */
static void volume_mount(void)
{
    records[0] = 0;
    disk[SB + 58] |= 1; /* unmounted: a journal's volume is not checked */
    journal_named(0);
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    memset(&mnt, 0, sizeof(mnt));
    memset(&tx, 0, sizeof(tx));
    mnt.type = &vfs_ext4_type;
    mnt.dev = &dev;
    if (mnt.type->mount(&mnt, &dev, 0, "errors=continue") != 0) {
        stop("a volume did not mount", records);
    }
    em = mnt.priv;
    em->mode = EXT2_MODE_RW; /* ext4 without a journal is only read */
    mnt.flags &= ~VFS_MS_RDONLY;
    ext2_journal_model(em, &journal);
    volume_sync();
    records[0] = 0;
}

/** Unmount, all files closed. */
static void volume_unmount(void)
{
    ext2_journal_model(em, 0);
    (void)mnt.type->ops->prepare_unmount(&mnt);
    mnt.type->ops->put(&mnt, mnt.root);
    mnt.type->ops->unmount(&mnt);
    volume_sync();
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

/** Judge a look at the file `n`, whose blocks `r` says, while another reader
 * that shares the file's lock sets the run kept: what stands there is neither
 * gone by nor written over, and the next look after it keeps its own. */
static void kept_judge(struct ext2_node *n, const struct ref *r)
{
    struct ext2_run want = ref_run(r, 6);

    n->extent.index = 0;
    n->extent.count = 0xFFFFFFu;
    n->extent.phys = want.phys + 1000;
    n->extent.state = 0;
    n->extent.epoch = em->dir_check_epoch;
    n->extent.turns = 7;
    check(find_right(n, r, 6, 1), "a look goes by a run that another reader is setting");
    check(n->extent.count == 0xFFFFFFu && n->extent.phys == want.phys + 1000 &&
              n->extent.turns == 7,
          "a look writes over a run that another reader is setting");
    n->extent.turns = 8;
    n->extent.count = 0;
    check(find_right(n, r, 6, 1) && n->extent.count != 0 && n->extent.turns == 10,
          "a look keeps no run once the other reader is done");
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

            n = node_hold(ino);
            kept_judge(n, &r);
            ref_free(&r);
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

    v_inode_seal(ino);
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
        ext2_journal_model(em, 0);
        check(ext2_write_bytes(em, (uint64_t)blk * bs, junk, 2, 0) == 0, "a write");
        ext2_journal_model(em, &journal);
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

/* ---- changes against a plain table ---- */

/* The plain table of one file: for each of its blocks in two windows, the first
 * from block 0 and the second up to the last block a file may have, the block
 * of the volume, 0 for a hole, and whether it is unwritten. */
#define LOW_BLOCKS  110000u
#define MIX_BLOCKS  70000u /* those of the first that changes by chance reach */
#define HIGH_BLOCKS 3000u
#define SLOTS       (LOW_BLOCKS + HIGH_BLOCKS)

static struct {
    uint64_t phys[SLOTS];
    uint8_t unwritten[SLOTS];
    uint32_t taken; /* the slots that have a block */
} table;

/* The blocks of the volume in use, a byte each: at the mount, and by the last
 * file that `ref_read` read, its tree's among them. NULL on a sparse volume,
 * whose bitmaps e2fsck judges. */
static uint8_t *used_first, *used_now;

/** The block of the file that slot `s` of the table is. */
static uint32_t slot_index(uint32_t s)
{
    return s < LOW_BLOCKS ? s : 0xFFFFFFFFu - HIGH_BLOCKS + (s - LOW_BLOCKS);
}

/** The slots from `s` on that lie in the same window. */
static uint32_t slot_left(uint32_t s)
{
    return (s < LOW_BLOCKS ? LOW_BLOCKS : SLOTS) - s;
}

/** Read the volume's bitmaps of blocks into `to`, a byte for each block. A
 * group whose bitmap nobody has written has its own tables alone. */
static void bitmaps_read(uint8_t *to)
{
    uint32_t bs = v_block(), first = rd32(disk + SB + 20), per = rd32(disk + SB + 32), b, k;
    uint32_t blocks = rd32(disk + SB + 4), table = rd32(disk + SB + 40) * 256 / bs;

    memset(to, 0, blocks);
    for (b = first; b < blocks; b++) {
        uint32_t i = (b - first) % per;
        const uint8_t *gd = disk + (first + 1) * bs + (b - first) / per * 32;
        const uint8_t *map = disk + (uint64_t)rd32(gd) * bs;

        if (!(rd16(gd + 18) & 2)) {
            to[b] = map[i / 8] >> (i % 8) & 1;
        } else if (i == 0) {
            to[rd32(gd)] = to[rd32(gd + 4)] = 1;
            for (k = 0; k < table; k++) {
                to[rd32(gd + 8) + k] = 1;
            }
        }
    }
}

/** Judge inode `ino` on the volume by the table: every block of the file, the
 * form of the tree, the count of blocks in the inode, and that the bitmaps have
 * what they had at first, the file's blocks and its tree's, and no more. */
static void table_judge(struct ext2_node *n, const char *what)
{
    uint32_t blocks = rd32(disk + SB + 4), sectors = v_block() / 512, i, k, seen = 0, wrong = 0;
    struct ref r;

    volume_sync();
    if (used_now) {
        memset(used_now, 0, blocks);
    }
    ref_seen = used_now;
    ref_read(&r, n->ino);
    ref_seen = 0;
    check(!r.fault, "%s: the test's reader finds a bad %s", what, r.fault ? r.fault : "");
    for (i = 0; i < r.n; i++) {
        const struct ref_extent *e = &r.e[i];
        uint32_t s =
            e->index < LOW_BLOCKS ? e->index : e->index - slot_index(LOW_BLOCKS) + LOW_BLOCKS;

        for (k = 0; k < e->count; k++) {
            wrong += s + k >= SLOTS || table.phys[s + k] != e->phys + k ||
                     table.unwritten[s + k] != e->unwritten;
            if (used_now) {
                used_now[e->phys + k]++;
            }
        }
        seen += e->count;
    }
    check(wrong == 0 && seen == table.taken, "%s: %u blocks are wrong, %u for %u", what, wrong,
          seen, table.taken);
    i = rd32(v_inode(n->ino) + 28);
    check(i == (seen + r.nodes) * sectors, "%s: %u sectors for %u blocks and %u nodes", what, i,
          seen, r.nodes);
    ref_free(&r);

    if (!used_now) {
        return;
    }
    bitmaps_read(used_now + blocks);
    for (i = wrong = 0; i < blocks; i++) {
        wrong += used_now[blocks + i] != used_first[i] + used_now[i];
    }
    check(wrong == 0, "%s: %u bits of the bitmaps are wrong", what, wrong);
}

/** Begin a table for inode `ino`, which has no block: its node, with the size
 * of the volume's largest file, so that no block lies past its end. */
static struct ext2_node *table_begin(uint32_t ino)
{
    uint32_t blocks = rd32(disk + SB + 4);
    struct ext2_node *n = node_hold(ino);
    struct ext2_tx t;

    memset(&table, 0, sizeof(table));
    free(used_first);
    free(used_now);
    used_first = used_now = 0;
    if (!sparse_path[0]) {
        used_first = memory(malloc(blocks));
        used_now = memory(malloc(2ul * blocks));
        bitmaps_read(used_first);
    }
    ext2_node_lock(n);
    (void)ext2_tx_begin(em, &t, 2, 0);
    ext2_node_size_set(n, ext2_size_limit(em, n));
    check(ext2_inode_store(em, n) == 0, "the size is not stored");
    ext2_tx_end(&t);
    return n;
}

/** Call `ext2_map` for slot `s` in a handle of its own, which has the room its
 * contract asks for, and store the inode. */
static int map_call(struct ext2_node *n, uint32_t s, uint32_t most, int how, struct ext2_run *run)
{
    uint32_t root[15];
    struct ext2_tx t;
    int rc, err;

    memcpy(root, n->block, sizeof(root));
    (void)ext2_tx_begin(em, &t, EXT2_MAP_ROOM + 2, 0);
    rc = ext2_map(em, n, slot_index(s), most, how, run);
    check(memcmp(root, n->block, sizeof(root)) == 0 || (n->unstored & EXT2_MARKED),
          "a root changed and the inode not marked");
    err = n->fenced ? 0 : ext2_inode_store(em, n);
    ext2_tx_end(&t);
    check(err == 0 || tx_refused, "the inode is not stored: %d", err);
    return rc;
}

/** Judge what `ext2_map` gave for slot `s` by the table, and bring the table up
 * to it. */
static void map_note(uint32_t s, uint32_t most, int how, const struct ext2_run *run)
{
    int hole = table.phys[s] == 0, was = table.unwritten[s], wrong = 0;
    int want = hole ? EXT2_RUN_HOLE : was ? EXT2_RUN_UNWRITTEN : 0;
    uint32_t i;

    if (hole && how != EXT2_MAP_FIND && how != EXT2_MAP_WRITTEN) {
        want = EXT2_RUN_NEW | (how != EXT2_MAP_TAKE ? EXT2_RUN_UNWRITTEN : 0);
    } else if (!hole && (how == EXT2_MAP_WRITTEN || how == EXT4_MAP_ZERO)) {
        want = how == EXT4_MAP_ZERO ? EXT2_RUN_UNWRITTEN : 0;
    }
    check(run->count > 0 && run->count <= most && run->state == want,
          "slot %u, %u blocks, %d: a run of %u in state %d for %d", s, most, how, run->count,
          run->state, want);
    for (i = 0; i < run->count && i < most; i++) {
        uint64_t phys = want & EXT2_RUN_HOLE ? 0 : run->phys + i;

        if (want & EXT2_RUN_NEW) {
            wrong += table.phys[s + i] != 0 || phys == 0;
            table.phys[s + i] = phys;
            table.taken++;
        }
        wrong +=
            table.phys[s + i] != phys || (!(want & EXT2_RUN_NEW) && table.unwritten[s + i] != was);
        table.unwritten[s + i] = (want & EXT2_RUN_UNWRITTEN) != 0;
    }
    check(wrong == 0, "slot %u, %u blocks, %d: %d blocks of the run are wrong", s, most, how,
          wrong);
}

/** Release the slots [`s`, `s` + `count`), or all from `s` on for ~0. */
static void unmap_call(struct ext2_node *n, uint32_t s, uint32_t count)
{
    uint32_t to = count == ~0u ? ~0u : slot_index(s) + count, i;
    int rc = ext2_unmap(em, n, slot_index(s), to);

    /* A hole inside an extent may want a block for the tree. */
    if (rc == -ENOSPC && count != ~0u) {
        struct ext2_run run;

        for (i = s; i < s + count; i++) { /* the end of the range may be gone */
            if (table.phys[i] != 0 && map_call(n, i, 1, EXT2_MAP_FIND, &run) == 0 &&
                (run.state & EXT2_RUN_HOLE)) {
                table.phys[i] = table.unwritten[i] = 0;
                table.taken--;
            }
        }
        return;
    }
    check(rc == 0, "the release of %u from slot %u: %d: %.120s", count, s, rc, records);
    for (i = s; i < (count == ~0u ? SLOTS : s + count); i++) {
        table.taken -= table.phys[i] != 0;
        table.phys[i] = table.unwritten[i] = 0;
    }
}

/** One change by chance, of up to `reach` blocks, `less` of 100 of them a
 * release. -ENOSPC, or 0. */
static int change_make(struct ext2_node *n, uint32_t reach, uint32_t less)
{
    uint32_t s = chance(8) ? chance(MIX_BLOCKS) : LOW_BLOCKS + chance(HIGH_BLOCKS);
    uint32_t most = 1 + chance(reach), what = chance(100);
    struct ext2_run run;
    int how, rc;

    most = most < slot_left(s) ? most : slot_left(s);
    if (what < less) {
        unmap_call(n, s, less > 50 && chance(400) == 0 ? ~0u : most);
        return 0;
    }
    what = chance(100);
    how = what < 40   ? EXT2_MAP_TAKE
          : what < 60 ? EXT2_MAP_RESERVE
          : what < 85 ? EXT2_MAP_WRITTEN
          : what < 95 ? EXT4_MAP_ZERO
                      : EXT2_MAP_FIND;
    rc = map_call(n, s, most, how, &run);
    if (rc == 0) {
        map_note(s, most, how, &run);
    }
    check(rc == 0 || rc == -ENOSPC, "slot %u, %u blocks, %d: %d: %.120s", s, most, how, rc,
          records);
    return rc;
}

/** Judge what debugfs prints of the file's extents by the table. */
static void debugfs_judge(uint32_t ino, const char *what)
{
    static char said[4000000];
    char request[40];
    const char *argv[] = {host_tool_path("debugfs"), "-R", request, image(), 0};
    uint32_t seen = 0, wrong = 0, k;
    const char *p;

    snprintf(request, sizeof(request), "dump_extents -l <%u>", ino);
    if (host_command(argv, 0, "/dev/null", said, sizeof(said)) != 0) {
        stop(request, said);
    }
    /* " 1/ 1   2/ 84     1 -     3  8193 -  8195      3 Uninit" */
    p = strstr(said, "\n");
    while (p && p[1]) {
        const char *end = strstr(p + 1, "\n"), *uninit = strstr(p + 1, "Uninit");
        uint64_t v[9];
        uint32_t i, s;

        for (i = 0; i < 9; i++) {
            for (p++; *p && (*p < '0' || *p > '9'); p++) {
            }
            for (v[i] = 0; *p >= '0' && *p <= '9'; p++) {
                v[i] = v[i] * 10 + (uint32_t)(*p - '0');
            }
            p--;
        }
        s = (uint32_t)v[4];
        s = s < LOW_BLOCKS ? s : s - slot_index(LOW_BLOCKS) + LOW_BLOCKS;
        for (k = 0; k < v[8]; k++) {
            wrong += s + k >= SLOTS || table.phys[s + k] != v[6] + k ||
                     table.unwritten[s + k] != (uninit != 0 && uninit < end);
        }
        seen += (uint32_t)v[8];
        p = end;
    }
    check(wrong == 0 && seen == table.taken, "%s: debugfs prints %u blocks wrong, %u for %u", what,
          wrong, seen, table.taken);
}

/** `steps` changes by chance, of up to `reach` blocks, of an empty file on a
 * volume of `mib` MiB with blocks of `bs` bytes and checksums in the trees. The
 * file grows and shrinks in `turns` turns. It is judged by the
 * table every few hundred, and by e2fsck and debugfs, with the volume
 * unmounted, every few thousand. */
static void random_volume(uint32_t bs, int mib, uint32_t steps, uint32_t reach, uint32_t turns)
{
    uint32_t ino, step, full = 0, deep = 0, most = 0;
    struct ext2_node *n;
    char what[80];

    tree_make(1024);
    volume_make(bs, ",metadata_csum,huge_file", mib, 0);
    debugfs("write /dev/null file");
    ino = v_find("file");
    volume_mount();
    n = table_begin(ino);
    for (step = 1; step <= steps && fails < 20; step++) {
        full += change_make(n, reach, step * (uint64_t)turns / steps % 2 ? 70 : 10) == -ENOSPC;
        deep = deep > n->block[1] >> 16 ? deep : n->block[1] >> 16;
        most = most > table.taken ? most : table.taken;
        snprintf(what, sizeof(what), "%u bytes, %d MiB, step %u", bs, mib, step);
        if (step % 512 == 0 || step == steps) {
            table_judge(n, what);
        }
        if (step % 8192 == 0 || step == steps) {
            ext2_node_unlock(n);
            node_drop(n);
            volume_unmount();
            (void)sound(what);
            debugfs_judge(ino, what);
            volume_mount();
            n = node_hold(ino);
            ext2_node_lock(n);
        }
    }
    unmap_call(n, 0, ~0u);
    table_judge(n, "all released");
    check(n->blocks == 0 && n->block[1] >> 16 == 0, "an empty file has %lu sectors",
          (unsigned long)n->blocks);
    check(most > 1000 && full < steps / 2, "%u blocks at most, %u times full", most, full);
    printf("%u bytes, %d MiB: %u changes, %u levels, %u blocks at most, %u times full\n", bs, mib,
           steps, deep, most, full);
    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
    (void)sound("all released");
}

/** 100,000 changes by chance, on volumes with room and one that fills up. */
static void random_rows(void)
{
    random_volume(1024, 96, 40000, 2, 2);
    random_volume(4096, 256, 20000, 600, 8);
    random_volume(2048, 64, 20000, 40, 8);
    random_volume(1024, 16, 20000, 60, 8);
}

#define SMALL ",^huge_file" /* files of 2 TiB at most */

/** Mount a new volume of `mib` MiB, with blocks of `bs` bytes, checksums in its
 * trees, the features `features` and an empty file, and begin the file's table.
 * Without SMALL among them a file may have 2^32 - 1 blocks. */
static struct ext2_node *file_begin(uint32_t bs, const char *features, int mib)
{
    char names[160];

    snprintf(names, sizeof(names), ",metadata_csum,huge_file%s", features);
    volume_make(bs, names, mib, 0);
    debugfs("write /dev/null file");
    volume_mount();
    return table_begin(v_find("file"));
}

/** Unmount, and hold the file `ino` again after a new mount. */
static struct ext2_node *file_again(struct ext2_node *n)
{
    uint32_t ino = n->ino;

    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
    volume_mount();
    n = node_hold(ino);
    ext2_node_lock(n);
    return n;
}

/** End the work on a file, whose volume e2fsck then finds sound. */
static void file_end(struct ext2_node *n, const char *what)
{
    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
    (void)sound(what);
}

/** Bring all slots [`from`, `to`) into the state `how` asks for, at most `most`
 * in one call. */
static void range_make(struct ext2_node *n, uint32_t from, uint32_t to, uint32_t most, int how)
{
    struct ext2_run run;

    while (from < to) {
        uint32_t want = to - from < most ? to - from : most;
        int rc = map_call(n, from, want, how, &run);

        if (rc != 0) {
            check(0, "slot %u, %d: %d: %.120s", from, how, rc, records);
            return;
        }
        map_note(from, want, how, &run);
        from += run.count;
    }
}

/** The extents of `n` on the volume. */
static uint32_t extents(const struct ext2_node *n)
{
    struct ref r;
    uint32_t count;

    volume_sync();
    ref_read(&r, n->ino);
    count = r.n;
    ref_free(&r);
    return count;
}

/** The blocks of the longest extent of `n` on the volume. */
static uint32_t longest(const struct ext2_node *n)
{
    struct ref r;
    uint32_t i, most = 0;

    volume_sync();
    ref_read(&r, n->ino);
    for (i = 0; i < r.n; i++) {
        most = most > r.e[i].count ? most : r.e[i].count;
    }
    ref_free(&r);
    return most;
}

/** Runs that go on where their neighbours end become one extent, whichever way
 * they came, up to the longest there is, and over the edge of a group. */
static void joins_rows(void)
{
    struct ext2_node *n = file_begin(1024, "", 64);
    uint32_t i;

    range_make(n, 0, 100, 1, EXT2_MAP_TAKE);
    check(extents(n) == 1, "a file written in order has %u extents", extents(n));
    range_make(n, 200, 300, 7, EXT2_MAP_RESERVE);
    check(extents(n) == 2, "with a range reserved behind a hole %u", extents(n));
    for (i = 0; i < 100; i++) {
        range_make(n, 200 + i * 37 % 100, 201 + i * 37 % 100, 1, EXT2_MAP_WRITTEN);
    }
    check(extents(n) == 2, "and with it written by chance %u", extents(n));
    range_make(n, 100, 200, 100, EXT2_MAP_TAKE);
    check(extents(n) == 1, "and with the hole filled %u", extents(n));
    unmap_call(n, 50, 1);
    unmap_call(n, 299, 1);
    unmap_call(n, 0, 1);
    check(extents(n) == 2, "and with three blocks gone %u", extents(n));
    table_judge(n, "joins");
    unmap_call(n, 0, ~0u);

    /* Written in order, the nodes fill: 84 extents each, the last the rest. */
    for (i = 0; i < 1000; i++) {
        range_make(n, 5 * i, 5 * i + 3, 3, EXT2_MAP_RESERVE);
        if (i % 84 == 83) { /* the last of a full leaf, in three */
            range_make(n, 5 * i + 1, 5 * i + 2, 1, EXT2_MAP_WRITTEN);
            unmap_call(n, 5 * i + 1, 2);
        }
    }
    table_judge(n, "in order");
    check(n->blocks / 2 - table.taken <= 1000 / 84 + 3, "1,000 extents in order have %u nodes",
          n->blocks / 2 - table.taken);
    unmap_call(n, 0, 4000);
    unmap_call(n, 4010, ~0u);
    check(n->block[1] >> 16 == 0, "two extents in a tree of %u levels", n->block[1] >> 16);
    table_judge(n, "narrowed");
    file_end(n, "joins");

    /* The groups' own blocks lie together at the front, so that runs go from
     * group to group. */
    n = file_begin(4096, ",flex_bg", 1024);
    range_make(n, 0, 109000, ~0u, EXT2_MAP_RESERVE);
    check(longest(n) == 32767, "the longest unwritten extent has %u blocks", longest(n));
    table_judge(n, "the longest unwritten");
    range_make(n, 0, 109000, ~0u, EXT2_MAP_WRITTEN);
    table_judge(n, "the longest written");
    unmap_call(n, 0, ~0u);
    n = file_again(n); /* the search for blocks begins at the front again */
    range_make(n, 0, 109000, ~0u, EXT2_MAP_TAKE);
    check(longest(n) == 32768, "the longest extent has %u blocks", longest(n));
    table_judge(n, "the longest");
    range_make(n, 0, 109000, ~0u, EXT4_MAP_ZERO);
    table_judge(n, "the longest zeroed");
    range_make(n, 0, 109000, ~0u, EXT2_MAP_WRITTEN);

    /* An extent over the edge of a group goes in two rounds, first or not. The
     * tree has its leaf before, whose block could lie at the edge. */
    for (i = 0; i < 6; i++) {
        unmap_call(n, 100 + 2 * i, 1);
    }
    check(n->block[1] >> 16 == 1, "a tree of %u levels", n->block[1] >> 16);
    for (i = 1;
         i < 109000 && (table.phys[i] % 32768 != 0 || table.phys[i - 1] + 1 != table.phys[i]);
         i++) {
    }
    unmap_call(n, i - 40, 80);
    range_make(n, i - 40, i + 40, 40, EXT2_MAP_RESERVE);
    range_make(n, i - 10, i + 10, 5, EXT2_MAP_WRITTEN);
    table_judge(n, "over the edge of a group");
    tx_rounds = 0;
    unmap_call(n, i - 5, 10);
    check(tx_rounds == 3, "%u rounds for a hole over the edge", tx_rounds);
    range_make(n, i - 5, i + 5, 5, EXT2_MAP_TAKE);
    tx_rounds = 0;
    unmap_call(n, i - 10, 50);
    check(tx_rounds == 4, "%u rounds for two extents, one over the edge", tx_rounds);
    table_judge(n, "holes over the edge of a group");
    range_make(n, i - 10, i + 40, 999, EXT2_MAP_TAKE);
    unmap_call(n, 20000, 40000);
    table_judge(n, "a long hole");
    range_make(n, 20000, 60000, 999, EXT2_MAP_TAKE);
    table_judge(n, "the hole filled");
    n = file_again(n);
    unmap_call(n, 1, ~0u);
    table_judge(n, "one block left");
    check(extents(n) == 1, "one block has %u extents", extents(n));
    file_end(n, "the longest");
}

/* ---- the deepest trees ---- */

/* What `craft` builds with: blocks of the volume, taken and not yet used, and
 * the next slot of the table. */
static struct {
    uint32_t blk[1600], next, slot;
    uint32_t ino, hole; /* the hole in the full leaf */
} crafts;

/** Make the entry at `e` for a node `height` above the leaves, or for an extent
 * of one block when `height` is -1, behind a hole of a block. A node on the
 * way, `full`, has as many entries as it has room for, and the one at place
 * `at` of three, the first, the middle or the last, is on the way as well. Any
 * other has one entry. */
static void craft(uint8_t *e, int height, int full, int at)
{
    uint32_t blk = crafts.blk[crafts.next++], room = (v_block() - 12) / 12, i, count, on;
    uint8_t *p = disk + (uint64_t)blk * v_block();

    if (height < 0) {
        wr32(e, crafts.slot);
        wr16(e + 4, 1);
        wr16(e + 6, 0);
        wr32(e + 8, blk);
        table.phys[crafts.slot] = blk;
        table.taken++;
        crafts.slot += 2;
        return;
    }
    count = full ? room : 1;
    on = at == 0 ? 0 : at == 1 ? room / 2 : room - 1;
    memset(p, 0, v_block());
    for (i = 0; i < count; i++) {
        if (full && height == 0 && i == on) {
            crafts.hole = crafts.slot + 1;
        }
        craft(p + 12 + i * 12, height - 1, full && i == on, at);
    }
    wr16(p, 0xF30A);
    wr16(p + 2, count);
    wr16(p + 4, room);
    wr16(p + 6, (uint32_t)height);
    v_seal(p, crafts.ino);
    memcpy(e, p + 12, 4);
    wr32(e + 4, blk);
    wr32(e + 8, 0);
}

/** Give the empty file `n` a tree of `depth` levels whose nodes on the way to
 * the hole `crafts.hole` are full (`craft`). The file as a new mount has it. */
static struct ext2_node *deep_make(struct ext2_node *n, int depth, int at)
{
    uint8_t *slot = v_inode(n->ino), *root = slot + 40;
    struct ext2_tx t;
    uint32_t i;

    for (i = 0; i < 1600; i++) {
        (void)ext2_tx_begin(em, &t, 8, 0);
        check(ext2_alloc_block(em, 0, &crafts.blk[i]) == 0, "a block to craft with");
        ext2_tx_end(&t);
    }
    crafts.next = 0;
    crafts.slot = 2;
    crafts.ino = n->ino;
    volume_sync();
    for (i = 0; i < 4; i++) {
        craft(root + 12 + i * 12, depth - 1, i == (uint32_t)at * 3 / 2, at);
    }
    wr16(root + 2, 4);
    wr16(root + 6, (uint32_t)depth);
    wr32(slot + 28, crafts.next * (v_block() / 512));
    v_inode_seal(n->ino);
    n->block[1] = 0;
    memcpy(n->block, root, 60);
    n->blocks = rd32(slot + 28);
    for (i = crafts.next; i < 1600; i++) {
        (void)ext2_tx_begin(em, &t, 8, 0);
        ext2_block_unwind(em, crafts.blk[i]);
        ext2_tx_end(&t);
    }
    volume_sync();
    return file_again(n);
}

/** A block put between the extents of a leaf that is full, as is each node
 * above it: with four levels under the root the tree gets a fifth, and with
 * five it is -EFBIG and nothing changes. All of it is then released. */
static void deep_rows(void)
{
    int depth, at;

    for (depth = 1; depth <= 5; depth++) {
        for (at = 0; at < 3; at++) {
            struct ext2_node *n = file_begin(1024, "", 16);
            struct ext2_run run;
            char what[60];
            int rc;

            snprintf(what, sizeof(what), "%d levels, way %d", depth, at);
            n = deep_make(n, depth, at);
            table_judge(n, what);
            tx_most = 0;
            rc = map_call(n, crafts.hole, 1, EXT2_MAP_RESERVE, &run);
            check(rc == (depth == 5 ? -EFBIG : 0), "%s: a block more: %d: %.120s", what, rc,
                  records);
            if (rc == 0) {
                map_note(crafts.hole, 1, EXT2_MAP_RESERVE, &run);
            }
            check(n->block[1] >> 16 == (uint32_t)(depth < 5 ? depth + 1 : 5), "%s: now %u", what,
                  n->block[1] >> 16);
            table_judge(n, what);
            printf("%s: a block more changes %u blocks", what, tx_most);
            tx_most = 0;
            n = file_again(n);
            unmap_call(n, 0, 2 * (LOW_BLOCKS / 8));
            table_judge(n, what);
            check(n->blocks == 0 && n->block[1] >> 16 == 0, "%s: released, %u sectors", what,
                  n->blocks);
            printf(", and the release %u in one handle\n", tx_most);
            file_end(n, what);
        }
    }
}

/* ---- failures ---- */

/* The changes made with each allocation of memory, each read and each leave of
 * the journal failed in turn, on a tree of four levels on whose way to
 * `crafts.hole` all is full. */
static const char *const failing[] = {"a block more",
                                      "the way released",
                                      "a hole in an extent",
                                      "a part made written",
                                      "the front of a leaf released",
                                      "a range inserted",
                                      "a range collapsed",
                                      "all but a leaf released"};

/** Make change `which` of `failing`. */
static int failing_make(struct ext2_node *n, int which)
{
    struct ext2_run run;

    switch (which) {
    case 0:
        return map_call(n, crafts.hole, 1, EXT2_MAP_RESERVE, &run);
    case 1:
        return ext2_unmap(em, n, crafts.hole - 60, crafts.hole + 60);
    case 2:
        return ext2_unmap(em, n, LOW_BLOCKS - 90, LOW_BLOCKS - 80);
    case 4:
        return ext2_unmap(em, n, 2, 3);
    case 5: /* in an extent of 50 blocks, which is cut in two */
        return ext4_extent_shift(em, n, LOW_BLOCKS - 90, 40, 0);
    case 6: /* all the file has */
        return ext4_extent_shift(em, n, 2, 2, 1);
    case 7: /* the tree gets lower */
        return ext2_unmap(em, n, 4, ~0u);
    }
    return map_call(n, LOW_BLOCKS - 90, 10, EXT2_MAP_WRITTEN, &run);
}

/** Take the table from the file as the driver finds it, once a change failed:
 * each block is as it was or, in a release, gone. */
static void table_after(struct ext2_node *n, int which, const char *what)
{
    uint32_t s, wrong = 0;

    for (s = 0; s < SLOTS; s++) {
        struct ext2_run run;
        int rc = ext4_extent_find(em, n, slot_index(s), 1, &run);

        if (rc == 0 && (run.state & EXT2_RUN_HOLE) && table.phys[s] != 0) {
            wrong += which == 0 || which == 3 || which == 5 || which == 6;
            table.phys[s] = table.unwritten[s] = 0;
            table.taken--;
        }
        wrong += rc != 0 || run.phys != table.phys[s] ||
                 (run.state & EXT2_RUN_UNWRITTEN) != table.unwritten[s] * EXT2_RUN_UNWRITTEN;
    }
    check(wrong == 0, "%s: %u blocks are wrong", what, wrong);
}

/** The file of `n` on the volume `kept`, which takes the place of the one
 * mounted. */
static struct ext2_node *file_kept(struct ext2_node *n, const uint8_t *kept)
{
    uint32_t ino = n->ino;

    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
    memcpy(disk, kept, disk_bytes);
    volume_mount();
    n = node_hold(ino);
    ext2_node_lock(n);
    return n;
}

/** Make change `which` with failure `k` of kind `kind`, 0 memory, 1 a read, 2 a
 * leave and 3 the first leave for a block, and 4 and 5 as 0 and 1 while a
 * commit waits for the handle, on the volume `kept`: the file is as it was,
 * with no block taken that it lacks, or the journal is aborted and the node
 * fenced. Whether there were so many to fail. */
static int failure_judge(struct ext2_node **held, int which, int kind, int k, const uint8_t *kept)
{
    static const char *const kinds[] = {"allocation",
                                        "read",
                                        "leave",
                                        "first leave",
                                        "allocation in a closing transaction",
                                        "read in a closing transaction"};
    struct ext2_node *n = *held = file_kept(*held, kept);
    char what[90];
    int rc, met;

    journal.error = 0;
    snprintf(what, sizeof(what), "%s, %s %d", failing[which], kinds[kind], k);
    tx_waits = kind >= 4;
    kind = kind >= 4 ? kind - 4 : kind;
    heap_left = kind == 0 ? k : -1;
    heap_failed = 0;
    reads_left = kind == 1 ? k : -1;
    tx_left = kind == 2 ? k : -1;
    tx_first = kind == 3 ? k : -1;
    tx_poor = kind == 1;
    rc = failing_make(n, which);
    tx_poor = tx_waits = 0;
    met = kind == 0 ? heap_failed : kind == 1 ? reads_left < 0 : tx_refused;
    heap_left = reads_left = tx_left = tx_first = -1;
    tx_refused = 0;
    if (!met) {
        check(rc == 0 && !n->fenced, "%s: none, and yet %d", what, rc);
        return 0;
    }
    check((journal.error != 0) == (n->fenced != 0), "%s: aborted %d, fenced %d", what,
          journal.error, n->fenced);
    check(kind == 2 || !n->fenced, "%s: a change stopped half way: %.120s", what, records);
    fenced_seen += n->fenced != 0;
    if (!n->fenced && rc != 0) {
        table_after(n, which, what);
    }
    if (kind < 2 && rc != 0) {
        table_judge(n, what);
    }
    n->unstored = kind >= 2 ? 0 : n->unstored; /* an aborted journal takes nothing */
    return 1;
}

/** Each failure of change `which` of `failing` on the volume `kept`, whose
 * table is `was`. */
static void failures_each(struct ext2_node **held, int which, const uint8_t *kept,
                          const uint8_t *was)
{
    int kind, k;

    for (kind = 0; kind < (which == 0 ? 6 : 4); kind++) { /* the one with new nodes */
        int by = which == 6 && kind > 0 ? 29 : 1;         /* of each of a thousand nodes */

        for (k = 0; k < 9000 && failure_judge(held, which, kind, k, kept); k += by) {
            memcpy(&table, was, sizeof(table));
        }
        check(k < 9000, "%s: failures without end", failing[which]);
        printf("%s: %d failures of kind %d\n", failing[which], k, kind);
        memcpy(&table, was, sizeof(table));
    }
}

/** Each failure of each change of `failing`. */
static void failures_rows(void)
{
    struct ext2_node *n = file_begin(1024, "", 16);
    uint32_t target = host_cache_target;
    int which, k;
    uint8_t *kept, *was;

    host_cache_target = 2 * TX_BLOCKS; /* one handle has all of a change */
    n = deep_make(n, 4, 1);
    range_make(n, LOW_BLOCKS - 100, LOW_BLOCKS - 50, 50, EXT2_MAP_RESERVE);
    range_make(n, 3, 4, 1, EXT2_MAP_RESERVE); /* a second extent in the first leaf */
    table_judge(n, "before the failures");
    kept = memory(malloc(disk_bytes));
    was = memory(malloc(sizeof(table)));
    memcpy(kept, disk, disk_bytes);
    memcpy(was, &table, sizeof(table));
    for (which = 0; which < 7; which++) {
        failures_each(&n, which, kept, was);
    }
    host_cache_target = target; /* and a move that needs many handles */
    for (k = 0; k < 100; k += 9) {
        check(failure_judge(&n, 6, 1, k, kept), "%s: %d reads", failing[6], k);
        memcpy(&table, was, sizeof(table));
    }

    /* The deep tree with few leaves, all but one of which go. */
    n = file_kept(n, kept);
    unmap_call(n, 30, ~0u);
    table_judge(n, "a deep tree of few leaves");
    memcpy(kept, disk, disk_bytes);
    memcpy(was, &table, sizeof(table));
    failures_each(&n, 7, kept, was);
    check(n->block[1] >> 16 == 0, "one leaf in a tree of %u levels", n->block[1] >> 16);
    check(fenced_seen > 0, "no change was stopped half way");
    free(kept);
    free(was);
    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
}

/** A release that stops after each of its handles: the tree is whole there, the
 * inode stored and every block accounted for, and the next one goes on. */
static void stops_rows(void)
{
    struct ext2_node *n = file_begin(1024, "", 64);
    uint32_t i, stops;

    for (i = 0; i < 6000; i++) {
        (void)change_make(n, 2, 5);
    }
    for (stops = 0; fails == 0; stops++) {
        int rc;

        tx_ends = 1 + (long)chance(3);
        rc = ext2_unmap(em, n, 0, ~0u);
        tx_ends = -1;
        if (rc == 0) {
            break;
        }
        table_after(n, 1, "a stop");
        if (stops % 8 == 0) {
            table_judge(n, "a stop");
            n = file_again(n);
        }
    }
    printf("a release with %u stops\n", stops);
    check(stops > 100 && n->blocks == 0, "%u stops, %u sectors", stops, n->blocks);
    file_end(n, "after the stops");
}

/* ---- moves ---- */

/** Move the first window of the table from slot `from` on by `by` slots, `down`
 * over slots that are empty or up. */
static void table_move(uint32_t from, uint32_t by, int down)
{
    uint32_t to = down ? from - by : from + by, count = LOW_BLOCKS - (down ? from : to);
    uint32_t clear = down ? LOW_BLOCKS - by : from;

    memmove(&table.phys[to], &table.phys[from], count * sizeof(table.phys[0]));
    memmove(&table.unwritten[to], &table.unwritten[from], count);
    memset(&table.phys[clear], 0, by * sizeof(table.phys[0]));
    memset(&table.unwritten[clear], 0, by);
}

/** The slot after the last one of the first window that has a block. */
static uint32_t table_end(void)
{
    uint32_t end = LOW_BLOCKS;

    while (end > 0 && table.phys[end - 1] == 0) {
        end--;
    }
    return end;
}

/** Take the first window of the table from the volume, after a move that
 * stopped between two handles: the file has the blocks it had, in the order it
 * had them in, and none at another place than before the move or after it. */
static void table_stopped(struct ext2_node *n, uint32_t by, int down)
{
    static uint64_t phys[LOW_BLOCKS];
    static uint32_t index[LOW_BLOCKS];
    uint32_t had = 0, i, k, wrong = 0;
    struct ref r;

    for (i = 0; i < LOW_BLOCKS; i++) {
        if (table.phys[i] != 0) {
            phys[had] = table.phys[i];
            index[had++] = i;
        }
    }
    volume_sync();
    ref_read(&r, n->ino);
    check(!r.fault, "a stopped move: the test's reader finds a bad %s", r.fault ? r.fault : "");
    memset(&table, 0, sizeof(table));
    for (i = 0; i < r.n && !r.fault; i++) {
        for (k = 0; k < r.e[i].count; k++) {
            uint32_t at = r.e[i].index + k, was = table.taken++;

            wrong += was >= had || phys[was] != r.e[i].phys + k ||
                     (index[was] != at && index[was] != (down ? at + by : at - by));
            table.phys[at] = r.e[i].phys + k;
            table.unwritten[at] = (uint8_t)r.e[i].unwritten;
        }
    }
    check(wrong == 0 && table.taken == had, "a stopped move: %u blocks wrong, %u for %u", wrong,
          table.taken, had);
    ref_free(&r);
}

/** Collapse a range by chance, or insert one, and judge the file by the table.
 * `stops` lets it stop between two handles. Whether it did. */
static int move_make(struct ext2_node *n, int stops)
{
    uint32_t end = table_end(), by = 1 + chance(chance(3) ? 60 : 4000), from = chance(end + 40);
    int down = chance(2) || end + by >= LOW_BLOCKS, rc;
    uint64_t size = n->size, bytes = (uint64_t)by * v_block();

    if (down) {
        unmap_call(n, from, by);
        from += by;
    }
    tx_tight = chance(3) ? (long)chance(9) : -1;
    tx_ends = stops ? (long)chance(3) : -1;
    if (stops) {
        tx_tight = (long)chance(9);
    }
    rc = ext4_extent_shift(em, n, from, by, down);
    stops = tx_ends == 0 && rc == -EIO;
    tx_tight = tx_ends = -1;
    if (stops) {
        table_stopped(n, by, down);
        check(n->size == (down ? size : size + bytes) || n->size == size,
              "a stopped move leaves the size %lu", (unsigned long)n->size);
    } else {
        check(rc == 0, "a move of %u from %u, down %d: %d: %.120s", by, from, down, rc, records);
        check(n->size == (down ? size - bytes : size + bytes), "a move makes the size %lu of %lu",
              (unsigned long)n->size, (unsigned long)size);
        table_move(from, by, down);
    }
    table_judge(n, down ? "a range collapsed" : "a range inserted");
    return stops;
}

/** Ranges collapsed and inserted by chance in files of many extents, in one
 * handle or in several, some of them stopped between two. */
static void moves_rows(void)
{
    static const struct {
        uint32_t bs, fill, reach, steps;
        int mib;
    } volumes[] = {{1024, 24000, 2, 250, 96}, {4096, 2000, 300, 250, 256}, {2048, 3, 9, 250, 16}};
    uint32_t v, i, stops, deep;

    for (v = 0; v < 3; v++) {
        struct ext2_node *n = file_begin(volumes[v].bs, "", volumes[v].mib);

        ext2_node_size_set(n, (uint64_t)0x7FFFFFFFu * v_block());
        for (i = 0; i < volumes[v].fill; i++) {
            (void)change_make(n, volumes[v].reach, 5);
        }
        range_make(n, SLOTS - 1, SLOTS, 1, EXT2_MAP_RESERVE);
        check(ext4_extent_shift(em, n, 0, 1, 0) == -EINVAL, "a move past the last block");
        table_judge(n, "a move past the last block");
        unmap_call(n, LOW_BLOCKS, ~0u);
        deep = n->block[1] >> 16;
        for (i = stops = 0; i < volumes[v].steps && fails == 0; i++) {
            stops += (uint32_t)move_make(n, i % 3 == 2);
            (void)change_make(n, 40, 40);
            unmap_call(n, LOW_BLOCKS, ~0u);
            if (i % 50 == 49) {
                n = file_again(n);
            }
        }
        printf("%u moves in a tree of %u levels, %u stopped between two handles\n",
               volumes[v].steps, deep, stops);
        check(v != 0 || stops > 20, "%u moves were stopped", stops);
        file_end(n, "moves");
    }
}

/** Take block `index` of the directory `n` with the leave for block `k` that is
 * new to the handle refused: either nothing is taken, or the block can be held
 * for its names. Whether there were so many leaves. */
static int directory_refused(struct ext2_node *n, uint32_t index, int k)
{
    uint32_t had = n->blocks, root[15];
    struct ext2_run run;
    struct ext2_meta m;
    struct ext2_tx t;
    int rc, met;

    memcpy(root, n->block, sizeof(root));
    (void)ext2_tx_begin(em, &t, EXT2_MAP_ROOM + 2, 0);
    tx_first = k;
    rc = ext2_map(em, n, index, 9, EXT2_MAP_TAKE, &run);
    met = tx_refused;
    tx_first = met ? -1 : 0; /* the next one new to the handle */
    tx_refused = 0;
    if (rc == 0) {
        rc = ext2_meta_get_node(em, META_DIR, n, run.phys, META_NEW, &m);
        check(rc == 0 && run.count == 1, "block %u of a directory is taken and not held: %d", index,
              rc);
        rc = rc == 0 ? ext2_meta_put(&m, 1) : rc;
    } else {
        check(met && n->blocks == had && memcmp(root, n->block, sizeof(root)) == 0,
              "block %u of a directory is refused, %d, and yet taken", index, rc);
    }
    tx_first = -1;
    tx_refused = 0;
    check(ext2_inode_store(em, n) == 0, "the directory's inode");
    ext2_tx_end(&t);
    return met;
}

/** A directory's blocks: each is zeroed when it is taken, and the journal
 * forgets each when it goes, and the tree's. */
static void directory_rows(void)
{
    uint32_t ino, i, b, k, wrong = 0, had;
    struct ext2_node *n;
    struct ext2_meta m;
    struct ext2_run run;
    struct ext2_tx t;

    volume_make(1024, ",metadata_csum", 16, 0);
    debugfs("mkdir dir");
    ino = v_find("dir");
    memset(disk + 9000 * 1024, 0xA5, 6000 * 1024); /* what others left */
    volume_mount();
    n = node_hold(ino);
    ext2_node_lock(n);
    for (i = 2; i < 1500; i += (i < 500 && i % 3 == 0) || (i < 900 && i % 60 == 0) ? 2 : 1) {
        (void)ext2_tx_begin(em, &t, EXT2_MAP_ROOM + 2, 0);
        check(ext2_map(em, n, i, 1, EXT2_MAP_TAKE, &run) == 0 && (run.state & EXT2_RUN_NEW),
              "block %u of a directory", i);
        b = (uint32_t)run.phys;
        check(ext2_map(em, n, i, 1, EXT2_MAP_TAKE, &run) == 0 && !(run.state & EXT2_RUN_NEW) &&
                  run.phys == b,
              "and again");
        check(ext2_meta_get_node(em, META_DIR, n, b, META_NEW, &m) == 0 &&
                  ext2_meta_put(&m, 1) == 0,
              "block %u of a directory made", i);
        ext2_node_dirty(n);
        check(ext2_inode_store(em, n) == 0, "the directory's inode");
        ext2_tx_end(&t);
        volume_sync();
        for (k = 0; k < 1024; k++) {
            wrong += disk[(uint64_t)b * 1024 + k] != 0;
        }
    }
    check(wrong == 0, "%u bytes of a directory's new blocks are another's", wrong);
    for (i = 0; i < 40; i++) {
        for (k = 0; directory_refused(n, 2000 + 2 * i, (int)k); k++) {
        }
        check(k >= 3, "a directory's block with %u leaves", k);
    }
    had = n->blocks / 2;
    check(n->block[1] >> 16 > 0, "a directory's tree of no level");
    tx_forgets = 0;
    check(ext2_unmap(em, n, 0, ~0u) == 0, "the release of a directory: %.120s", records);
    check(n->blocks == 0 && tx_forgets == had, "%u of a directory's %u blocks forgotten",
          tx_forgets, had);
    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
}

/* ---- bytes ---- */

#define BYTES_MOST 3000000u

/* The modes of fallocate(2), as Linux numbers them. */
#define KEEP     0x01u
#define PUNCH    0x02u
#define COLLAPSE 0x08u
#define ZERO     0x10u
#define INSERT   0x20u

/** What the `len` bytes of `n` from `at` on have of blocks, as
 * `ext2_map` says: the states of those that lie in the range whole, a bit
 * each: 1 for blocks written, 2 for unwritten ones and 4 for a hole. */
static int states(struct ext2_node *n, uint32_t at, uint32_t len)
{
    uint32_t bs = v_block(), i;
    int seen = 0;

    for (i = (at + bs - 1) / bs; i < (at + len) / bs; i++) {
        struct ext2_run run;

        ext2_node_lock(n);
        check(ext2_map(em, n, i, 1, EXT2_MAP_FIND, &run) == 0, "a look at block %u", i);
        ext2_node_unlock(n);
        seen |= run.state & EXT2_RUN_HOLE ? 4 : run.state & EXT2_RUN_UNWRITTEN ? 2 : 1;
    }
    return seen;
}

/** Do to `plain`, a copy of a file of `size` bytes, what `fallocate` in `mode`
 * does to the file. The size after it. */
static uint32_t plain_allocate(uint8_t *plain, uint32_t size, uint32_t mode, uint32_t at,
                               uint32_t len)
{
    uint32_t kind = mode & ~KEEP, end = at + len;

    if (kind == PUNCH || kind == ZERO) {
        memset(plain + at, 0, at < size ? (end < size ? end : size) - at : 0);
    }
    if (kind == COLLAPSE) {
        memmove(plain + at, plain + end, size - end);
        memset(plain + size - len, 0, len);
        return size - len;
    }
    if (kind == INSERT) {
        memmove(plain + end, plain + at, size - at);
        memset(plain + at, 0, len);
        return size + len;
    }
    return kind != PUNCH && !(mode & KEEP) && end > size ? end : size;
}

/** Call `fallocate` in a mode by chance for `len` bytes of `n` at `at`, judge
 * its answer and the blocks it leaves, and do the same to `plain`. The size
 * after it. */
static uint32_t bytes_allocate(struct ext2_node *n, uint8_t *plain, uint32_t size, uint32_t at,
                               uint32_t len)
{
    static const uint32_t modes[] = {0, KEEP, PUNCH | KEEP, ZERO, ZERO | KEEP, COLLAPSE, INSERT};
    uint32_t mode = modes[chance(7)], bs = v_block(), end, kind = mode & ~KEEP;
    int whole = chance(8) != 0, moves = kind == COLLAPSE || kind == INSERT, want = 0, rc, seen;

    if (moves && whole) {
        at = at / bs * bs;
        len = (len + bs - 1) / bs * bs;
    }
    if (kind == INSERT && (size + len > BYTES_MOST || at + len > BYTES_MOST)) {
        return size;
    }
    end = at + len;
    if (moves) {
        want = at % bs != 0 || len % bs != 0 || (kind == INSERT ? at : end) >= size ? -EINVAL : 0;
    }
    rc = ext2_fallocate(&mnt, n, mode, at, len);
    check(rc == want, "fallocate %x of %u at %u of %u: %d for %d: %.120s", mode, len, at, size, rc,
          want, records);
    if (rc != 0) {
        return size;
    }
    seen = kind == COLLAPSE || (kind == PUNCH && at >= size) ? 0 : states(n, at, len);
    if (kind == 0 || kind == ZERO) {
        check((seen & (kind == 0 ? 4 : 5)) == 0, "fallocate %x leaves blocks %d", mode, seen);
    }
    if (kind == INSERT || (kind == PUNCH && end <= size)) {
        check((seen & 3) == 0, "a hole of %u at %u has blocks %d", len, at, seen);
    }
    return plain_allocate(plain, size, mode, at, len);
}

/** Write, reserve, cut and read by chance, `steps` times, the file `n`, whose
 * bytes are `plain`. Its size at the end. */
static uint32_t bytes_change(struct ext2_node *n, uint8_t *plain, uint32_t steps)
{
    static uint8_t some[90000];
    uint32_t size = 0, step, i, bs = v_block();

    for (step = 0; step < steps && fails == 0; step++) {
        uint32_t at = chance(BYTES_MOST - sizeof(some)), len = 1 + chance(chance(4) ? 3000 : 90000);
        uint32_t what = chance(100);
        int32_t did;

        at = chance(4) ? at : at / bs * bs;
        if (what < 45) {
            for (i = 0; i < len; i++) {
                some[i] = (uint8_t)(1 + (step + i) % 255);
            }
            did = ext2_write(&mnt, n, some, len, at);
            check(did == (int32_t)len, "step %u: a write of %u at %u: %d: %.120s", step, len, at,
                  did, records);
            memcpy(plain + at, some, len);
            size = size > at + len ? size : at + len;
        } else if (what < 65) {
            if (ext4_has_tree(em, n)) {
                at = chance(2) ? chance(size + 1) : at;
                size = bytes_allocate(n, plain, size, at, len);
                check(n->size == size, "step %u: a size of %lu for %u", step,
                      (unsigned long)n->size, size);
            }
        } else if (what < 70) {
            i = chance(2) ? chance(size + 1) : size - (size < 5000 ? 0 : chance(5000));
            check(ext2_truncate(&mnt, n, i, 1) == 0, "step %u: a cut to %u", step, i);
            memset(plain + i, 0, BYTES_MOST - i);
            size = i;
        } else {
            uint32_t want = at >= size ? 0 : size - at < len ? size - at : len;

            did = ext2_read(&mnt, n, some, len, at);
            check(did == (int32_t)want && memcmp(some, plain + at, want) == 0,
                  "step %u: a read of %u at %u: %d for %u", step, len, at, did, want);
        }
    }
    return size;
}

/* The calls of `fallocate` that answer something else than 0, on a file of ten
 * blocks and a half, in blocks and half blocks. */
static const struct {
    uint32_t mode, at, len;
    int rc;
} errors[] = {
    {0x40, 0, 2, -EOPNOTSUPP},  {0x80, 0, 2, -EOPNOTSUPP},       {0x04, 0, 2, -EOPNOTSUPP},
    {COLLAPSE, 1, 2, -EINVAL},  {COLLAPSE, 2, 1, -EINVAL},       {COLLAPSE, 2, 20, -EINVAL},
    {COLLAPSE, 20, 2, -EINVAL}, {INSERT, 1, 2, -EINVAL},         {INSERT, 2, 1, -EINVAL},
    {INSERT, 22, 2, -EINVAL},   {INSERT, 2, 0xFFFFFFF0, -EFBIG}, {KEEP, 0, 0x7FFFFFFE, -ENOSPC},
};

/** A new empty file of a volume of `mib` MiB, whose node nobody has locked. */
static struct ext2_node *form_begin(uint32_t bs, int mib)
{
    struct ext2_node *n = file_begin(bs, SMALL, mib);

    ext2_node_unlock(n);
    check(ext2_truncate(&mnt, n, 0, 1) == 0, "the cut to nothing");
    return n;
}

/** The answers of `fallocate` that are errors, on the empty file `n` of a
 * volume of 1 KiB blocks, which gets ten blocks and a half, and the cut of what
 * a file has past its end. */
static void ranges_errors(struct ext2_node *n)
{
    static uint8_t some[12 * 1024];
    uint32_t i, bs = 1024, half = 512, had;
    int rc;

    memset(some, 7, sizeof(some));
    check(ext2_write(&mnt, n, some, 21 * half, 0) == (int32_t)(21 * half), "a write");
    for (i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        rc = ext2_fallocate(&mnt, n, errors[i].mode, (uint64_t)errors[i].at * half,
                            (uint64_t)errors[i].len * half);
        check(rc == errors[i].rc && n->size == 21 * half, "answer %u: %d for %d, size %lu", i, rc,
              errors[i].rc, (unsigned long)n->size);
    }
    check(ext2_fallocate(&mnt, mnt.root, 0, 0, bs) == -ENODEV, "a directory's blocks");

    /* What the last of them got past the end goes with a cut to the size. */
    check(n->blocks > 20000, "a full volume gave %u sectors", n->blocks);
    check(ext2_truncate(&mnt, n, 21 * half, 0) == 0 && n->blocks == 22, "%u sectors past the end",
          n->blocks);
    had = n->blocks;
    check(ext2_truncate(&mnt, n, 21 * half, 1) == 0 && n->blocks == had, "a second cut");
}

/** The form of the file of `ranges_errors` after ranges zeroed and holes. */
static void ranges_form(struct ext2_node *n)
{
    static uint8_t some[1024];
    uint32_t bs = 1024, half = 512, had = n->blocks;

    /* A range zeroed keeps its blocks and one extent for each state. */
    check(ext2_fallocate(&mnt, n, ZERO | KEEP, 2 * bs, 3 * bs) == 0 && n->blocks == had &&
              extents(n) == 3 && states(n, 2 * bs, 3 * bs) == 2 && states(n, 0, 2 * bs) == 1,
          "a range zeroed: %u extents, %u sectors", extents(n), n->blocks);
    check(ext2_fallocate(&mnt, n, 0, 0, 21 * half) == 0 && n->blocks == had && extents(n) == 3,
          "a range that has its blocks");

    /* What lies past the end behind a hole goes with a cut to the size too. */
    check(ext2_fallocate(&mnt, n, KEEP, 40 * bs, 3 * bs) == 0 && n->blocks == had + 6 &&
              ext2_truncate(&mnt, n, 21 * half, 1) == 0 && n->blocks == had,
          "%u sectors past the end and a hole", n->blocks);

    /* In part of one block, and up to the block the end is in. */
    check(ext2_fallocate(&mnt, n, PUNCH | KEEP, 6 * bs + 100, 200) == 0 && n->blocks == had &&
              ext2_read(&mnt, n, some, bs, 6 * bs) == (int32_t)bs && some[99] == 7 &&
              some[100] == 0 && some[299] == 0 && some[300] == 7,
          "a hole in a block");
    check(ext2_fallocate(&mnt, n, KEEP, 20 * bs, 4 * bs) == 0 && n->blocks == had + 8,
          "blocks past the end");
    check(ext2_fallocate(&mnt, n, PUNCH | KEEP, 10 * bs, 90 * bs) == 0 && n->blocks == had + 6 &&
              n->size == 21 * half,
          "a hole over the end: %u sectors", n->blocks);
    check(ext2_fallocate(&mnt, n, PUNCH | KEEP, 11 * bs, 90 * bs) == 0 && n->blocks == had + 6,
          "a hole past the end: %u sectors", n->blocks);
}

/** The size of `n` after a range at its end, and on a full volume. */
static void ranges_size(struct ext2_node *n)
{
    uint32_t bs = 1024, had;
    int rc;

    /* A file of whole blocks: a range that ends where it does, and one that
     * grows it. */
    check(ext2_truncate(&mnt, n, 10 * bs, 1) == 0 &&
              ext2_fallocate(&mnt, n, COLLAPSE, 8 * bs, 2 * bs) == -EINVAL &&
              ext2_fallocate(&mnt, n, INSERT, 10 * bs, 2 * bs) == -EINVAL && n->size == 10 * bs,
          "a move at the end of a file of %lu bytes", (unsigned long)n->size);
    check(ext2_fallocate(&mnt, n, ZERO, 8 * bs, 8 * bs) == 0 && n->size == 16 * bs &&
              states(n, 8 * bs, 8 * bs) == 2,
          "a range zeroed over the end: size %lu", (unsigned long)n->size);

    /* The size grows as far as there was room, and not when there was none. */
    check(ext2_truncate(&mnt, n, 0, 1) == 0, "the cut to nothing");
    rc = ext2_fallocate(&mnt, n, 0, 100 * bs, 90000ul * bs);
    check(rc == -ENOSPC && n->size > 9000 * bs && states(n, 100 * bs, 9000 * bs) == 2,
          "a volume filled: %d, size %lu", rc, (unsigned long)n->size);
    had = (uint32_t)n->size;
    rc = ext2_fallocate(&mnt, n, 0, had + 100 * bs, bs);
    check(rc == -ENOSPC && n->size == had, "a full volume: %d, size %lu for %u", rc,
          (unsigned long)n->size, had);

    /* What was freed since the last commit is there after one. */
    tx_holds = 1;
    check(ext2_fallocate(&mnt, n, PUNCH | KEEP, 500 * bs, 300 * bs) == 0 &&
              ext2_fallocate(&mnt, n, 0, had + 100 * bs, 200 * bs) == 0 &&
              n->size == had + 300 * bs,
          "blocks freed in a full volume: size %lu", (unsigned long)n->size);
    tx_holds = 0;
}

/** A volume filled by one reservation: each second block of it can be written,
 * in any order, and a block be taken out of what is left, though each makes an
 * extent more and the tree gets nodes from the blocks kept for them. Data gets
 * none of those. */
static void ranges_kept(struct ext2_node *n)
{
    static uint8_t some[1024];
    uint32_t bs = 1024, blocks, i, at;
    int rc = ext2_truncate(&mnt, n, 0, 1);

    check(rc == 0 && ext2_fallocate(&mnt, n, 0, 0, 90000ul * bs) == -ENOSPC, "a volume filled");
    blocks = (uint32_t)(n->size / bs);
    memset(some, 7, sizeof(some));
    for (i = 0, rc = 0; i < blocks / 2 && rc == 0; i++) {
        at = (uint32_t)(i * 7919ul % (blocks / 2)) * 2;
        rc = ext2_write(&mnt, n, some, bs, (uint64_t)at * bs) == (int32_t)bs ? 0 : -ENOSPC;
    }
    check(rc == 0 && extents(n) >= blocks - 1, "write %u of %u into a full volume: %u extents", i,
          blocks / 2, extents(n));
    rc = ext2_write(&mnt, n, some, bs, (uint64_t)(blocks + 1) * bs);
    check(rc == -ENOSPC && ext2_free_blocks(em) != 0, "a block of data: %d with %lu free", rc,
          (unsigned long)ext2_free_blocks(em));
}

/** The answers of `fallocate`, and the form of the file it leaves. */
static void ranges_rows(void)
{
    struct ext2_node *n = form_begin(1024, 16);

    ranges_errors(n);
    ranges_form(n);
    ranges_size(n);
    ranges_kept(n);
    ext2_node_lock(n);
    file_end(n, "ranges");
}

/** The bytes of a file with a tree through the driver's own calls, with blocks
 * reserved ahead of the writes and behind the size and ranges taken out and put
 * in, by a plain copy; and as debugfs reads the file. The last file has
 * pointers, whose runs of blocks come from the same function. */
static void bytes_rows(void)
{
    static uint8_t plain[BYTES_MOST];
    char request[300], path[256];
    uint32_t b, size;

    for (b = 0; b < 4; b++) {
        struct ext2_node *n = file_begin(1024u << b % 3, "", 32);
        void *f;

        memset(plain, 0, sizeof(plain));
        if (b == 3) {
            n->flags &= ~(uint32_t)TREE_FLAG;
            memset(n->block, 0, sizeof(n->block));
        }
        ext2_node_unlock(n);
        check(ext2_truncate(&mnt, n, 0, 1) == 0, "the cut to nothing");
        size = bytes_change(n, plain, 2500);
        check(n->size == size, "%lu bytes for %u", (unsigned long)n->size, size);
        if (fails) {
            return;
        }
        ext2_node_lock(n);
        file_end(n, "bytes");

        snprintf(path, sizeof(path), "%s", fix_path("dumped"));
        snprintf(request, sizeof(request), "dump file %s", path);
        debugfs(request);
        f = fopen(path, "rb");
        if (!f) {
            stop(path, "not dumped");
        }
        used_now = memory(realloc(used_now, BYTES_MOST + 1));
        check(fread(used_now, 1, BYTES_MOST + 1, f) == size && memcmp(used_now, plain, size) == 0,
              "%u bytes a block, file %u: debugfs reads other bytes", 1024u << b % 3, b);
        fclose(f);
    }
}

/* ---- what a stop leaves of a range taken out or put in ---- */

#define WHOLE_BLOCKS 12000u

/* What a file maps, by the volume: its size, and for each block twice the
 * volume's block with 1 more for an unwritten one, or 0. */
struct whole_map {
    uint64_t size;
    uint64_t at[WHOLE_BLOCKS];
};

/* The file that a range is taken out of or put in: as it was, as it is to be,
 * and as an end of a handle finds it; the ends seen, and those that found it
 * neither way. */
static struct {
    uint32_t ino;
    struct whole_map was, will, now;
    uint32_t ends, parts;
} whole;

/** Read what the file maps on the volume into `m`. */
static void whole_read(struct whole_map *m)
{
    const uint8_t *slot = v_inode(whole.ino);
    struct ref r;
    uint32_t i, k;

    volume_sync();
    memset(m, 0, sizeof(*m));
    m->size = rd32(slot + 4) | (uint64_t)rd32(slot + 108) << 32;
    ref_read(&r, whole.ino);
    check(!r.fault && r.end <= WHOLE_BLOCKS, "the end of a handle: a bad %s, %lu blocks",
          r.fault ? r.fault : "end", (unsigned long)r.end);
    for (i = 0; i < r.n && !r.fault && r.end <= WHOLE_BLOCKS; i++) {
        for (k = 0; k < r.e[i].count; k++) {
            m->at[r.e[i].index + k] = (r.e[i].phys + k) * 2 + (uint32_t)r.e[i].unwritten;
        }
    }
    ref_free(&r);
}

/** Judge the file at the end of a handle. */
static void whole_seen(void)
{
    whole_read(&whole.now);
    whole.ends++;
    whole.parts += memcmp(&whole.now, &whole.was, sizeof(whole.now)) != 0 &&
                   memcmp(&whole.now, &whole.will, sizeof(whole.now)) != 0;
}

/** Take a range of the file `n` out, or put one in, by chance, while a handle
 * gets no more room than it began with after a few leaves. */
static void whole_change(struct ext2_node *n)
{
    uint32_t bs = v_block(), end = (uint32_t)(n->size / bs), from = chance(end - 1);
    uint32_t by = 1 + chance(chance(3) ? 9 : end / 2), rest = end - from, parts = whole.parts;
    int down = from + by < end && (chance(2) || end + by > WHOLE_BLOCKS), rc;

    by = down || end + by <= WHOLE_BLOCKS ? by : 1;
    whole_read(&whole.was);
    memset(&whole.will, 0, sizeof(whole.will));
    memcpy(whole.will.at, whole.was.at, from * sizeof(whole.will.at[0]));
    whole.will.size = down ? whole.was.size - by * bs : whole.was.size + by * bs;
    memcpy(whole.will.at + from + (down ? 0 : by), whole.was.at + from + (down ? by : 0),
           (rest - (down ? by : 0)) * sizeof(whole.will.at[0]));
    tx_tight = chance(3) ? (long)chance(6) : -1;
    tx_seen = whole_seen;
    rc = ext2_fallocate(&mnt, n, down ? COLLAPSE : INSERT, (uint64_t)from * bs, (uint64_t)by * bs);
    tx_seen = 0;
    tx_tight = -1;
    whole_read(&whole.now);
    check(rc == 0 && memcmp(&whole.now, &whole.will, sizeof(whole.now)) == 0,
          "%u blocks at %u of %u, down %d: %d, size %lu: %.120s", by, from, end, down, rc,
          (unsigned long)whole.now.size, records);
    check(whole.parts == parts, "%u blocks at %u of %u, down %d: done in part at %u ends", by, from,
          end, down, whole.parts - parts);
}

/** A range taken out of a file or put in, whose tree a transaction holds: the
 * end of each handle, after which the power may go, finds the file as it was or
 * as it is to be. */
static void whole_rows(void)
{
    static const struct {
        uint32_t bs, pieces, steps;
    } files[] = {{1024, 2, 40}, {4096, 3, 40}, {1024, 300, 60}, {1024, 2400, 60}};
    uint32_t target = host_cache_target, v, i;

    host_cache_target = 2 * TX_BLOCKS;
    for (v = 0; v < sizeof(files) / sizeof(files[0]); v++) {
        struct ext2_node *n = form_begin(files[v].bs, 32);
        uint32_t bs = files[v].bs;
        int fell = fails;

        whole.ino = n->ino;
        whole.ends = whole.parts = 0;
        for (i = 0; i < files[v].pieces; i++) {
            check(ext2_fallocate(&mnt, n, 0, 4ul * i * bs, 3 * bs) == 0, "piece %u", i);
        }
        for (i = 0; i < files[v].steps && n->size > 2 * bs && fails < fell + 3; i++) {
            whole_change(n);
        }
        printf("%u ranges of a file of %u pieces: %u ends of a handle, %u in part\n", i,
               files[v].pieces, whole.ends, whole.parts);
        ext2_node_lock(n);
        file_end(n, "ranges taken out and put in");
    }
    host_cache_target = target;
}

/* ---- the largest files ---- */

/** The end of the longest file of `most` bytes, on a volume of `bs`-byte blocks
 * with the features `features`: its last bytes are written and read, and
 * nothing is had past them. A file with `pointers` has no tree. */
static void wide_end(uint32_t bs, const char *features, int pointers, uint64_t most)
{
    static uint8_t some[8192];
    struct ext2_node *n = file_begin(bs, features, 16);
    const char *what = pointers ? "the last pointer" : "the last extent";
    int rc;

    if (pointers) {
        n->flags &= ~(uint32_t)TREE_FLAG;
        memset(n->block, 0, sizeof(n->block));
    }
    ext2_node_unlock(n);
    check(ext2_truncate(&mnt, n, 0, 1) == 0, "the cut to nothing");
    memset(some, 7, sizeof(some));
    check(ext2_size_limit(em, n) == most, "%s of %u%s: a limit of %lu", what, bs, features,
          (unsigned long)ext2_size_limit(em, n));
    rc = ext2_write(&mnt, n, some, bs, most - bs / 2);
    check(rc == (int)(bs / 2) && n->size == most, "%s: a write over the end: %d", what, rc);
    check(ext2_write(&mnt, n, some, bs, most) == -EFBIG, "%s: a write past it", what);
    check(ext2_truncate(&mnt, n, most + 1, 1) == -EFBIG, "%s: a size past it", what);
    rc = ext2_read(&mnt, n, some, bs + 1, most - bs);
    check(rc == (int)bs && some[0] == 0 && some[bs / 2 - 1] == 0 && some[bs / 2] == 7 &&
              some[bs - 1] == 7,
          "%s: a read of it: %d", what, rc);
    if (!pointers) {
        check(ext2_fallocate(&mnt, n, KEEP, most, bs) == -EFBIG, "blocks past the limit");
        check(ext2_fallocate(&mnt, n, INSERT, 0, bs) == -EFBIG, "a file moved past the limit");
        check(ext2_fallocate(&mnt, n, 0, most - 3 * bs, 3 * bs) == 0 && extents(n) == 2,
              "blocks up to the limit: %u extents", extents(n));
        check(ext2_fallocate(&mnt, n, COLLAPSE, 0, bs) == 0 && n->size == most - bs &&
                  ext2_read(&mnt, n, some, bs, most - 2 * bs) == (int)bs && some[bs - 1] == 7,
              "the end moved down");
    }
    ext2_node_lock(n);
    file_end(n, what);
}

/** Give the file `n` on the volume the count of blocks `low` and `high`, in
 * blocks of the volume with `whole`, and hold it again after a new mount. */
static struct ext2_node *count_set(struct ext2_node *n, uint32_t low, uint32_t high, int whole)
{
    uint32_t ino = n->ino;
    uint8_t *slot = v_inode(ino);

    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
    wr32(slot + 28, low);
    wr16(slot + 116, high);
    wr32(slot + 32, (rd32(slot + 32) & ~EXT2_HUGE_FILE_FL) | (whole ? EXT2_HUGE_FILE_FL : 0));
    v_inode_seal(ino);
    volume_mount();
    n = node_hold(ino);
    ext2_node_lock(n);
    return n;
}

/** The count of a file's blocks past 32 bits, in both of its units, and the 16
 * bits and the flag that say nothing of it on a volume without `huge_file`. */
static void wide_count(int huge, int whole)
{
    struct ext2_node *n = file_begin(1024, huge ? "" : SMALL, 16);
    uint8_t *slot = v_inode(n->ino);
    uint64_t want = ((uint64_t)(huge ? 3 : 0) << 32 | 0xFFFFFFF0u) << (huge && whole);
    struct vfs_stat st;

    ext2_node_unlock(n);
    check(ext2_truncate(&mnt, n, 0, 1) == 0, "the cut to nothing");
    ext2_node_lock(n);
    n = count_set(n, 0xFFFFFFF0u, 3, whole);
    ext2_node_unlock(n);
    check(n->blocks == want, "%d%d: read as %lu sectors", huge, whole, (unsigned long)n->blocks);
    check(ext2_fallocate(&mnt, n, 0, 0, 4 * 1024) == 0 && n->blocks == want + 8,
          "%d%d: four blocks more: %lu sectors", huge, whole, (unsigned long)n->blocks);
    check(ext2_getattr(&mnt, n, &st) == 0 && st.blocks == want + 8, "%d%d: a stat of %lu", huge,
          whole, (unsigned long)st.blocks);
    volume_sync();
    want += 8;
    want >>= huge && whole;
    check(rd32(slot + 28) == (uint32_t)want && rd16(slot + 116) == 3, "%d%d: stored as %u and %u",
          huge, whole, rd32(slot + 28), rd16(slot + 116));

    /* Past 2^32 in the file's own unit. */
    check(!huge || (ext2_fallocate(&mnt, n, 0, 0, 40 * 1024) == 0), "%d%d: more", huge, whole);
    volume_sync();
    want += huge ? 36 << !whole : 0;
    check(rd32(slot + 28) == (uint32_t)want && rd16(slot + 116) == (huge ? 4 : 3),
          "%d%d: stored past 32 bits as %u and %u", huge, whole, rd32(slot + 28), rd16(slot + 116));
    ext2_node_lock(n);
    n = count_set(n, huge ? 80 : 8, 0, 0);
    file_end(n, "a wide count");
}

#define PLAIN SMALL ",^metadata_csum,^extent,^has_journal" /* a volume of ext2 */

/** A file whose count of blocks has room for one more gets one, by either map,
 * and the next is -EFBIG, with nothing taken. Not `logged` is a volume without
 * a journal, whose writes go through the batch, in blocks of 4 KiB alone. */
static void wide_full(uint32_t bs, int pointers, int logged)
{
    static uint8_t some[4096];
    struct ext2_node *n = file_begin(bs, logged ? SMALL : PLAIN, 16);
    uint32_t each = bs / 512, full = 0xFFFFFFFFu - (each - 1), at;
    struct ext2_run run;
    uint64_t left;
    int rc;

    if (pointers) {
        n->flags &= ~(uint32_t)TREE_FLAG;
        memset(n->block, 0, sizeof(n->block));
    }
    ext2_node_unlock(n);
    check(ext2_truncate(&mnt, n, 0, 1) == 0, "the cut to nothing");
    ext2_node_lock(n);
    n = count_set(n, full - each, 0, 0);
    ext2_node_unlock(n);
    ext2_journal_model(em, logged ? &journal : 0);
    rc = ext2_write(&mnt, n, some, bs, 0);
    check(rc == (int)bs && n->blocks == full, "%d%d: the last block counted: %d, %lu sectors",
          pointers, logged, rc, (unsigned long)n->blocks);
    left = ext2_free_blocks(em);
    for (at = 1; at < 8; at += 3) {
        rc = ext2_write(&mnt, n, some, bs, (uint64_t)at * bs);
        check(rc == -EFBIG && n->blocks == full && ext2_free_blocks(em) == left,
              "%d%d: block %u, past the count: %d, %lu sectors", pointers, logged, at, rc,
              (unsigned long)n->blocks);
    }
    check(logged || ext2_writeback_drain(em) == 0, "the batch written");
    ext2_node_lock(n);
    check(logged || ext2_map(em, n, 5, 1, EXT2_MAP_TAKE, &run) == -EFBIG, "a block without one");
    ext2_node_unlock(n);
    ext2_journal_model(em, &journal);
    ext2_node_lock(n);
    n = count_set(n, each, 0, 0);
    file_end(n, "a full count");
}

/** The largest files and the largest counts of blocks. */
static void wide_rows(void)
{
    wide_end(1024, SMALL, 0, 0x7FFFFFFFull << 10);
    wide_end(1024, "", 0, 0xFFFFFFFFull << 10);
    wide_end(4096, SMALL, 0, 0x1FFFFFFFull << 12);
    wide_end(4096, "", 0, 0xFFFFFFFFull << 12);
    wide_end(1024, "", 1, 17247252480ull);
    wide_end(4096, SMALL, 1, 2196873666560ull);
    wide_end(4096, "", 1, 4402345721856ull);
    wide_count(0, 0);
    wide_count(0, 1);
    wide_count(1, 0);
    wide_count(1, 1);
    wide_full(1024, 0, 1);
    wide_full(1024, 1, 1);
    wide_full(4096, 1, 0);
}

/* ---- a node that the bitmap calls free ---- */

/** The one leaf of a file, full of unwritten extents of three blocks from slot
 * 4 on, is free in the bitmap, and is given out for a second leaf or, with
 * `data`, for the block of slot 0: -EIO, reported, with the tree as it was and
 * the leaf's bit set again. */
static void given_leaf(int data)
{
    struct ext2_node *n = file_begin(1024, "", 16);
    const char *what = data ? "a leaf given for data" : "a leaf given for a node";
    struct ext2_run run;
    struct ext2_tx t;
    uint32_t i, leaf;
    int rc;

    for (i = 1; i <= 84; i++) {
        range_make(n, i * 4, i * 4 + 3, 3, EXT2_MAP_RESERVE);
    }
    leaf = n->block[4];
    table_judge(n, what);
    (void)ext2_tx_begin(em, &t, 8, 0);
    ext2_block_unwind(em, leaf);
    ext2_tx_end(&t);
    ext2_count_blocks(em, 0, leaf); /* where the next search begins */
    tx_live = 0;
    rc = data ? map_call(n, 0, 1, EXT2_MAP_RESERVE, &run)
              : map_call(n, 5, 1, EXT2_MAP_WRITTEN, &run);
    check(rc == -EIO && strstr(records, "is free in the bitmap") && (em->state & EXT2_ERROR_FS),
          "%s: %d: %.120s", what, rc, records);
    check(tx_live == 0 && !n->fenced, "%s: %d live blocks given back", what, tx_live);
    table_judge(n, what);
    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
}

/** `given_leaf` in both ways. */
static void given_rows(void)
{
    given_leaf(0);
    given_leaf(1);
}

/* ---- the first file of 2 GiB ---- */

/** The first write past 2 GiB on a volume without `large_file`, into a file
 * whose one leaf is full, with each read failed in turn and no memory for what
 * the handle does not keep: the block is written, or the volume stays as it
 * was. */
static void large_rows(void)
{
    static uint8_t some[4096];
    struct ext2_node *n = file_begin(4096, "", 16);
    uint32_t i, ino = n->ino, bs = 4096;
    uint8_t *kept, *was;
    int k, rc, met = 1, failed = 0;
    struct ext2_tx t;

    for (i = 0; i < 340; i++) {
        range_make(n, i * 2, i * 2 + 1, 1, EXT2_MAP_RESERVE);
    }
    (void)ext2_tx_begin(em, &t, 2, 0);
    ext2_node_size_set(n, (uint64_t)1 << 30);
    check(ext2_inode_store(em, n) == 0, "the size is not stored");
    ext2_tx_end(&t);
    ext2_node_unlock(n);
    node_drop(n);
    volume_unmount();
    wr32(disk + SB + S_ROCOMPAT, rd32(disk + SB + S_ROCOMPAT) & ~(uint32_t)EXT2_RO_LARGE_FILE);
    v_super_seal();
    kept = memory(malloc(disk_bytes));
    was = memory(malloc(sizeof(table)));
    memcpy(kept, disk, disk_bytes);
    memcpy(was, &table, sizeof(table));
    volume_mount();
    n = node_hold(ino);
    ext2_node_lock(n);
    for (k = 0; k < 100 && met; k++) {
        n = file_kept(n, kept);
        memcpy(&table, was, sizeof(table));
        ext2_node_unlock(n);
        reads_left = k;
        tx_poor = 1;
        rc = ext2_write(&mnt, n, some, bs, (uint64_t)2 << 30);
        tx_poor = 0;
        met = reads_left < 0;
        reads_left = -1;
        ext2_node_lock(n);
        check((rc == (int)bs || (met && rc == -EIO)) && !n->fenced, "read %d of a large file: %d",
              k, rc);
        if (rc < 0) {
            failed++;
            table_judge(n, "a large file refused");
        }
    }
    check(!met && failed > 0, "%d writes of a large file, %d refused", k, failed);
    volume_sync();
    check(rd32(disk + SB + S_ROCOMPAT) & EXT2_RO_LARGE_FILE, "a large file and no flag for it");
    free(kept);
    free(was);
    file_end(n, "a large file");
}

/* ---- the ends of numbers ---- */

/** A release of no block trusts nothing in the root, here the room of one from
 * a foreign disk, and changes nothing. */
static void ends_release(void)
{
    static struct ext2_node was;
    struct ext2_node *n = file_begin(1024, "", 16);
    uint32_t i;
    int rc;

    for (i = 0; i < 20; i++) {
        range_make(n, i * 2, i * 2 + 1, 1, EXT2_MAP_RESERVE);
    }
    wr16((uint8_t *)n->block + 4, 84); /* the room of a block, not of the root */
    memcpy(&was, n, sizeof(was));
    rc = ext4_extent_unmap(em, n, 0xFFFFFFFFu, 0xFFFFFFFFu);
    check(rc == 0 && memcmp(&was, n, sizeof(was)) == 0, "a release of nothing: %d", rc);
    memcpy(n, &was, sizeof(was));
    wr16((uint8_t *)n->block + 4, 4);
    table_judge(n, "a release of nothing");
    file_end(n, "a release of nothing");
}

/** No range is put into a file whose size, from a foreign disk, is past the
 * largest one: it would grow further, or come round to nothing. */
static void ends_insert(void)
{
    static const uint64_t sizes[] = {(uint64_t)3 << 40, 0xFFFFFFFFFFFFFC00ull};
    struct ext2_node *n = file_begin(1024, SMALL, 16);
    unsigned i;
    int rc;

    range_make(n, 0, 10, 10, EXT2_MAP_RESERVE);
    for (i = 0; i < 2; i++) {
        ext2_node_size_set(n, sizes[i]);
        ext2_node_unlock(n);
        rc = ext2_fallocate(&mnt, n, INSERT, 0, 1024);
        ext2_node_lock(n);
        check(rc == -EFBIG && n->size == sizes[i], "a range into a file past the limit: %d, %lu",
              rc, (unsigned long)n->size);
    }
    ext2_node_size_set(n, 10 * 1024);
    table_judge(n, "a file past the limit");
    file_end(n, "a file past the limit");
}

/** A file with pointers whose size is past what 32 bits count of its blocks, on
 * a volume without a journal or with one: cut to a size that is large still, it
 * keeps its blocks and their bytes. */
static void ends_cut(int logged)
{
    static const uint64_t sizes[] = {
        ((uint64_t)16 << 40) + 100, (uint64_t)16 << 40, ((uint64_t)16 << 40) - 4096,
        ((uint64_t)12 << 40) + 100, /* past the last block that a pointer leads to */
        (uint64_t)12 << 40,
    };
    static uint8_t some[20 * 4096], back[sizeof(some)];
    struct ext2_node *n = file_begin(4096, logged ? "" : PLAIN, 16);
    uint64_t had;
    unsigned i;
    int rc;

    n->flags &= ~(uint32_t)TREE_FLAG;
    memset(n->block, 0, sizeof(n->block));
    ext2_node_unlock(n);
    check(ext2_truncate(&mnt, n, 0, 1) == 0, "the cut to nothing");
    ext2_journal_model(em, logged ? &journal : 0);
    memset(some, 7, sizeof(some));
    check(ext2_write(&mnt, n, some, sizeof(some), 0) == (int)sizeof(some), "twenty blocks");
    had = n->blocks;
    ext2_node_size_set(n, (uint64_t)20 << 40);
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        rc = ext2_truncate(&mnt, n, sizes[i], 1);
        check(rc == 0 && n->size == sizes[i] && n->blocks == had,
              "%d: cut %u of a file past the limit: %d, %lu sectors of %lu", logged, i, rc,
              (unsigned long)n->blocks, (unsigned long)had);
        rc = ext2_read(&mnt, n, back, sizeof(back), 0);
        check(rc == (int)sizeof(back) && memcmp(some, back, sizeof(back)) == 0,
              "%d: cut %u of a file past the limit: its bytes are changed", logged, i);
    }
    check(ext2_truncate(&mnt, n, 4096, 1) == 0 && n->blocks == 8, "%d: %lu sectors in one block",
          logged, (unsigned long)n->blocks);
    check(logged || ext2_writeback_drain(em) == 0, "the batch written");
    ext2_journal_model(em, &journal);
    ext2_node_lock(n);
    file_end(n, "a cut past the limit");
}

/** A file whose inode is stored and whose blocks are not yet told to the
 * volume: its last put would open a handle, so reclaim leaves its name. */
static void ends_put(void)
{
    static uint8_t some[4096];
    struct ext2_node *n = file_begin(4096, "", 16);

    ext2_node_unlock(n);
    check(ext2_truncate(&mnt, n, 0, 1) == 0, "the cut to nothing");
    check(ext2_write(&mnt, n, some, sizeof(some), 0) == (int)sizeof(some), "a block");
    check(n->fresh && !n->unstored, "a block that is not fresh");
    check(!ext2_put_writes_nothing(&mnt, n), "the put of a file with fresh blocks writes nothing");
    check(ext2_fsync(&mnt, n) == 0 && !n->fresh && ext2_put_writes_nothing(&mnt, n),
          "the put of a file on the disk writes");
    ext2_node_lock(n);
    file_end(n, "a put");
}

/** Counts and sizes where 32 or 64 bits end. */
static void ends_rows(void)
{
    ends_release();
    ends_insert();
    ends_cut(0);
    ends_cut(1);
    ends_put();
}

/* ---- block numbers past 2^32 ---- */

/* The volume of these rows is a sparse file of 20 TiB, of which mke2fs and the
 * driver write some 300 MiB. Its group FAR_GROUP begins at block FAR. */
#define FAR       ((uint64_t)1 << 32)
#define FAR_GROUP 131072u
#define FAR_BYTES (20ull << 40)

#define OPS (mnt.type->ops)

/** Have the allocator look for the next free block from `b` on. */
static void far_from(uint64_t b)
{
    ext2_count_blocks(em, 0, b);
}

/** Have the groups before FAR look full to the mount, or show them `again`. */
static void low_groups(int again)
{
    static uint32_t kept[FAR_GROUP][2];
    static const int which[2] = {EXT2_GD_FREE_BLOCKS, EXT2_GD_FREE_INODES};
    uint32_t g, i;

    for (g = 0; g < FAR_GROUP; g++) {
        for (i = 0; i < 2; i++) {
            if (!again) {
                kept[g][i] = ext2_gd_count(ext2_gd(em, g), which[i]);
            }
            ext2_gd_count_set(ext2_gd(em, g), which[i], again ? kept[g][i] : 0);
        }
    }
}

/** Take up to `most` blocks for slot `s` of `n`: the run, which the table has
 * then. */
static struct ext2_run far_take(struct ext2_node *n, uint32_t s, uint32_t most, int how)
{
    struct ext2_run run;
    int rc = map_call(n, s, most, how, &run);

    check(rc == 0, "slot %u past 2^32: %d: %.120s", s, rc, records);
    if (rc == 0) {
        map_note(s, most, how, &run);
    }
    return run;
}

/** Unmount, have e2fsck judge the volume, and mount it again. */
static void far_again(const char *what)
{
    check(!(em->state & EXT2_ERROR_FS), "%s: damage was reported: %.160s", what, records);
    ext2_orphan_close(em);
    volume_unmount();
    (void)sound(what);
    volume_mount();
    check(ext2_orphan_open(em) == 0, "%s: the orphans", what);
}

/** A file with a tree whose blocks and nodes lie on both sides of block 2^32,
 * changed by chance, judged by the table and by debugfs, written, read and
 * released. */
static void far_tree(uint32_t ino)
{
    static uint8_t out[3 * 4096], in[3 * 4096];
    struct ext2_node *n = table_begin(ino);
    const uint8_t *root = v_inode(ino) + 40;
    struct ext2_run run;
    uint32_t i;

    far_from(FAR - 10);
    run = far_take(n, 0, 64, EXT2_MAP_TAKE);
    check(run.phys == FAR - 10 && run.count == 10, "a run to 2^32: %u blocks", run.count);
    run = far_take(n, 10, 64, EXT2_MAP_TAKE);
    check(run.phys > FAR && run.phys < FAR + 32768 && run.count == 64, "a run past 2^32: %u blocks",
          run.count);
    run = far_take(n, 2000, 30000, EXT2_MAP_RESERVE);
    check(run.phys > FAR && run.count > 20000, "a long run past 2^32: %u blocks", run.count);
    (void)far_take(n, 2100, 7, EXT2_MAP_WRITTEN);
    for (i = 100; i < 1700; i += 2) {
        (void)far_take(n, i, 1, EXT2_MAP_TAKE);
    }
    table_judge(n, "a comb past 2^32");
    for (i = 0; i < rd16(root + 2) && rd16(root + 6) > 0; i++) {
        check(rd16(root + 12 + i * 12 + 8) == 1, "node %u lies below 2^32", i);
    }
    check(rd16(root + 6) > 0, "a comb without a node");
    far_from(FAR - 3000);
    for (i = 1; i <= 6000 && fails < 20; i++) {
        (void)change_make(n, 60, i % 2000 < 1300 ? 20 : 60);
        if (i % 1000 == 0) {
            table_judge(n, "changes by chance past 2^32");
        }
    }
    ext2_node_unlock(n);
    node_drop(n);
    far_again("a file past 2^32");
    debugfs_judge(ino, "a file past 2^32");

    n = node_hold(ino);
    for (i = 0; i < sizeof(out); i++) {
        out[i] = (uint8_t)(i * 7 + i / 4096 + 1);
    }
    low_groups(0);
    check(ext2_write(&mnt, n, out, sizeof(out), 105000ull * 4096) == (int)sizeof(out),
          "a write past 2^32: %.120s", records);
    low_groups(1);
    check(ext2_map_find(em, n, 105000, 3, &run) == 0 && run.phys >= FAR, "its blocks");
    check(ext2_fsync(&mnt, n) == 0, "its fsync");
    volume_sync();
    check(memcmp(disk + run.phys * 4096, out, 4096) == 0, "its bytes on the disk");
    check(ext2_read(&mnt, n, in, sizeof(in), 105000ull * 4096) == (int)sizeof(in) &&
              memcmp(in, out, sizeof(in)) == 0,
          "its bytes read");
    ext2_node_lock(n);
    check(ext2_unmap(em, n, 0, ~0u) == 0 && n->blocks == 0, "its release: %.120s", records);
    ext2_node_unlock(n);
    node_drop(n);
}

/** A file with pointers, which have 32 bits, gets its blocks and its pointer
 * blocks below 2^32, and none when only others are free. */
static void far_pointers(uint32_t ino)
{
    static const uint32_t slots[] = {0, 12, 12 + 1024 + 5, 12 + 1024 + 1024 * 1024 + 7};
    struct ext2_node *n = node_hold(ino);
    struct ext2_run run;
    struct ext2_tx t;
    ext2_blk_t b;
    unsigned i;
    int rc;

    ext2_node_lock(n);
    n->flags &= ~(uint32_t)TREE_FLAG;
    memset(n->block, 0, sizeof(n->block));
    ext2_node_size_set(n, (uint64_t)(slots[3] + 4) * 4096);
    ext2_node_dirty(n);
    for (i = 0; i < 4; i++) {
        (void)ext2_tx_begin(em, &t, EXT2_MAP_ROOM + 2, 0);
        far_from(FAR + 5000);
        rc = ext2_map(em, n, slots[i], 4, EXT2_MAP_TAKE, &run);
        check(rc == 0 && run.phys != 0 && run.phys + run.count <= FAR && run.count == 4,
              "slot %u of a file with pointers: %d", slots[i], rc);
        check(ext2_inode_store(em, n) == 0, "its inode");
        ext2_tx_end(&t);
    }
    n->block[6] = 0xFFFFFFFFu; /* the last block a pointer can name, and a hole */
    rc = ext2_map_find(em, n, 6, 2, &run);
    check(rc == 0 && run.phys == FAR - 1 && run.count == 1,
          "the block before 2^32 and a hole: %d, a run of %u", rc, run.count);
    n->block[6] = 0;
    (void)ext2_tx_begin(em, &t, EXT2_MAP_ROOM + 2, 0);
    low_groups(0);
    rc = ext2_map(em, n, 8, 1, EXT2_MAP_TAKE, &run);
    check(rc == -ENOSPC, "a file with pointers and no block below 2^32: %d", rc);
    check(ext2_alloc_run(em, FAR + 40000, EXT2_ALLOC_LOW | EXT2_ALLOC_HERE, 1, &b) == 0,
          "a run of low blocks goes on past 2^32");
    low_groups(1);
    ext2_tx_end(&t);
    ext2_node_unlock(n);
    node_drop(n);
}

/** Find `name` in the directory `dir`, or stop. */
static struct ext2_node *far_look(struct ext2_node *dir, const char *name)
{
    void *n = 0;

    OPS->lock_node(&mnt, dir);
    if (OPS->lookup(&mnt, dir, name, &n) != 0) {
        stop(name, records);
    }
    OPS->unlock_node(&mnt, dir);
    return n;
}

/** A directory with files, a long link and attributes in a block, whose inodes
 * and blocks all lie past 2^32, or with `again` as a new mount finds them and
 * removes them. */
static void far_names(int again)
{
    static char value[3000], back[3000], target[600];
    struct vfs_xattr attr = {VFS_XATTR_SET, "user.long", value, sizeof(value), 0};
    struct ext2_node *d, *n;
    uint32_t i, far = FAR_GROUP * em->ipg;
    ext2_blk_t blk = 0;
    char name[120];
    void *made = 0;

    memset(value, 'v', sizeof(value));
    memset(target, 't', sizeof(target) - 1);
    if (!again) {
        low_groups(0);
        far_from(FAR + 100000);
        OPS->lock_node(&mnt, mnt.root);
        check(OPS->mkdir(&mnt, mnt.root, "dir", 0755) == 0, "mkdir past 2^32: %.120s", records);
        OPS->unlock_node(&mnt, mnt.root);
    }
    d = far_look(mnt.root, "dir");
    check(d->ino > far && ext2_block_at(em, d, 2, &blk) == 0 && (blk >= FAR || !again),
          "the directory %u, whose third block is %lu", d->ino, (unsigned long)blk);
    for (i = 0; i < 200; i++) {
        snprintf(name, sizeof(name), "%0100u", i);
        if (again) {
            n = far_look(d, name);
            check(n->ino > far, "file %u is inode %u", i, n->ino);
            node_drop(n);
        }
        OPS->lock_node(&mnt, d);
        check((again ? OPS->unlink(&mnt, d, name) : OPS->create(&mnt, d, name, 0644, &made)) == 0,
              "file %u: %.120s", i, records);
        OPS->unlock_node(&mnt, d);
        if (!again) {
            node_drop(made);
        }
    }
    if (!again) {
        OPS->lock_node(&mnt, d);
        check(OPS->symlink(&mnt, d, "link", target) == 0, "a long link: %.120s", records);
        OPS->unlock_node(&mnt, d);
    }
    n = far_look(d, "link");
    memset(back, 0, sizeof(back));
    check(OPS->readlink(&mnt, n, back, sizeof(back)) == (int)sizeof(target) - 1 &&
              strcmp(back, target) == 0 && ext2_block_at(em, n, 0, &blk) == 0 && blk >= FAR,
          "the long link reads \"%.20s\"", back);
    node_drop(n);
    if (!again) {
        check(OPS->xattr(&mnt, d, &attr) == 0, "a long attribute: %.120s", records);
    }
    attr.op = VFS_XATTR_GET;
    attr.value = back;
    check(OPS->xattr(&mnt, d, &attr) == (int)sizeof(value) &&
              memcmp(back, value, sizeof(value)) == 0 && d->file_acl >= FAR,
          "the attribute in block %lu", (unsigned long)d->file_acl);
    if (again) {
        OPS->lock_node(&mnt, d);
        check(OPS->unlink(&mnt, d, "link") == 0, "the link removed");
        OPS->unlock_node(&mnt, d);
    }
    node_drop(d);
    if (again) {
        OPS->lock_node(&mnt, mnt.root);
        check(OPS->rmdir(&mnt, mnt.root, "dir") == 0, "the directory removed: %.120s", records);
        OPS->unlock_node(&mnt, mnt.root);
    } else {
        low_groups(1);
    }
}

/** A volume of 20 TiB, where Linux needs all 48 bits of a block's number. */
static void far_rows(void)
{
    uint32_t file, low;
    uint64_t blocks, inodes;

    if (disk) {
        munmap(disk, disk_bytes);
    }
    disk = sparse_make(FAR_BYTES, sparse_path, sizeof(sparse_path));
    if (!disk) {
        printf("far: this host has no file of 20 TiB: left out\n");
        return;
    }
    disk_bytes = FAR_BYTES;
    dev.sector_count = disk_bytes / 512;
    volume_make(4096, ",metadata_csum,64bit,flex_bg,huge_file", 20 << 20, 0);
    debugfs("write /dev/null file");
    debugfs("write /dev/null low");
    file = v_find("file");
    low = v_find("low");
    volume_mount();
    check(ext2_orphan_open(em) == 0, "the orphans");
    blocks = ext2_free_blocks(em);
    inodes = ext2_free_inodes(em);
    far_tree(file);
    check(ext2_free_blocks(em) == blocks, "%d blocks are lost",
          (int)(blocks - ext2_free_blocks(em)));
    far_pointers(low);
    far_names(0);
    far_again("names past 2^32");
    far_names(1);
    check(ext2_free_inodes(em) == inodes, "%d inodes are lost",
          (int)(inodes - ext2_free_inodes(em)));
    far_again("the names removed");
    ext2_orphan_close(em);
    volume_unmount();
    sparse_free(disk, disk_bytes);
    disk = 0;
    sparse_path[0] = 0;
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*rows)(void);
    } groups[] = {
        {"read", read_rows},         {"checks", checks_rows}, {"kinds", kinds_rows},
        {"random", random_rows},     {"joins", joins_rows},   {"deep", deep_rows},
        {"failures", failures_rows}, {"stops", stops_rows},   {"directory", directory_rows},
        {"bytes", bytes_rows},       {"moves", moves_rows},   {"ranges", ranges_rows},
        {"wide", wide_rows},         {"far", far_rows},       {"given", given_rows},
        {"large", large_rows},       {"ends", ends_rows},     {"whole", whole_rows}};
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
