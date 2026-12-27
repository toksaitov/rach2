/*
 * ext2_write_hosttest.c: the writes, the cuts and the syncs of files on a
 * volume with a journal (rach2/sys/fs/ext2_file.c, ext2_sync.c and ext2_map.c),
 * under the ext2 driver and the buffer cache, on volumes of ext3 and of ext4
 * that the host's mke2fs makes, and there the fresh blocks of ext2_fresh.c.
 *
 * host-tools: mke2fs e2fsck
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
 * host-deps: rach2/sys/fs/ext2_seek.c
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
 * host-deps: tests/host/compat/filecache_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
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
 * no code with the driver, reads each file through its pointers or its extents
 * from what the medium has, and from what the disk has answered, and must find
 * OLD nowhere. A file that was synced is there as it was written, and `e2fsck`
 * finds nothing wrong with the volume but orphans that a cut left.
 *
 * On ext4 a commit does not wait for the data of a file being written, and the
 * flusher's turn tells its blocks once their data is on the disk. The test has
 * the source of that itself, so that a row can work on inside a turn, before
 * the data goes out or behind it (`turn_data`).
 *
 * The groups run alone with --NAME-only: life, beside, shared, uncut, fault,
 * full, wide, sync, place, grow, stop, holes and range on ext3, of which life,
 * fault, full, wide, stop, holes and range run on ext4 too, alone with
 * --NAME4-only, and late, told, turn, room, lost, rest, ahead, leaf and swap
 * on ext4. The test includes no hosted header, as ext2_hosttest.c does not.
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/ext4_extents.h"
#include "../../rach2/sys/fs/jbd2.h"
#include "../../rach2/sys/mm/usercopy.h"
#include "../../rach2/sys/proc/tgroup.h"
#include "command_host.h"
#include "work_one.h"
#include "ext2_journal_model.h"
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

extern long kheap_host_fail_in; /* of kheap_host.c: the allocation that fails */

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
static const struct cred plain_cred = {.refs = 1, .id = 2, .euid = 1000}; /* an ordinary user */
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
int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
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
static int unwritten;   /* every write fails */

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

    if (unwritten || (lba + count) * 512 > disk_bytes) {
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

#define SB          1024    /* the superblock's place on the volume */
#define HAS_JOURNAL 4       /* the bit of its compatible features, at 92 */
#define EXTENTS     0x40    /* the bit of its incompatible ones, at 96 */
#define TREE_FLAG   0x80000 /* the flag of an inode with extents, at 32 */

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

/** The bytes of block `i` of a file of the volume `v` by the tree of extents
 * whose root is at `node`, or NULL for a hole and for an unwritten block. */
static const uint8_t *v_tree(const uint8_t *v, const uint8_t *node, uint32_t i)
{
    int level;

    for (level = 0; level < 6 && node && rd16(node) == 0xF30A; level++) {
        const uint8_t *e = node;
        uint32_t k, in, b;

        for (k = 1; k <= rd16(node + 2) && rd32(node + k * 12) <= i; k++) {
            e = node + k * 12;
        }
        if (e == node) {
            return 0;
        }
        if (rd16(node + 6) != 0) {
            node = v_named(v, e + 4);
            continue;
        }
        in = i - rd32(e);
        b = rd32(e + 8) + in;
        check(b < rd32(v + SB + 4), "an extent with block %u", b);
        return rd16(e + 4) <= 32768 && in < rd16(e + 4) && b < rd32(v + SB + 4)
                   ? v + (uint64_t)b * v_block(v)
                   : 0;
    }
    check(0, "a tree without a leaf for block %u", i);
    return 0;
}

/** The bytes of block `i` of inode `ino` of the volume `v`, or NULL for a hole:
 * through its extents, or through the inode, one pointer block or two. */
static const uint8_t *v_data(const uint8_t *v, uint32_t ino, uint32_t i)
{
    const uint8_t *slot = v_inode(v, ino) + 40, *map;
    uint32_t per = v_block(v) / 4;

    if (rd32(slot - 8) & TREE_FLAG) {
        return v_tree(v, slot, i);
    }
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

/** How far the volume `v` has the file: its size there, up to which every byte
 * is as it was written. */
static uint32_t file_begun(const uint8_t *v, const struct file *f)
{
    static const uint8_t zero[4096];
    uint32_t bs = v_block(v), size = rd32(v_inode(v, f->ino) + 4), at;

    check(size <= f->size, "%u bytes of a file of %u", size, f->size);
    for (at = 0; at < size && size <= f->size; at += bs) {
        const uint8_t *p = v_data(v, f->ino, at / bs);
        uint32_t len = size - at < bs ? size - at : bs;

        if (memcmp(p ? p : zero, f->now + at, len) != 0) {
            check(0, "a file of %u bytes that ends at %u has not its own at %u", f->size, size, at);
            break;
        }
    }
    return size;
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
static int on_ext4; /* the volumes to make have extents */
static struct model_tx running, closed;
static struct model_tx kept; /* the blocks whose log lacks names the cache has */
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
static int watched = -1;      /* the file each commit must have as far as it goes, or -1 */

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
 * them already, or when the log has them without the names of refused data
 * (`ext2_refused_image`); the blocks freed in it may be taken again. An aborted
 * journal gets nothing. */
static void commit_finish(void)
{
    uint32_t i, at, bs = em->block_size;
    int k;

    for (k = 0; k < closed.nfiles && !journal.error; k++) {
        int rc = ext2_commit_data(em, closed.file[k], 0, ~(uint64_t)0, ~(uint64_t)0);

        check(rc == 0, "the data of a commit: %d", rc);
    }
    closed_tx.state = JBD2_TX_LOGGING;
    if (closed.n > 0 && !journal.error) {
        disk_flush();
    }
    for (i = 0; i < closed.n; i++) {
        uint64_t off = closed.blk[i] * bs;
        int differs = !journal.error && ext2_refused_image(em, closed.blk[i], closed.bytes[i]) > 0;

        if (!journal.error) {
            memcpy(disk + off, closed.bytes[i], bs);
            memcpy(medium + off, closed.bytes[i], bs);
        }
        free(closed.bytes[i]);
        if (differs && tx_find(&running, closed.blk[i]) == running.n) {
            kept.blk[kept.n++] = closed.blk[i];
            journal.nkept = kept.n;
        } else if (tx_find(&running, closed.blk[i]) == running.n) {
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

static void notes_right(void);

/** Commit, and judge what a stop then leaves. */
static void commit_judged(void)
{
    notes_right();
    commit_close();
    if (between) {
        void (*work)(void) = between;

        between = 0;
        work();
    }
    commit_finish();
    if (on_ext4 || bcache_refused(&dev, 0) == 0) { /* a pointer is logged as it is */
        nothing_old(medium, "a stop after a commit");
        nothing_old(disk, "a stop after a commit, all writes there");
    }
    if (watched >= 0) {
        (void)file_begun(medium, &files[watched]);
    }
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

/** A handle has the room it asks for. */
int ext2_tx_holds(struct ext2_mount *m, uint32_t blocks, uint32_t revokes)
{
    (void)m;
    (void)blocks;
    (void)revokes;
    return 1;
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

int ext2_tx_untake(struct ext2_mount *m, ext2_blk_t blk)
{
    return ext2_tx_forget(m, blk);
}

/* Whether no handle takes a name for the commit's data. */
static int data_refused;

int ext2_tx_data(struct ext2_mount *m, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    int i;

    (void)from;
    if (!m->journal || len == 0) {
        return 0;
    }
    check(h.depth > 0, "data named with no handle");
    if (data_refused) {
        return -EIO;
    }
    for (i = 0; i < running.nfiles && running.file[i] != n->ino; i++) {
    }
    running.file[i] = n->ino;
    running.nfiles += i == running.nfiles;
    return 0;
}

/** Drop nothing: a removed file's data goes to the disk like any other. */
void ext2_tx_data_drop(struct ext2_mount *m, const struct ext2_node *n)
{
    (void)m;
    (void)n;
}

/** Nor the data of blocks that a file gives up. */
void ext2_tx_data_cut(struct ext2_mount *m, const struct ext2_node *n, ext2_blk_t blk,
                      uint32_t count)
{
    (void)m;
    (void)n;
    (void)blk;
    (void)count;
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

/** A block that the log has otherwise than the cache, once each. */
int jbd2_kept(struct jbd2 *j, uint64_t *blk)
{
    uint32_t i;

    for (i = 0; i < kept.n && tx_find(&running, kept.blk[i]) < running.n; i++) {
    }
    if (i == kept.n) {
        return 0;
    }
    *blk = kept.blk[i];
    kept.blk[i] = kept.blk[--kept.n];
    j->nkept = kept.n;
    return 1;
}

/** Not reached, as `jbd2_open`. */
int jbd2_close(struct jbd2 *j)
{
    (void)j;
    k_panic("a journal closed");
    return -EIO;
}

/** The blocks that file `i`, with the note `f`, has ahead are behind its fresh
 * ones, unwritten, and where the note says, with a hole behind them. */
static void ahead_right(int i, const struct ext2_fresh *f)
{
    const struct ext2_ahead *a = &f->ahead;
    struct ext2_run run;
    uint32_t at;

    check(a->count == 0 || f->count == 0 ||
              a->first >= f->run[f->count - 1].first + f->run[f->count - 1].count,
          "file %d: a block ahead is a fresh one", i);
    for (at = 0; at < a->count; at += run.count) {
        if (ext4_extent_find(em, f->node, a->first + at, a->count - at, &run) != 0 ||
            run.count == 0 || !(run.state & EXT2_RUN_UNWRITTEN) || run.phys != a->phys + at) {
            check(0, "file %d: block %u is not ahead", i, a->first + at);
            break;
        }
    }
    check(a->count == 0 || (ext4_extent_find(em, f->node, a->first + a->count, 1, &run) == 0 &&
                            (run.state & EXT2_RUN_HOLE)),
          "file %d: the blocks ahead join others", i);
}

/** Between two handles each file's note of fresh blocks has its runs in order,
 * none beside another, and the volume has all of their blocks unwritten, and
 * those ahead. Not looked at while the disk refuses to read. */
static void notes_right(void)
{
    int i;

    for (i = 0; i < FILES && !unread; i++) {
        struct ext2_node *n = files[i].n;
        const struct ext2_fresh *f = em->fresh;
        uint32_t k, at, end = 0;

        while (f && f->node != n) {
            f = f->next;
        }
        if (f) {
            ahead_right(i, f);
        }
        for (k = 0; f && k < f->count; k++) {
            check(k == 0 || f->run[k].first > end, "file %d: run %u of its note is not in order", i,
                  k);
            end = f->run[k].first + f->run[k].count;
            for (at = f->run[k].first; at < end;) {
                struct ext2_run run;

                if (ext4_extent_find(em, n, at, end - at, &run) != 0 || run.count == 0 ||
                    !(run.state & EXT2_RUN_UNWRITTEN)) {
                    check(0, "file %d: block %u of its note is not an unwritten one", i, at);
                    break;
                }
                at += run.count;
            }
        }
    }
}

/** Whether the last commit waited for the data of the file. */
static int commit_named(const struct file *f)
{
    int i;

    for (i = 0; i < closed.nfiles && closed.file[i] != f->ino; i++) {
    }
    return i < closed.nfiles;
}

/* ---- the fresh blocks and the flusher's turn ---- */

/* The row's work inside a turn of the flusher, before the data of the file goes
 * out with `meanwhile_early`, and otherwise once the disk has it and before its
 * blocks are marked written. */
static void (*meanwhile)(void);
static int meanwhile_early;

/** `ext2_commit_data` for the flusher's turn, with the row's work. */
static int turn_data(void *arg, uint64_t file, uint64_t first, uint64_t last, uint64_t upto)
{
    void (*work)(void) = meanwhile;
    int rc;

    meanwhile = 0;
    if (work && meanwhile_early) {
        work();
    }
    rc = ext2_commit_data(arg, file, first, last, upto);
    if (work && !meanwhile_early) {
        work();
    }
    return rc;
}

#define ext2_commit_data turn_data
#include "../../rach2/sys/fs/ext2_fresh.c"
#undef ext2_commit_data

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
    copy[SB + 96] |= on_ext4 ? EXTENTS : 0;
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
                          on_ext4 ? "ext4" : "ext3",
                          "-b",
                          bs,
                          "-O",
                          on_ext4 ? "none,filetype,extent,has_journal,sparse_super,large_file"
                                  : "^resize_inode",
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
    disk[SB + 96] &= (uint8_t)~EXTENTS;     /* the mount wants the real one for them */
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
        em->mode = EXT2_MODE_RW; /* refused by the check of a mount without one */
        mnt.flags &= ~VFS_MS_RDONLY;
    }
    em->incompat |= on_ext4 ? EXTENTS : 0;
    bcache_sync(&dev);
    memset(&journal, 0, sizeof(journal));
    memset(&running_tx, 0, sizeof(running_tx));
    kept.n = 0;
    running_tx.tid = 100;
    journal.done_tid = 99;
    journal.running = &running_tx;
    rc = bcache_journal(&dev, wrote, 0);
    ext2_journal_model(em, &journal);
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
    meanwhile = 0;
}

/** Close the file. */
static void file_close(struct file *f)
{
    OPS->release(&mnt, f->open);
    OPS->put(&mnt, f->n);
}

/** Take the model of the journal from the volume, whose files are closed, and
 * unmount it. */
static void volume_leave(void)
{
    ext2_orphan_close(em);
    if (running.n > 0) {
        commit_judged();
    }
    ext2_journal_model(em, 0);
    (void)bcache_journal(&dev, 0, 0);
    (void)OPS->prepare_unmount(&mnt);
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
    em = 0;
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
    volume_leave();
}

/** Leave a volume whose journal has stopped, with nothing of it in the cache.
 */
static void volume_stopped(void)
{
    int i;

    for (i = 0; i < FILES; i++) {
        file_close(&files[i]);
    }
    volume_leave();
    (void)bcache_sync(&dev);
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

/** Whether SEEK_DATA and SEEK_HOLE cut the file into data and holes, one behind
 * the other up to its end, with nothing but zeros in the holes. */
static int file_seeks(const struct file *f)
{
    uint64_t at = 0, next = 0;
    int rc;

    while (at < f->size) {
        rc = OPS->seek_extent(&mnt, f->open, 0, at, &next);
        if (rc == -ENXIO) {
            next = f->size; /* a hole up to the end */
        } else if (rc != 0 || next < at || next >= f->size) {
            return 0;
        }
        for (; at < next; at++) {
            if (f->now[at] != 0) {
                return 0;
            }
        }
        if (at < f->size) {
            rc = OPS->seek_extent(&mnt, f->open, 1, at, &next);
            if (rc != 0 || next <= at || next > f->size) {
                return 0;
            }
            at = next;
        }
    }
    return OPS->seek_extent(&mnt, f->open, 0, at, &next) == -ENXIO &&
           OPS->seek_extent(&mnt, f->open, 1, at, &next) == -ENXIO;
}

/** Change the file's mode alone. */
static int file_chmod(struct file *f, uint32_t mode)
{
    struct vfs_stat st;

    memset(&st, 0, sizeof(st));
    st.mode = mode;
    return OPS->setattr(&mnt, f->n, VFS_SET_MODE, &st);
}

/** Take blocks out of the file, and zero the bytes [`at`, `at` + `len`). */
static int file_punch(struct file *f, uint32_t at, uint32_t len)
{
    int rc = OPS->fallocate(&mnt, f->open, 3, at, len);

    if (rc == 0 && at < f->size) {
        memset(f->now + at, 0, len < f->size - at ? len : f->size - at);
    }
    return rc;
}

/** Append `len` bytes to the file, which has room for all of them. */
static void file_append(struct file *f, uint32_t len)
{
    int rc;

    user_fill(len);
    rc = file_write(f, f->size, len);
    check(rc == (int)len, "an append of %u bytes: %d", len, rc);
}

/** The flusher's turn on the volume. */
static void turn(void)
{
    int rc = OPS->writeback(&mnt, 1);

    check(rc >= 0, "the flusher's turn: %d", rc);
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

/** Appends of a random length each, a few or many, all of them small. */
static void life_grow(struct file *f)
{
    uint32_t i, len, most = roll(2) ? 300 : 6000;

    for (i = 5 + roll(40); i > 0 && f->size + most < FILE_MOST; i--) {
        len = 1 + roll(most);
        user_fill(len);
        absent[0] = roll(9) == 0;
        leaves_in = roll(9) == 0 ? 1 + (int)roll(3) : 0;
        check(file_write(f, f->size, len) == (int)len, "a small append of %u bytes", len);
        leaves_in = 0;
        memset(absent, 0, sizeof(absent));
    }
}

static void life_inside(void);

/** A random call of those that ext4 alone has: a turn of the flusher, with a
 * call of any kind inside, small appends, which get blocks ahead there, a hole,
 * or a close and an open. 0 or -errno. */
static int life_tree(struct file *f)
{
    uint32_t act = roll(7);

    if (act >= 4) {
        life_grow(f);
        return 0;
    }

    if (act < 2) {
        meanwhile = meanwhile || roll(4) == 0 ? 0 : life_inside;
        meanwhile_early = (int)roll(2);
        turn();
        meanwhile = 0;
        return 0;
    }
    if (act == 2) {
        return file_punch(f, roll(f->size + 1), 1 + roll(100000));
    }
    OPS->release(&mnt, f->open);
    return OPS->open(&mnt, f->n, 0, &f->open);
}

/** One random call. */
static void life_step(int step)
{
    struct file *f = &files[roll(FILES)];
    uint32_t act = roll(on_ext4 ? 23 : 16);
    int i, rc = 0;

    if (act >= 16) {
        rc = life_tree(f);
    } else if (act < 7) {
        life_write(f);
    } else if (act < 10) {
        rc = file_truncate(f, roll(2) ? roll(f->size + 1) : roll(FILE_MOST));
    } else if (act == 10) {
        rc = file_chmod(f, 0600 + roll(8));
    } else if (act < 14) {
        rc = act == 11   ? OPS->fdatasync(&mnt, f->open)
             : act == 12 ? OPS->fsync(&mnt, f->open)
                         : OPS->write_data(&mnt, f->open);
        check(act == 13 || file_equal(medium, f), "step %d: a synced file is not on the medium",
              step);
    } else if (act == 14) {
        rc = OPS->sync(&mnt);
        for (i = 0; i < FILES; i++) {
            check(file_equal(medium, &files[i]), "step %d: sync left file %d", step, i);
        }
    } else {
        check(file_reads(f), "step %d: a read is not what was written", step);
        check(file_seeks(f), "step %d: a hole is no hole", step);
    }
    check(rc == 0, "step %d, act %u: %d", step, act, rc);
}

/** A random call inside a turn of the flusher. */
static void life_inside(void)
{
    life_step(-1);
}

/** Random lives of the files, with a commit and its stop after every few
 * handles, and e2fsck over some of the stops. */
static void life_rows(void)
{
    static const struct {
        int block, mib;
        const char *name;
    } forms[] = {{4096, 44, "life, 4 KiB"}, {1024, 40, "life, 1 KiB"}};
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
 * outgrows its first room, or ends where it gets no more. The commit after the
 * cut lets the write have them before the blocks kept for nodes, which are one
 * run. On ext4, where a handle ends with the leaf of the tree that it fills,
 * the blocks lie so far apart that there are two in a group. */
static void wide_rows(void)
{
    static const int large[] = {2, 4, 5};
    uint32_t apart = (on_ext4 ? 125 : 15) * 1024, len = (on_ext4 ? 60 : 400) * 1024;
    uint8_t *made = volume_grouped(1024, 256, 10);
    int k, i, rc;

    for (k = 0; k < 2; k++) {
        volume_mount(made, "wide");
        rc = 1;
        for (i = 0; rc > 0; i++) {
            struct file *f = &files[large[i % 3]];

            user_fill(apart);
            rc = file_write(&files[0], files[0].size, 1024);
            rc = rc > 0 ? file_write(f, f->size, apart) : rc;
        }
        check(rc == -ENOSPC, "the volume did not fill: %d", rc);
        check(file_truncate(&files[0], 0) == 0, "the cut");
        commit_judged();
        commit_each = 1;
        more_says = k;
        widest = 0;
        user_fill(len);
        rc = file_write(&files[1], files[1].size, len);
        check(rc == (int)len, "the write: %d", rc);
        check(k ? widest <= EXT2_MAP_ROOM + 3 : widest > EXT2_MAP_ROOM + 3, "the widest handle: %u",
              widest);
        volume_unmount();
    }
    free(made);
}

/** A stop between the data of an append and the size that has it leaves the
 * appended bytes in the last block, behind the file's end. A growth over them,
 * by a cut to a larger size, a write farther on or `fallocate`, reads zeros
 * there. */
static void grow_over(const uint8_t *made)
{
    static const char *const how[] = {"a larger size over lost bytes", "a write behind lost bytes",
                                      "fallocate over lost bytes"};
    struct file *f = &files[1];
    uint8_t *left = memory(disk_bytes);
    uint32_t size;
    int k, rc;

    volume_mount(made, "an append without its size");
    size = f->size;
    file_append(f, 500);
    check(bcache_sync(&dev) == 0, "the data does not go out");
    memcpy(left, disk, disk_bytes);
    check(rd32(v_inode(left, f->ino) + 4) == size &&
              memcmp(v_data(left, f->ino, size / em->block_size) + size % em->block_size,
                     f->now + size, 100) == 0,
          "the bytes are not behind the end");
    volume_unmount();
    for (k = 0; k < (on_ext4 ? 3 : 2); k++) {
        volume_mount(left, how[k]);
        memset(f->now + size, 0, FILE_MOST - size);
        user_fill(10);
        rc = k == 0   ? file_truncate(f, size + 9000)
             : k == 1 ? file_write(f, size + 90, 10) - 10
                      : OPS->fallocate(&mnt, f->open, 0, size + 50, 9000);
        f->size = k == 2 ? size + 9050 : f->size;
        check(rc == 0 && file_reads(f), "the lost bytes are in the file: %d", rc);
        check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "the fsync");
        volume_unmount();
    }
    free(left);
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
        grow_over(made);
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

/** The write of sync_file_range(2) for the file: 0, with no flush, no commit
 * and nothing left of the file for a second one. */
static void range_written(struct file *f, const char *what)
{
    long flushed = flushes, wrote;
    uint32_t done = journal.done_tid;

    check(OPS->write_data(&mnt, f->open) == 0, "%s: the write", what);
    wrote = writes;
    check(OPS->write_data(&mnt, f->open) == 0 && writes == wrote,
          "%s: a second write of the same data wrote %ld times", what, writes - wrote);
    check(flushes == flushed && journal.done_tid == done, "%s: %ld flushes, commit %u after %u",
          what, flushes - flushed, journal.done_tid, done);
}

/** Have the fsync of another file commit, and find that the commit had none of
 * file `f` left to write and that the medium has the file whole. */
static void range_kept(struct file *f, const char *what)
{
    long wrote = writes;

    check(!file_equal(medium, f), "%s: on the medium with no flush", what);
    check(file_chmod(&files[1], 0600 + roll(64)) == 0, "a mode");
    check(OPS->fsync(&mnt, files[1].open) == 0 && writes == wrote, "%s: the commit wrote %ld times",
          what, writes - wrote);
    check(file_equal(medium, f), "%s: the commit has not the file as it was written", what);
    sound(medium, what);
}

extern int around_ino_err; /* of ext2_around_host.c, with the next */
extern uint64_t around_ino_err_of;

/** The disk has refused the bytes of `f` from `from` on, and takes writes
 * again: the file has its error and nothing else has one, no block of its own
 * that lacks its bytes is there as written, and the bytes go when they are
 * written once more. */
static void bytes_lost(struct file *f, uint32_t from, const char *what)
{
    uint32_t bs = em->block_size, at, len = f->size - from;

    check(around_ino_err == -EIO && around_ino_err_of == f->ino, "%s: error %d of file %u", what,
          around_ino_err, (unsigned)around_ino_err_of);
    around_ino_err = 0;
    check(em->mode == EXT2_MODE_RW && !ext2_failed(em) && journal.error == 0,
          "%s: the mount has failed", what);
    work_one_run();
    check(bcache_refused(&dev, 0) == 0 && !work_one_waits(), "%s: bytes are refused still", what);
    for (at = (from + bs - 1) / bs; at < (f->size + bs - 1) / bs; at++) {
        check(!v_data(medium, f->ino, at), "%s: block %u is there", what, at);
    }
    memset(f->now + from, 0, len);
    check(file_begun(medium, f) == f->size, "%s: the size", what);
    sound(medium, what);
    user_fill(len);
    check(file_write(f, from, len) == (int)len, "%s: the bytes again", what);
    check(OPS->fsync(&mnt, f->open) == 0 && around_ino_err == 0 && file_equal(medium, f),
          "%s: their fsync", what);
    sound(medium, what);
}

/** What sync_file_range(2) writes goes to the disk with no flush and no
 * commit, and is in the next commit whole, whosever that is. What the disk
 * refuses of it is the file's loss alone. */
static void range_rows(void)
{
    static const int blocks[] = {4096, 1024};
    struct file *f = &files[0];
    int k;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], 24);

        volume_mount(made, "range");
        file_append(f, 300000);
        range_written(f, "an append");
        range_kept(f, "an append");
        user_fill(50000);
        check(file_write(f, 4096, 50000) == 50000, "the overwrite");
        commit_judged();
        range_written(f, "an overwrite");
        check(file_equal(disk, f), "an overwrite is not on the disk");
        range_kept(f, "an overwrite");

        file_append(f, 50000);
        unwritten = 1;
        check(OPS->write_data(&mnt, f->open) == 0, "a write that the disk refuses");
        check(OPS->fsync(&mnt, f->open) == 0, "the fsync after a refused write");
        unwritten = 0;
        bytes_lost(f, f->size - 50000, "a refused range");
        volume_unmount();
        free(made);
    }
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
    int rc;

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
    volume_stopped();
    free(made);
}

/** Commit, which must not wait for the data of the file, and find `size` bytes
 * of it on the medium. */
static void commit_late(const struct file *f, uint32_t size, const char *what)
{
    uint32_t has;

    commit_judged();
    check(!commit_named(f), "%s: the commit waited for the file's data", what);
    has = file_begun(medium, f);
    check(has == size, "%s: %u bytes on the medium, not %u", what, has, size);
    sound(medium, what);
}

/** Commit, and find the file on the medium as it was written. */
static void commit_whole(const struct file *f, const char *what)
{
    commit_judged();
    check(file_equal(medium, f), "%s: the commit has not the file as it was written", what);
    sound(medium, what);
}

/** The blocks that are free by `statfs`. */
static uint32_t blocks_free(void)
{
    struct vfs_statfs st;

    memset(&st, 0, sizeof(st));
    check(OPS->statfs(&mnt, &st) == 0, "statfs");
    return (uint32_t)st.bfree;
}

/** Whoever reads the file finds its fresh blocks as they were written, by
 * another open too, and also once the cache has given them up. The other open's
 * hold is put back without its close, which would tell the blocks. */
static void late_read(const struct file *f)
{
    void *again = 0;
    uint64_t at = 0;
    int k;

    check(OPS->open(&mnt, f->n, 0, &again) == 0, "a second open");
    for (k = 0; k < 2; k++) {
        check(file_reads(f), "a read of fresh blocks%s", k ? " from the disk" : "");
        check(OPS->data_at(&mnt, f->open, 4096, f->size) == 4096, "fresh blocks are no data");
        check(OPS->seek_extent(&mnt, f->open, 0, 0, &at) == 0 && at == 0 &&
                  OPS->seek_extent(&mnt, f->open, 1, 0, &at) == 0 && at == f->size,
              "fresh blocks are a hole");
        check(OPS->read(&mnt, again, user, 4096, 8192) == 4096 &&
                  memcmp(user, f->now + 8192, 4096) == 0,
              "a second open reads something else");
        check(k || (bcache_sync(&dev) == 0 && bcache_invalidate(&dev) == 0),
              "the cache does not empty");
    }
    OPS->put(&mnt, f->n);
}

/** A file that is being written: its blocks are taken at the write, no commit
 * waits for its data, and the volume has it as far as the flusher's last turn;
 * the syncs answer with all of it on the medium. */
static void late_rows(void)
{
    static const int blocks[] = {4096, 1024};
    struct file *f = &files[0];
    int k;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], 24);
        uint32_t had;

        volume_mount(made, "late");
        had = blocks_free();
        file_append(f, 300000);
        check(had - blocks_free() >= 300000u / (uint32_t)blocks[k], "%u blocks free of %u",
              blocks_free(), had);
        commit_late(f, 0, "a file being written");
        late_read(f);
        check(file_chmod(f, 0640) == 0 && file_chmod(&files[1], 0640) == 0, "the modes");
        commit_late(f, 0, "a mode beside fresh blocks");
        check((rd16(v_inode(medium, f->ino)) & 07777) == 0640, "the mode is not there");
        turn();
        commit_late(f, 300000, "a turn");
        file_append(f, 30);
        commit_late(f, 300000, "a few bytes more in a block that is there");
        turn();
        commit_late(f, 300030, "their turn");

        file_append(f, 50000);
        commit_judged();
        turn();
        check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "fsync behind a turn");
        file_append(f, 50000);
        commit_judged();
        turn();
        check(OPS->fdatasync(&mnt, f->open) == 0 && file_equal(medium, f),
              "fdatasync behind a turn");
        file_append(f, 50000);
        check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "fsync");
        file_append(f, 50000);
        check(OPS->fdatasync(&mnt, f->open) == 0 && file_equal(medium, f), "fdatasync");
        file_append(f, 50000);
        check(OPS->sync(&mnt) == 0 && file_equal(medium, f), "sync");
        volume_unmount();
        free(made);
    }
}

/* The names file 0 may get, in the order of `told_name`. */
#define TOLD_NAMES 5

/** Give file 0 another name: a new one, that of file 1, a second one, or in an
 * exchange that of file 1, asked for from either side. 0 or -errno. */
static int told_name(int how)
{
    void *root = mnt.root;
    int rc;

    OPS->lock_node(&mnt, root);
    switch (how) {
    case 0:
        rc = OPS->rename(&mnt, root, "f0", root, "new");
        break;
    case 1:
        rc = OPS->rename(&mnt, root, "f0", root, "f1");
        break;
    case 2:
        rc = OPS->link(&mnt, root, "new", files[0].n);
        break;
    default:
        rc = OPS->rename_flags(&mnt, root, how == 3 ? "f0" : "f1", root, how == 3 ? "f1" : "f0",
                               VFS_RENAME_EXCHANGE);
    }
    OPS->unlock_node(&mnt, root);
    return rc;
}

/** Do to the file what has its data go before the next commit. 0 or -errno. */
static int told_by(int how, struct file *f)
{
    uint64_t block = 0;
    uint32_t size;
    int rc;

    switch (how) {
    case 0:
        OPS->release(&mnt, f->open);
        return OPS->open(&mnt, f->n, 0, &f->open);
    case 1:
    case 2:
    case 3:
        return told_name(how - 1);
    case 4:
        return file_truncate(f, 100000);
    case 5:
        return file_truncate(f, 900000);
    case 6:
        return file_punch(f, 40960, 81920);
    case 7:
        return OPS->fallocate(&mnt, f->open, 1, 400000, 100000);
    case 8:
        rc = OPS->bmap(&mnt, f->n, 3, &block, &size);
        return rc == 0 && block == 0 ? -EIO : rc;
    case 9:
    case 10:
        return told_name(how - 6);
    default:
        mnt.flags |= VFS_MS_SYNCHRONOUS;
        file_append(f, 10);
        mnt.flags &= ~VFS_MS_SYNCHRONOUS;
        return file_equal(medium, f) ? 0 : -EIO;
    }
}

/** The inode that the root directory has under `name`, or 0. */
static uint32_t told_ino(const char *name)
{
    void *n = 0;
    uint32_t ino;

    if (OPS->lookup(&mnt, mnt.root, name, &n) != 0) {
        return 0;
    }
    ino = ((struct ext2_node *)n)->ino;
    OPS->put(&mnt, n);
    return ino;
}

/** A file whose blocks cannot be told gets no other name, and the file that has
 * the name keeps it with all its bytes, also after a stop. Once they can be
 * told, the same call has the file in the next commit. */
static void told_refused(const uint8_t *made)
{
    struct file *f = &files[0];
    int k, rc;

    for (k = 0; k < TOLD_NAMES; k++) {
        volume_mount(made, "a name refused");
        file_append(&files[1], 50000);
        check(OPS->fsync(&mnt, files[1].open) == 0, "the old file");
        file_append(f, 200000);
        data_refused = 1;
        rc = told_name(k);
        data_refused = 0;
        check(rc == -EIO, "name %d of a file that is not told: %d", k, rc);
        check(told_ino("f0") == f->ino && told_ino("f1") == files[1].ino && !told_ino("new"),
              "name %d changed all the same", k);
        commit_late(f, 0, "the file without another name");
        check(file_equal(medium, &files[1]), "the old file is not there");
        rc = told_name(k);
        check(rc == 0, "name %d once the file can be told: %d", k, rc);
        commit_whole(f, "the same call again");
        volume_unmount();
    }
}

/** A file that was closed, named, cut or asked for its blocks keeps its data in
 * the next commit. */
static void told_rows(void)
{
    static const char *const how[] = {"a close",     "a rename",    "a rename over another",
                                      "a link",      "a cut",       "a growth",
                                      "a hole",      "fallocate",   "bmap",
                                      "an exchange", "an exchange", "a strict write"};
    uint8_t *made = volume_make(4096, 24);
    int k, rc;

    told_refused(made);
    for (k = 0; k < 12; k++) {
        volume_mount(made, how[k]);
        file_append(&files[0], 200000);
        commit_late(&files[0], 0, "before");
        rc = told_by(k, &files[0]);
        check(rc == 0, "the call: %d", rc);
        commit_whole(&files[0], "after");
        volume_unmount();
    }
    free(made);
}

/* What a row does inside a turn, and what the call gave. */
static int inside_rc;

/** Cut the file and give it other bytes, in other blocks at the same places. */
static void inside_again(void)
{
    inside_rc = file_truncate(&files[0], 0);
    file_append(&files[0], 250000);
}

/** Cut the file in the middle of a block. */
static void inside_cut(void)
{
    inside_rc = file_truncate(&files[0], 123456);
}

/** Make a hole in the file. */
static void inside_hole(void)
{
    inside_rc = file_punch(&files[0], 50000, 100000);
}

/** Make a hole in the file and fill it again. */
static void inside_refill(void)
{
    inside_hole();
    user_fill(100000);
    inside_rc |= file_write(&files[0], 50000, 100000) != 100000;
}

/** Append to the last extent of the file. */
static void inside_more(void)
{
    inside_rc = 0;
    file_append(&files[0], 70000);
}

/** Commit, with the data on the disk and its blocks unwritten. */
static void inside_commit(void)
{
    inside_rc = file_chmod(&files[0], 0604);
    commit_late(&files[0], 0, "inside");
}

/** Sync the file, which must not wait for the turn's end to be whole. */
static void inside_sync(void)
{
    inside_rc = OPS->fsync(&mnt, files[0].open);
    check(file_equal(medium, &files[0]), "an fsync inside a turn");
}

/** Close the file and open it again. */
static void inside_close(void)
{
    OPS->release(&mnt, files[0].open);
    inside_rc = OPS->open(&mnt, files[0].n, 0, &files[0].open);
}

/** Write bytes of the file again. */
static void inside_over(void)
{
    user_fill(20000);
    inside_rc = file_write(&files[0], 5000, 20000) - 20000;
}

/** The MiB of a volume of blocks of `block` bytes with so many free that a file
 * gets some ahead. */
static int ahead_mib(int block)
{
    return block == 4096 ? 44 : 24;
}

/** Append a block at a time to the file until it has three or more ahead. */
static void ahead_grow(struct file *f)
{
    int i;

    for (i = 0; i < 100 && (i < 12 || f->n->fresh->ahead.count < 3); i++) {
        file_append(f, em->block_size);
    }
    check(f->n->fresh && f->n->fresh->ahead.count >= 3, "the file has no blocks ahead");
}

/** A file that changes inside a turn, whose blocks are looked at before their
 * data goes out and marked behind it: a stop after the turn's commit finds no
 * other bytes, and the next sync has all of them. With `ahead` the file has
 * blocks ahead at the turn. */
static void turn_deeds(int ahead)
{
    static const struct {
        const char *name;
        void (*work)(void);
        int older; /* the volume may have what the work wrote over, or its hole */
    } deeds[] = {{"cut and written again", inside_again, 0},
                 {"cut", inside_cut, 0},
                 {"a hole", inside_hole, 0},
                 {"a hole filled again", inside_refill, 1},
                 {"longer", inside_more, 0},
                 {"a commit", inside_commit, 0},
                 {"an fsync", inside_sync, 0},
                 {"a close", inside_close, 0},
                 {"written over", inside_over, 1}};
    static const int blocks[] = {4096, 1024};
    int k, i;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], ahead ? ahead_mib(blocks[k]) : 24);

        for (i = 0; i < 18; i++) {
            volume_mount(made, deeds[i / 2].name);
            file_append(&files[0], 300000);
            if (ahead) {
                ahead_grow(&files[0]);
            }
            commit_judged();
            meanwhile = deeds[i / 2].work;
            meanwhile_early = i % 2;
            inside_rc = -1;
            turn();
            check(!meanwhile && inside_rc == 0, "the work inside the turn: %d", inside_rc);
            commit_judged();
            sound(medium, "a stop after the turn");
            if (!deeds[i / 2].older) {
                (void)file_begun(medium, &files[0]);
            }
            check(OPS->fsync(&mnt, files[0].open) == 0 && file_equal(medium, &files[0]),
                  "the fsync behind it");
            volume_unmount();
        }
        free(made);
    }
}

/** The same without blocks ahead. */
static void turn_rows(void)
{
    turn_deeds(0);
}

/* The blocks taken from those that a volume keeps for the nodes of trees. */
static ext2_blk_t room_taken[1024];
static uint32_t room_count;

/** Take every block kept for nodes, or with `back` give them back, in a handle
 * for each. */
static void room_nodes(int back)
{
    struct ext2_tx tx;
    int rc = 0;

    while (rc == 0 && (back ? room_count > 0 : room_count < 1024)) {
        rc = ext2_tx_begin(em, &tx, 4, 0);
        if (rc == 0 && back) {
            rc = ext2_block_free(em, 0, room_taken[--room_count], 1, 0);
        } else if (rc == 0) {
            rc = ext2_alloc_node(em, ext2_alloc_hint(em), &room_taken[room_count]);
            room_count += rc == 0;
        }
        ext2_tx_end(&tx);
    }
    check(rc == (back ? 0 : -ENOSPC), "the blocks for nodes: %d with %u taken", rc, room_count);
}

/** Append one block after another to file 5 until the volume has none, not one
 * for a node either. `room_nodes` gives those back, before the next commit. */
static void room_fill(void)
{
    uint32_t bs = em->block_size;
    int rc;

    do {
        user_fill(bs);
        rc = file_write(&files[5], files[5].size, bs);
    } while (rc > 0);
    check(rc == -ENOSPC, "the volume did not fill: %d", rc);
    room_nodes(0);
}

/** The blocks from block 6 of file 0 on that are one run, all with data. */
static uint32_t room_run(void)
{
    struct ext2_run run;

    return ext2_map_find(em, files[0].n, 6, 100, &run) == 0 && run.state == 0 ? run.count : 0;
}

/** Make the last extent of file 0 longer and take every other free block. */
static void room_inside(void)
{
    inside_rc = 0;
    file_append(&files[0], 4 * em->block_size);
    check(room_run() == 8, "the last extent has %u blocks, not 8", room_run());
    room_fill();
}

/** Mount the volume `made` with file 0 of three extents, one fewer than its
 * inode has room for, and one stretch of free blocks, 19 more than are kept for
 * nodes: the end of file 2, cut on a volume without any other. */
static void room_mount(const uint8_t *made, const char *name)
{
    struct file *f = &files[0];
    uint32_t bs, i;
    int rc;

    volume_mount(made, name);
    bs = em->block_size;
    for (i = 0; i < 3; i++) {
        user_fill(bs);
        check(file_write(f, 2 * i * bs, bs) == (int)bs, "an extent by itself");
    }
    check(OPS->fsync(&mnt, f->open) == 0, "the first three");
    full_fill();
    room_fill();
    rc = file_truncate(&files[2], (files[2].size / bs - 19 - ext2_node_spare(em)) * bs);
    check(rc == 0, "the room: %d", rc);
    commit_judged();
}

/** Blocks beside those that `fallocate` left, which are unwritten too: what a
 * write took is told without a block for a split. */
static void room_beside(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t bs;
    int rc;

    room_mount(made, "beside fallocate's blocks");
    bs = em->block_size;
    rc = OPS->fallocate(&mnt, f->open, 1, 6 * bs, 4 * bs);
    user_fill(4 * bs);
    check(rc == 0 && file_write(f, 10 * bs, 4 * bs) == 4 * (int)bs, "the write: %d", rc);
    room_fill();
    ext2_node_lock(f->n);
    rc = ext2_fresh_end(em, f->n);
    ext2_node_unlock(f->n);
    room_nodes(1);
    check(rc == 0, "the marks on a full volume: %d", rc);
    check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "the fsync");
    volume_unmount();
}

/** A turn that could mark a part of an extent alone, on a volume without a
 * block for the node that the split needs: the data of the whole extent goes to
 * the commit instead, and all of it is marked. */
static void room_split(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t bs;

    room_mount(made, "a split without a block");
    bs = em->block_size;
    user_fill(4 * bs);
    check(file_write(f, 6 * bs, 4 * bs) == 4 * (int)bs, "the last extent");
    check(room_run() == 4, "the last extent has %u blocks, not 4", room_run());
    meanwhile = room_inside;
    meanwhile_early = 0;
    inside_rc = -1;
    turn();
    check(inside_rc == 0, "nothing was done inside the turn");
    room_nodes(1);
    commit_judged();
    check(commit_named(f), "the turn had a block for the split");
    check(file_equal(medium, f), "the turn left the file behind");
    sound(medium, "a turn on a full volume");
    volume_unmount();
}

/** Append to the writer of the turn, as far as there is room. */
static void room_writer(void)
{
    static uint32_t next;
    static const int writers[] = {0, 1, 3, 5};
    struct file *f = &files[writers[next++ % 4]];
    uint32_t bs = em->block_size, len = (1 + roll(3)) * bs, at = f->size;

    at = roll(5) == 0 ? (at / bs + 2) * bs : at;
    if (at + len < FILE_MOST) {
        user_fill(len);
        inside_rc = file_write(f, at, len);
        check(inside_rc > 0 || inside_rc == -ENOSPC, "a write to a volume that fills: %d",
              inside_rc);
    }
}

/** Several writers fill a volume to its last block, in extents that split and
 * trees that grow meanwhile. What a write took is there after a sync, which
 * never finds the volume too small. */
static void room_writers(const uint8_t *made)
{
    int step, none = 0, i, rc;

    volume_mount(made, "writers on a full volume");
    for (step = 0; none < 12 && step < 12000; step++) {
        inside_rc = 0;
        room_writer();
        none = inside_rc > 0 ? 0 : none + (inside_rc == -ENOSPC);
        if (step % 16 == 15) {
            meanwhile = room_writer;
            meanwhile_early = step % 32 == 31;
            turn();
        }
        if (step % 200 == 199) {
            commit_judged();
        }
    }
    check(none == 12, "the volume did not fill in %d writes", step);
    sound(medium, "a stop on a full volume");
    for (i = 0; i < FILES; i++) {
        rc = i % 2 ? OPS->fsync(&mnt, files[i].open) : 0;
        check(rc == 0 && (i % 2 == 0 || file_equal(medium, &files[i])), "file %d, fsync: %d", i,
              rc);
    }
    volume_unmount();
}

/** Writes into blocks that `fallocate` reserved, whose extent each would cut in
 * two or three, on a volume without a block for a node of the tree: all go in,
 * and no stop leaves another's bytes where the volume was told of more blocks
 * than were written. An extent that reaches past the file's end takes none. */
static void room_reserved(const uint8_t *made)
{
    struct file *f = &files[0], *past = &files[1];
    uint32_t bs, i;
    int rc = 0;

    volume_mount(made, "writes into reserved blocks");
    bs = em->block_size;
    check(file_truncate(f, 0) == 0 && file_truncate(past, 0) == 0, "the files are not empty");
    check(OPS->fallocate(&mnt, f->open, 0, 0, 600 * bs) == 0, "the blocks reserved");
    f->size = 600 * bs;
    for (i = 0; i < 4 && rc == 0; i++) {
        rc = OPS->fallocate(&mnt, past->open, 1, 20ul * i * bs, 10 * bs);
    }
    check(rc == 0, "the blocks past an end: %d", rc);
    full_fill();
    room_fill();
    commit_each = 1;
    for (i = 0; i < 90; i++) {
        user_fill(2 * bs);
        rc = file_write(f, roll(599) * bs + (i % 3 ? 0 : 1 + roll(bs)), i % 5 ? 100 : bs);
        check(rc == (i % 5 ? 100 : (int)bs), "write %u: %d", i, rc);
    }
    check(file_reads(f), "the file reads otherwise");
    rc = file_write(past, 5 * bs, bs);
    check(rc == -ENOSPC && past->size == 0, "a write into an extent past the end: %d", rc);
    commit_each = 0;
    room_nodes(1);
    volume_unmount();
}

/** Fresh and reserved blocks on a volume without a free one. */
static void room_rows(void)
{
    static const int blocks[] = {4096, 1024};
    int k;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], 10);

        room_beside(made);
        room_split(made);
        room_reserved(made);
        room_writers(made);
        free(made);
    }
}

static void rest_extents(struct file *f);

/** Mount the volume `made` with file 0 being written, in more extents than its
 * inode has room for and nothing of it in the cache, and do `work` while the
 * disk reads nothing: the file's blocks are not told and the journal goes on,
 * so the file must have the error for syncfs(2) and its own syncs to report. */
static void lost_tree(const uint8_t *made, const char *name, int (*work)(void))
{
    struct file *f = &files[0];
    int rc;

    volume_mount(made, name);
    rest_extents(f);
    check(bcache_sync(&dev) == 0 && bcache_invalidate(&dev) == 0, "the cache does not empty");
    around_ino_err = 0;
    around_ino_err_of = 0;
    unread = 1;
    rc = work();
    unread = 0;
    check(journal.error == 0, "the journal stopped");
    check(rc != 0 || (around_ino_err == -EIO && around_ino_err_of == f->ino),
          "%d for a file left out, with error %d of file %u", rc, around_ino_err,
          (unsigned)around_ino_err_of);
    around_ino_err = 0;
}

/** The sync of the volume. */
static int lost_sync(void)
{
    return OPS->sync(&mnt);
}

/** The last close of file 0, and its last put. */
static int lost_close(void)
{
    file_close(&files[0]);
    return 0;
}

/** A sync that cannot read the tree of a file, after which the next one has all
 * of it, and a last put that cannot, which leaves the file as the volume has
 * it. */
static void lost_trees(const uint8_t *made)
{
    struct file *f = &files[0];
    void *node = 0;

    lost_tree(made, "a sync without the tree", lost_sync);
    check(f->n->fresh != 0, "the file is told");
    check(OPS->sync(&mnt) == 0 && around_ino_err == 0 && file_equal(medium, f), "the next sync");
    volume_unmount();

    lost_tree(made, "a last put without the tree", lost_close);
    check(OPS->lookup(&mnt, mnt.root, "f0", &node) == 0 && OPS->open(&mnt, node, 0, &f->open) == 0,
          "the file opens again");
    f->n = node;
    check(f->n->size == 0 && !f->n->fresh, "the file has %d bytes", (int)f->n->size);
    f->size = 0;
    volume_unmount();
}

/** Stop the journal, as a commit that fails does. */
static void lost_journal(void)
{
    inside_rc = 0;
    journal.error = -EIO;
}

/** What a failure leaves: data the disk refuses, in the flusher's turn, in an
 * fsync or before a sync of the volume, which is the file's loss; a journal
 * that stops between the data and the marks; and no memory for the note. */
static void lost_rows(void)
{
    uint8_t *made = volume_make(4096, 24);
    struct file *f = &files[0];
    int rc, k;

    for (k = 0; k < 3; k++) {
        volume_mount(made, k ? "a refused fsync" : "a refused turn");
        file_append(f, 200000);
        commit_late(f, 0, "before");
        unwritten = 1;
        if (k != 1) {
            turn();
            commit_judged();
            sound(medium, "a turn whose writes failed");
        }
        rc = k == 2 ? OPS->sync(&mnt) : OPS->fsync(&mnt, f->open);
        check(rc == 0, "a sync of data that the disk refused: %d", rc);
        check(file_reads(f), "the data is no longer in memory");
        unwritten = 0;
        bytes_lost(f, 0, k ? "a refused fsync" : "a refused turn");
        volume_unmount();
    }

    lost_trees(made);

    volume_mount(made, "no memory");
    kheap_host_fail_in = 1;
    file_append(f, 200000);
    check(kheap_host_fail_in == 0 && !f->n->fresh, "no allocation failed");
    commit_judged();
    check(commit_named(f) && file_equal(medium, f), "a write without a note");
    volume_unmount();

    volume_mount(made, "a journal that stops");
    file_append(f, 200000);
    commit_late(f, 0, "before");
    meanwhile = lost_journal;
    meanwhile_early = 0;
    turn();
    check(journal.error == -EIO, "the journal did not stop");
    commit_judged();
    check(file_begun(medium, f) == 0, "the stopped journal gave the file its size");
    sound(medium, "after the journal's stop");
    check(OPS->fsync(&mnt, f->open) < 0, "an fsync after the stop");
    volume_stopped();
    free(made);
}

/** Go on with the volume a stop left, in which blocks without data stand behind
 * the end of file 0: write there as many bytes as `len`, or cut the file at the
 * size it has for 0. */
static void rest_behind(const uint8_t *left, uint32_t len)
{
    struct file *f = &files[0];

    volume_mount(left, "behind the end");
    check(f->size == 0 && rd32(v_inode(disk, f->ino) + 28) >= 200000 / 512,
          "nothing stands behind the end");
    if (len != 0) {
        file_append(f, len);
        check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "%u bytes there", len);
    } else {
        check(file_truncate(f, 0) == 0, "the cut");
        commit_judged();
        check(rd32(v_inode(medium, f->ino) + 28) == 0, "the cut left blocks behind the end");
    }
    sound(medium, "behind the end");
    volume_unmount();
}

/* The first block of the note's first run, which is marked while the note is
 * still full, and whether the row writes the block behind that run too. */
#define NOTE_AT 2
static int note_behind;

/** Write block `index` of file 0. */
static void note_write(uint32_t index)
{
    uint32_t bs = em->block_size;

    user_fill(bs);
    check(file_write(&files[0], index * bs, bs) == (int)bs, "the write of block %u", index);
}

/** Have a run of the note begin before the part whose data went out, and go on
 * behind it with `note_behind`, and have the note full. */
static void note_inside(void)
{
    inside_rc = 0;
    note_write(NOTE_AT - 1);
    if (note_behind) {
        note_write(NOTE_AT + 2);
    }
    note_write(300);
    check(files[0].n->fresh && files[0].n->fresh->count == EXT2_FRESH_RUNS, "the note is not full");
}

/** Whether the medium has blocks [`index`, `end`) of file 0 as they were
 * written, inside its size. */
static int note_there(uint32_t index, uint32_t end)
{
    const struct file *f = &files[0];
    uint32_t bs = em->block_size;

    for (; index < end; index++) {
        const uint8_t *p = v_data(medium, f->ino, index);

        if (!p || (index + 1) * bs > rd32(v_inode(medium, f->ino) + 4) ||
            memcmp(p, f->now + index * bs, bs) != 0) {
            return 0;
        }
    }
    return 1;
}

/** A turn that finds its note full, and in it a run that begins before the part
 * it wrote: a block of that part never stands unwritten inside the size. The
 * end of a run is marked alone. One with more behind it, or with its end in two
 * extents, as blocks written backwards are, has no room in the note for its
 * parts, and the whole file is told. */
static void note_rows(const uint8_t *made)
{
    static const char *const names[] = {"the end of a run", "the middle of a run",
                                        "the end of a run in two extents"};
    struct file *f = &files[0];
    int k;
    uint32_t i;

    for (k = 0; k < 3; k++) {
        volume_mount(made, names[k]);
        for (i = 0; i < EXT2_FRESH_RUNS - 1; i++) {
            note_write(6 * i + NOTE_AT + (k == 2));
            note_write(6 * i + NOTE_AT + (k != 2));
        }
        commit_late(f, 0, "31 runs");
        note_behind = k == 1;
        meanwhile = note_inside;
        meanwhile_early = 0;
        inside_rc = -1;
        turn();
        check(!meanwhile && inside_rc == 0, "nothing was done inside the turn");
        commit_judged();
        sound(medium, names[k]);
        check(note_there(NOTE_AT, NOTE_AT + 2), "a block is unwritten inside the size");
        check(commit_named(f) == (k != 0), "the data was %snamed to the commit", k ? "not " : "");
        check(k == 0 || file_equal(medium, f), "the file is not told");
        check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "the fsync behind it");
        volume_unmount();
    }
}

/** Give the empty file 20 extents of fresh blocks, with holes between them. */
static void rest_extents(struct file *f)
{
    uint32_t i, bs = em->block_size;

    for (i = 0; i < 20; i++) {
        user_fill(2 * bs);
        check(file_write(f, 3 * i * bs, 2 * bs) == 2 * (int)bs, "an extent of fresh blocks");
    }
    commit_late(f, 0, "fresh extents");
}

/** Blocks behind the end after a stop, more runs than a note has room for, a
 * file whose extents are marked in a handle each, with a stop after every one,
 * and a file that loses its name while it is written. */
static void rest_rows(void)
{
    uint8_t *made = volume_make(4096, 24), *left = memory(disk_bytes);
    struct file *f = &files[0];
    void *node = 0;
    long had;
    int i, rc;

    volume_mount(made, "a stop");
    file_append(f, 200000);
    commit_late(f, 0, "a stop");
    memcpy(left, medium, disk_bytes);
    volume_unmount();
    rest_behind(left, 0);
    rest_behind(left, 100000);
    rest_behind(left, 400000);
    free(left);

    volume_mount(made, "many runs");
    for (i = 0; i < 80; i++) {
        user_fill(4096);
        check(file_write(f, (uint32_t)i * 3 * 4096, 4096) == 4096, "a write between holes");
        check(!f->n->fresh || f->n->fresh->count <= EXT2_FRESH_RUNS, "the note is too long");
    }
    commit_judged();
    sound(medium, "many runs");
    check(file_begun(medium, f) > 32 * 3 * 4096, "the runs before the last note are not there");
    volume_unmount();
    note_rows(made);

    for (i = 0; i < 2; i++) {
        volume_mount(made, i ? "a turn in many handles" : "a close in many handles");
        rest_extents(f);
        more_says = 1;
        commit_each = 1;
        sound_each = 1;
        watched = 0;
        had = commits;
        if (i) {
            turn();
        } else {
            inside_close();
        }
        check(commits - had >= 20, "%ld commits for 20 extents", commits - had);
        watched = -1;
        commit_whole(f, "the last handle");
        volume_unmount();
    }

    volume_mount(made, "a mark in a leaf");
    rest_extents(f);
    check(OPS->fsync(&mnt, f->open) == 0, "the extents");
    user_fill(4096);
    check(file_write(f, 2 * 4096, 4096) == 4096, "a block between two of them");
    commit_judged();
    turn();
    check(OPS->fdatasync(&mnt, f->open) == 0 && file_equal(medium, f), "fdatasync behind it");
    volume_unmount();

    grow_over(made);

    volume_mount(made, "no name");
    f = &files[5];
    file_append(f, 200000);
    commit_judged();
    OPS->lock_node(&mnt, mnt.root);
    check(OPS->unlink(&mnt, mnt.root, "f5") == 0, "the removal");
    OPS->unlock_node(&mnt, mnt.root);
    turn();
    file_append(f, 10000);
    commit_judged();
    sound(medium, "a file without a name");
    check(file_reads(f), "its bytes");
    file_close(f);
    OPS->lock_node(&mnt, mnt.root);
    rc = OPS->create(&mnt, mnt.root, "f5", 0644, &node);
    OPS->unlock_node(&mnt, mnt.root);
    check(rc == 0 && OPS->open(&mnt, node, 0, &f->open) == 0, "another of the name: %d", rc);
    f->n = node;
    f->ino = f->n->ino;
    f->size = 0;
    file_append(f, 5000);
    volume_unmount();
    free(made);
}

/* ---- the blocks taken ahead ---- */

/** The blocks the volume `v` has for the file beside those with its data. */
static int ahead_behind(const uint8_t *v, const struct file *f)
{
    uint32_t bs = v_block(v), i;
    int left = (int)(rd32(v_inode(v, f->ino) + 28) / (bs / 512));

    for (i = 0; i < (f->size + bs - 1) / bs; i++) {
        left -= v_data(v, f->ino, i) != 0;
    }
    return left;
}

/** Sync the file and find all of it on the medium, with no block beside. */
static void ahead_none(struct file *f, const char *what)
{
    int rc = OPS->fsync(&mnt, f->open), left;

    check(rc == 0 && file_equal(medium, f), "%s: the fsync: %d", what, rc);
    left = ahead_behind(medium, f);
    check(left == 0, "%s: %d blocks beside the file's own", what, left);
}

/** A file that grows up to the blocks that `fallocate` left behind its end, and
 * into them, gets none ahead beside those. */
static void ahead_beside(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t bs, i;

    volume_mount(made, "blocks ahead beside fallocate's");
    commit_each = 1;
    bs = em->block_size;
    check(OPS->fallocate(&mnt, f->open, 1, 20 * bs, 4 * bs) == 0, "fallocate");
    for (i = 0; i < 30; i++) {
        file_append(f, bs);
    }
    check(file_reads(f), "the bytes read back");
    ahead_grow(f);
    ahead_none(f, "the end");
    volume_unmount();
}

/** A file that grows by small writes: most of them take no handle, no commit
 * waits for one, the turns tell them, and a turn that finds the file no longer
 * than the one before gives back what it has ahead, as a close does. */
static void ahead_steps(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t bs, had, i;
    long before;

    volume_mount(made, "blocks ahead");
    bs = em->block_size;
    had = blocks_free();
    before = handles;
    for (i = 0; i < 100; i++) {
        file_append(f, bs);
    }
    check(handles - before < 30, "%ld handles for 100 appends", handles - before);
    ahead_grow(f);
    commit_late(f, 0, "small appends");
    late_read(f);
    before = handles;
    file_append(f, bs / 2);
    file_append(f, bs / 4);
    file_append(f, bs);
    check(handles == before, "%ld handles for appends that have their blocks", handles - before);
    check(had - blocks_free() > (f->size + bs - 1) / bs, "the blocks ahead are free");
    turn();
    commit_late(f, f->size, "a turn");
    check(ahead_behind(medium, f) > 0 && f->n->fresh, "a turn took the blocks ahead");
    file_append(f, bs);
    turn();
    commit_late(f, f->size, "a turn after an append");
    check(f->n->fresh && f->n->fresh->ahead.count > 0, "a turn took them from a file that grows");
    turn();
    commit_late(f, f->size, "a turn after none");
    check(!f->n->fresh && ahead_behind(medium, f) == 0, "the blocks ahead stay with an idle file");
    check(had - blocks_free() == (f->size + bs - 1) / bs, "%u blocks are free of %u", blocks_free(),
          had);
    ahead_grow(f);
    inside_close();
    commit_whole(f, "a close");
    check(ahead_behind(medium, f) == 0, "a close leaves blocks ahead");
    check(had - blocks_free() == (f->size + bs - 1) / bs, "%u blocks are free of %u", blocks_free(),
          had);
    volume_unmount();
}

/** An fsync that cannot read the file's tree gives none of the blocks ahead
 * back and leaves them noted, so that the next one does. The file then has one
 * block beside those with its data, the tree's node. */
static void ahead_unread(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t had;
    int rc;

    volume_mount(made, "blocks ahead without the tree");
    rest_extents(f);
    ahead_grow(f);
    commit_judged();
    had = f->n->fresh->ahead.count;
    check(bcache_sync(&dev) == 0 && bcache_invalidate(&dev) == 0, "the cache does not empty");
    unread = 1;
    rc = OPS->fsync(&mnt, f->open);
    unread = 0;
    check(rc == -EIO && journal.error == 0, "an fsync without the tree: %d", rc);
    check(f->n->fresh && f->n->fresh->ahead.count == had, "the blocks ahead are forgotten");
    rc = OPS->fsync(&mnt, f->open);
    check(rc == 0 && file_equal(medium, f), "the next fsync: %d", rc);
    rc = ahead_behind(medium, f);
    check(rc == 1, "%d blocks beside the file's own", rc);
    volume_unmount();
}

/** Do write `k` to a file that has blocks ahead. */
static void ahead_write(struct file *f, int k)
{
    uint32_t bs = em->block_size, at = f->size, len = 2 * bs;
    int rc;

    switch (k) {
    case 0: /* behind a hole */
        at += 5 * bs;
        break;
    case 1: /* in the block behind the end, but not at the end */
        at += 7;
        break;
    case 2: /* over the end */
        at -= 2 * bs + 10;
        len = 5 * bs;
        break;
    case 3: /* inside the file */
        at = bs + 5;
        break;
    case 4: /* longer than what is ahead */
        len = 90 * bs + 3;
        break;
    case 5: /* a page leaves before its copy */
        leaves_in = 1;
        break;
    case 6: /* one leaves later */
        leaves_in = 2;
        break;
    case 7: /* one leaves in the write that takes the next blocks ahead */
    case 8:
        while (f->n->fresh->ahead.count > 0) {
            file_append(f, bs);
        }
        at = f->size;
        leaves_in = k - 6;
        commit_each = 1;
        break;
    default: /* the buffer ends */
        len = 2 * 4096;
        bad_page = 1;
        absent[1] = 1;
    }
    user_fill(len);
    rc = file_write(f, at, len);
    check(rc == (bad_page < 0 ? (int)len : 4096), "a write of %u bytes at %u: %d", len, at, rc);
    leaves_in = 0;
    bad_page = -1;
    absent[1] = 0;
    commit_each = 0;
}

/** Each kind of write to a file with blocks ahead, and small appends behind it,
 * with a stop after each, before the volume is told and after. */
static void ahead_writes(const uint8_t *made)
{
    static const char *const how[] = {"a write behind a hole", "a write 7 bytes off",
                                      "a write over the end",  "a write inside",
                                      "a long append",         "a page that leaves",
                                      "a later page",          "a page at the next blocks",
                                      "a later one there",     "a buffer that ends early"};
    struct file *f = &files[0];
    int k;

    for (k = 0; k < 20; k++) {
        volume_mount(made, how[k / 2]);
        if (k % 2) {
            file_append(f, 100);
        }
        ahead_grow(f);
        ahead_write(f, k / 2);
        check(file_reads(f), "the bytes read back");
        commit_late(f, 0, "a stop behind the write");
        ahead_grow(f);
        check(file_reads(f), "the bytes read back after more");
        turn();
        commit_late(f, f->size, "a stop behind a turn");
        ahead_none(f, "the end");
        volume_unmount();
    }
}

/** Every call that has the volume told of the file gives back the blocks ahead,
 * and what a stop leaves of them is no harm to the next mount. */
static void ahead_told(const uint8_t *made)
{
    struct file *f = &files[0];
    uint8_t *left = memory(disk_bytes);
    int k, rc;

    for (k = 0; k < 12; k++) {
        volume_mount(made, "a call with blocks ahead");
        file_append(f, 200000);
        ahead_grow(f);
        commit_late(f, 0, "before");
        memcpy(left, medium, disk_bytes);
        rc = told_by(k, f);
        check(rc == 0, "call %d: %d", k, rc);
        commit_whole(f, "after");
        check(k == 7 || ahead_behind(medium, f) == 0, "call %d left blocks behind the end", k);
        ahead_grow(f);
        check(k == 7 || OPS->fsync(&mnt, f->open) == 0, "an fsync after call %d", k);
        volume_unmount();
    }
    rest_behind(left, 0);
    rest_behind(left, 100000);
    rest_behind(left, 400000);
    free(left);
}

/** The blocks that a closed file gives back are the next one's at once, with no
 * gap between the two. A stop with the second's bytes in them, before a commit
 * that has the give-back, leaves the first with nothing of these: not at its
 * end, nor when it grows over the blocks it has there. */
static void ahead_given(const uint8_t *made)
{
    struct file *f = &files[0], *next = &files[1];
    uint8_t *left = memory(disk_bytes);
    struct ext2_run run;
    ext2_blk_t place;
    uint32_t bs, size, i;

    volume_mount(made, "blocks given back");
    bs = em->block_size;
    check(file_truncate(next, 0) == 0, "the next file is not empty");
    ahead_grow(f);
    turn();
    commit_late(f, f->size, "a turn");
    place = f->n->fresh->ahead.phys;
    inside_close();
    check(!f->n->fresh, "a close leaves the note");
    for (i = 0; i < 3; i++) {
        file_append(next, bs);
        check(ext2_map_find(em, next->n, i, 1, &run) == 0 && run.phys == place + i,
              "block %u of the next file is not number %u given back", i, i);
    }
    check(bcache_sync(&dev) == 0, "the data does not go out");
    memcpy(left, disk, disk_bytes);
    check(memcmp(left + (uint64_t)place * bs, next->now, 3 * bs) == 0, "the data is not there");
    check(ahead_behind(left, f) >= 3, "the volume has the give-back before a commit");
    check(file_equal(left, f), "a stop before the commit");
    ahead_none(next, "the next file");
    commit_whole(f, "the end");
    size = f->size;
    volume_unmount();
    volume_mount(left, "a stop with another's bytes in blocks given back");
    check(f->size == size && file_truncate(f, size + 3 * bs) == 0 && file_reads(f),
          "the file grows over another's bytes");
    ahead_none(next, "the next file, which the stop left empty");
    check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "the fsync");
    sound(medium, "the end");
    volume_unmount();
    free(left);
}

/** The blocks of a cut, which have data, are nobody's before its commit: a stop
 * until then finds the file as it was, whatever another has written since. */
static void ahead_cut(const uint8_t *made)
{
    struct file *f = &files[0], *next = &files[1], was;
    int i;

    volume_mount(made, "another's bytes behind a cut");
    check(file_truncate(next, 0) == 0, "the next file is not empty");
    ahead_grow(f);
    inside_close();
    commit_whole(f, "a close");
    was = *f;
    was.now = memory(FILE_MOST);
    memcpy(was.now, f->now, f->size);
    check(file_truncate(f, 0) == 0, "the cut");
    for (i = 0; i < 20; i++) {
        file_append(next, em->block_size);
    }
    check(bcache_sync(&dev) == 0, "the data does not go out");
    check(file_equal(disk, &was), "a stop finds another's bytes in the file");
    free(was.now);
    ahead_none(next, "the next file");
    volume_unmount();
}

/** Each hole that a file with blocks ahead has filled takes a run of the note.
 * With the note full and the file's end told by a turn, an append into the
 * blocks ahead has no room there. */
static void ahead_note(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t bs, i;

    volume_mount(made, "blocks ahead with the note full");
    bs = em->block_size;
    user_fill(bs);
    check(file_write(f, 200 * bs, bs) == (int)bs, "the write behind the holes");
    ahead_grow(f);
    turn();
    check(f->n->fresh && f->n->fresh->ahead.count > 0, "a turn took the blocks ahead");
    for (i = 0; i < EXT2_FRESH_RUNS; i++) {
        user_fill(bs);
        check(file_write(f, 3 * i * bs, bs) == (int)bs, "the write in a hole");
    }
    check(f->n->fresh->count == EXT2_FRESH_RUNS, "the note has %u runs", f->n->fresh->count);
    for (i = 0; i < 4; i++) {
        file_append(f, bs);
        check(!f->n->fresh || f->n->fresh->count <= EXT2_FRESH_RUNS, "the note is too long");
    }
    check(file_reads(f), "the bytes read back");
    check(OPS->fsync(&mnt, f->open) == 0 && file_equal(medium, f), "the fsync");
    check(ahead_behind(medium, f) == 1, "more than the tree's node is beside the file's own");
    volume_unmount();
}

/** What the superblock keeps from an ordinary user counts for nothing: one who
 * may take 60 blocks more gets none ahead, and has all 60 for data. */
static void ahead_edge(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t bs, left;
    int rc = 0, i;

    volume_mount(made, "blocks ahead at the reserve");
    proc.cred = &plain_cred;
    bs = em->block_size;
    em->r_blocks = blocks_free() - ext2_node_spare(em) - 60;
    for (i = 0; i < 20; i++) {
        file_append(f, bs);
    }
    left = f->n->fresh->ahead.count;
    for (i = 0; rc >= 0 && i < 100; i++) {
        user_fill(bs);
        rc = file_write(&files[1], files[1].size, bs);
    }
    check(rc == -ENOSPC && left == 0 && i > 40, "%d blocks of 40, with %u ahead: %d", i - 1, left,
          rc);
    proc.cred = &root_cred;
    volume_unmount();
}

/** Take the lock of the file as another process, or with `give` give it back.
 */
static void other_locks(struct file *f, int give)
{
    static process_t other = {.pid = 2, .tg = &group, .cred = &root_cred, .fs = &proc_fs};

    cpu_table[0].current = &other;
    if (give) {
        sleep_lock_give(&f->n->lock);
    } else {
        sleep_lock_take(&f->n->lock);
    }
    cpu_table[0].current = &proc;
}

/** Who finds no block gets those that other files have ahead: a write, and a
 * change of names. One that another process works on is passed over, with no
 * wait for it. */
static void ahead_call(const uint8_t *made)
{
    struct file *f = &files[0], *next = &files[1];
    uint32_t bs, had;
    int k, rc;

    for (k = 0; k < 3; k++) {
        volume_mount(made, k == 0   ? "blocks called back for a write"
                           : k == 1 ? "blocks called back for a directory"
                                    : "blocks ahead of a file at work");
        bs = em->block_size;
        ahead_grow(f);
        ahead_grow(&files[2]);
        had = f->n->fresh->ahead.count;
        em->r_blocks = blocks_free() - ext2_node_spare(em);
        proc.cred = &plain_cred;
        user_fill(bs);
        if (k == 2) {
            other_locks(f, 0);
        }
        ext2_node_lock(mnt.root);
        rc = k == 1 ? OPS->mkdir(&mnt, mnt.root, "called", 0755) : file_write(next, next->size, bs);
        ext2_node_unlock(mnt.root);
        check(rc == (k == 1 ? 0 : (int)bs), "no room beside %u blocks ahead: %d", had, rc);
        check(!files[2].n->fresh || files[2].n->fresh->ahead.count == 0, "some stay with a file");
        check((f->n->fresh->ahead.count == 0) == (k != 2), "%u of %u stay ahead",
              f->n->fresh->ahead.count, had);
        if (k == 2) {
            other_locks(f, 1);
        }
        proc.cred = &root_cred;
        file_append(f, bs);
        ahead_none(f, "the end");
        volume_unmount();
    }
}

/** A volume that fills up gives a file nothing ahead, and has no block left at
 * the write that finds none, not even one that another file had ahead. */
static void ahead_full(const uint8_t *made)
{
    uint32_t bs, keep;
    int i, rc = 0;

    volume_mount(made, "blocks ahead on a full volume");
    bs = em->block_size;
    keep = ext2_node_spare(em) + 300;
    ahead_grow(&files[0]);
    for (i = 0; rc == 0 && blocks_free() > keep + 100; i++) {
        uint64_t len = (uint64_t)(blocks_free() - keep) * bs;

        rc = OPS->fallocate(&mnt, files[3].open, 1, (uint64_t)files[3].size + 8 * bs, len);
    }
    check(rc == 0, "the volume does not fill: %d", rc);
    for (i = 0; rc >= 0 && i < 4000; i++) {
        user_fill(bs);
        rc = file_write(&files[1], files[1].size, bs);
        check(files[1].n->fresh->ahead.count == 0, "blocks ahead on a volume that is full");
    }
    check(rc == -ENOSPC, "the volume did not fill: %d", rc);
    check(files[0].n->fresh->ahead.count == 0 && blocks_free() == ext2_node_spare(em),
          "%u blocks are free of a full volume, with %u ahead", blocks_free(),
          files[0].n->fresh->ahead.count);
    check(OPS->fsync(&mnt, files[1].open) == 0 && file_equal(medium, &files[1]), "the fsync");
    volume_unmount();
}

/** Blocks taken ahead of a file's writes. */
static void ahead_rows(void)
{
    static const int blocks[] = {4096, 1024};
    int k;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], ahead_mib(blocks[k]));

        ahead_steps(made);
        ahead_note(made);
        ahead_edge(made);
        ahead_call(made);
        ahead_beside(made);
        ahead_unread(made);
        ahead_writes(made);
        ahead_told(made);
        ahead_given(made);
        ahead_cut(made);
        ahead_full(made);
        free(made);
    }
    turn_deeds(1);
}

/* ---- the leaves of a large tree ---- */

/* The extents that a leaf holds in blocks of 1 KiB, and the leaves from which
 * on their index has a block of its own, since the inode names four. The host's
 * e2fsck refuses a tree so high with a leaf farther behind the size than its
 * end (dev-log/95-ext4/upstream.md). */
#define LEAF_HOLDS 84
#define LEAF_HIGH  5

/* What a walk over the leaves of a file on a volume found. */
struct leaf_walk {
    uint32_t end;    /* the first block behind the file's size there */
    uint32_t leaves; /* seen so far */
    uint32_t held;   /* the extents in the last of them */
    uint32_t behind; /* those but the first that begin at `end` or farther */
};

/** Count the leaves below the index node at `node` of the volume `v`. */
static void leaf_count(const uint8_t *v, const uint8_t *node, struct leaf_walk *w)
{
    uint32_t k;

    for (k = 1; k <= rd16(node + 2); k++) {
        const uint8_t *below = v_named(v, node + k * 12 + 4);

        if (!below || rd16(below) != 0xF30A || rd16(below + 6) + 1 != rd16(node + 6)) {
            check(0, "entry %u of an index names no node", k);
        } else if (rd16(below + 6) != 0) {
            leaf_count(v, below, w);
        } else {
            w->behind += w->leaves > 0 && rd32(node + k * 12) >= w->end;
            w->leaves++;
            w->held = rd16(below + 2);
        }
    }
}

/** The leaves of file 0 on the medium, none of which but the first may begin
 * behind the size that the file has there. */
static struct leaf_walk leaves(const char *what)
{
    const uint8_t *slot = v_inode(medium, files[0].ino);
    uint32_t bs = em->block_size;
    struct leaf_walk w;

    memset(&w, 0, sizeof(w));
    w.end = (rd32(slot + 4) + bs - 1) / bs;
    if (rd16(slot + 46) != 0) {
        leaf_count(medium, slot + 40, &w);
    }
    check(w.behind == 0, "%s: %u of %u leaves begin behind block %u, the file's end", what,
          w.behind, w.leaves, w.end);
    return w;
}

/** Give the empty file 0 `count` blocks, each `step` behind the one before, so
 * an extent for each, and sync it. */
static void leaf_fill(uint32_t count, uint32_t step)
{
    uint32_t i;

    for (i = 0; i < count; i++) {
        note_write(step * i);
    }
    check(OPS->fsync(&mnt, files[0].open) == 0 && file_equal(medium, &files[0]), "the fsync");
}

/** A file of single blocks, with a stop after each: none leaves a leaf behind
 * the size, and e2fsck is asked wherever there is a new one and before the
 * next. Most of the commits wait for no data. */
static void leaf_grow(const uint8_t *made)
{
    uint32_t i, had = 0, late = 0;

    volume_mount(made, "a leaf for a growing file");
    for (i = 0; i < (LEAF_HIGH + 1) * LEAF_HOLDS + 40; i++) {
        struct leaf_walk w;

        note_write(2 * i);
        commit_judged();
        late += !commit_named(&files[0]);
        (void)file_begun(medium, &files[0]);
        w = leaves("a commit");
        if (w.leaves != had || i % LEAF_HOLDS == LEAF_HOLDS / 2) {
            sound(medium, "a stop at a new leaf");
        }
        had = w.leaves;
    }
    check(had == LEAF_HIGH + 2, "the file has %u leaves", had);
    check(late > i * 9 / 10, "%u of %u commits waited for no data", late, i);
    volume_unmount();
}

/** A write in a hole of a full leaf, beside no other block, whose split makes a
 * leaf in the middle of the tree, while the file's end is fresh: the volume is
 * told all of it first. */
static void leaf_hole(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t had;

    volume_mount(made, "a hole in a full leaf");
    leaf_fill(LEAF_HIGH * LEAF_HOLDS + 10, 4);
    had = leaves("the fsync").leaves;
    note_write(f->size / em->block_size + 1);
    commit_judged();
    check(!commit_named(f) && !file_equal(medium, f), "the end is told");
    note_write(4 * (LEAF_HOLDS + 10) + 2);
    commit_judged();
    check(commit_named(f) && file_equal(medium, f), "the new leaf came before the file's end");
    check(leaves("the split").leaves == had + 1, "the leaf did not split");
    sound(medium, "the split");
    volume_unmount();
}

/** The flusher's turn on a file with blocks ahead, whose extent it cuts in two:
 * in a leaf with room for one more entry it tells the whole file, with its data
 * named to the commit, and in one with room for two only what it wrote. */
static void leaf_turn(const uint8_t *made)
{
    struct file *f = &files[0];
    uint32_t k;

    for (k = 0; k < 2; k++) {
        struct leaf_walk w;

        volume_mount(made, k ? "a turn in a leaf with room" : "a turn in a leaf about full");
        leaf_fill(LEAF_HIGH * LEAF_HOLDS - 2 - k, 2);
        ahead_grow(f);
        commit_judged();
        w = leaves("before the turn");
        check(w.leaves == LEAF_HIGH && w.held == LEAF_HOLDS - 1 - k,
              "leaf %u has %u extents before the turn", w.leaves, w.held);
        check(!commit_named(f) && !file_equal(medium, f), "the end is told");
        turn();
        commit_judged();
        check(commit_named(f) == (k == 0), "the data was %snamed to the commit", k ? "" : "not ");
        check(file_equal(medium, f), "the turn left the file behind");
        check(leaves("the turn").leaves == LEAF_HIGH, "the turn made a leaf");
        sound(medium, "the turn");
        volume_unmount();
    }
}

/** `fallocate` of single blocks behind the end, and the same with zeros, with a
 * stop after each handle: the size goes up in the one that takes the block. */
static void leaf_reserve(const uint8_t *made)
{
    static const uint32_t modes[] = {0, 0x10}; /* none, and FALLOC_FL_ZERO_RANGE */
    struct file *f = &files[0];
    uint32_t k, i;

    for (k = 0; k < 2; k++) {
        uint32_t bs, had;

        volume_mount(made, k ? "zeros in a new leaf" : "fallocate in a new leaf");
        bs = em->block_size;
        leaf_fill(LEAF_HIGH * LEAF_HOLDS - 1, 2);
        had = leaves("the fsync").leaves;
        commit_each = 1;
        sound_each = 1;
        for (i = 0; i < 4; i++) {
            uint32_t at = f->size + bs;
            int rc = OPS->fallocate(&mnt, f->open, modes[k], at, bs);

            check(rc == 0, "block %u: %d", at / bs, rc);
            f->size = at + bs;
            (void)leaves("fallocate");
        }
        commit_each = 0;
        sound_each = 0;
        check(leaves("the last").leaves == had + 1, "fallocate made no leaf");
        volume_unmount();
    }
}

/** No stop leaves a leaf of a file's tree behind the size. */
static void leaf_rows(void)
{
    uint8_t *made = volume_make(1024, ahead_mib(1024));

    leaf_grow(made);
    leaf_hole(made);
    leaf_turn(made);
    leaf_reserve(made);
    free(made);
}

/** A swap file that has blocks of a cut file, which was written over just
 * before: what swap puts there past the cache stays, whatever the cache still
 * had to write of the file that is gone. */
static void swap_rows(void)
{
    static const int blocks[] = {4096, 1024};
    static uint8_t taken[640]; /* the blocks of the cut file that swap has */
    int k;

    for (k = 0; k < 2; k++) {
        struct file *f = &files[0], *next = &files[1];
        uint8_t *made = volume_make(blocks[k], 24);
        uint32_t bs, size, cut = 640 * 1024 / (uint32_t)blocks[k], old = 0, lost = 0, i;
        uint64_t len, first, blk;
        struct ext2_run run;
        int rc;

        volume_mount(made, blocks[k] == 4096 ? "a swap file" : "a swap file of small blocks");
        bs = em->block_size;
        check(file_truncate(next, 0) == 0 && file_truncate(f, 0) == 0, "the files are not empty");
        file_append(f, cut * bs);
        check(OPS->fsync(&mnt, f->open) == 0, "the fsync");
        check(ext2_map_find(em, f->n, 0, cut, &run) == 0 && run.count == cut, "a file in parts");
        first = run.phys;
        user_fill(cut * bs);
        check(file_write(f, 0, cut * bs) == (int)(cut * bs), "the write over it");
        check(file_truncate(f, 0) == 0, "the cut");
        commit_judged();
        for (i = 0; i < cut; i++) {
            old += bcache_state(&dev, (first + i) * bs / BCACHE_BLOCK_BYTES) == 2;
        }
        check(old == cut, "the cache has %u of the %u blocks to write", old, cut);
        len = (uint64_t)(blocks_free() - ext2_node_spare(em) - 8) * bs;
        rc = OPS->fallocate(&mnt, next->open, 1, 0, len);
        check(rc == 0 && OPS->fsync(&mnt, next->open) == 0, "fallocate: %d", rc);
        memset(taken, 0, sizeof(taken));
        for (i = 0, old = 0; i < len / bs; i++) {
            rc = OPS->bmap(&mnt, next->n, i, &blk, &size);
            check(rc == 0 && blk != 0 && size == bs, "the place of block %u: %d", i, rc);
            if (blk >= first && blk < first + cut) {
                memset(disk + blk * bs, 0x5A, bs);
                taken[blk - first] = 1;
                old++;
            }
        }
        check(old >= 16, "%u of the cut file's blocks are the swap file's", old);
        check(bcache_sync(&dev) == 0, "the data does not go out");
        for (i = 0; i < cut; i++) {
            lost += taken[i] && disk[(first + i) * bs] != 0x5A;
        }
        check(lost == 0, "%u of %u blocks of swap have the cut file's bytes", lost, old);
        volume_unmount();
        free(made);
    }
}

/** The file's data is in the `n` runs of blocks at `runs`, each a first block
 * and the one behind its last, and all else of it is holes: SEEK_DATA and
 * SEEK_HOLE say so from the ends of each run and from inside it, and answer
 * -ENXIO at the end and SEEK_DATA behind the last run. */
static void hole_runs(const struct file *f, const uint32_t (*runs)[2], int n, const char *what)
{
    uint32_t bs = em->block_size, before = 0;
    uint64_t at;
    int i;

    for (i = 0; i <= n; i++) {
        uint64_t first = i < n ? (uint64_t)runs[i][0] * bs : f->size;
        uint64_t last = i < n ? (uint64_t)runs[i][1] * bs : f->size;
        int none = i < n ? 0 : -ENXIO;

        last = last < f->size ? last : f->size;
        at = first;
        check(before == first ||
                  (OPS->seek_extent(&mnt, f->open, 0, before, &at) == none && at == first &&
                   OPS->seek_extent(&mnt, f->open, 0, first - 1, &at) == none && at == first),
              "%s: data %d is not found from the hole", what, i);
        check(before == first ||
                  (OPS->seek_extent(&mnt, f->open, 1, before + 1, &at) == 0 && at == before + 1),
              "%s: hole %d is not found inside it", what, i);
        if (i < n) {
            check(OPS->seek_extent(&mnt, f->open, 0, last - 1, &at) == 0 && at == last - 1,
                  "%s: data %d is not found inside it", what, i);
            check(OPS->seek_extent(&mnt, f->open, 1, first, &at) == 0 && at == last,
                  "%s: the hole behind data %d is at %lu", what, i, (unsigned long)at);
        }
        before = (uint32_t)last;
    }
    check(file_seeks(f), "%s: a hole is no hole", what);
}

/** Where a file has its holes, and when it was made: with blocks its map has no
 * place for, fresh ones, ones that `fallocate` set aside, which are holes until
 * they are written on ext4 and zeros in blocks on ext3, and ones taken out,
 * before a turn of the flusher, behind it and behind a sync. */
static void hole_rows(void)
{
    static const int blocks[] = {4096, 1024};
    static const uint32_t wrote[][2] = {{3, 4}, {40, 42}},
                          aside[][2] = {{3, 4}, {40, 42}, {55, 56}},
                          zeros[][2] = {{3, 4}, {40, 42}, {50, 58}},
                          cut[][2] = {{3, 4}, {41, 42}, {55, 56}}, end[][2] = {{3, 4}, {60, 61}};
    struct file *f = &files[0];
    int k, step;

    for (k = 0; k < 2; k++) {
        uint8_t *made = volume_make(blocks[k], 24);
        struct vfs_stat st;
        uint64_t at;
        uint32_t bs;

        volume_mount(made, "holes");
        bs = em->block_size;
        memset(&st, 0, sizeof(st));
        check(OPS->getattr(&mnt, f->n, &st) == 0 && st.btime_known &&
                  (uint32_t)st.btime_sec == rd32(v_inode(disk, f->ino) + 0x90),
              "the time the file was made");
        check(file_truncate(f, 0) == 0 && file_truncate(f, 60 * bs + 5) == 0, "the empty file");
        hole_runs(f, wrote, 0, "a file of holes");
        user_fill(2 * bs);
        check(file_write(f, 3 * bs + 7, 9) == 9 && file_write(f, 40 * bs, 2 * bs) == (int)(2 * bs),
              "the writes");
        for (step = 0; step < 3; step++) {
            hole_runs(f, wrote, 2, step == 0 ? "written" : step == 1 ? "a turn" : "synced");
            if (step == 0) {
                turn();
            } else {
                check(OPS->fsync(&mnt, f->open) == 0, "fsync");
            }
        }
        check(OPS->fallocate(&mnt, f->open, 0, 50 * bs, 8 * bs) == 0, "fallocate");
        hole_runs(f, on_ext4 ? wrote : zeros, on_ext4 ? 2 : 3, "set aside");
        user_fill(9);
        check(file_write(f, 55 * bs, 9) == 9, "a write into them");
        hole_runs(f, on_ext4 ? aside : zeros, 3, "set aside and written");
        if (on_ext4) {
            check(file_punch(f, 40 * bs, bs) == 0, "the punch");
            hole_runs(f, cut, 3, "taken out");
        }
        check(file_truncate(f, 20 * bs) == 0 && file_truncate(f, 70 * bs) == 0, "the cut");
        user_fill(9);
        check(file_write(f, 60 * bs, 9) == 9, "a write behind the cut");
        hole_runs(f, end, 2, "cut and grown");
        f->n->fenced = 1;
        check(OPS->seek_extent(&mnt, f->open, 0, 0, &at) == -EIO, "a file that is fenced");
        f->n->fenced = 0;
        volume_unmount();
        free(made);
    }
}

/** Run the groups, or with --NAME-only the one of that name. */
int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
        int forms; /* 1 for ext3, 2 for ext4 */
    } groups[] = {{"life", life_rows, 3},   {"beside", beside_rows, 1}, {"shared", shared_rows, 1},
                  {"uncut", uncut_rows, 1}, {"wide", wide_rows, 3},     {"fault", fault_rows, 3},
                  {"full", full_rows, 3},   {"sync", sync_rows, 1},     {"place", place_rows, 1},
                  {"grow", grow_rows, 1},   {"stop", stop_rows, 3},     {"late", late_rows, 2},
                  {"told", told_rows, 2},   {"turn", turn_rows, 2},     {"room", room_rows, 2},
                  {"lost", lost_rows, 2},   {"rest", rest_rows, 2},     {"ahead", ahead_rows, 2},
                  {"leaf", leaf_rows, 2},   {"swap", swap_rows, 2},     {"holes", hole_rows, 3},
                  {"range", range_rows, 3}};
    unsigned i, ran = 0;
    char only[32];

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    blockmax_flush_hook = disk_flush;
    bcache_set_limit(1024);
    tree_make();
    for (i = 0; i < 2 * sizeof(groups) / sizeof(groups[0]); i++) {
        int form = 1 + (int)(i % 2), forms = groups[i / 2].forms;

        snprintf(only, sizeof(only), "--%s%s-only", groups[i / 2].name,
                 form == 2 && forms == 3 ? "4" : "");
        if ((forms & form) && (argc < 2 || strcmp(argv[1], only) == 0)) {
            on_ext4 = form == 2;
            groups[i / 2].run();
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
