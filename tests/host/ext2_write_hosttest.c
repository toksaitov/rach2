/*
 * ext2_write_hosttest.c: the writes, the cuts and the syncs of files on a
 * volume with a journal (rach2/sys/fs/ext2_file.c, ext2_sync.c and ext2_map.c),
 * under the ext2 driver and the buffer cache, on volumes of ext3 that the
 * host's mke2fs makes.
 * host-tools: mke2fs e2fsck
 * host-deps: tests/host/compat/command_host.c tests/host/compat/fixdir_host.c
 * host-deps: tools/etude/capture.c tools/etude/posix/exec.c
 * host-deps: tools/etude/posix/keeper.c tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/ext2xattr.c rach2/sys/fs/posixacl.c
 * host-deps: rach2/sys/fs/ext2_alloc.c rach2/sys/fs/ext2_batch.c
 * host-deps: rach2/sys/fs/ext2_check.c rach2/sys/fs/ext2_dir.c
 * host-deps: rach2/sys/fs/ext2_file.c rach2/sys/fs/ext2_acl.c
 * host-deps: rach2/sys/fs/ext2_fresh.c
 * host-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * host-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * host-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * host-deps: rach2/sys/fs/ext2_path.c rach2/sys/fs/ext2_super.c
 * host-deps: rach2/sys/fs/ext2_journal.c rach2/sys/fs/jbd2_recover.c
 * host-deps: tests/host/compat/disks_one.c tests/host/compat/work_none.c
 * host-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * host-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * host-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * host-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c rach2/sys/fs/fatcommon.c
 * host-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/ext2_around_host.c
 * host-deps: tests/host/compat/kheap_host.c
 * host-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * host-deps: tests/host/compat/blockmax_host.c
 * host-deps: tests/host/compat/pressure_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/frames_host.c tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/kirq_on.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/fsize_none.c tests/host/compat/spin_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/dcache_none.c tests/host/compat/psi_none.c
 *
 * Every free block of a new volume holds the bytes OLD, another user's, which
 * no row writes. The disk has a cache of its own, which a flush alone puts on
 * the medium. In place of ext2_tx.c stands a model of the journal: a handle
 * counts the blocks it changes against the room it asked for, the cache keeps
 * them from the disk (`bcache_journal_hold`), and a commit goes in the real
 * one's steps, between which a row may work on: the changed blocks copied, the
 * data of the files that were named, the flush, the log.
 *
 * The judge is a stop after a commit. A reader of the test's own, which shares
 * no code with the driver, reads each file through its pointers from what the
 * medium has, and from what the disk has answered, and must find OLD nowhere. A
 * file that was synced is there as it was written, and `e2fsck` finds nothing
 * wrong with the volume but orphans that a cut left.
 *
 * The groups run alone with --NAME-only: life, beside, shared, uncut, fault,
 * full, wide, sync, place and stop. The test includes no hosted header, as
 * ext2_hosttest.c does not.
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/jbd2.h"
#include "../../rach2/sys/mm/usercopy.h"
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
extern void *fopen(const char *path, const char *mode);
extern int fseek(void *f, long off, int whence);
extern long ftell(void *f);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);
extern char *strstr(const char *s, const char *needle);
extern unsigned long strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memchr(const void *p, int c, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);
extern void *malloc(unsigned long n);
extern void *calloc(unsigned long n, unsigned long size);
extern void free(void *p);

static int fails;
static const char *row = "";

/** Count and print a failed check of the row. */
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
    if (++fails <= 30) {
        printf("FAIL: %s: %s\n", row, text);
    }
}

/** Memory that a test cannot go on without. */
static void *memory(unsigned long bytes)
{
    void *p = calloc(1, bytes);

    if (!p) {
        printf("ext2_write_hosttest: no memory\n");
        exit(1);
    }
    return p;
}

static uint32_t dice = 1;

/** The next number below `n` of a fixed series. */
static uint32_t roll(uint32_t n)
{
    dice = dice * 1103515245u + 12345u;
    return (dice >> 16) % n;
}

/* ---- the kernel around the driver ---- */

static struct tgroup group;
static const struct cred root_cred = {.refs = 1, .id = 1};
static struct fs_struct proc_fs; /* a creation takes its umask, 0 */
static process_t proc = {.tg = &group, .cred = &root_cred, .fs = &proc_fs};
struct percpu cpu_table[NR_CPUS] = {{.current = &proc}};

static char record[256]; /* the last one */

/** Print the panic's message and exit with status 3. */
void k_panic(const char *s)
{
    printf("ext2_write_hosttest: %s: panic: %s\nthe last record: %s\n", row, s, record);
    exit(3);
}

/** Keep the record. */
void klog(int level, const char *sys, const char *fmt, ...)
{
    __builtin_va_list ap;

    (void)level;
    (void)sys;
    __builtin_va_start(ap, fmt);
    vsnprintf(record, sizeof(record), fmt, ap);
    __builtin_va_end(ap);
}

/* ---- the program's memory ---- */

#define USER_PAGES 512
#define USER_BYTES (USER_PAGES * 4096u)

/* The buffer the writes come from. A page may be absent, or not the program's
 * at all, and the page a copy is about to read may leave just before it: after
 * `leaves_in` more copies, 0 for never, and with `leaves_ever` for good. */
static uint8_t user[USER_BYTES] __attribute__((aligned(4096)));
static uint8_t absent[USER_PAGES];
static int bad_page = -1, leaves_in, leaves_ever, faults;

static int in_handle(void);

/** Copy `n` bytes from the program's memory as far as its pages are there, or
 * from the kernel's. The bytes not copied. */
size_t copy_from_buffer(void *dst, const void *src, size_t n, int fault)
{
    const uint8_t *from = src;
    size_t left = n;

    if (from < user || from >= user + USER_BYTES) {
        memcpy(dst, src, n);
        return 0;
    }
    check(fault == BUFFER_NOFAULT, "a copy that may take a page fault");
    if (n > 1 && leaves_in > 0 && --leaves_in == 0) {
        int page = (int)((unsigned long)(from + n - 1 - user) / 4096);

        absent[page] = 1;
        bad_page = leaves_ever ? page : bad_page;
    }
    while (left > 0) {
        unsigned long at = (unsigned long)(from - user), take = 4096 - at % 4096;

        if (absent[at / 4096]) {
            break;
        }
        take = take < left ? take : left;
        memcpy((uint8_t *)dst + (n - left), from, take);
        from += take;
        left -= take;
    }
    return left;
}

/** Copy all `n` bytes to a reader's buffer, zeros for a null `src`: 0 left. */
size_t copy_to_buffer(void *dst, const void *src, size_t n, int fault)
{
    (void)fault;
    if (src) {
        memcpy(dst, src, n);
    } else {
        memset(dst, 0, n);
    }
    return 0;
}

/** Bring in the pages of [`addr`, `addr` + `len`), as page faults do, which may
 * wait for a commit or for a file's lock. 0 at the page that is not the
 * program's. */
int vm_prefault_range(uintptr_t addr, uintptr_t len, int write)
{
    uintptr_t page = (addr - (uintptr_t)user) / 4096,
              last = (addr + len - 1 - (uintptr_t)user) / 4096;

    (void)write;
    check(!in_handle(), "a page fault inside a handle");
    check(proc.file_locks == 0, "a page fault under a file's lock");
    faults++;
    for (; page <= last; page++) {
        if ((int)page == bad_page) {
            return 0;
        }
        absent[page] = 0;
    }
    return 1;
}

/* ---- the disk ---- */

/* What the disk has answered, what is on its medium, and the pages of 4 KiB in
 * which the two differ. */
static uint8_t *disk, *medium;
static uint64_t disk_bytes;
static uint8_t unflushed[1 << 14];
static long writes, flushes;
static int free_unread; /* a read with a sector that still holds OLD fails */
static int unread;      /* every read fails */

#define OLD 0xEE

/** Read from the disk. */
static int disk_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    uint32_t i;

    (void)d;
    if (unread || (lba + count) * 512 > disk_bytes) {
        return -EIO;
    }
    for (i = 0; free_unread && i < count; i++) {
        if (disk[(lba + i) * 512] == OLD) {
            return -EIO;
        }
    }
    memcpy(buf, disk + lba * 512, (unsigned long)count * 512);
    return 0;
}

/** Write to the disk's cache, never a sector that a transaction keeps. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    uint64_t page;

    if ((lba + count) * 512 > disk_bytes) {
        return -EIO;
    }
    bcache_journal_check(d, lba, count);
    writes++;
    memcpy(disk + lba * 512, buf, (unsigned long)count * 512);
    for (page = lba / 8; page <= (lba + count - 1) / 8; page++) {
        unflushed[page] = 1;
    }
    return 0;
}

extern void (*blockmax_flush_hook)(void); /* called by the next `block_flush` */

/** Put what the disk has answered on its medium, at every flush. */
static void disk_flush(void)
{
    uint64_t page;

    blockmax_flush_hook = disk_flush;
    flushes++;
    for (page = 0; page < disk_bytes / 4096; page++) {
        if (unflushed[page]) {
            memcpy(medium + page * 4096, disk + page * 4096, 4096);
            unflushed[page] = 0;
        }
    }
}

static block_device_t dev = {
    .sector_size = 512, .flags = BLOCK_FAULT_SAFE, .read = disk_read, .write = disk_write};

int block_request(block_device_t *d, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? d->write(d, lba, count, data) : d->read(d, lba, count, data);
}

/* ---- a reader of its own ---- */

#define SB          1024 /* the superblock's place on the volume */
#define HAS_JOURNAL 4    /* the bit of its compatible features, at 92 */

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

/** The block size of the volume `v`. */
static uint32_t v_block(const uint8_t *v)
{
    return 1024u << rd32(v + SB + 24);
}

/** The slot of inode `ino` in the volume `v`. */
static const uint8_t *v_inode(const uint8_t *v, uint32_t ino)
{
    uint32_t bs = v_block(v), ipg = rd32(v + SB + 40), g = (ino - 1) / ipg;
    const uint8_t *gd = v + (uint64_t)(rd32(v + SB + 20) + 1) * bs + g * 32;

    return v + (uint64_t)rd32(gd + 8) * bs + (uint64_t)((ino - 1) % ipg) * rd16(v + SB + 88);
}

/** The block that the pointer at `p` names in the volume `v`, or NULL for none
 * and for one past the volume, which is a failure. */
static const uint8_t *v_named(const uint8_t *v, const uint8_t *p)
{
    uint32_t b = p ? rd32(p) : 0;

    if (b >= rd32(v + SB + 4)) {
        check(0, "a pointer to block %u", b);
        return 0;
    }
    return b ? v + (uint64_t)b * v_block(v) : 0;
}

/** The bytes of block `i` of inode `ino` of the volume `v`, or NULL for a hole:
 * through the inode, one pointer block or two. */
static const uint8_t *v_data(const uint8_t *v, uint32_t ino, uint32_t i)
{
    const uint8_t *slot = v_inode(v, ino) + 40, *map;
    uint32_t per = v_block(v) / 4;

    if (i < 12) {
        return v_named(v, slot + i * 4);
    }
    i -= 12;
    if (i < per) {
        map = v_named(v, slot + 48);
    } else {
        i -= per;
        map = v_named(v, slot + 52);
        map = v_named(v, map ? map + i / per * 4 : 0);
    }
    return v_named(v, map ? map + i % per * 4 : 0);
}

/* ---- the files ---- */

#define FILES     6
#define FILE_MOST (5u << 20)

/* A file, open for writing, and the bytes it should have. */
struct file {
    struct ext2_node *n;
    void *open;
    uint32_t ino, size;
    uint8_t *now;
};
static struct file files[FILES];

/** Whether the volume `v` has the file as it should be. */
static int file_equal(const uint8_t *v, const struct file *f)
{
    static const uint8_t zero[4096];
    uint32_t bs = v_block(v), at;

    if (rd32(v_inode(v, f->ino) + 4) != f->size) {
        return 0;
    }
    for (at = 0; at < f->size; at += bs) {
        const uint8_t *p = v_data(v, f->ino, at / bs);
        uint32_t len = f->size - at < bs ? f->size - at : bs;

        if (memcmp(p ? p : zero, f->now + at, len) != 0) {
            return 0;
        }
    }
    return 1;
}

/** Read each file from the volume `v` to the end of its last block, where a
 * growth would read on, and find OLD nowhere. */
static void nothing_old(const uint8_t *v, const char *where)
{
    uint32_t bs = v_block(v), at;
    int i;

    for (i = 0; i < FILES; i++) {
        uint32_t size = rd32(v_inode(v, files[i].ino) + 4);

        for (at = 0; at < size; at += bs) {
            const uint8_t *p = v_data(v, files[i].ino, at / bs);
            const uint8_t *old = p ? memchr(p, OLD, bs) : 0;

            if (old) {
                check(0, "%s: file %d of %u bytes has another's at %u", where, i, size,
                      at + (uint32_t)(old - p));
                break;
            }
        }
    }
}

/* ---- the journal's model, in place of ext2_tx.c ---- */

static struct ext2_mount *em; /* the mounted volume */

#define TX_BLOCKS 512
#define TX_KEPT   4096
#define TX_FILES  64

/* The caller's handle: how deep it is joined, the blocks it has room for and
 * those it changed. `loose` is a handle nobody opened, of the free bits that
 * the driver without a journal keeps for later. */
static struct {
    int depth, loose;
    uint32_t room, used;
    uint64_t blocks[TX_BLOCKS];
} h;

/* A transaction: the blocks it changed, their bytes once it is closed, and the
 * files whose data goes before it. */
struct model_tx {
    uint32_t n;
    uint64_t blk[TX_KEPT];
    uint8_t *bytes[TX_KEPT];
    int nfiles;
    uint64_t file[TX_FILES];
};
static struct model_tx running, closed;
static struct jbd2 journal;
static struct jbd2_tx running_tx, closed_tx;

static long handles, commits, waits;
static int lacked;      /* blocks changed without room or a handle */
static uint32_t widest; /* the most blocks one handle changed */
/* What `ext2_tx_more` answers: 0 yes, 1 no, 2 each by turns; and but for 0
 * `ext2_tx_room` ends the handle and opens the next. */
static int more_says;
static int commit_each;       /* a commit after so many handles, 0 for none */
static int sound_each;        /* e2fsck after so many commits, 0 for none */
static void (*between)(void); /* the row's work inside a commit, before the data */

/** Whether the program has a handle open. */
static int in_handle(void)
{
    return h.depth > 0;
}

/** The held buffer of block `blk` of the volume, whose place in it goes to
 * `*at`. */
static struct bbuf *block_get(uint64_t blk, uint32_t *at)
{
    uint64_t off = blk * em->block_size;
    int rc;
    struct bbuf *b = bcache_get_status(&dev, off / BCACHE_BLOCK_BYTES, 0, &rc);

    if (!b) {
        k_panic("a block of a transaction is not in the cache");
    }
    *at = (uint32_t)(off % BCACHE_BLOCK_BYTES);
    return b;
}

/** The place of block `blk` in `tx`, or its count. */
static uint32_t tx_find(const struct model_tx *tx, uint64_t blk)
{
    uint32_t i;

    for (i = 0; i < tx->n && tx->blk[i] != blk; i++) {
    }
    return i;
}

/** Close the running transaction, with no handle open: copy its blocks. */
static void commit_close(void)
{
    uint32_t i, at;

    check(h.depth == 0, "a commit waits for the handle of its own caller");
    closed = running;
    memset(&running, 0, sizeof(running));
    for (i = 0; i < closed.n; i++) {
        struct bbuf *b = block_get(closed.blk[i], &at);

        closed.bytes[i] = memory(em->block_size);
        memcpy(closed.bytes[i], b->data + at, em->block_size);
        bcache_release(b);
    }
    closed_tx = running_tx;
    closed_tx.state = JBD2_TX_DATA;
    running_tx.tid++;
    running_tx.nblocks = 0;
    journal.committing = &closed_tx;
}

/** End the commit: the data of the files named, the flush, the log, and the
 * blocks in their places, which stay the cache's when the next transaction has
 * them already; the blocks freed in it may be taken again. An aborted journal
 * gets nothing. */
static void commit_finish(void)
{
    uint32_t i, at, bs = em->block_size;
    int k;

    for (k = 0; k < closed.nfiles && !journal.error; k++) {
        int rc = ext2_commit_data(em, closed.file[k], 0, ~(uint64_t)0);

        check(rc == 0, "the data of a commit: %d", rc);
    }
    closed_tx.state = JBD2_TX_LOGGING;
    if (closed.n > 0 && !journal.error) {
        disk_flush();
    }
    for (i = 0; i < closed.n; i++) {
        uint64_t off = closed.blk[i] * bs;

        if (!journal.error) {
            memcpy(disk + off, closed.bytes[i], bs);
            memcpy(medium + off, closed.bytes[i], bs);
        }
        free(closed.bytes[i]);
        if (tx_find(&running, closed.blk[i]) == running.n) {
            struct bbuf *b = block_get(closed.blk[i], &at);

            bcache_journal_drop(b, at, bs);
            bcache_release(b);
        }
    }
    commits++;
    journal.done_tid = closed_tx.tid;
    journal.committing = 0;
    ext2_held_drop(em, closed_tx.tid);
    closed.n = 0;
}

static void sound(const uint8_t *v, const char *what);

/** Commit, and judge what a stop then leaves. */
static void commit_judged(void)
{
    commit_close();
    if (between) {
        void (*work)(void) = between;

        between = 0;
        work();
    }
    commit_finish();
    nothing_old(medium, "a stop after a commit");
    nothing_old(disk, "a stop after a commit, all writes there");
    if (sound_each && commits % sound_each == 0) {
        sound(medium, "a stop after a commit");
    }
}

/** The end of the caller's handle, with the bits of the blocks it freed. */
static void handle_end(void)
{
    static int inside;
    int changed = h.used != 0;

    widest = h.used > widest ? h.used : widest;
    h.loose = 1;
    if (em->lates) {
        (void)ext2_late_free(em);
    }
    h.loose = 0;
    h.used = 0;
    handles += changed;
    if (changed && commit_each && handles % commit_each == 0 && !inside && !journal.committing) {
        inside = 1;
        commit_judged();
        inside = 0;
    }
}

int ext2_tx_begin(struct ext2_mount *m, struct ext2_tx *t, uint32_t blocks, uint32_t revokes)
{
    (void)revokes;
    t->em = 0;
    if (!m->journal) {
        return 0;
    }
    if (journal.error) {
        return journal.error;
    }
    if (h.depth == 0 && running_tx.nblocks > bcache_journal_share() / 2) {
        commit_judged();
    }
    if (h.depth++ == 0) {
        h.room = blocks;
        h.used = 0;
        proc.fs_tx = t;
    }
    t->em = m;
    return 0;
}

int ext2_tx_more(struct ext2_mount *m, uint32_t blocks, uint32_t revokes)
{
    static int turn;

    (void)revokes;
    if (!m->journal) {
        return 0;
    }
    check(h.depth > 0, "room asked for with no handle");
    if (more_says == 1 || (more_says == 2 && ++turn % 2)) {
        return 1;
    }
    h.room += blocks;
    return 0;
}

int ext2_tx_room(struct ext2_mount *m, uint32_t blocks, uint32_t revokes)
{
    (void)revokes;
    if (!m->journal || h.room - h.used >= blocks) {
        return 0;
    }
    if (more_says && h.depth == 1) {
        h.depth = 0;
        handle_end();
        h.depth = 1;
        h.room = blocks;
        return journal.error ? journal.error : 1;
    }
    h.room = h.used + blocks;
    return 0;
}

void ext2_tx_end(struct ext2_tx *t)
{
    if (t->em && --h.depth == 0) {
        proc.fs_tx = 0;
        handle_end();
    }
    t->em = 0;
}

/** Count block `blk` among those of the handle. 0, or -ENOSPC for one more than
 * it has room for. */
static int handle_takes(uint64_t blk)
{
    uint32_t i;

    for (i = 0; i < h.used && h.blocks[i] != blk; i++) {
    }
    if (i < h.used || h.loose) {
        return 0;
    }
    if (h.depth == 0 || h.used == h.room || h.used == TX_BLOCKS) {
        check(0, "block %lu changed by a handle of %u with %u taken", (unsigned long)blk,
              h.depth ? h.room : 0, h.used);
        lacked++;
        return -ENOSPC;
    }
    h.blocks[h.used++] = blk;
    return 0;
}

int ext2_tx_access(struct ext2_mount *m, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    uint64_t blk = (b->blk * BCACHE_BLOCK_BYTES + at) / m->block_size;
    int rc = 0;

    (void)fresh;
    for (; m->journal && rc == 0 && len > 0; blk++) {
        uint32_t take = m->block_size - (at & (m->block_size - 1));

        rc = journal.error ? journal.error : handle_takes(blk);
        take = take > len ? len : take;
        at += take;
        len -= take;
    }
    return rc;
}

int ext2_tx_dirty(struct ext2_mount *m, struct bbuf *b, uint32_t at, uint32_t len)
{
    uint32_t bs = m->block_size, first = at & ~(bs - 1);

    if (!m->journal) {
        return 0;
    }
    for (; first < at + len; first += bs) {
        uint64_t blk = (b->blk * BCACHE_BLOCK_BYTES + first) / bs;
        uint32_t i = tx_find(&running, blk);

        if (i == TX_KEPT) {
            k_panic("a transaction of too many blocks");
        }
        running.blk[i] = blk;
        running.n += i == running.n;
        running_tx.nblocks = running.n;
        bcache_journal_hold(b, first, bs);
    }
    return 1;
}

int ext2_tx_forget(struct ext2_mount *m, ext2_blk_t blk)
{
    uint32_t i = m->journal ? tx_find(&running, blk) : 0, at;

    if (m->journal && i < running.n) {
        struct bbuf *b = block_get(blk, &at);

        bcache_journal_drop(b, at, m->block_size);
        bcache_release(b);
        running.blk[i] = running.blk[--running.n];
        running_tx.nblocks = running.n;
    }
    return 0;
}

int ext2_tx_data(struct ext2_mount *m, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    int i;

    (void)from;
    if (!m->journal || len == 0) {
        return 0;
    }
    check(h.depth > 0, "data named with no handle");
    for (i = 0; i < running.nfiles && running.file[i] != n->ino; i++) {
    }
    running.file[i] = n->ino;
    running.nfiles += i == running.nfiles;
    return 0;
}

void ext2_tx_note(struct ext2_mount *m, struct ext2_node *n, int data)
{
    if (m->journal && h.depth > 0) {
        n->sync_tid = running_tx.tid;
        n->datasync_tid = data ? running_tx.tid : n->datasync_tid;
    }
}

int ext2_tx_wait(struct ext2_mount *m, uint32_t tid)
{
    if (!m->journal) {
        return 0;
    }
    check(h.depth == 0, "a wait for a commit inside a handle");
    waits++;
    if (!journal.error && tid == running_tx.tid) {
        commit_judged();
    }
    check(journal.error || !jbd2_tid_before(journal.done_tid, tid), "a wait for commit %u of %u",
          tid, running_tx.tid);
    return journal.error;
}

uint32_t ext2_tx_tid(const struct ext2_mount *m)
{
    return m->journal && h.depth > 0 ? running_tx.tid : 0;
}

void jbd2_abort(struct jbd2 *j, int error)
{
    j->error = j->error ? j->error : error;
}

/** Not reached: the driver mounts a volume without a journal. */
int jbd2_open(const struct jbd2_setup *setup, struct jbd2 **out)
{
    (void)setup;
    (void)out;
    k_panic("a journal opened");
    return -EIO;
}

/** Not reached, as `jbd2_open`. */
int jbd2_close(struct jbd2 *j)
{
    (void)j;
    k_panic("a journal closed");
    return -EIO;
}

/* ---- the pages a program has mapped ---- */

/* The mapped file and the page of it that a store has changed, or -1. */
static struct file *mapped;
static int mapped_page = -1;

/** Fill `len` bytes of the program's buffer with a letter none has twice in a
 * row, never OLD. */
static void user_fill(uint32_t len)
{
    static uint32_t letter;

    letter = letter % 200 + 1;
    memset(user, (int)letter, len);
}

static int file_write(struct file *f, uint32_t at, uint32_t len);

/** Whether the pages in memory of file `ino` may hold stores it lacks. */
int filemap_disk_stores(const struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    return mapped && mapped->ino == ino && mapped_page >= 0;
}

/** Write the changed page to the file, as the kernel's does, through `write`.
 */
int filemap_write_file(const struct vfs_mount *m, uint64_t ino)
{
    int rc = 0;

    check(!in_handle(), "a mapped page written inside a handle");
    if (filemap_disk_stores(m, ino)) {
        user_fill(4096);
        rc = file_write(mapped, (uint32_t)mapped_page * 4096, 4096);
        mapped_page = -1;
    }
    return rc < 0 ? rc : 0;
}

/* ---- volumes ---- */

/** Read the file `path` whole into new memory, its length into `*bytes`. */
static uint8_t *image_read(const char *path, uint64_t *bytes)
{
    void *f = fopen(path, "rb");
    uint8_t *p;

    if (!f || fseek(f, 0, 2) != 0) {
        printf("ext2_write_hosttest: %s did not open\n", path);
        exit(1);
    }
    *bytes = (uint64_t)ftell(f);
    p = memory(*bytes);
    if (fseek(f, 0, 0) != 0 || fread(p, 1, *bytes, f) != *bytes) {
        printf("ext2_write_hosttest: %s was not read\n", path);
        exit(1);
    }
    fclose(f);
    return p;
}

/** Write `v` to `path`, its pages of zeros as holes. */
static void image_write(const char *path, const uint8_t *v)
{
    static const uint8_t zero[4096];
    void *f = fopen(path, "wb");
    uint64_t at;
    int ok = f != 0;

    for (at = 0; ok && at < disk_bytes; at += 4096) {
        if (at + 4096 == disk_bytes || memcmp(v + at, zero, 4096) != 0) {
            ok = fseek(f, (long)at, 0) == 0 && fwrite(v + at, 1, 4096, f) == 4096;
        }
    }
    if (!f || fclose(f) != 0 || !ok) {
        printf("ext2_write_hosttest: %s was not written\n", path);
        exit(1);
    }
}

/** Store `v` in the 32 bits at `p`. */
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/** Make the superblock's counts of free blocks and inodes of the volume `v` the
 * sums of its groups', as a mount does: they are written at an unmount alone.
 */
static void counts_sum(uint8_t *v)
{
    uint32_t bs = v_block(v), first = rd32(v + SB + 20), bpg = rd32(v + SB + 32), g, sums[2];

    sums[0] = sums[1] = 0;
    for (g = 0; g < (rd32(v + SB + 4) - first + bpg - 1) / bpg; g++) {
        const uint8_t *gd = v + (uint64_t)(first + 1) * bs + g * 32;

        sums[0] += rd16(gd + 12);
        sums[1] += rd16(gd + 14);
    }
    wr32(v + SB + 12, sums[0]);
    wr32(v + SB + 16, sums[1]);
}

/** Whether e2fsck finds the volume `v` whole after a stop, but for the orphans
 * that a cut left on the list. */
static void sound(const uint8_t *v, const char *what)
{
    static char said[16384];
    uint8_t *copy = memory(disk_bytes);
    const char *path = fix_path("judged.img");
    const char *argv[] = {host_tool_path("e2fsck"), "-fy", path, 0};
    const char *last;
    int rc, orphans;

    memcpy(copy, v, disk_bytes);
    copy[SB + 92] |= HAS_JOURNAL;
    copy[SB + 58] |= 1; /* a volume with a journal is clean once that is replayed */
    counts_sum(copy);
    orphans = rd32(copy + SB + 232) != 0;
    image_write(path, copy);
    free(copy);
    said[0] = 0;
    rc = host_command(argv, 0, "/dev/null", said, sizeof(said));
    last = strstr(said, "Pass 5: Checking group summary information\n");
    last = last ? last + 43 : said;
    check(rc <= orphans && !strstr(said, "UNEXPECTED") && !strstr(said, "Fix? yes"),
          "%s: e2fsck says %d: %.180s", what, rc, last);
}

/** Make the tree the volumes hold: an empty file, small ones, one with a hole
 * of 3 MiB before its data, one with a pointer block. */
static void tree_make(void)
{
    static const uint32_t skip[FILES] = {0, 0, 0, 3 << 20, 0, 0},
                          size[FILES] = {0, 5000, 100000, 3000, 700000, 10};
    char path[256];
    int i;

    mkdir(fix_path("tree"), 0755);
    for (i = 0; i < FILES; i++) {
        void *f;

        snprintf(path, sizeof(path), "%s/f%d", fix_path("tree"), i);
        f = fopen(path, "wb");
        user_fill(size[i]);
        if (!f || fseek(f, (long)skip[i], 0) != 0 || fwrite(user, 1, size[i], f) != size[i] ||
            fclose(f) != 0) {
            printf("ext2_write_hosttest: the tree was not made\n");
            exit(1);
        }
    }
}

/** Fill the free blocks of the volume `v` with OLD. */
static void free_fill(uint8_t *v)
{
    uint32_t bs = v_block(v), bpg = rd32(v + SB + 32), first = rd32(v + SB + 20), b;

    for (b = first; b < rd32(v + SB + 4); b++) {
        const uint8_t *gd = v + (uint64_t)(first + 1) * bs + (b - first) / bpg * 32;
        uint32_t i = (b - first) % bpg;

        if (!(v[(uint64_t)rd32(gd) * bs + i / 8] >> (i % 8) & 1)) {
            memset(v + (uint64_t)b * bs, OLD, bs);
        }
    }
}

/** A volume of `mib` MiB of the tree, with blocks of `block` bytes in groups of
 * `group`. It becomes the size of the disk. */
static uint8_t *volume_grouped(int block, int group, int mib)
{
    const char *path = fix_path("made.img");
    char bs[16], in_group[16], size[16], out[2048];
    const char *argv[] = {host_tool_path("mke2fs"),
                          "-q",
                          "-F",
                          "-t",
                          "ext3",
                          "-b",
                          bs,
                          "-O",
                          "^resize_inode",
                          "-g",
                          in_group,
                          "-I",
                          "256",
                          "-N",
                          "128",
                          "-J",
                          block == 1024 ? "size=1" : "size=4",
                          "-d",
                          fix_path("tree"),
                          path,
                          size,
                          0};
    uint8_t *v;

    snprintf(bs, sizeof(bs), "%d", block);
    snprintf(in_group, sizeof(in_group), "%d", group);
    snprintf(size, sizeof(size), "%dM", mib);
    remove(path);
    if (host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        printf("ext2_write_hosttest: mke2fs failed: %s\n", out);
        exit(1);
    }
    v = image_read(path, &disk_bytes);
    free_fill(v);
    free(disk);
    free(medium);
    disk = memory(disk_bytes);
    medium = memory(disk_bytes);
    dev.sector_count = disk_bytes / 512;
    return v;
}

/** `volume_grouped` in the largest groups. */
static uint8_t *volume_make(int block, int mib)
{
    return volume_grouped(block, block * 8, mib);
}

static struct vfs_mount mnt;

#define OPS (vfs_ext2_type.ops)

/** Take note of a write's end, which the model does not need. */
static void wrote(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc)
{
    (void)arg;
    (void)b;
    (void)sectors;
    (void)version;
    (void)rc;
}

/** Mount the volume `made` for the row `name`, with the model as its journal,
 * and open its files. */
static void volume_mount(const uint8_t *made, const char *name)
{
    int rc, i;

    row = name;
    memcpy(disk, made, disk_bytes);
    disk[SB + 92] &= (uint8_t)~HAS_JOURNAL; /* the journal here is the model */
    memcpy(medium, disk, disk_bytes);
    memset(unflushed, 0, sizeof(unflushed));
    memset(absent, 0, sizeof(absent));
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    memset(&mnt, 0, sizeof(mnt));
    mnt.type = &vfs_ext2_type;
    mnt.dev = &dev;
    rc = vfs_ext2_type.mount(&mnt, &dev, 0, "errors=continue");
    if (rc != 0) {
        printf("ext2_write_hosttest: a volume did not mount: %d: %s\n", rc, record);
        exit(1);
    }
    em = mnt.priv;
    if (em->mode != EXT2_MODE_RW) {
        em->mode = EXT2_MODE_RW; /* blocks of 1 KiB */
        mnt.flags &= ~VFS_MS_RDONLY;
    }
    bcache_sync(&dev);
    memset(&journal, 0, sizeof(journal));
    memset(&running_tx, 0, sizeof(running_tx));
    running_tx.tid = 100;
    journal.done_tid = 99;
    journal.running = &running_tx;
    rc = bcache_journal(&dev, wrote, 0);
    em->journal = &journal;
    rc = rc != 0 ? rc : ext2_orphan_open(em);
    check(rc == 0, "the journal's start: %d", rc);
    for (i = 0; i < FILES; i++) {
        struct file *f = &files[i];
        char path[8];
        void *node = 0;
        uint32_t at, bs = em->block_size;

        snprintf(path, sizeof(path), "f%d", i);
        if (OPS->lookup(&mnt, mnt.root, path, &node) != 0) {
            k_panic("a file is not there");
        }
        f->n = node;
        check(OPS->open(&mnt, node, 0, &f->open) == 0, "file %d opens", i);
        f->ino = f->n->ino;
        f->size = rd32(v_inode(disk, f->ino) + 4);
        f->now = f->now ? f->now : memory(FILE_MOST);
        memset(f->now, 0, FILE_MOST);
        for (at = 0; at < f->size; at += bs) {
            const uint8_t *p = v_data(disk, f->ino, at / bs);

            if (p) {
                memcpy(f->now + at, p, bs);
            }
        }
    }
    commit_each = 0;
    sound_each = 0;
    more_says = 0;
    leaves_in = 0;
    bad_page = -1;
    between = 0;
}

/** Close the file. */
static void file_close(struct file *f)
{
    OPS->release(&mnt, f->open);
    OPS->put(&mnt, f->n);
}

/** Commit what is left, find every file as it should be and the volume whole,
 * and unmount. */
static void volume_unmount(void)
{
    int i, rc = OPS->sync(&mnt);

    commit_each = 0;
    check(rc == 0, "the last sync: %d", rc);
    for (i = 0; i < FILES; i++) {
        check(file_equal(medium, &files[i]), "file %d is not as written at the end", i);
        file_close(&files[i]);
    }
    sound(medium, "at the end");
    check(!ext2_batch_pending(em), "the batch holds writes of a volume with a journal");
    ext2_orphan_close(em);
    if (running.n > 0) {
        commit_judged();
    }
    em->journal = 0;
    (void)bcache_journal(&dev, 0, 0);
    (void)OPS->prepare_unmount(&mnt);
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
    em = 0;
}

/* ---- the calls of a program ---- */

/** Write `len` bytes of the program's buffer to the file at `at`, and keep what
 * the file should have. What the call answers. */
static int file_write(struct file *f, uint32_t at, uint32_t len)
{
    int rc = OPS->write(&mnt, f->open, user, len, at);

    if (rc > 0 && at + (uint32_t)rc > FILE_MOST) {
        k_panic("a file longer than the test's copy of it");
    }
    if (rc > 0) {
        memcpy(f->now + at, user, (unsigned long)rc);
        f->size = at + (uint32_t)rc > f->size ? at + (uint32_t)rc : f->size;
    }
    return rc;
}

/** Cut the file to `size` bytes, or grow it. */
static int file_truncate(struct file *f, uint32_t size)
{
    int rc = OPS->truncate(&mnt, f->open, size, 1);

    if (rc == 0) {
        if (size < f->size) {
            memset(f->now + size, 0, f->size - size);
        }
        f->size = size;
    }
    return rc;
}

/** Whether a read of the whole file gives what it should have. */
static int file_reads(const struct file *f)
{
    static uint8_t got[FILE_MOST];
    uint32_t at = 0;

    while (at < f->size) {
        int rc = OPS->read(&mnt, f->open, got + at, f->size - at, at);

        if (rc <= 0) {
            return 0;
        }
        at += (uint32_t)rc;
    }
    return memcmp(got, f->now, f->size) == 0;
}

/** Change the file's mode alone. */
static int file_chmod(struct file *f, uint32_t mode)
{
    struct vfs_stat st;

    memset(&st, 0, sizeof(st));
    st.mode = mode;
    return OPS->setattr(&mnt, f->n, VFS_SET_MODE, &st);
}

/* ---- the groups ---- */

/** A write of a random length to a random place of the file, from a buffer of
 * which some pages are absent and one may leave before its copy. */
static void life_write(struct file *f)
{
    uint32_t len = roll(5) == 0 ? 1 + roll(400000) : 1 + roll(20000), at, i;
    int rc;

    at = roll(3) == 0 ? f->size : roll(3) == 0 ? roll(FILE_MOST - 400001) : roll(f->size + 1);
    if (at >= FILE_MOST - len) {
        at = 0;
    }
    user_fill(len);
    for (i = 0; i < len / 4096; i++) {
        absent[i] = roll(9) == 0;
    }
    leaves_in = roll(3) == 0 ? 1 + (int)roll(6) : 0;
    rc = file_write(f, at, len);
    leaves_in = 0;
    memset(absent, 0, sizeof(absent));
    check(rc == (int)len, "a write of %u bytes at %u: %d", len, at, rc);
}

/** One random call. */
static void life_step(int step)
{
    struct file *f = &files[roll(FILES)];
    uint32_t act = roll(16);
    int i, rc = 0;

    if (act < 7) {
        life_write(f);
    } else if (act < 10) {
        rc = file_truncate(f, roll(2) ? roll(f->size + 1) : roll(FILE_MOST));
    } else if (act == 10) {
        rc = file_chmod(f, 0600 + roll(8));
    } else if (act < 14) {
        rc = act == 11 ? OPS->fdatasync(&mnt, f->open) : OPS->fsync(&mnt, f->open);
        check(file_equal(medium, f), "step %d: a synced file is not on the medium", step);
    } else if (act == 14) {
        rc = OPS->sync(&mnt);
        for (i = 0; i < FILES; i++) {
            check(file_equal(medium, &files[i]), "step %d: sync left file %d", step, i);
        }
    } else {
        check(file_reads(f), "step %d: a read is not what was written", step);
    }
    check(rc == 0, "step %d, act %u: %d", step, act, rc);
}

/** Random lives of the files, with a commit and its stop after every few
 * handles, and e2fsck over some of the stops. */
static void life_rows(void)
{
    static const struct {
        int block, mib;
        const char *name;
    } forms[] = {{4096, 40, "life, 4 KiB"}, {1024, 40, "life, 1 KiB"}};
    int k, step;
    uint32_t seed;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(forms[k].block, forms[k].mib);

        for (seed = 1; seed <= 6; seed++) {
            dice = seed;
            volume_mount(made, forms[k].name);
            commit_each = 1 + (int)(seed % 4);
            sound_each = 7;
            more_says = (int)(seed % 3);
            for (step = 0; step < 100; step++) {
                life_step(step);
            }
            volume_unmount();
        }
        free(made);
    }
}

static int beside_rc;

/** Cut the file that was just written, inside the commit of its data. */
static void beside_cut(void)
{
    beside_rc = file_truncate(&files[0], 8192);
}

/** A cut beside the commit of the data it cuts: a stop before the cut's own
 * commit leaves the file whole, with its new bytes. */
static void beside_rows(void)
{
    static const int blocks[] = {4096, 1024};
    int k;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], 24);
        struct file before;

        volume_mount(made, "beside");
        user_fill(900000);
        check(file_write(&files[0], 0, 900000) == 900000, "the write");
        before = files[0];
        before.now = memory(FILE_MOST);
        memcpy(before.now, files[0].now, FILE_MOST);
        between = beside_cut;
        commit_judged();
        check(beside_rc == 0, "the cut: %d", beside_rc);
        check(file_equal(medium, &before), "the commit has not the bytes that were cut beside it");
        sound(medium, "a stop between the write's commit and the cut's");
        commit_judged();
        check(file_equal(medium, &files[0]), "the cut is not in its own commit");
        commit_each = 1;
        sound_each = 1;
        check(file_truncate(&files[4], 5000) == 0, "a cut with a stop at each handle");
        volume_unmount();
        free(before.now);
        free(made);
    }
}

/** Write over the second of the files that share their buffers, inside the
 * commit of the first one's data. */
static void shared_over(void)
{
    user_fill(20000);
    beside_rc = file_write(&files[5], 0, 20000);
}

/** Two files whose blocks of 1 KiB lie by turns in the same buffers: the sync
 * of the first puts its data on the medium, whoever wrote there last, and so
 * does a commit that has its new blocks. */
static void shared_rows(void)
{
    uint8_t *made = volume_make(1024, 24);
    int i, rc = 0;

    volume_mount(made, "shared");
    for (i = 0; i < 20; i++) {
        user_fill(1024);
        rc |= file_write(&files[0], (uint32_t)i * 1024, 1024) != 1024;
        user_fill(1024);
        rc |= file_write(&files[5], (uint32_t)i * 1024, 1024) != 1024;
    }
    between = shared_over;
    commit_judged();
    check(rc == 0 && beside_rc == 20000, "the writes: %d", beside_rc);
    check(file_equal(medium, &files[0]), "the first file's commit");
    check(OPS->sync(&mnt) == 0, "a sync");
    user_fill(20000);
    check(file_write(&files[0], 0, 20000) == 20000, "an overwrite");
    shared_over();
    check(OPS->fsync(&mnt, files[0].open) == 0 && file_equal(medium, &files[0]),
          "the first file's fsync");
    volume_unmount();
    free(made);
}

/** A cut whose pointer blocks cannot be read keeps its new size, and what it
 * left past the end does not come back when the file grows. */
static void uncut_rows(void)
{
    static const int blocks[] = {4096, 1024};
    int k, rc;

    for (k = 0; k < 4; k++) {
        uint8_t *made = volume_make(blocks[k / 2], 24);
        struct file *f = &files[4];

        volume_mount(made, "uncut");
        unread = 1;
        rc = OPS->truncate(&mnt, f->open, 5000, 1);
        unread = 0;
        check(rc == -EIO && f->n->size == 5000, "a cut that fails: %d, size %d", rc,
              (int)f->n->size);
        memset(f->now + 5000, 0, f->size - 5000);
        f->size = 5000;
        commit_judged();
        sound(medium, "after a cut that failed");
        user_fill(10);
        rc = k % 2 ? file_truncate(f, 600000) : file_write(f, 600000, 10) - 10;
        check(rc == 0 && file_reads(f), "what the cut left is in the file again: %d", rc);
        volume_unmount();
        free(made);
    }
}

/** Page faults inside a write: into a hole and at the end of a file, with a
 * page that leaves between the look and the copy, or is not the program's. */
static void fault_rows(void)
{
    static const int blocks[] = {4096, 1024};
    int k, leave, rc;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], 24);

        for (leave = 1; leave <= 12; leave++) {
            volume_mount(made, "fault");
            commit_each = 1;
            faults = 0;
            user_fill(40000);
            leaves_in = leave;
            rc = file_write(&files[3], (1u << 20) + 700, 40000);
            check(rc == 40000 && (faults == 1 || leave > 10), "into a hole: %d, %d faults", rc,
                  faults);
            user_fill(40000);
            leaves_in = leave;
            rc = file_write(&files[1], files[1].size, 40000);
            check(rc == 40000, "at the end: %d", rc);
            check(file_reads(&files[3]) && file_reads(&files[1]), "the bytes read back");
            leaves_in = 0;
            volume_unmount();
        }
        for (leave = 1; leave <= 9; leave += 2) {
            volume_mount(made, "a page that is gone");
            user_fill(40000);
            leaves_in = leave;
            leaves_ever = 1;
            rc = file_write(&files[4], 8192, 40000);
            check(rc == (bad_page == 0 ? -EFAULT : bad_page * 4096),
                  "over older bytes up to page %d: %d", bad_page, rc);
            check(file_reads(&files[4]), "the older bytes behind it");
            leaves_ever = 0;
            bad_page = -1;
            volume_unmount();
        }
        volume_mount(made, "a page of nobody's");
        commit_each = 1;
        user_fill(40000);
        absent[5] = 1;
        bad_page = 5;
        rc = file_write(&files[0], 0, 40000);
        check(rc == 5 * 4096, "a write up to a page that is not there: %d", rc);
        absent[0] = 1;
        bad_page = 0;
        rc = file_write(&files[0], 0, 40000);
        check(rc == -EFAULT, "a write from a page that is not there: %d", rc);
        bad_page = -1;
        volume_unmount();
        free(made);
    }
}

/** Append to files 2 and 4 by turns until the volume is full. */
static void full_fill(void)
{
    int i, rc = 0;

    for (i = 0; i < 80 && rc >= 0; i++) {
        struct file *f = &files[i % 2 ? 2 : 4];

        user_fill(300000);
        rc = f->size + 300000 < FILE_MOST ? file_write(f, f->size, 300000) : 0;
        check(rc >= 0 || rc == -ENOSPC, "a write to a volume that fills: %d", rc);
    }
    check(rc == -ENOSPC, "the volume did not fill: %d", rc);
}

/** A volume that fills up: with room for a part of a write, with every free
 * block by itself, and with much room again after a cut. */
static void full_rows(void)
{
    static const int blocks[] = {4096, 1024};
    int k, i, rc;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], 10);
        uint32_t bs = (uint32_t)blocks[k];

        volume_mount(made, "full");
        for (i = 0; i < 120; i++) {
            user_fill(bs);
            rc = file_write(&files[0], files[0].size, bs) == (int)bs &&
                 file_write(&files[3], files[3].size, bs) == (int)bs;
            check(rc, "a block for each file by turns");
        }
        commit_each = 3;
        full_fill();
        sound(medium, "a full volume");
        rc = file_truncate(&files[2], (files[2].size / bs - 5) * bs);
        user_fill(11 * bs);
        check(rc == 0 && commit_each && (rc = file_write(&files[5], bs, 11 * bs)) > 0 &&
                  rc < 11 * (int)bs,
              "a write that fits in part: %d", rc);
        more_says = k;
        rc = file_truncate(&files[0], 0);
        user_fill(100 * bs);
        check(rc == 0 && (rc = file_write(&files[1], files[1].size, 100 * bs)) == 100 * (int)bs,
              "a write to blocks that lie by themselves: %d", rc);
        more_says = 0;
        rc = file_truncate(&files[4], 100);
        user_fill(500000);
        check(rc == 0 && (rc = file_write(&files[0], 0, 500000)) == 500000, "room after a cut: %d",
              rc);
        volume_unmount();
        free(made);
    }
}

/** A write to free blocks that lie by themselves in many groups, whose handle
 * outgrows its first room, or ends where it gets no more. */
static void wide_rows(void)
{
    static const int large[] = {2, 4, 5};
    uint8_t *made = volume_grouped(1024, 256, 10);
    int k, i, rc;

    for (k = 0; k < 2; k++) {
        volume_mount(made, "wide");
        rc = 1;
        for (i = 0; rc > 0; i++) {
            struct file *f = &files[large[i % 3]];

            user_fill(15 * 1024);
            rc = file_write(&files[0], files[0].size, 1024);
            rc = rc > 0 ? file_write(f, f->size, 15 * 1024) : rc;
        }
        check(rc == -ENOSPC, "the volume did not fill: %d", rc);
        check(file_truncate(&files[0], 0) == 0, "the cut");
        commit_each = 1;
        more_says = k;
        widest = 0;
        user_fill(400 * 1024);
        rc = file_write(&files[1], files[1].size, 400 * 1024);
        check(rc == 400 * 1024, "the write: %d", rc);
        check(k ? widest <= EXT2_MAP_ROOM + 3 : widest > EXT2_MAP_ROOM + 3, "the widest handle: %u",
              widest);
        volume_unmount();
    }
    free(made);
}

/** A file that grows inside the block it ends in, with a commit after each
 * write and nobody's sync: a stop finds every byte its size covers. */
static void grow_rows(void)
{
    static const int blocks[] = {4096, 1024};
    struct file *f = &files[0];
    int k, i, rc;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], 24);

        volume_mount(made, "grow");
        user_fill(100);
        check(file_write(f, 0, 100) == 100, "the first write");
        commit_judged();
        for (i = 0; i < 40; i++) {
            uint32_t len = 1 + roll(300), at = i % 4 == 3 ? f->size - 50 : f->size + roll(2) * 30;

            user_fill(len + 50);
            rc = file_write(f, at, len + 50);
            check(rc == (int)len + 50, "a write of %u bytes at %u: %d", len + 50, at, rc);
            commit_judged();
            check(file_equal(medium, f), "%u bytes: the size is on the medium before the bytes",
                  f->size);
        }
        sound(medium, "a file that grew by small writes");
        volume_unmount();
        free(made);
    }
}

/** What each sync waits for, and what the disk is asked. */
static void sync_rows(void)
{
    uint8_t *made = volume_make(4096, 24);
    struct file *f = &files[2];
    uint32_t done;
    long flushed;

    volume_mount(made, "sync");
    user_fill(50000);
    check(file_write(f, 0, 50000) == 50000 && OPS->fsync(&mnt, f->open) == 0, "a first fsync");

    /* An overwrite whose inode another commit took. */
    user_fill(50000);
    check(file_write(f, 0, 50000) == 50000, "an overwrite");
    commit_judged();
    check(!file_equal(medium, f), "an overwrite is on the medium with nobody asking");
    flushed = flushes;
    done = journal.done_tid;
    check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "an overwrite's fsync");
    check(flushes == flushed + 1 && journal.done_tid == done,
          "an overwrite's fsync: %ld flushes, commit %u after %u", flushes - flushed,
          journal.done_tid, done);

    /* New blocks: the commit's flush serves the data too. */
    user_fill(50000);
    check(file_write(f, f->size, 50000) == 50000, "an append");
    flushed = flushes;
    check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "an append's fsync");
    check(flushes == flushed + 1, "an append's fsync: %ld flushes", flushes - flushed);

    /* A mode is no matter of fdatasync's. */
    done = journal.done_tid;
    check(file_chmod(f, 0640) == 0 && OPS->fdatasync(&mnt, f->open) == 0, "a mode's fdatasync");
    check(journal.done_tid == done, "fdatasync waited for a mode");
    check(OPS->fsync(&mnt, f->open) == 0 && (rd16(v_inode(medium, f->ino)) & 07777) == 0640,
          "a mode's fsync");

    /* A file that was loaded after the change. */
    user_fill(3000);
    check(file_write(f, f->size, 3000) == 3000, "a write before the load");
    f->n->sync_tid = 0;
    f->n->datasync_tid = 0;
    check(OPS->fdatasync(&mnt, f->open) == 0 && file_equal(medium, f), "fdatasync after a load");

    /* sync, with an overwrite alone. */
    user_fill(9000);
    check(file_write(f, 0, 9000) == 9000, "an overwrite");
    commit_judged();
    check(OPS->sync(&mnt) == 0 && file_equal(medium, f), "sync of an overwrite");
    volume_unmount();
    free(made);
}

/** The pages that a mapping wrote over a hole get their blocks and are named to
 * the commit, and a file without such pages costs nothing. */
static void place_rows(void)
{
    uint8_t *made = volume_make(4096, 24);
    long had, wrote_had;

    volume_mount(made, "place");
    mapped = &files[3];
    mapped_page = 200;
    wrote_had = writes;
    check(ext2_data_place(em, mapped->n) == 0 && mapped_page == -1, "the page is placed");
    check(writes == wrote_had, "placing wrote %ld times to the disk", writes - wrote_had);
    commit_judged();
    check(file_equal(medium, mapped), "the commit has the page's bytes");
    had = handles;
    wrote_had = writes;
    check(ext2_data_place(em, mapped->n) == 0 && ext2_data_place(em, files[1].n) == 0 &&
              handles == had && writes == wrote_had,
          "a file with its blocks: %ld handles, %ld writes", handles - had, writes - wrote_had);
    mapped = 0;
    volume_unmount();
    free(made);
}

/** A new block that cannot be filled stops the journal before its commit names
 * the block, and a stopped journal takes no change. */
static void stop_rows(void)
{
    uint8_t *made = volume_make(1024, 24);
    int rc, i;

    volume_mount(made, "stop");
    user_fill(1000);
    free_unread = 1;
    rc = file_write(&files[0], 0, 1000);
    free_unread = 0;
    check(rc == -EIO && files[0].n->fenced && journal.error == -EIO,
          "a block that cannot be filled: %d, fenced %d, journal %d", rc, files[0].n->fenced,
          journal.error);
    commit_judged();
    sound(medium, "after a journal's stop");
    check(rd32(v_inode(medium, files[0].ino) + 4) == 0, "the stopped commit reached the medium");
    check(file_write(&files[1], 0, 1000) < 0, "a write after the stop");
    check(OPS->truncate(&mnt, files[1].open, 10, 1) < 0, "a cut after the stop");
    check(file_chmod(&files[1], 0600) < 0, "a mode after the stop");
    check(OPS->fsync(&mnt, files[1].open) < 0 && OPS->sync(&mnt) < 0, "a sync after the stop");
    for (i = 0; i < FILES; i++) {
        file_close(&files[i]);
    }
    ext2_orphan_close(em);
    free(made);
}

/** Run the groups, or with --NAME-only the one of that name. */
int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } groups[] = {{"--life-only", life_rows},     {"--beside-only", beside_rows},
                  {"--shared-only", shared_rows}, {"--uncut-only", uncut_rows},
                  {"--wide-only", wide_rows},     {"--fault-only", fault_rows},
                  {"--full-only", full_rows},     {"--sync-only", sync_rows},
                  {"--place-only", place_rows},   {"--grow-only", grow_rows},
                  {"--stop-only", stop_rows}};
    unsigned i, ran = 0;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    blockmax_flush_hook = disk_flush;
    bcache_set_limit(1024);
    tree_make();
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        if (argc < 2 || strcmp(argv[1], groups[i].name) == 0) {
            groups[i].run();
            ran++;
        }
    }
    if (ran == 0) {
        printf("ext2_write_hosttest: usage: ext2_write_hosttest [--NAME-only]\n");
        return 2;
    }
    check(argc > 1 || (widest > 8 && waits > 20), "the widest handle: %u, %ld waits", widest,
          waits);
    printf("ext2_write_hosttest: %s: %ld handles, %ld commits, at most %u blocks in one\n",
           fails ? "FAIL" : "pass", handles, commits, widest);
    if (fails == 0) {
        fix_passed();
    }
    return fails != 0;
}
