/*
 * ext2_journal_hosttest.c: the mount, the remount and the unmount of a volume
 * with a journal (rach2/sys/fs/ext2_journal.c, ext2_super.c), and the blocks
 * its allocator holds back until a commit (ext2_alloc.c), under the whole ext2
 * driver with the real journal, on volumes that the host's mke2fs makes.
 *
 * host-tools: mke2fs e2fsck debugfs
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
 * host-deps: rach2/sys/fs/ext2_sync.c rach2/sys/fs/ext2_xattr_ops.c
 * host-deps: rach2/sys/fs/ext2_orphan.c rach2/sys/fs/ext2_journal.c
 * host-deps: rach2/sys/fs/ext2_refused.c
 * host-deps: rach2/sys/fs/ext2_tx.c rach2/sys/fs/crc32c.c
 * host-deps: rach2/sys/fs/jbd2_tx.c rach2/sys/fs/jbd2_revoke.c
 * host-deps: rach2/sys/fs/jbd2_commit.c rach2/sys/fs/jbd2_checkpoint.c
 * host-deps: rach2/sys/fs/jbd2_recover.c
 * host-deps: rach2/sys/fs/ext4_extents.c rach2/sys/fs/ext4_htree.c
 * host-deps: rach2/sys/fs/ext4_hash.c rach2/sys/fs/ext4_csum.c
 * host-deps: rach2/sys/fs/ext2.c rach2/sys/fs/bcache.c rach2/sys/fs/fatcommon.c
 * host-deps: rach2/sys/block/chain.c rach2/sys/fs/sleeplock.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/ext2_around_host.c
 * host-deps: tests/host/compat/disks_one.c tests/host/compat/kheap_host.c
 * host-deps: tests/host/compat/work_one.c
 * host-deps: tests/host/compat/ids_root.c tests/host/compat/walkseq_host.c
 * host-deps: tests/host/compat/buffer_kernel.c
 * host-deps: tests/host/compat/blockmax_host.c
 * host-deps: tests/host/compat/pressure_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/frames_host.c tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/kirq_on.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/fsize_none.c tests/host/compat/spin_none.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/dcache_none.c tests/host/compat/psi_none.c
 * host-deps: tests/host/compat/filemap_none.c tests/host/compat/sparse_host.c
 * host-deps: tests/host/compat/filecache_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 *
 * One thread does everything: no thread of the journal runs, so whoever waits
 * for a commit makes it (`jbd2_turn_here`).
 *
 * The disk has a cache of its own, which a flush puts on its medium, and keeps
 * a record of every write and flush of a row. Afterwards each of them is judged
 * as the moment the power went, once with what the disk had not flushed lost
 * and once with a part of it there:
 *
 * - A volume that does not say `needs_recovery` is whole as it is: `e2fsck`
 *   finds no journal to replay and no fault but the orphans that a mount to
 *   read leaves.
 * - On any other `e2fsck` replays the journal and finds no fault but orphans.
 * - This driver mounts it, and leaves it whole.
 * - What was synced is there, and no file has a byte that is not its own.
 * - The error of a mount that stopped has moved from the journal into the
 *   volume's state, and `e2fsck` finds no fault then but the orphans, whose
 *   list neither it nor a mount goes by any more.
 *
 * The groups run alone with --NAME-only: life, life-orphan, again, replay,
 * held, late, near, moved, taken, first, memory, abort, ends, half, unread,
 * error, error-again, damage, panic, options, and of volumes with the features
 * of ext4 four, four-list, four-small, each, tail, busy and sums, and far on
 * sparse ones of nearly 16 TiB and of more; and of bytes of a file that the
 * disk refuses (ext2_lost_rows.h) lost-over, lost-new, lost-close, lost-pieces,
 * lost-full and lost-other. The test includes no hosted header, as
 * ext2_hosttest.c does not.
 */
#include "../../rach2/sys/block/disk.h"
#include "../../rach2/sys/fs/ext2.h"
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/jbd2.h"
#include "../../rach2/sys/proc/sched.h"
#include "../../rach2/sys/proc/tgroup.h"
#include "command_host.h"
#include "sparse_host.h"
#include "fixdir_host.h"
#include "work_one.h"

extern int printf(const char *fmt, ...);
extern int sscanf(const char *s, const char *fmt, ...);
extern int snprintf(char *s, unsigned long n, const char *fmt, ...);
extern int vsnprintf(char *s, unsigned long n, const char *fmt, __builtin_va_list ap);
extern int remove(const char *path);
extern int setenv(const char *name, const char *value, int overwrite);
extern void exit(int status);
extern void *fopen(const char *path, const char *mode);
extern int fseek(void *f, long off, int whence);
extern long ftell(void *f);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);
extern int fputs(const char *s, void *f);
extern int fflush(void *f);
extern char *strstr(const char *s, const char *needle);
extern unsigned long strlen(const char *s);
extern int strcmp(const char *a, const char *b);
extern int strncmp(const char *a, const char *b, unsigned long n);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);
extern void *calloc(unsigned long n, unsigned long size);
extern void free(void *p);

extern struct disk disks_one;             /* compat/disks_one.c */
extern void (*blockmax_flush_hook)(void); /* called by the next `block_flush` */
extern int blockmax_flush_rc;             /* what `block_flush` answers */
/* The cache's several writes at once: on, with answers in a random order; what
 * is called for each as it is sent; the number of the one that is answered now,
 * in the order they were sent, or 0; and those out. */
extern void blockmax_several(uint32_t seed);
extern void (*blockmax_sending)(uint64_t lba, uint32_t count);
extern int blockmax_answering, blockmax_out;
extern long kheap_host_blocks;  /* the kernel's blocks in use */
extern long kheap_host_fail_in; /* the allocation that fails, from 1 */

static int fails;
static const char *row = "", *step = "";

/** Count and print a failed check of the row. */
static void check(int ok, const char *fmt, ...)
{
    __builtin_va_list ap;
    char text[400];

    if (ok) {
        return;
    }
    __builtin_va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    __builtin_va_end(ap);
    if (++fails <= 30) {
        printf("FAIL: %s: %s: %s\n", row, step, text);
        fflush(0);
    }
}

/** Zeroed memory that the test cannot go on without. */
static void *memory(unsigned long bytes)
{
    void *p = calloc(1, bytes);

    if (!p) {
        printf("ext2_journal_hosttest: no memory\n");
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
/* Another process, which a hook runs as. */
static process_t rival = {.tg = &group, .cred = &root_cred, .fs = &proc_fs};
struct percpu cpu_table[NR_CPUS] = {{.current = &proc}};

/* The records since the last mount, a line each, as many as fit. */
static char records[8192];

static void *panic_to[5]; /* where a panic that a row waits for goes on */
static int panic_waited;

/** Go on in the row that waits for a panic, or print the message and exit with
 * status 3. */
void k_panic(const char *s)
{
    if (panic_waited) {
        panic_waited = 0;
        __builtin_longjmp(panic_to, 1);
    }
    printf("ext2_journal_hosttest: %s: %s: panic: %s\nrecords:\n%s", row, step, s, records);
    exit(3);
}

/** Keep the record. */
void klog(int level, const char *sys, const char *fmt, ...)
{
    __builtin_va_list ap;
    unsigned long used = strlen(records);

    (void)level;
    (void)sys;
    if (used + 256 < sizeof(records)) {
        __builtin_va_start(ap, fmt);
        vsnprintf(records + used, 254, fmt, ap);
        __builtin_va_end(ap);
        used += strlen(records + used);
        records[used] = '\n';
        records[used + 1] = 0;
    }
}

/** Every page of the program's buffer is there: 1. */
int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
{
    (void)addr;
    (void)len;
    (void)write;
    return 1;
}

/* ---- the disk ---- */

#define EVENTS 4096

/* A write of the row, its bytes from `memory`, or a flush, which has none, with
 * the step it came in. `sent` is a write's number in the order they were sent,
 * or 0 for one that had no other beside it. */
struct event {
    uint64_t lba;
    uint32_t count;
    int sent;
    uint8_t *bytes;
    const char *step;
};
static struct event past[EVENTS];
static int events, recording;

static uint8_t *disk; /* what it answers */
static uint64_t disk_bytes;
static uint8_t *in_journal; /* for each sector of 512 bytes, whether the journal has it, or NULL */
static long asked;          /* the writes and flushes asked for */
static long written;        /* the writes that were done */
static long fail_at = -1;   /* the number of the one that fails, or -1 */
static int failed;          /* that one came */
static int power_off;       /* the writes from now on are lost, and nobody is told */
static uint64_t unread[2];  /* the sectors whose reads fail, or 0 */
/* The file, or -1, whose bytes from the first to the second the disk refuses,
 * how often yet or -1 for ever, how often it has, and the file whose bytes the
 * first of those sectors had, from 1. */
static int refuse_file = -1, refuse_times, refusals, refused_over;
static uint32_t refuse_from, refuse_to;
/* What else it refuses, once: a write of the journal, a write that has neither
 * that nor bytes of a file, or a flush. */
#define REFUSE_LOG   1
#define REFUSE_META  2
#define REFUSE_FLUSH 3
static int refuse_kind;
static void (*in_commit)(void); /* the row's work inside a commit, at its first write to the log */

static struct vfs_mount mnt;
static struct ext2_mount *em; /* its record while it is mounted */

/** Whether the write or flush asked for now is the one to fail. */
static int fails_now(void)
{
    int now = asked++ == fail_at;

    failed |= now;
    return now;
}

/** Whether the disk refuses the write of `buf`, which has bytes of the file and
 * the stretch that the row names: a sector outside the journal that begins with
 * a word of `bytes_of` there. */
static int refuses(uint64_t lba, uint32_t count, const uint8_t *buf)
{
    uint32_t i;

    for (i = 0; ((refuse_file >= 0 && refuse_times != 0) || refuse_kind) && i < count; i++) {
        const uint8_t *p = buf + i * 512;
        uint32_t at = ((uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)(p[2] & 0x7F) << 16) * 4;
        int log = in_journal && in_journal[lba + i];

        if (refuse_kind == (log ? REFUSE_LOG : p[3] == 0 || at % 512 != 0 ? REFUSE_META : -1)) {
            refuse_kind = 0;
            refusals++;
            return 1;
        }
        if (p[3] != refuse_file + 1 || at % 512 != 0 || at < refuse_from || at >= refuse_to ||
            log || refuse_times == 0) {
            continue;
        }
        if (refusals++ == 0) {
            refused_over = disk[(lba + i) * 512 + 3];
        }
        refuse_times -= refuse_times > 0;
        return 1;
    }
    return 0;
}

/** Note a write, or a flush with a NULL `bytes`. */
static void note(uint64_t lba, uint32_t count, const void *bytes)
{
    struct event *e = &past[events];

    if (!recording) {
        return;
    }
    if (++events == EVENTS) {
        k_panic("more writes than the record has room for");
    }
    e->lba = lba;
    e->count = count;
    e->sent = blockmax_answering;
    e->step = step;
    e->bytes = bytes ? memory((unsigned long)count * 512) : 0;
    if (bytes) {
        memcpy(e->bytes, bytes, (unsigned long)count * 512);
    }
}

/** The device's read, from what the disk answers. */
static int disk_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    if ((lba + count) * 512 > disk_bytes || (unread[0] && unread[0] - lba < count) ||
        (unread[1] && unread[1] - lba < count)) {
        return -EIO;
    }
    memcpy(buf, disk + lba * 512, (unsigned long)count * 512);
    return 0;
}

/** Stop at a write of `lba` sent once the mount has failed, but to the journal,
 * or in a panic to the superblock. A mount with no journal writes what it has
 * to at the next sync. */
static void disk_sent(uint64_t lba, uint32_t count)
{
    (void)count;
    check(!mnt.write_error || (em && !em->journal) || (in_journal && in_journal[lba]) ||
              (panic_waited && lba <= 2),
          "a write at sector %lu after the mount failed", (unsigned long)lba);
}

/** Write, never a sector that a transaction keeps. The cache has several writes
 * out, which are judged when they were sent (`disk_sent`): those out when one
 * fails end as they will. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    if ((lba + count) * 512 > disk_bytes) {
        return -EIO;
    }
    if (in_commit && in_journal && in_journal[lba]) {
        void (*work)(void) = in_commit;

        in_commit = 0;
        work();
    }
    bcache_journal_check(d, lba, count);
    if (!blockmax_answering) {
        disk_sent(lba, count);
    }
    if (fails_now() || refuses(lba, count, buf)) {
        return -EIO;
    }
    if (power_off) {
        return 0;
    }
    written++;
    memcpy(disk + lba * 512, buf, (unsigned long)count * 512);
    note(lba, count, buf);
    return 0;
}

/** Answer the flush that asks this, and stay to answer the next. */
static void disk_flush(void)
{
    check(blockmax_out == 0, "a flush begins with a write of the cache out");
    blockmax_flush_hook = disk_flush;
    blockmax_flush_rc = fails_now() || refuse_kind == REFUSE_FLUSH ? -EIO : 0;
    if (refuse_kind == REFUSE_FLUSH) {
        refuse_kind = 0;
        refusals++;
    }
    if (blockmax_flush_rc == 0) {
        note(0, 0, 0);
    }
}

static block_device_t dev = {
    .sector_size = 512, .flags = BLOCK_FAULT_SAFE, .read = disk_read, .write = disk_write};

int block_request(block_device_t *d, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? d->write(d, lba, count, data) : d->read(d, lba, count, data);
}

/** Forget the record of the row. */
static void past_forget(void)
{
    while (events > 0) {
        free(past[--events].bytes);
    }
}

/* ---- a reader of the volume that shares no code with the driver ---- */

#define SB             1024 /* the superblock's place on the volume */
#define NEEDS_RECOVERY 4u   /* the bit of its incompatible features, at 96 */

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
    uint32_t wide = rd32(v + SB + 96) & 0x80 ? rd16(v + SB + 254) : 32;
    const uint8_t *gd = v + (uint64_t)(rd32(v + SB + 20) + 1) * bs + g * wide;

    return v + (uint64_t)rd32(gd + 8) * bs + (uint64_t)((ino - 1) % ipg) * rd16(v + SB + 88);
}

/** The block of the volume `v` that has block `i` of the extent tree whose node
 * is at `node`; 0 for a hole. */
static uint32_t v_extent(const uint8_t *v, const uint8_t *node, uint32_t i)
{
    const uint8_t *e = 0;
    uint32_t k, depth = rd16(node + 6);

    for (k = 0; k < rd16(node + 2) && rd32(node + 12 + k * 12) <= i; k++) {
        e = node + 12 + k * 12;
    }
    if (!e) {
        return 0;
    }
    if (depth > 0) {
        return v_extent(v, v + (uint64_t)rd32(e + 4) * v_block(v), i);
    }
    return i - rd32(e) < rd16(e + 4) ? rd32(e + 8) + (i - rd32(e)) : 0;
}

/** The block of the volume `v` that has block `i` of inode `ino`, by its tree,
 * or through the inode, one pointer block or two; 0 for a hole. */
static uint32_t v_map(uint8_t *v, uint32_t ino, uint32_t i)
{
    const uint8_t *slot = v_inode(v, ino) + 40;
    uint32_t bs = v_block(v), per = bs / 4, map;

    if (rd32(slot - 8) & 0x80000) {
        return v_extent(v, slot, i);
    }
    if (i < 12) {
        return rd32(slot + i * 4);
    }
    i -= 12;
    if (i < per) {
        map = rd32(slot + 48);
    } else {
        i -= per;
        map = rd32(slot + 52);
        map = map ? rd32(v + (uint64_t)map * bs + i / per * 4) : 0;
    }
    return map ? rd32(v + (uint64_t)map * bs + i % per * 4) : 0;
}

/** The journal's superblock in the volume `v`. */
static uint8_t *v_journal(uint8_t *v)
{
    return v + (uint64_t)v_map(v, 8, 0) * v_block(v);
}

/** Whether the volume `v` says that its journal needs a replay. */
static int v_needs(const uint8_t *v)
{
    return (rd32(v + SB + 96) & NEEDS_RECOVERY) != 0;
}

/* ---- volumes ---- */

/* The kinds of volume the rows run on. One with `group`, the blocks of a group,
 * has the `features` and no others, and with `flex` as many groups in a
 * flexible one; the others have those of ext3 or ext2, and `features` more. */
struct shape {
    const char *name;
    int block, mib;
    const char *features;
    const struct vfs_type *type;
    int group, flex;
};
static const struct shape shapes[] = {
    {"1 KiB", 1024, 8, "^resize_inode", &vfs_ext3_type},
    {"4 KiB", 4096, 10, "^resize_inode", &vfs_ext4_type},
    {"1 KiB, orphan file", 1024, 8, "^resize_inode,orphan_file", &vfs_ext4_type},
    {"4 KiB, orphan file", 4096, 10, "resize_inode,orphan_file", &vfs_ext3_type},
};
#define SHAPES 4 /* those with a journal */
static const struct shape plain[] = {{"4 KiB, no journal", 4096, 10, 0, &vfs_ext2_type},
                                     {"4 KiB, no journal, as ext4", 4096, 10, 0, &vfs_ext4_type}};
static const struct shape plain_small = {"1 KiB, no journal", 1024, 8, 0, &vfs_ext2_type, 0, 0};

/* Volumes with the features of ext4: each alone, and all that mke2fs gives a
 * volume by default. */
#define PLAIN   "has_journal,ext_attr,dir_index,filetype,sparse_super,large_file"
#define SUMLESS PLAIN ",extent,huge_file,flex_bg,64bit,dir_nlink,extra_isize,orphan_file"
#define ALL     SUMLESS ",metadata_csum,metadata_csum_seed"
static const struct shape fours[] = {
    {"all", 4096, 16, ALL, &vfs_ext4_type, 512, 4},
    {"all, 1 KiB", 1024, 12, ALL ",resize_inode", &vfs_ext4_type, 1024, 4},
    {"all, 2 KiB", 2048, 12, ALL, &vfs_ext4_type, 1024, 2},
    {"all but sums", 4096, 16, SUMLESS, &vfs_ext4_type, 512, 4},
    {"all but sums, 1 KiB", 1024, 12, SUMLESS ",resize_inode", &vfs_ext4_type, 1024, 4},
    {"metadata_csum", 4096, 16, PLAIN ",extent,metadata_csum", &vfs_ext4_type, 512, 0},
    {"metadata_csum, pointers", 4096, 16, PLAIN ",metadata_csum", &vfs_ext4_type, 512, 0},
    {"metadata_csum, 1 KiB", 1024, 12, PLAIN ",extent,metadata_csum", &vfs_ext4_type, 1024, 0},
    {"extent", 4096, 16, PLAIN ",extent", &vfs_ext4_type, 512, 0},
    {"64bit", 4096, 16, PLAIN ",64bit,extent", &vfs_ext4_type, 512, 0},
    {"64bit, 1 KiB", 1024, 12, PLAIN ",64bit,extent", &vfs_ext4_type, 1024, 0},
    {"flex_bg", 4096, 16, PLAIN ",flex_bg", &vfs_ext4_type, 512, 4},
    {"flex_bg, 1 KiB", 1024, 12, PLAIN ",flex_bg,resize_inode", &vfs_ext4_type, 1024, 2},
    {"huge_file", 4096, 16, PLAIN ",huge_file", &vfs_ext4_type, 512, 0},
    {"extra_isize", 4096, 16, PLAIN ",extra_isize,dir_nlink", &vfs_ext4_type, 512, 0},
    {"sparse_super2", 4096, 16, "has_journal,filetype,extent,sparse_super2", &vfs_ext4_type, 512,
     0},
};
#define FOURS        ((int)(sizeof(fours) / sizeof(fours[0])))
#define FOUR_SUMLESS 3 /* "all but sums" */
#define FOUR_LIST    5 /* "metadata_csum" */

/** Read the file `path` whole into new memory, its length into `*bytes`. */
static uint8_t *image_read(const char *path, uint64_t *bytes)
{
    void *f = fopen(path, "rb");
    uint8_t *p;

    if (!f || fseek(f, 0, 2) != 0) {
        printf("ext2_journal_hosttest: %s did not open\n", path);
        exit(1);
    }
    *bytes = (uint64_t)ftell(f);
    p = memory(*bytes);
    if (fseek(f, 0, 0) != 0 || fread(p, 1, *bytes, f) != *bytes) {
        printf("ext2_journal_hosttest: %s was not read\n", path);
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
        printf("ext2_journal_hosttest: %s was not written\n", path);
        exit(1);
    }
}

/** What e2fsck, asked with `how`, says of the volume `v`, its status in
 * `*rc`. */
static const char *fsck(const uint8_t *v, const char *how, int *rc)
{
    static char said[16384];
    const char *path = fix_path("judged.img");
    const char *argv[] = {host_tool_path("e2fsck"), how, path, 0};

    image_write(path, v);
    said[0] = 0;
    *rc = host_command(argv, 0, "/dev/null", said, sizeof(said));
    return said;
}

/** Note which sectors of the volume `v` its journal has. */
static void journal_find(uint8_t *v)
{
    uint32_t i, k, sectors = v_block(v) / 512;

    free(in_journal);
    in_journal = memory(disk_bytes / 512);
    for (i = 0; i < rd32(v_inode(v, 8) + 4) / v_block(v); i++) {
        for (k = 0; k < sectors; k++) {
            in_journal[v_map(v, 8, i) * sectors + k] = 1;
        }
    }
}

/** Make a volume of `s`, which becomes the size of the disk. */
static uint8_t *volume_make(const struct shape *s)
{
    const char *path = fix_path("made.img");
    char bs[16], size[16], group[16], flex[16], features[256], out[2048];
    const char *argv[32];
    uint8_t *v;
    int n = 0;

    snprintf(bs, sizeof(bs), "%d", s->block);
    snprintf(size, sizeof(size), "%dM", s->mib);
    snprintf(group, sizeof(group), "%d", s->group);
    snprintf(flex, sizeof(flex), "%d", s->flex);
    snprintf(features, sizeof(features), "%s%s", s->group ? "none," : "",
             s->features ? s->features : "^resize_inode");
    argv[n++] = host_tool_path("mke2fs");
    argv[n++] = "-qF";
    argv[n++] = s->group ? "-text4" : s->features ? "-text3" : "-text2";
    argv[n++] = "-b";
    argv[n++] = bs;
    argv[n++] = "-O";
    argv[n++] = features;
    argv[n++] = "-I256";
    argv[n++] = s->group ? "-N512" : "-N128";
    argv[n++] = "-m0";
    if (s->features) {
        argv[n++] = s->block == 1024 ? "-Jsize=1" : s->block == 2048 ? "-Jsize=2" : "-Jsize=4";
    }
    if (s->group) {
        argv[n++] = "-g";
        argv[n++] = group;
    }
    if (s->flex) {
        argv[n++] = "-G";
        argv[n++] = flex;
    }
    argv[n++] = path;
    argv[n++] = size;
    argv[n] = 0;
    remove(path);
    if (host_command(argv, 0, 0, out, sizeof(out)) != 0) {
        printf("ext2_journal_hosttest: mke2fs failed for %s: %s\n", s->name, out);
        exit(1);
    }
    v = image_read(path, &disk_bytes);
    free(disk);
    disk = memory(disk_bytes);
    dev.sector_count = disk_bytes / 512;
    journal_find(v);
    return v;
}

/** Give the disk the bytes of the volume `v`, and forget what was known of
 * another. */
static void disk_load(const uint8_t *v)
{
    dev.flags = BLOCK_FAULT_SAFE;
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    memcpy(disk, v, disk_bytes);
}

/* ---- mounts ---- */

#define OPS (vfs_ext2_type.ops)

/** Mount the disk as `type`; the mount's answer. A refused one leaves the cache
 * empty, as the VFS sees to (`mount_refused`). */
static int volume_mount(const struct vfs_type *type, uint32_t flags, const char *options)
{
    int rc;

    records[0] = 0;
    memset(&mnt, 0, sizeof(mnt));
    mnt.type = type;
    mnt.dev = &dev;
    mnt.flags = flags;
    mnt.source = "test";
    mnt.ns.holder = -1;
    rc = type->mount(&mnt, &dev, flags, options);
    em = rc == 0 ? mnt.priv : 0;
    if (rc != 0) {
        if (!(dev.flags & BLOCK_WRITE_FAILED)) {
            (void)bcache_sync(&dev);
        }
        (void)bcache_drop(&dev);
        mnt.write_error = 0;
        check(!work_one_waits(), "a work left after a refused mount");
    }
    return rc;
}

/** Unmount as the VFS does (`unmount_whole`). The first error it met. */
static int volume_unmount(void)
{
    int rc = OPS->sync(&mnt), prepared = 0, flushed;

    work_one_run();
    if (rc == 0 && (dev.flags & BLOCK_WRITE_FAILED)) {
        rc = -EIO;
    }
    if (rc == 0) {
        rc = OPS->prepare_unmount(&mnt);
        prepared = rc == 0;
    }
    rc = rc == 0 ? bcache_sync(&dev) : rc;
    flushed = bcache_flush(&dev);
    rc = rc == 0 ? flushed : rc;
    if (rc != 0 && prepared) {
        OPS->abort_unmount(&mnt);
    }
    (void)bcache_drop(&dev);
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
    em = 0;
    mnt.write_error = 0;
    check(!work_one_waits(), "a work left after an unmount");
    check(bcache_invalidate(&dev) == 0, "a buffer left after an unmount");
    return rc;
}

/* ---- files, and what a stop may leave of them ---- */

#define FILES 10

/* What is known of a file: whether it may be there and must, the least and the
 * most bytes it has then, those of which time (`bytes_gen`), and how exactly.
 * One not known exactly may end with its last block, as e2fsck has it when the
 * blocks reached the disk before the size, and has its bytes of either time
 * from `sure_from` to `sure`. */
#define LAX_OWN 1 /* each word is the file's of either time, or 0 */
#define LAX_ANY 2 /* another file's too, which `foreign_seen` counts */
struct known {
    uint8_t may, must, lax;
    uint32_t least, most, gen, sure_from, sure;
};
static struct known known[FILES + 1]; /* the last a filler, which no one judges */

/* What was known from each number of events on. */
#define PROMISES 256
static struct {
    int from;
    struct known known[FILES + 1];
} promises[PROMISES];
static int npromises;

/** From the next event on `known` holds. */
static void promise(void)
{
    if (npromises == PROMISES) {
        k_panic("more promises than there is room for");
    }
    promises[npromises].from = events;
    memcpy(promises[npromises++].known, known, sizeof(known));
}

/* An open file. */
struct file {
    int number;
    void *node, *open;
};

static uint8_t bytes[1 << 20], back[1 << 20];

/* The bit of each word that tells a file's second bytes from its first, for
 * `bytes_gen`. */
#define GEN 0x800000u
static uint32_t bytes_gen;

static int foreign_seen; /* the looks at a file that found another's bytes */

/** Fill `bytes` with what file `number` has at `at`: words that no other file
 * and no other place has. */
static void bytes_of(int number, uint32_t at, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i += 4) {
        wr32(bytes + i, (uint32_t)(number + 1) << 24 | bytes_gen | (at + i) / 4);
    }
}

/** The name of file `number`. */
static const char *name_of(int number)
{
    static char name[8];

    snprintf(name, sizeof(name), "f%d", number);
    return name;
}

/** Create file `number`, open. What the call answers. */
static int file_create(struct file *f, int number)
{
    int rc;

    f->number = number;
    f->node = f->open = 0;
    known[number].may = 1;
    promise();
    OPS->lock_node(&mnt, mnt.root);
    rc = OPS->create(&mnt, mnt.root, name_of(number), 0600, &f->node);
    OPS->unlock_node(&mnt, mnt.root);
    if (rc == 0) {
        rc = OPS->open(&mnt, f->node, 0, &f->open);
        check(rc == 0, "a new file does not open: %d", rc);
    }
    return rc;
}

/** Write its bytes from `at` on to the file. What the call answers. */
static int file_write(struct file *f, uint32_t at, uint32_t len)
{
    int rc;

    if (!f->open) {
        return -EIO;
    }
    if (at + len > known[f->number].most) {
        known[f->number].most = at + len;
        promise();
    }
    bytes_of(f->number, at, len);
    OPS->lock_node(&mnt, f->node);
    rc = OPS->write(&mnt, f->open, bytes, len, at);
    OPS->unlock_node(&mnt, f->node);
    return rc;
}

/** Sync the file, which has `size` bytes. What the call answers. */
static int file_sync(struct file *f, uint32_t size)
{
    int rc = f->open ? OPS->fsync(&mnt, f->open) : -EIO;

    if (rc == 0) {
        known[f->number].must = 1;
        known[f->number].least = size;
        promise();
    }
    return rc;
}

/** Close the file. */
static void file_close(struct file *f)
{
    if (f->open) {
        OPS->release(&mnt, f->open);
    }
    if (f->node) {
        OPS->put(&mnt, f->node);
    }
    f->node = f->open = 0;
}

/** Remove the name of file `number`, and note the file as an orphan in the same
 * handle. What the calls answer. */
static int file_remove(int number)
{
    void *node;
    int rc = OPS->lookup(&mnt, mnt.root, name_of(number), &node);

    if (rc != 0) {
        return rc;
    }
    known[number].must = 0;
    promise();
    OPS->lock_node(&mnt, mnt.root);
    OPS->lock_node(&mnt, node);
    rc = OPS->unlink(&mnt, mnt.root, name_of(number));
    OPS->unlock_node(&mnt, node);
    OPS->unlock_node(&mnt, mnt.root);
    OPS->put(&mnt, node);
    return rc;
}

/** Sync the mount, on which the files of `sizes` have as many bytes and those
 * of -1 are gone. What the call answers. */
static int all_sync(const int *sizes)
{
    int i, rc = OPS->sync(&mnt);

    for (i = 0; rc == 0 && i < FILES; i++) {
        known[i].may = known[i].must = sizes[i] >= 0;
        known[i].least = sizes[i] > 0 ? (uint32_t)sizes[i] : 0;
    }
    promise();
    return rc;
}

/** Whether the `size` bytes in `back` are what `want` allows a file whose own
 * are in `bytes`. */
static int bytes_allowed(const struct known *want, uint32_t size)
{
    uint32_t i, foreign = 0;

    if (!want->lax) {
        return memcmp(back, bytes, size) == 0;
    }
    for (i = 0; i + 4 <= size; i += 4) {
        uint32_t word = rd32(back + i);
        int own = (word & ~GEN) == (rd32(bytes + i) & ~GEN);

        if (!own && i >= want->sure_from && i < want->sure) {
            return 0;
        }
        if (!own && word != 0) {
            foreign++;
        }
    }
    foreign_seen += foreign != 0;
    return foreign == 0 || want->lax == LAX_ANY;
}

/** Whether each file of the mounted volume is one that `want` allows: it is
 * there or not, long enough, and has its own bytes. */
static void files_judge(const struct known *want, const char *what)
{
    int i;

    for (i = 0; i < FILES; i++) {
        struct vfs_stat st;
        void *node, *open;
        uint32_t size, most;
        int32_t got;
        int rc = OPS->lookup(&mnt, mnt.root, name_of(i), &node);

        if (rc != 0) {
            check(rc == -ENOENT && !want[i].must, "%s: file %d is not there: %d", what, i, rc);
            continue;
        }
        check(want[i].may, "%s: file %d is there", what, i);
        memset(&st, 0, sizeof(st));
        rc = OPS->getattr(&mnt, node, &st);
        size = (uint32_t)st.size;
        most = want[i].lax ? (want[i].most + em->block_size - 1) & ~(em->block_size - 1)
                           : want[i].most;
        check(rc == 0 && size >= want[i].least && size <= most,
              "%s: file %d has %u bytes, not %u to %u", what, i, size, want[i].least, most);
        if (OPS->open(&mnt, node, 0, &open) == 0) {
            got = size <= sizeof(back) ? OPS->read(&mnt, open, back, size, 0) : -1;
            bytes_gen = want[i].gen;
            bytes_of(i, 0, size <= sizeof(back) ? size : 0);
            bytes_gen = 0;
            check(got == (int32_t)size && bytes_allowed(&want[i], size),
                  "%s: file %d has another's bytes", what, i);
            OPS->release(&mnt, open);
        }
        OPS->put(&mnt, node);
    }
}

/* ---- a stop ---- */

static long cuts, replays;

/** Whether the line at `line` of e2fsck's is about the superblock's own free
 * counts, which a mount writes at its end alone and sums up at its start, as
 * Linux's does; or offers to shorten a tree that has nothing wrong. */
static int count_line(const char *line)
{
    const char *shorter = strstr(line, ") could be shorter."), *end = strstr(line, "\n");

    return strncmp(line, "Free blocks count wrong (", 25) == 0 ||
           strncmp(line, "Free inodes count wrong (", 25) == 0 ||
           (strncmp(line, "Inode ", 6) == 0 && shorter && (!end || shorter < end));
}

/* A tree of the row may leave out blocks that its file has in the bitmap and in
 * its count, for want of room in a full node (`ext4_extent_hide`). */
static int leaves_out;

/** Whether the line is about what a removed file leaves whose place on the
 * orphans' list was given up: its inode, marks in the bitmaps too many, none
 * too few, the counts of its group, which go with the bitmaps, and its place in
 * the orphan file; or with `leaves_out` a file's count of blocks too high. */
static int orphan_line(const char *line)
{
    const char *end = strstr(line, "\n"), *plus = strstr(line, "+");
    unsigned ino, is, should;

    if (leaves_out &&
        sscanf(line, "Inode %u, i_blocks is %u, should be %u.", &ino, &is, &should) == 3) {
        return is > should;
    }

    if (strncmp(line, "Deleted inode ", 14) == 0 ||
        strncmp(line, "Feature orphan_present is set but ", 34) == 0 ||
        strncmp(line, "Orphan file (inode ", 19) == 0 ||
        strncmp(line, "Failed to initialize orphan file.", 33) == 0 ||
        strncmp(line, "Free blocks count wrong for group #", 35) == 0 ||
        strncmp(line, "Free inodes count wrong for group #", 35) == 0) {
        return 1;
    }
    return (strncmp(line, "Block bitmap differences:  -", 28) == 0 ||
            strncmp(line, "Inode bitmap differences:  -", 28) == 0) &&
           (!plus || (end && plus > end));
}

/** Whether `line` is a question of its own about the line before it. */
static int question_line(const char *line)
{
    return strncmp(line, "Fix? ", 5) == 0 || strncmp(line, "Clear? ", 7) == 0 ||
           strncmp(line, "Recreate? ", 10) == 0;
}

/** The first line of what e2fsck said, `said`, whose fault it asked to repair,
 * but for one of `count_line`, and with `lost` for one of `orphan_line`; or
 * NULL. */
static const char *fault_in(const char *said, int lost)
{
    const char *line = said, *fault = 0, *at;

    if (strstr(said, "UNEXPECTED")) {
        return strstr(said, "UNEXPECTED");
    }
    for (at = said; *at; at++) {
        if (at[0] == '?' && (strncmp(at, "? yes", 5) == 0 || strncmp(at, "? no", 4) == 0)) {
            if (!question_line(line)) {
                fault = line; /* the question ends the fault's own line */
            }
            if (!fault || !(count_line(fault) || (lost && orphan_line(fault)))) {
                return fault ? fault : line;
            }
        }
        if (*at == '\n') {
            if (at[1] != '\n' && !question_line(at + 1)) {
                fault = at + 1;
            }
            line = at + 1;
        }
    }
    return 0;
}

/** Whether an earlier mount stopped with an error, which the state or the
 * journal says. Neither e2fsck nor a mount goes by the orphans' list then, and
 * a full check finds what was on it. */
static int v_error(uint8_t *v)
{
    return (rd16(v + SB + 58) & 2) != 0 || rd32(v_journal(v) + 32) != 0;
}

/** Judge `v`, the volume as a loss of power left it, whose files `want` knows,
 * as the head of this file says. The disk is another's afterwards. */
static void cut_judge(uint8_t *v, const struct known *want, const char *what)
{
    const char *said, *fault;
    int rc, needs = v_needs(v), lost = v_error(v), more = lost || leaves_out,
            orphans = rd32(v + SB + 232) != 0 || (rd32(v + SB + 100) & 0x10000) != 0;

    cuts++;
    replays += needs;
    check(rd16(v + SB + 58) & 1, "%s: the valid bit is clear", what);
    said = fsck(v, needs || orphans ? "-fy" : "-fn", &rc);
    fault = fault_in(said, more);
    check(!fault && (needs || !strstr(said, "recover")) && (needs || orphans || more || rc == 0),
          "%s: %s: e2fsck says %d: %.250s", what, needs ? "to replay" : "no mark", rc,
          fault ? fault : said);
    disk_load(v);
    rc = volume_mount(&vfs_ext4_type, 0, "");
    check(rc == 0 && em->mode == EXT2_MODE_RW, "%s: the mount: %d: %.250s", what, rc, records);
    if (rc == 0) {
        files_judge(want, what);
        rc = volume_unmount();
        check(rc == 0 && !v_needs(disk), "%s: the unmount: %d: %.200s", what, rc, records);
        check(!lost || (v_error(disk) && rd32(v_journal(disk) + 32) == 0),
              "%s: the error did not go from the journal into the state", what);
        said = fsck(disk, "-fn", &rc);
        fault = fault_in(said, more);
        check(more ? !fault : rc == 0, "%s: after a mount e2fsck says %d: %.250s", what, rc,
              fault ? fault : said);
    }
}

/** Judge `v` as `cut_judge` does a volume with no journal: nobody finds another
 * file's bytes, neither a mount to read of the volume as it is, nor one to
 * write, whose own check goes before, nor one after e2fsck, which repairs it
 * with nothing left to do. */
static void plain_judge(uint8_t *v, const struct known *want, const char *what)
{
    const char *said;
    uint8_t *mended;
    int rc, k;

    cuts++;
    for (k = 0; k < 2; k++) {
        disk_load(v);
        rc = volume_mount(&vfs_ext2_type, k ? 0 : VFS_MS_RDONLY, "");
        check(rc == 0 && (!k || em->mode == EXT2_MODE_RW), "%s: a mount to %s: %d: %.250s", what,
              k ? "write" : "read", rc, records);
        if (rc == 0) {
            files_judge(want, what);
            (void)volume_unmount();
        }
    }
    said = fsck(v, "-fy", &rc);
    check(rc >= 0 && rc < 4, "%s: e2fsck says %d: %.250s", what, rc, said);
    mended = image_read(fix_path("judged.img"), &disk_bytes);
    disk_load(mended);
    free(mended);
    rc = volume_mount(&vfs_ext2_type, 0, "");
    check(rc == 0 && em->mode == EXT2_MODE_RW, "%s: the mount: %d: %.250s", what, rc, records);
    if (rc == 0) {
        files_judge(want, what);
        check(volume_unmount() == 0, "%s: the unmount: %.200s", what, records);
    }
}

/* Who judges the stops of `past_judge`. */
static void (*judge_stop)(uint8_t *v, const struct known *want, const char *what) = cut_judge;

/** Judge a loss of power at each event of the row, which began with the volume
 * `from`. A volume with no journal has its order by the writes alone, so its
 * disk keeps those it has answered. */
static void past_judge(const uint8_t *from)
{
    uint8_t *flushed = memory(disk_bytes), *cut = memory(disk_bytes);
    int i, k, since = 0, at = 0;

    memcpy(flushed, from, disk_bytes);
    recording = 0;
    for (i = 0; i <= events; i++) {
        const struct event *e = i > 0 ? &past[i - 1] : 0;
        char what[64];

        while (at + 1 < npromises && promises[at + 1].from <= i) {
            at++;
        }
        step = e ? e->step : "before";
        snprintf(what, sizeof(what), "stop at %d of %d", i, events);
        if (e && e->bytes) {
            memcpy(cut, flushed, disk_bytes);
            for (k = since; k < i; k++) {
                if (k == i - 1 || judge_stop == plain_judge || roll(2)) {
                    memcpy(cut + past[k].lba * 512, past[k].bytes,
                           (unsigned long)past[k].count * 512);
                }
            }
            judge_stop(cut, promises[at].known, what);
            continue;
        }
        for (k = since; k < i; k++) {
            if (past[k].bytes) {
                memcpy(flushed + past[k].lba * 512, past[k].bytes,
                       (unsigned long)past[k].count * 512);
            }
        }
        if (since < i - 1 || i == 0) {
            judge_stop(flushed, promises[at].known, what);
        }
        since = i;
    }
    free(flushed);
    free(cut);
}

/** Begin a row on the volume `v` with its writes on record. */
static void row_begin(const uint8_t *v, const char *name)
{
    row = name;
    step = "begin";
    disk_load(v);
    past_forget();
    npromises = 0;
    promise();
    recording = 1;
}

/* ---- the rows ---- */

static int tolerant; /* the disk fails somewhere, so a call may */

/** A call of the row answered `rc`. */
static void went(int rc, const char *what)
{
    check(tolerant || rc >= 0, "%s: %d: %.200s", what, rc, records);
}

/** The volume's marks and its log on the disk: `open` for a mount that writes,
 * and else for a volume that needs nothing. A volume with no journal has its
 * valid bit alone. */
static void marks_judge(int open)
{
    uint32_t start;

    if (tolerant) {
        return;
    }
    if (!(rd32(disk + SB + 92) & 4)) {
        check((rd16(disk + SB + 58) & 1) != open, "the valid bit is %d", open);
        return;
    }
    start = rd32(v_journal(disk) + 28);
    check(v_needs(disk) == open, "needs_recovery is %d", !open);
    check(open || start == 0, "the log is not empty: %u", start);
    if (rd32(disk + SB + 92) & 0x1000) {
        check(((rd32(disk + SB + 100) & 0x10000) != 0) == open, "orphan_present is %d", !open);
    }
}

/** A life of the volume: a mount, work, a remount both ways and an unmount.
 * Files 0 to 6. */
static void life(const struct vfs_type *type)
{
    static const int sizes[FILES] = {3000, -1, 90000, -1, -1, -1, -1, -1, -1, -1},
                     sizes_last[FILES] = {3000, -1, 90000, -1, 700, 40000, -1, -1, -1, -1};
    struct file f0, f1, f2, f3, f4, f5;
    int rc, mounted;

    memset(&f3, 0, sizeof(f3));
    step = "mount";
    rc = volume_mount(type, 0, "");
    went(rc, "the mount");
    mounted = rc == 0;
    if (!mounted) {
        return;
    }
    marks_judge(1);
    step = "first commit";
    went(file_create(&f0, 0), "a create");
    went(file_write(&f0, 0, 3000), "a write");
    went(file_create(&f1, 1), "a create");
    went(file_write(&f1, 0, 100000), "a write");
    went(file_sync(&f1, 100000), "an fsync");
    file_close(&f1);
    step = "work";
    went(file_remove(1), "an unlink");
    went(file_create(&f2, 2), "a create");
    went(file_write(&f2, 0, 50000), "a write");
    went(file_write(&f2, 50000, 40000), "a write");
    went(file_create(&f3, 3), "a create");
    went(file_write(&f3, 0, 60000), "a write");
    went(file_remove(3), "an unlink of an open file");
    file_close(&f0);
    file_close(&f2);
    went(all_sync(sizes), "a sync");
    step = "remount";
    if (!tolerant) {
        rc = OPS->remount(&mnt, VFS_MS_RDONLY, "");
        check(rc == -EBUSY, "a remount with a removed file open: %d", rc);
    }
    file_close(&f3);
    rc = OPS->remount(&mnt, VFS_MS_RDONLY, "");
    went(rc, "a remount read-only");
    marks_judge(0);
    if (rc == 0) {
        mnt.flags |= VFS_MS_RDONLY;
        rc = file_create(&f4, 6);
        check(rc == -EROFS || (tolerant && rc != 0), "a create on a read-only mount: %d", rc);
        known[6].may = 0;
        promise();
        step = "remount writable";
        rc = mnt.write_error ? -EROFS : OPS->remount(&mnt, 0, "");
        went(rc, "a remount writable");
        marks_judge(rc == 0);
    }
    if (rc == 0) {
        mnt.flags &= ~VFS_MS_RDONLY;
    }
    step = "work after it";
    went(file_create(&f4, 4), "a create");
    went(file_write(&f4, 0, 700), "a write");
    went(file_sync(&f4, 700), "an fsync");
    went(file_create(&f5, 5), "a create");
    went(file_write(&f5, 0, 40000), "a write");
    file_close(&f4);
    file_close(&f5);
    step = "unmount";
    rc = volume_unmount();
    went(rc, "the unmount");
    if (rc == 0) {
        memcpy(known, promises[npromises - 1].known, sizeof(known));
        for (rc = 0; rc < FILES && !tolerant; rc++) {
            known[rc].must = sizes_last[rc] >= 0;
            known[rc].least = sizes_last[rc] >= 0 ? (uint32_t)sizes_last[rc] : 0;
        }
        promise();
        marks_judge(0);
    }
}

/** A life on the shape `s`, with a stop at each of its writes. */
static void life_stopped(const struct shape *s)
{
    uint8_t *made = volume_make(s);

    memset(known, 0, sizeof(known));
    row_begin(made, s->name);
    life(s->type);
    past_judge(made);
    free(made);
}

/** A life with its stops on the shapes without an orphan file, and on a volume
 * with no journal, whose stops are ext2_hosttest.c's, one that ends well. */
static void life_rows(void)
{
    const char *said;
    int i, rc;

    for (i = 0; i < 2; i++) {
        uint8_t *made = volume_make(&plain[i]);

        memset(known, 0, sizeof(known));
        row_begin(made, plain[i].name);
        recording = 0;
        life(plain[i].type);
        said = fsck(disk, "-fn", &rc);
        check(rc == 0, "e2fsck says %d: %.250s", rc, said);
        went(volume_mount(plain[i].type, VFS_MS_RDONLY, ""), "a mount to read");
        files_judge(known, "after it");
        went(volume_unmount(), "its unmount");
        free(made);
    }
    for (i = 0; i < 2; i++) {
        life_stopped(&shapes[i]);
    }
}

/** The same on the shapes with an orphan file. */
static void life_orphan_rows(void)
{
    int i;

    for (i = 2; i < SHAPES; i++) {
        life_stopped(&shapes[i]);
    }
}

/* ---- volumes with the features of ext4 ---- */

/** A life with its stops on a volume with every feature, of 4 KiB blocks. */
static void four_rows(void)
{
    life_stopped(&fours[0]);
}

/** The same with checksums and the list of orphans in place of their file. */
static void four_list_rows(void)
{
    life_stopped(&fours[FOUR_LIST]);
}

/** The same with blocks of 1 KiB, where the superblock has a block of its own
 * and a buffer has four of the volume's. */
static void four_small_rows(void)
{
    life_stopped(&fours[1]);
}

/** A life without stops on each of the other shapes. */
static void each_rows(void)
{
    int i, rc;

    for (i = 2; i < FOURS; i++) {
        uint8_t *made = volume_make(&fours[i]);
        const char *said;

        memset(known, 0, sizeof(known));
        row_begin(made, fours[i].name);
        recording = 0;
        life(fours[i].type);
        said = fsck(disk, "-fn", &rc);
        check(rc == 0, "e2fsck says %d: %.250s", rc, said);
        free(made);
    }
}

/** A cut inside the last block a file with a tree can have leaves none of the
 * bytes it had there, which a growth would read back. */
static void tail_rows(void)
{
    uint64_t at = (uint64_t)0xFFFFFFFEu << 12;
    uint8_t *made = volume_make(&fours[FOUR_SUMLESS]);
    struct file f;
    int i, left = 0;

    row_begin(made, "tail");
    recording = 0;
    step = "a cut in the last block";
    went(volume_mount(&vfs_ext4_type, 0, ""), "the mount");
    went(file_create(&f, 0), "a create");
    memset(back, 0x11, 4096);
    OPS->lock_node(&mnt, f.node);
    went(OPS->write(&mnt, f.open, back, 4096, at), "a write");
    went(OPS->truncate(&mnt, f.open, at + 100, 1), "a cut");
    went(OPS->truncate(&mnt, f.open, at + 4096, 1), "a growth");
    OPS->unlock_node(&mnt, f.node);
    check(OPS->read(&mnt, f.open, back, 4096, at) == 4096, "a read is short");
    for (i = 0; i < 4096; i++) {
        left += back[i] != (i < 100 ? 0x11 : 0);
    }
    check(left == 0, "%d bytes past the cut are not zero", left);
    file_close(&f);
    went(volume_unmount(), "the unmount");
    free(made);
}

#define DIRS      6
#define BUSY      150   /* the files a busy life makes */
#define BUSY_MOST 90000 /* the bytes of the largest */

/** Give the node of `name` in the directory `dir` an attribute of `size` bytes:
 * inside the inode a short one, and in a block one that has no room there. */
static void attr_give(void *dir, const char *name, uint32_t size)
{
    struct vfs_xattr arg = {VFS_XATTR_SET, "user.a", bytes, 0, 0};
    void *node;
    int rc = OPS->lookup(&mnt, dir, name, &node);

    arg.size = size;
    if (rc == 0) {
        OPS->lock_node(&mnt, node);
        rc = OPS->xattr(&mnt, node, &arg);
        OPS->unlock_node(&mnt, node);
        OPS->put(&mnt, node);
    }
    went(rc, "an attribute");
}

/** Remove `name` in `dir`, a directory with `is_dir`; the removal's answer. */
static int name_removal(void *dir, const char *name, int is_dir)
{
    void *node;
    int rc = OPS->lookup(&mnt, dir, name, &node);

    if (rc == 0) {
        OPS->lock_node(&mnt, dir);
        OPS->lock_node(&mnt, node);
        rc = is_dir ? OPS->rmdir(&mnt, dir, name) : OPS->unlink(&mnt, dir, name);
        OPS->unlock_node(&mnt, node);
        OPS->unlock_node(&mnt, dir);
        OPS->put(&mnt, node);
    }
    return rc;
}

/** Remove `name`, a file, or a directory with `is_dir`, from the directory
 * `dir`. */
static void name_remove(void *dir, const char *name, int is_dir)
{
    went(name_removal(dir, name, is_dir), "a removal");
}

/** Make the file `name` in the directory `dir`, of `size` bytes. */
static void name_make(void *dir, const char *name, uint32_t size)
{
    void *node = 0, *open = 0;
    int rc;

    OPS->lock_node(&mnt, dir);
    rc = OPS->create(&mnt, dir, name, 0644, &node);
    OPS->unlock_node(&mnt, dir);
    went(rc, "a create");
    if (rc != 0) {
        return;
    }
    if (OPS->open(&mnt, node, 0, &open) == 0) {
        OPS->lock_node(&mnt, node);
        went(OPS->write(&mnt, open, bytes, size, 0), "a write");
        OPS->unlock_node(&mnt, node);
        OPS->release(&mnt, open);
    }
    OPS->put(&mnt, node);
}

/** Move the directory `name` from `from` into `to`, which has none of that
 * name. The walk that looks for `to` below it loads directories into nodes of
 * its own stack. */
static void dir_move(void *from, void *to, const char *name)
{
    int rc;

    sleep_lock_take(&mnt.rename);
    OPS->lock_node(&mnt, from);
    OPS->lock_node(&mnt, to);
    rc = OPS->rename(&mnt, from, name, to, name);
    OPS->unlock_node(&mnt, to);
    OPS->unlock_node(&mnt, from);
    sleep_lock_give(&mnt.rename);
    went(rc, "a move of a directory");
}

/** What e2fsck says of the volume on the disk, which must be nothing. */
static void busy_judge(const char *when)
{
    int rc;
    const char *said = fsck(disk, "-fn", &rc);

    check(rc == 0, "%s: e2fsck says %d: %.300s", when, rc, said);
}

/**
 * A busy life of the volume: directories with files of many sizes in every
 * group, attributes in the inode and in a block, slow links, and a part of all
 * that removed, given other attributes and made anew; a directory moved into
 * others and back; and then all of it removed. `e2fsck` judges each of the two
 * unmounts, and at the end the volume has the free blocks and inodes it began
 * with.
 */
static void busy(const struct shape *s)
{
    void *dirs[DIRS];
    char name[16], target[200];
    uint64_t blocks, inodes;
    int i, pass;

    went(volume_mount(s->type, 0, ""), "the mount");
    if (!em) {
        return;
    }
    blocks = em->free_blocks;
    inodes = em->free_inodes;
    memset(target, 't', sizeof(target));
    target[sizeof(target) - 1] = 0;
    step = "fill";
    for (i = 0; i < DIRS; i++) {
        snprintf(name, sizeof(name), "d%d", i);
        OPS->lock_node(&mnt, mnt.root);
        went(OPS->mkdir(&mnt, mnt.root, name, 0755), "a mkdir");
        OPS->unlock_node(&mnt, mnt.root);
        went(OPS->lookup(&mnt, mnt.root, name, &dirs[i]), "a lookup");
        OPS->lock_node(&mnt, dirs[i]);
        went(OPS->symlink(&mnt, dirs[i], "slow", target), "a symlink");
        OPS->unlock_node(&mnt, dirs[i]);
    }
    for (pass = 0; pass < 2; pass++) {
        for (i = pass; i < BUSY; i += 1 + pass) {
            snprintf(name, sizeof(name), "f%d", i);
            name_make(dirs[i % DIRS], name, roll(8) ? roll(20000) : roll(BUSY_MOST));
            if (i % 3 != 0) {
                attr_give(dirs[i % DIRS], name, i % 3 == 1 ? 40 : 600);
            }
        }
        for (i = 1; i < BUSY && pass == 0; i += 2) {
            snprintf(name, sizeof(name), "f%d", i);
            if (i % 3 != 0) {
                attr_give(dirs[i % DIRS], name, i % 3 == 1 ? 700 : 30);
            }
            name_remove(dirs[i % DIRS], name, 0);
        }
        went(OPS->sync(&mnt), "a sync");
    }
    dir_move(mnt.root, dirs[0], "d1");
    dir_move(dirs[0], dirs[2], "d1");
    dir_move(dirs[2], mnt.root, "d1");
    for (i = 0; i < DIRS; i++) {
        OPS->put(&mnt, dirs[i]);
    }
    went(volume_unmount(), "the unmount");
    busy_judge("filled");
    step = "empty";
    went(volume_mount(s->type, 0, ""), "the second mount");
    for (i = 0; i < DIRS; i++) {
        snprintf(name, sizeof(name), "d%d", i);
        went(OPS->lookup(&mnt, mnt.root, name, &dirs[i]), "a lookup");
        name_remove(dirs[i], "slow", 0);
    }
    for (i = 0; i < BUSY; i++) {
        snprintf(name, sizeof(name), "f%d", i);
        name_remove(dirs[i % DIRS], name, 0);
    }
    for (i = 0; i < DIRS; i++) {
        OPS->put(&mnt, dirs[i]);
        snprintf(name, sizeof(name), "d%d", i);
        name_remove(mnt.root, name, 1);
    }
    went(OPS->sync(&mnt), "a sync");
    check(em->free_blocks == blocks && em->free_inodes == inodes,
          "%ld blocks and %ld inodes are lost", (long)(blocks - em->free_blocks),
          (long)(inodes - em->free_inodes));
    went(volume_unmount(), "the second unmount");
    busy_judge("emptied");
}

/** A busy life on each shape. */
static void busy_rows(void)
{
    int i;

    for (i = 0; i < FOURS; i++) {
        uint8_t *made = volume_make(&fours[i]);

        row_begin(made, fours[i].name);
        recording = 0;
        busy(&fours[i]);
        free(made);
    }
}

/* ---- volumes with checksums ---- */

/** The attribute block of the file `name` in the root, or 0. */
static uint64_t attrs_of(const char *name)
{
    void *node = 0;
    uint64_t at = 0;
    int rc = OPS->lookup(&mnt, mnt.root, name, &node);

    went(rc, "a lookup");
    if (rc == 0) {
        at = ((struct ext2_node *)node)->file_acl;
        OPS->put(&mnt, node);
    }
    return at;
}

/** Let the file `other` of the volume on the disk have the attribute block `at`
 * of a second file, as Linux does with two files whose attributes are the same
 * and this driver never does: debugfs names it there, and e2fsck counts who
 * names it and gives the file's own block back. */
static void attrs_share(const char *other, uint64_t at)
{
    const char *path = fix_path("judged.img");
    char request[64], out[2048];
    const char *argv[] = {host_tool_path("debugfs"), "-w", "-R", request, path, 0};
    uint64_t size;
    uint8_t *v;
    int rc;

    image_write(path, disk);
    snprintf(request, sizeof(request), "sif /%s file_acl %lu", other, (unsigned long)at);
    check(host_command(argv, 0, 0, out, sizeof(out)) == 0, "debugfs says %.200s", out);
    v = image_read(path, &size);
    (void)fsck(v, "-fy", &rc);
    free(v);
    check(rc == 1, "e2fsck repairs nothing: %d", rc);
    v = image_read(path, &size);
    disk_load(v);
    free(v);
}

/** Two files with one attribute block on a volume of `s`. One of them goes, or
 * with `change` gets another attribute: the count in the block goes down with
 * its checksum made anew, and the other file has its attributes. Then that one
 * goes too, with the block. */
static void shared_row(const struct shape *s, int change)
{
    uint8_t *made = volume_make(s);
    uint64_t at, blocks;

    row_begin(made, s->name);
    recording = 0;
    step = change ? "shared, changed" : "shared, removed";
    went(volume_mount(s->type, 0, ""), "the mount");
    blocks = em->free_blocks;
    name_make(mnt.root, "a", 100);
    attr_give(mnt.root, "a", 600);
    name_make(mnt.root, "b", 100);
    attr_give(mnt.root, "b", 600);
    at = attrs_of("a");
    check(at != 0 && at != attrs_of("b"), "each file has a block");
    went(volume_unmount(), "the unmount");
    attrs_share("b", at);
    at = at * (uint32_t)s->block + 4;
    check(rd32(disk + at) == 2, "%u files share the block", rd32(disk + at));
    went(volume_mount(s->type, 0, ""), "a mount");
    if (change) {
        attr_give(mnt.root, "b", 700);
        check(attrs_of("b") != attrs_of("a"), "the changed file has a block of its own");
    } else {
        name_remove(mnt.root, "b", 0);
    }
    went(volume_unmount(), "its unmount");
    check(rd32(disk + at) == 1, "%u files have the block", rd32(disk + at));
    busy_judge("one file left");
    went(volume_mount(s->type, 0, ""), "the last mount");
    name_remove(mnt.root, "a", 0);
    if (change) {
        name_remove(mnt.root, "b", 0);
    }
    went(OPS->sync(&mnt), "a sync");
    check(em->free_blocks == blocks, "%ld blocks are lost", (long)(blocks - em->free_blocks));
    went(volume_unmount(), "its unmount");
    busy_judge("none left");
    free(made);
}

/** A remount to write of a volume whose descriptor was damaged since it was
 * mounted to read, on the disk and not in the cache, stays read-only with the
 * counts it had, and writes once `e2fsck` has repaired it. */
static void damaged_later(const struct shape *s)
{
    uint8_t *made = volume_make(s), *gd;
    uint32_t inodes;
    int rc;

    row_begin(made, s->name);
    recording = 0;
    step = "damaged later";
    went(volume_mount(s->type, VFS_MS_RDONLY, ""), "a mount to read");
    inodes = em->free_inodes;
    gd = disk + (s->block == 1024 ? 2048 : s->block);
    gd[14] ^= 1; /* the free inodes of group 0 */
    rc = OPS->remount(&mnt, 0, "");
    check(rc == -EROFS && strstr(records, "stays read-only: a group descriptor is damaged") != 0,
          "a remount writable: %d: %s", rc, records);
    check(em->free_inodes == inodes, "a refused remount changed the count of free inodes");
    gd[14] ^= 1;
    went(OPS->remount(&mnt, 0, ""), "a remount writable once repaired");
    mnt.flags &= ~VFS_MS_RDONLY;
    name_make(mnt.root, "a", 5000);
    went(volume_unmount(), "the unmount");
    busy_judge("written");
    free(made);
}

/** A bitmap of the first group damaged on the disk, the one of blocks or with
 * `inodes` of inodes, takes the group out of use, and once `e2fsck` has mended
 * the volume under a mount to read, a remount to write has it in use again: the
 * next file is in it, and the removal of one there gives back what it had. */
static void damaged_mended(const struct shape *s, int inodes)
{
    uint8_t *made = volume_make(s), *mended, *gd;
    int count = inodes ? EXT2_GD_FREE_INODES : EXT2_GD_FREE_BLOCKS, rc;
    uint32_t had, bits;

    row_begin(made, s->name);
    recording = 0;
    step = inodes ? "inode bitmap mended" : "block bitmap mended";
    went(volume_mount(s->type, 0, ""), "the mount");
    name_make(mnt.root, "a", 50000);
    went(volume_unmount(), "the unmount");
    gd = disk + (s->block == 1024 ? 2048 : s->block);
    bits = inodes ? rd32(disk + SB + 40) : (uint32_t)s->group;
    disk[(unsigned long)rd32(gd + (inodes ? 4 : 0)) * s->block + bits / 8 - 1] ^= 0x80;
    went(volume_mount(s->type, 0, "errors=continue"), "a mount");
    had = ext2_gd_count(ext2_gd(em, 0), count);
    name_make(mnt.root, "b", 5000);
    check(strstr(records, inodes ? "inode bitmap" : "block bitmap") != 0, "nothing is said: %s",
          records);
    check(ext2_gd_count(ext2_gd(em, 0), count) == had, "the damaged group is in use");
    went(OPS->remount(&mnt, VFS_MS_RDONLY, ""), "a remount to read");
    mnt.flags |= VFS_MS_RDONLY;
    (void)fsck(disk, "-fy", &rc);
    check(rc == 1, "e2fsck -fy says %d", rc);
    mended = image_read(fix_path("judged.img"), &disk_bytes);
    memcpy(disk, mended, disk_bytes);
    free(mended);
    records[0] = 0;
    went(OPS->remount(&mnt, 0, ""), "a remount to write");
    mnt.flags &= ~VFS_MS_RDONLY;
    em->alloc_hint = em->first_data;
    had = ext2_gd_count(ext2_gd(em, 0), count);
    name_make(mnt.root, "c", 5000);
    check(ext2_gd_count(ext2_gd(em, 0), count) < had, "the mended group is not in use");
    had = ext2_gd_count(ext2_gd(em, 0), count);
    name_remove(mnt.root, "a", 0);
    check(ext2_gd_count(ext2_gd(em, 0), count) > had, "a removal gives nothing back");
    went(volume_unmount(), "the last unmount");
    busy_judge("mended");
    free(made);
}

static uint32_t name_ino(void *dir, const char *name, uint32_t *links);
static void debugfs_ask(uint8_t *v, const char *asks);
static void unread_make(void *dir, const char *name, int is_dir);

/** A file is open on a mount to read while `e2fsck` mends its count of links.
 * A remount to write is refused, since a store of the inode in memory would put
 * the wrong count back, and is made once the file is closed. */
static void changed_open(const struct shape *s)
{
    uint8_t *made = volume_make(s);
    void *node = 0;
    uint32_t ino, links;
    int rc;

    row_begin(made, s->name);
    recording = 0;
    step = "an open file mended";
    went(volume_mount(s->type, 0, ""), "the mount");
    name_make(mnt.root, "a", 5000);
    ino = name_ino(mnt.root, "a", &links);
    went(volume_unmount(), "the unmount");
    wr16(v_inode(disk, ino) + 26, 3);
    went(volume_mount(s->type, VFS_MS_RDONLY, ""), "a mount to read");
    went(OPS->lookup(&mnt, mnt.root, "a", &node), "the look-up");
    wr16(v_inode(disk, ino) + 26, 1);
    records[0] = 0;
    rc = OPS->remount(&mnt, 0, "");
    check(rc == -EUCLEAN && strstr(records, "in use and changed on the disk") != 0,
          "a remount to write with the file open: %d: %s", rc, records);
    check(em->mode == EXT2_MODE_RO && !v_needs(disk), "a refused remount left the mode %d",
          em->mode);
    OPS->put(&mnt, node);
    went(OPS->remount(&mnt, 0, ""), "a remount to write once it is closed");
    mnt.flags &= ~VFS_MS_RDONLY;
    name_remove(mnt.root, "a", 0);
    went(volume_unmount(), "the last unmount");
    busy_judge("removed");
    free(made);
}

/** A file whose tree has a leaf of its own is open on a mount to read, and the
 * run read last is kept with its inode. The leaf then has the blocks of the
 * first two runs the other way round, as `e2fsck` gives a file a new block for
 * one that two files had: the inode is as it was, and after a remount to write
 * a read goes by the leaf on the disk. */
static void changed_leaf(const struct shape *s)
{
    uint8_t *made = volume_make(s), *leaf, was[4];
    static uint8_t got[4096];
    void *node = 0, *open = 0;
    struct ext2_run run;
    uint32_t ino, i;

    row_begin(made, s->name);
    recording = 0;
    step = "a leaf changed";
    went(volume_mount(s->type, 0, ""), "the mount");
    name_make(mnt.root, "a", (uint32_t)s->block);
    went(OPS->lookup(&mnt, mnt.root, "a", &node), "the look-up");
    ino = ((struct ext2_node *)node)->ino;
    went(OPS->open(&mnt, node, 1, &open), "the open");
    for (i = 2; i < 14; i += 2) {
        OPS->lock_node(&mnt, node);
        went(OPS->write(&mnt, open, bytes + i * 100, (uint32_t)s->block, i * (uint32_t)s->block),
             "a write");
        OPS->unlock_node(&mnt, node);
    }
    OPS->release(&mnt, open);
    OPS->put(&mnt, node);
    went(volume_unmount(), "the unmount");
    went(volume_mount(s->type, VFS_MS_RDONLY, ""), "a mount to read");
    went(OPS->lookup(&mnt, mnt.root, "a", &node), "the look-up");
    went(OPS->open(&mnt, node, 0, &open), "the open");
    went(OPS->read(&mnt, open, got, (uint32_t)s->block, 0), "a read");
    check(memcmp(got, bytes, (size_t)s->block) == 0, "the first block reads wrong");
    OPS->lock_node(&mnt, node);
    went(ext2_map_find(em, node, 0, 1, &run), "a look at the map");
    OPS->unlock_node(&mnt, node);
    check(rd16(v_inode(disk, ino) + 40 + 6) == 1, "the tree has no leaf");
    leaf = disk + (unsigned long)rd32(v_inode(disk, ino) + 40 + 12 + 4) * (unsigned long)s->block;
    memcpy(was, leaf + 12 + 8, 4);
    memcpy(leaf + 12 + 8, leaf + 24 + 8, 4);
    memcpy(leaf + 24 + 8, was, 4);
    went(OPS->remount(&mnt, 0, ""), "a remount to write");
    mnt.flags &= ~VFS_MS_RDONLY;
    OPS->lock_node(&mnt, node);
    went(ext2_map_find(em, node, 0, 1, &run), "a look at the map");
    OPS->unlock_node(&mnt, node);
    check(run.phys == rd32(leaf + 12 + 8), "the map goes by the leaf as it was");
    went(OPS->read(&mnt, open, got, (uint32_t)s->block, 0), "a read");
    check(memcmp(got, bytes + 200, (size_t)s->block) == 0, "the file reads as it was");
    OPS->release(&mnt, open);
    OPS->put(&mnt, node);
    went(volume_unmount(), "the last unmount");
    busy_judge("read");
    free(made);
}

/** Set the size of the file "a" of the volume on the disk to `size` and mount
 * it with `flags`. What the look-up of the file says, with its node in `*node`.
 * */
static int large_opened(const struct shape *s, uint64_t size, uint32_t flags, void **node)
{
    char asks[64];

    snprintf(asks, sizeof(asks), "sif /a size %llu\n", (unsigned long long)size);
    debugfs_ask(disk, asks);
    records[0] = 0;
    went(volume_mount(s->type, flags, "errors=continue"), "a mount");
    *node = 0;
    return OPS->lookup(&mnt, mnt.root, "a", node);
}

/** A file of the largest size its map may have opens. One of a block more is
 * damaged on ext3 and ext4, and one of 2^63 bytes on ext2 too. On ext2 the
 * other opens and reads nothing past the limit: its 2^32nd block has the number
 * 0 in 32 bits, and must not give what the first has. It can be cut. */
static void large_file(const struct shape *s)
{
    static uint8_t page[4096];
    const uintptr_t frame = (uintptr_t)page;
    uint8_t *made = volume_make(s), got[16];
    int two = s->type == &vfs_ext2_type, rc, k;
    uint64_t limit, wraps = (uint64_t)s->block << 32;
    void *node, *open = 0;

    row_begin(made, s->name);
    recording = 0;
    step = "a large file";
    went(volume_mount(s->type, 0, ""), "the mount");
    name_make(mnt.root, "a", 5000);
    went(OPS->lookup(&mnt, mnt.root, "a", &node), "the look-up");
    limit = ext2_size_limit(em, node);
    OPS->put(&mnt, node);
    went(volume_unmount(), "the unmount");
    for (k = 0; k < 3; k++) {
        uint64_t size = k == 0   ? limit
                        : k == 1 ? (two ? wraps + 4096 : limit + (uint32_t)s->block)
                                 : (uint64_t)1 << 63;
        int opens = k == 0 || (k == 1 && two);

        rc = large_opened(s, size, VFS_MS_RDONLY, &node);
        check(rc == (opens ? 0 : -EIO), "a file of %llu bytes: %d", (unsigned long long)size, rc);
        check((strstr(records, "its size is past the largest") != 0) == !opens,
              "a file of %llu bytes: %.200s", (unsigned long long)size, records);
        if (rc == 0) {
            went(OPS->open(&mnt, node, 0, &open), "the open");
            check(OPS->read(&mnt, open, got, 16, 0) == 16 && memcmp(got, bytes, 16) == 0,
                  "the first bytes read wrong");
            rc = OPS->read(&mnt, open, got, 16, size - 100);
            check(rc == (k == 0 ? 16 : 0), "a read at the end of %llu bytes: %d",
                  (unsigned long long)size, rc);
            check(OPS->data_at(&mnt, open, wraps, wraps + 4096) == wraps + 4096,
                  "the file has data past the largest");
            memset(page, 1, sizeof(page));
            rc = OPS->read_frames(&mnt, open, 1, 1, &frame, 0);
            check(rc == 1 && memcmp(page, bytes + 4096, 5000 - 4096) == 0,
                  "the second page into a frame: %d", rc);
            if (wraps >> 12 <= 0xFFFFFFFFu) {
                rc = OPS->read_frames(&mnt, open, (uint32_t)(wraps >> 12), 1, &frame, 0);
                check(rc == 0, "a page past the largest into a frame: %d", rc);
            }
            OPS->release(&mnt, open);
            OPS->put(&mnt, node);
        }
        went(volume_unmount(), "its unmount");
    }
    went(two ? large_opened(s, limit + 8192, 0, &node) : large_opened(s, limit, 0, &node),
         "the look-up");
    went(OPS->open(&mnt, node, 1, &open), "the open");
    went(OPS->truncate(&mnt, open, 5000, 1), "a cut");
    OPS->release(&mnt, open);
    OPS->put(&mnt, node);
    went(volume_unmount(), "the last unmount");
    busy_judge("cut");
    free(made);
}

/** Whether block `b` of the volume `v` is taken in its group's bitmap. */
static int owner_taken(const uint8_t *v, uint32_t b)
{
    uint32_t bs = v_block(v), first = rd32(v + SB + 20), group = (b - first) / rd32(v + SB + 32);
    uint32_t size = rd32(v + SB + 96) & 0x80 ? rd16(v + SB + 254) : 32; /* 64bit */
    const uint8_t *desc = v + (uint64_t)(first + 1) * bs + group * size;
    uint32_t bit = (b - first) % rd32(v + SB + 32);

    return v[(uint64_t)rd32(desc) * bs + bit / 8] >> bit % 8 & 1;
}

/** Whether file `name` reads as `bytes` has it, at the six places `owner_rows`
 * wrote; the first error, or 1 for other bytes. */
static int owner_read(const char *name)
{
    void *node = 0, *open = 0;
    int i, rc = OPS->lookup(&mnt, mnt.root, name, &node);

    if (rc != 0) {
        return rc;
    }
    went(OPS->open(&mnt, node, 0, &open), "the open");
    for (i = 0; i < 6 && rc == 0; i++) {
        uint64_t at = (uint64_t)i * 2 * em->block_size;

        rc = OPS->read(&mnt, open, back, 100, at);
        rc = rc < 0 ? rc : rc != 100 || memcmp(back, bytes + at + (uint8_t)name[0], 100) != 0;
    }
    OPS->release(&mnt, open);
    OPS->put(&mnt, node);
    return rc;
}

/** What a look for `name` in the directory `dir` of the root says. */
static int owner_name(const char *dir, const char *name)
{
    void *d = 0, *node = 0;
    int rc = OPS->lookup(&mnt, mnt.root, dir, &d);

    if (rc != 0) {
        return rc;
    }
    rc = OPS->lookup(&mnt, d, name, &node);
    if (rc == 0) {
        OPS->put(&mnt, node);
    }
    OPS->put(&mnt, d);
    return rc;
}

/** On a volume with checksums whose file "b" was given the leaf of file "a",
 * and whose directory "e" the block of "d", the first of each is whole and the
 * second answers -EIO, whichever is read first, and a removal of "b" gives back
 * no block of "a". */
static void owner_rows(void)
{
    static const char *const names[] = {"a", "b"};
    int i, k, second;

    for (i = 0; i < 6; i++) {
        const struct shape *s = &fours[i / 2];
        uint8_t *made = volume_make(s);
        uint32_t inos[4], links;
        char asks[128];
        void *node = 0, *open = 0, *dir = 0;

        second = i & 1;
        row_begin(made, s->name);
        recording = 0;
        step = second ? "the second owner first" : "the first owner first";
        went(volume_mount(s->type, 0, ""), "the mount");
        for (k = 0; k < 2; k++) {
            int j;

            name_make(mnt.root, names[k], 0);
            went(OPS->lookup(&mnt, mnt.root, names[k], &node), "a lookup");
            went(OPS->open(&mnt, node, 1, &open), "the open");
            for (j = 0; j < 6; j++) {
                uint64_t at = (uint64_t)j * 2 * em->block_size;

                OPS->lock_node(&mnt, node);
                check(OPS->write(&mnt, open, bytes + at + (uint8_t)names[k][0], 100, at) == 100,
                      "a write");
                OPS->unlock_node(&mnt, node);
            }
            OPS->release(&mnt, open);
            OPS->put(&mnt, node);
            unread_make(mnt.root, k ? "e" : "d", 1);
            went(OPS->lookup(&mnt, mnt.root, k ? "e" : "d", &dir), "a lookup");
            name_make(dir, k ? "in-e" : "in-d", 0);
            OPS->put(&mnt, dir);
        }
        inos[0] = name_ino(mnt.root, "a", &links);
        inos[1] = name_ino(mnt.root, "b", &links);
        inos[2] = name_ino(mnt.root, "d", &links);
        inos[3] = name_ino(mnt.root, "e", &links);
        went(volume_unmount(), "the unmount");
        check(rd16(v_inode(disk, inos[0]) + 40 + 6) == 1, "the file's tree has no leaf");
        snprintf(asks, sizeof(asks), "sif <%u> block[4] %u\nsif <%u> block[5] %u\n", inos[1],
                 rd32(v_inode(disk, inos[0]) + 40 + 16), inos[3],
                 rd32(v_inode(disk, inos[2]) + 40 + 20));
        debugfs_ask(disk, asks);
        went(volume_mount(s->type, 0, "errors=continue"), "the second mount");
        for (k = 0; k < 4; k++) {
            int at = (k & 1) ^ second, rc;

            rc = k < 2 ? owner_read(names[at]) : owner_name(at ? "e" : "d", "in-d");
            check(rc == (at ? -EIO : 0), "%s %s: %d: %.200s", k < 2 ? "file" : "directory",
                  k < 2 ? names[at]
                  : at  ? "e"
                        : "d",
                  rc, records);
        }
        OPS->lock_node(&mnt, mnt.root);
        (void)OPS->unlink(&mnt, mnt.root, "b");
        OPS->unlock_node(&mnt, mnt.root);
        check(owner_read("a") == 0, "the first file after the removal of the second");
        (void)volume_unmount();
        for (k = 0; k < 6; k++) {
            uint32_t b = v_map(disk, inos[0], (uint32_t)k * 2);

            check(b != 0 && owner_taken(disk, b), "block %u of the first file was given back", b);
        }
        free(made);
    }
}

/** The rows of a file as large as its map allows and larger. */
static void large_rows(void)
{
    static const int four[] = {0, 1, FOUR_SUMLESS, 6};
    unsigned i;

    large_file(&plain[0]);
    large_file(&plain_small);
    large_file(&shapes[0]);
    large_file(&shapes[1]);
    for (i = 0; i < sizeof(four) / sizeof(four[0]); i++) {
        large_file(&fours[four[i]]);
    }
}

/** Whether the file "a" has the first `size` of `bytes`. */
static int unread_same(uint32_t size)
{
    void *node = 0, *open = 0;
    int32_t got;

    went(OPS->lookup(&mnt, mnt.root, "a", &node), "the look-up");
    went(OPS->open(&mnt, node, 0, &open), "the open");
    memset(back, 0, size);
    got = OPS->read(&mnt, open, back, size, 0);
    OPS->release(&mnt, open);
    OPS->put(&mnt, node);
    return got == (int32_t)size && memcmp(back, bytes, size) == 0;
}

/** A remount to write whose second reading of the volume `s` fails, since the
 * superblock is none by then, leaves a mount that reads on, and that is made to
 * write once the superblock is there again. */
static void changed_unread(const struct shape *s)
{
    uint8_t *made = volume_make(s);

    row_begin(made, s->name);
    recording = 0;
    step = "a superblock that is none";
    went(volume_mount(s->type, 0, ""), "the mount");
    name_make(mnt.root, "a", 300000);
    went(volume_unmount(), "the unmount");
    went(volume_mount(s->type, VFS_MS_RDONLY, ""), "the mount to read");
    check(unread_same(300000), "the file before the remount");
    disk[SB + 56] ^= 1;
    check(OPS->remount(&mnt, 0, "") == -EINVAL, "the remount is not refused: %.200s", records);
    check(unread_same(300000), "the file after a remount that was refused");
    disk[SB + 56] ^= 1;
    went(OPS->remount(&mnt, 0, ""), "the second remount");
    mnt.flags &= ~VFS_MS_RDONLY;
    check(unread_same(300000), "the file after the remount");
    name_make(mnt.root, "b", 5000);
    went(volume_unmount(), "the last unmount");
    busy_judge("the end");
    free(made);
}

/** The rows of a volume that somebody else changed under a mount to read, which
 * is then made to write. */
static void changed_rows(void)
{
    static const int four[] = {FOUR_SUMLESS, FOUR_SUMLESS + 1};
    int i;

    for (i = 0; i < 2; i++) {
        changed_open(&shapes[i]);
        changed_open(&fours[four[i]]);
        changed_leaf(&fours[four[i]]);
    }
    changed_unread(&plain[0]);
    changed_unread(&plain_small);
    changed_unread(&shapes[0]);
}

/** A volume whose descriptors say that every block and inode of a group is
 * free, more than there are: a removal counts none past the group's size, so
 * that the volume mounts again, and marks it for `e2fsck`. */
static void counts_wrong(const struct shape *s)
{
    uint8_t *made = volume_make(s), *gd;
    uint32_t g;

    row_begin(made, s->name);
    recording = 0;
    step = "wrong counts";
    went(volume_mount(s->type, 0, ""), "the mount");
    name_make(mnt.root, "a", 50000);
    attr_give(mnt.root, "a", 600);
    went(volume_unmount(), "the unmount");
    gd = disk + (s->block == 1024 ? 2048 : s->block);
    for (g = 0; g < rd32(disk + SB) / rd32(disk + SB + 40); g++, gd += rd16(disk + SB + 254)) {
        gd[12] = (uint8_t)s->group;
        gd[13] = (uint8_t)(s->group >> 8);
        gd[14] = (uint8_t)rd32(disk + SB + 40);
        gd[15] = 0;
    }
    went(volume_mount(s->type, 0, "errors=continue"), "a mount");
    name_remove(mnt.root, "a", 0);
    check(strstr(records, ": its free count is wrong: run e2fsck") != 0, "nothing is said: %s",
          records);
    went(volume_unmount(), "its unmount");
    check((rd16(disk + SB + 58) & 2) != 0, "the volume is not marked");
    went(volume_mount(s->type, 0, ""), "the mount after it");
    went(volume_unmount(), "the last unmount");
    free(made);
}

/** What checksums show, and what they would hide. */
static void sums_rows(void)
{
    int i;

    for (i = 0; i < 3; i++) {
        shared_row(&fours[i], i & 1);
        shared_row(&fours[i], !(i & 1));
        damaged_later(&fours[i]);
        damaged_mended(&fours[i], 0);
        damaged_mended(&fours[i], 1);
    }
    counts_wrong(&fours[FOUR_SUMLESS]);
}

/* ---- volumes of nearly 16 TiB, and of more ---- */

/* The blocks that a volume has past the place where a file has its own by
 * hand. */
#define FAR_ROOM 1000

/** The answer of the tool `argv`, with what it says in `said`, which has room
 * for 4,096 bytes. */
static int far_tool(const char *const argv[], char *said)
{
    said[0] = 0;
    return host_command(argv, 0, "/dev/null", said, 4096);
}

/** Move the bytes of file 0, one extent, to block `place` and those after it,
 * and have e2fsck make right what counts them, with the volume at `path`. */
static void far_move(const char *path, uint32_t ino, uint64_t place)
{
    const char *argv[] = {host_tool_path("e2fsck"), "-fy", path, 0};
    uint8_t *slot = v_inode(disk, ino);
    uint32_t from = rd32(slot + 60), count = rd16(slot + 56);
    char said[4096];
    int rc;

    check(rd16(slot + 40) == 0xF30A && rd16(slot + 42) == 1 && count < 1000,
          "file 0 has %u extents", rd16(slot + 42));
    memcpy(disk + place * 4096, disk + from * 4096ul, count * 4096ul);
    memset(disk + from * 4096ul, 0xEE, count * 4096ul);
    wr32(slot + 60, (uint32_t)place);
    wr16(slot + 58, (uint32_t)(place >> 32));
    check(bcache_invalidate(&dev) == 0, "a buffer is held");
    rc = far_tool(argv, said);
    check(rc == 1, "the moved file: e2fsck says %d: %.300s", rc, said);
}

/** Block `index` of the node `node` is at `place` or past it. */
static void far_at(const void *node, uint32_t index, uint64_t place)
{
    struct ext2_run run = {0};

    went(ext2_map_find(em, node, index, 1, &run), "a look-up of a block");
    check(run.phys >= place && run.phys < em->blocks, "block %u is block %lu of the volume", index,
          (unsigned long)run.phys);
}

/** Make the directory "d" on the mounted volume, with a file that has an
 * attribute block and one that is removed, and a file of so many extents that
 * its tree has a node. All but the attributes are at `place` or past it. */
static void far_names(uint64_t place)
{
    void *dir, *node;
    struct file f;
    uint32_t i;
    int rc;

    OPS->lock_node(&mnt, mnt.root);
    rc = OPS->mkdir(&mnt, mnt.root, "d", 0755);
    OPS->unlock_node(&mnt, mnt.root);
    rc = rc == 0 ? OPS->lookup(&mnt, mnt.root, "d", &dir) : rc;
    went(rc, "a mkdir");
    if (rc != 0) {
        return;
    }
    far_at(dir, 0, place);
    name_make(dir, "a", 100000);
    name_make(dir, "b", 100000);
    attr_give(dir, "b", 600);
    name_remove(dir, "a", 0);
    went(OPS->lookup(&mnt, dir, "b", &node), "a lookup");
    far_at(node, 0, place);
    OPS->put(&mnt, node);
    OPS->put(&mnt, dir);
    em->alloc_hint = place; /* the search for the attributes began at block 0 */
    went(file_create(&f, FILES), "a create");
    for (i = 0; i < 12; i++) {
        went(file_write(&f, i * 8192, 4096), "a write with holes");
    }
    went(file_sync(&f, 11 * 8192 + 4096), "an fsync");
    far_at(f.node, 22, place);
    check(rd16((uint8_t *)((struct ext2_node *)f.node)->block + 6) == 1, "the tree has no node");
    check((rd16((uint8_t *)((struct ext2_node *)f.node)->block + 20) != 0) == (place >> 32 != 0),
          "the tree's node is not where the file is");
    file_close(&f);
}

/** Remove what `far_names` made. */
static void far_empty(void)
{
    void *dir;

    went(OPS->lookup(&mnt, mnt.root, "d", &dir), "a lookup");
    name_remove(dir, "b", 0);
    OPS->put(&mnt, dir);
    name_remove(mnt.root, "d", 1);
    went(file_remove(FILES), "a removal");
}

/** Make the disk a sparse volume of every feature with `blocks` blocks, whose
 * path has room for `room` bytes at `path`. Whether this host can. */
static int far_make(uint64_t blocks, char *path, uint32_t room)
{
    static const char extended[] = "num_backup_sb=0,lazy_itable_init=1,lazy_journal_init=1";
    char size[32], said[4096];
    const char *make[] = {host_tool_path("mke2fs"),
                          "-qF",
                          "-text4",
                          "-I256",
                          "-m0",
                          "-Jsize=16",
                          "-b4096",
                          "-O",
                          "none," ALL ",sparse_super2",
                          "-E",
                          extended,
                          path,
                          size,
                          0};

    free(disk);
    free(in_journal);
    in_journal = 0;
    disk_bytes = blocks * 4096;
    disk = sparse_make(disk_bytes, path, room);
    if (!disk) {
        printf("far: this host has no such file: left out\n");
        return 0;
    }
    step = "make";
    recording = 0;
    memset(known, 0, sizeof(known));
    npromises = 0;
    dev.flags = BLOCK_FAULT_SAFE;
    dev.sector_count = disk_bytes / 512;
    check(bcache_invalidate(&dev) == 0, "a buffer is held");
    snprintf(size, sizeof(size), "%luK", (unsigned long)blocks * 4);
    check(far_tool(make, said) == 0, "mke2fs says %.300s", said);
    return 1;
}

/** Unmount, and hear what e2fsck says of the volume at `path`, which must be
 * nothing. */
static void far_judge(const char *path)
{
    const char *judge[] = {host_tool_path("e2fsck"), "-fn", path, 0};
    char said[4096];
    int rc;

    went(volume_unmount(), "the unmount");
    rc = far_tool(judge, said);
    check(rc == 0, "e2fsck says %d: %.300s", rc, said);
}

/** Write to the sparse volume `name` of `blocks` blocks. A file at its end
 * grows there, and names come; the power goes and the journal is replayed; and
 * the names go. `e2fsck` finds nothing then, and the file has its bytes. */
static void far_volume(const char *name, uint64_t blocks)
{
    const uint64_t place = blocks - FAR_ROOM;
    char path[128];
    struct file f;
    uint32_t ino;

    row = name;
    if (!far_make(blocks, path, sizeof(path))) {
        return;
    }
    went(volume_mount(&vfs_ext4_type, 0, ""), "the mount");
    if (em->mode != EXT2_MODE_RW) {
        check(0, "the mode is %d: %s", em->mode, records);
        went(volume_unmount(), "the unmount");
        sparse_free(disk, disk_bytes);
        disk = 0;
        return;
    }
    went(file_create(&f, 0), "a create");
    went(file_write(&f, 0, 60000), "a write");
    ino = ((struct ext2_node *)f.node)->ino;
    file_close(&f);
    went(volume_unmount(), "the unmount");
    far_move(path, ino, place);
    step = "write";
    went(volume_mount(&vfs_ext4_type, 0, ""), "the second mount");
    went(OPS->lookup(&mnt, mnt.root, "f0", &f.node), "a lookup");
    went(OPS->open(&mnt, f.node, 0, &f.open), "an open");
    went(file_write(&f, 60000, 300000), "a write");
    went(file_sync(&f, 360000), "an fsync");
    far_at(f.node, 359999 / 4096, place);
    file_close(&f);
    far_names(place);
    power_off = 1;
    went(volume_unmount(), "the unmount whose writes are lost");
    power_off = 0;
    check(v_needs(disk), "nothing is left to replay");
    step = "replay";
    went(volume_mount(&vfs_ext4_type, 0, ""), "the mount after the power went");
    files_judge(known, "after it");
    far_judge(path);
    step = "empty";
    went(volume_mount(&vfs_ext4_type, 0, ""), "the last mount");
    far_empty();
    files_judge(known, "after the removals");
    far_judge(path);
    sparse_free(disk, disk_bytes);
    disk = 0;
}

/** The largest volume whose blocks have numbers of 32 bits. */
static void far_rows(void)
{
    far_volume("2^32 - 1 blocks", 0xFFFFFFFFul);
    far_volume("2^32 blocks and more", 0x100000000ul + 8192);
    far_volume("17 TiB", (17ul << 28) + 4321);
}

/**
 * A mount after a stop: the volume as a stop in the middle of the work left it,
 * with commits to replay and an orphan, is mounted, worked on and unmounted,
 * and stopped at each write of that. Then again with a mount that only reads,
 * whose replay writes too.
 */
static void again_rows(void)
{
    int i, reads;

    for (i = 0; i < 2 * SHAPES; i++) {
        const struct shape *s = &shapes[i / 2];
        static const int sizes[FILES] = {-1, -1, 50000, -1, -1, -1, 100, -1, -1, -1};
        uint8_t *made = volume_make(s), *stopped = memory(disk_bytes);
        struct file f2, f3, f6;
        int rc;

        reads = i % 2;
        memset(known, 0, sizeof(known));
        row_begin(made, s->name);
        step = "a life to stop";
        went(volume_mount(s->type, 0, ""), "the mount");
        went(file_create(&f2, 2), "a create");
        went(file_write(&f2, 0, 50000), "a write");
        went(file_sync(&f2, 50000), "an fsync");
        went(file_create(&f3, 3), "a create");
        went(file_write(&f3, 0, 90000), "a write");
        went(file_sync(&f3, 90000), "an fsync");
        went(file_remove(3), "an unlink");
        went(OPS->sync(&mnt), "a sync");
        memcpy(stopped, disk, disk_bytes);
        file_close(&f2);
        file_close(&f3);
        (void)volume_unmount();
        known[3].may = 0;
        check(v_needs(stopped), "a stopped volume without the mark");
        row_begin(stopped, s->name);
        step = reads ? "mount to read" : "mount again";
        went(volume_mount(s->type, reads ? VFS_MS_RDONLY : 0, ""), "the mount");
        check(strstr(records, "journal: replayed: ") != 0, "no replay: %s", records);
        check((em->mode == EXT2_MODE_RW) == !reads, "the mode is %d", em->mode);
        if (reads) {
            check(!v_needs(disk) && rd32(v_journal(disk) + 28) == 0, "the marks stay");
        } else {
            marks_judge(1);
            step = "work again";
            went(file_create(&f6, 6), "a create");
            went(file_write(&f6, 0, 100), "a write");
            file_close(&f6);
            went(all_sync(sizes), "a sync");
        }
        step = "unmount again";
        rc = volume_unmount();
        went(rc, "the unmount");
        past_judge(stopped);
        free(stopped);
        free(made);
    }
}

static uint8_t *orphans_made(const struct shape *s);

/**
 * A volume whose log gives the journal other blocks: its first two changed
 * places in each image of the inode in a transaction. The mount replays it and
 * is refused, to write and to read, since the log it knows is no longer the
 * journal's.
 */
static void moved_rows(void)
{
    uint8_t *made = volume_make(&shapes[1]), *stopped = memory(disk_bytes);
    uint32_t at, i, n = 0, bs = v_block(made);
    struct file f;
    int rc;

    memset(known, 0, sizeof(known));
    row_begin(made, "moved");
    recording = 0;
    step = "a life to stop";
    went(volume_mount(&vfs_ext4_type, 0, ""), "the mount");
    went(file_create(&f, 0), "a create");
    went(file_write(&f, 0, 9000), "a write");
    went(file_sync(&f, 9000), "an fsync");
    memcpy(stopped, disk, disk_bytes);
    file_close(&f);
    went(volume_unmount(), "the unmount");
    at = (uint32_t)(v_inode(stopped, 8) - stopped) % bs;
    for (i = 1; v_map(stopped, 8, i) != 0; i++) {
        uint8_t *image = stopped + (uint64_t)v_map(stopped, 8, i) * bs + at, first[4];

        if (memcmp(image, v_inode(stopped, 8), 128) == 0) {
            memcpy(first, image + 40, 4);
            memcpy(image + 40, image + 44, 4);
            memcpy(image + 44, first, 4);
            n++;
        }
    }
    check(n > 0, "no transaction has the journal's inode");
    step = "a mount of it";
    for (i = 0; i < 2; i++) {
        disk_load(stopped);
        rc = volume_mount(&vfs_ext4_type, i ? VFS_MS_RDONLY : 0, "");
        check(rc == -EUCLEAN && strstr(records, "after its replay: it has other blocks") != 0,
              "the mount %s: %d: %s", i ? "to read" : "to write", rc, records);
        if (rc == 0) {
            (void)volume_unmount();
        }
    }
    free(stopped);
    free(made);
}

/** A volume to replay whose superblock gives the journal the inode that keeps
 * the blocks for later descriptors, here a copy of the journal's own: the mount
 * is refused before a byte of the disk changes. */
static void taken_rows(void)
{
    uint8_t *stopped = orphans_made(&shapes[0]);
    int rc;

    row = "taken";
    step = "a journal in the inode of another";
    memcpy(v_inode(stopped, 7), v_inode(stopped, 8), 256);
    wr32(stopped + SB + 224, 7);
    disk_load(stopped);
    rc = volume_mount(&vfs_ext3_type, 0, "");
    check(rc == -EUCLEAN && strstr(records, "its inode is one the volume has") != 0,
          "the mount: %d: %.300s", rc, records);
    check(memcmp(disk, stopped, disk_bytes) == 0, "the refused mount has written");
    if (rc == 0) {
        (void)volume_unmount();
    }
    free(stopped);
}

/** A volume whose superblock has files begin at the root's inode, which is then
 * named as an orphan of no bytes: the mount is refused before a byte of the
 * disk changes, and does not cut the root directory. */
static void first_rows(void)
{
    uint8_t *made = volume_make(&shapes[0]);
    int rc;

    row = "first";
    step = "files that begin at the root";
    wr32(made + SB + 84, 2);
    wr32(made + SB + 232, 2);
    wr32(v_inode(made, 2) + 4, 0);
    disk_load(made);
    rc = volume_mount(&vfs_ext3_type, 0, "");
    check(rc == -EINVAL && strstr(records, "refused: counts") != 0, "the mount: %d: %.300s", rc,
          records);
    if (rc == 0) {
        (void)volume_unmount();
    }
    check(memcmp(disk, made, disk_bytes) == 0, "the mount has written");
    check(v_map(disk, 2, 0) != 0, "the root directory has lost its block");
    free(made);
}

static int ended_late; /* the pairs of a replay's writes that ended in the other order */

/** The writes of the replay the row has on record, up to its first flush: in
 * the order they were sent they rise over the disk with no sector twice. The
 * sectors they wrote. */
static uint32_t rising_judge(void)
{
    uint32_t sectors = 0;
    int i, k;

    for (i = 0; i < events && past[i].bytes; i++) {
        for (k = 0; k < i; k++) {
            const struct event *a = past[k].sent < past[i].sent ? &past[k] : &past[i];
            const struct event *b = a == &past[k] ? &past[i] : &past[k];

            check(a->sent != b->sent && a->lba + a->count <= b->lba,
                  "sector %lu is sent after sector %lu", (unsigned long)b->lba,
                  (unsigned long)a->lba);
            ended_late += a == &past[i];
        }
        sectors += past[i].count;
    }
    check(i < events && i > 0, "%d writes, and no flush after them", i);
    return sectors;
}

/**
 * The writes of a replay: a log of many transactions that change the same
 * blocks is replayed by writes that rise over the disk and write each block
 * once; and with a cache that has room for a part of the log at a time, the
 * volume ends the same.
 */
static void replay_rows(void)
{
    static const struct shape *const kinds[] = {&shapes[0], &shapes[1], &fours[0], &fours[2]};
    static const uint32_t limits[] = {8192, BCACHE_MIN_BUFFERS};
    unsigned i, k;

    for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        const struct shape *s = kinds[i];
        uint8_t *made = volume_make(s), *stopped = memory(disk_bytes), *whole = memory(disk_bytes);
        struct file f;
        int n;

        row_begin(made, s->name);
        step = "a life to stop";
        went(volume_mount(s->type, 0, ""), "the mount");
        for (n = 2; n < FILES; n++) {
            went(file_create(&f, n), "a create");
            went(file_write(&f, 0, 3000), "a write");
            went(file_sync(&f, 3000), "an fsync");
            file_close(&f);
        }
        memcpy(stopped, disk, disk_bytes);
        (void)volume_unmount();
        for (k = 0; k < 2; k++) {
            unsigned transactions = 0, blocks = 0;
            const char *said;

            row_begin(stopped, s->name);
            step = k ? "a replay in a small cache" : "a replay";
            bcache_set_limit(limits[k]);
            went(volume_mount(s->type, VFS_MS_RDONLY, ""), "the mount");
            said = strstr(records, "journal: replayed: ");
            if (!said || sscanf(said, "journal: replayed: %u transactions, %u blocks",
                                &transactions, &blocks) != 2) {
                said = 0;
            }
            check(said && transactions >= FILES - 2, "%u transactions: %s", transactions, records);
            if (k == 0) {
                n = (int)rising_judge();
                check((uint32_t)n < blocks * (uint32_t)(s->block / 512),
                      "%d sectors written for %u blocks of the log", n, blocks);
                memcpy(whole, disk, disk_bytes);
            } else {
                check(memcmp(whole, disk, disk_bytes) == 0, "the volume is another");
            }
            went(volume_unmount(), "the unmount");
            bcache_set_limit(8192);
        }
        free(whole);
        free(stopped);
        free(made);
    }
    check(ended_late > 0, "void: every write ended in the order it was sent");
}

/* ---- the blocks held back ---- */

/** The blocks of the open file `f`, at most `most`, into `at`. Their number. */
static int file_blocks(const struct file *f, uint32_t *at, int most)
{
    const struct ext2_node *n = f->node;
    uint32_t i, count = (uint32_t)((n->size + em->block_size - 1) >> em->block_shift);
    int got = 0;

    for (i = 0; i < count && got < most; i++) {
        struct ext2_run run;

        if (ext2_map_find(em, n, i, 1, &run) == 0 && !(run.state & EXT2_RUN_HOLE)) {
            at[got++] = (uint32_t)run.phys;
        }
    }
    return got;
}

/** How many of the `n` blocks at `a` are among the `m` at `b`. */
static int blocks_shared(const uint32_t *a, int n, const uint32_t *b, int m)
{
    int i, k, same = 0;

    for (i = 0; i < n; i++) {
        for (k = 0; k < m; k++) {
            same += a[i] == b[k];
        }
    }
    return same;
}

static uint32_t freed[256], taken[256];
static int nfreed;
static struct file beside; /* made inside a commit */

/** Whether none of the blocks of `f`, `want` of them, is one of `freed`. */
static void apart_judge(const struct file *f, int want, const char *when)
{
    int n = file_blocks(f, taken, 256), same = blocks_shared(taken, n, freed, nfreed);

    check(n == want && same == 0, "%s: %d of %d blocks were freed and not committed", when, same,
          n);
}

/** Make a file in the transaction after the one that is being committed, whose
 * freed blocks are still held back. */
static void beside_make(void)
{
    check(em->journal->committing != 0, "no commit is under way");
    went(file_create(&beside, 7), "a create inside a commit");
    went(file_write(&beside, 0, 5 * 1024), "a write inside a commit");
    apart_judge(&beside, 5, "in the transaction after");
}

/** Fill the volume `made` with file 9, which no row judges, but for `left`
 * blocks, and put file 2 of 60 KiB on it. */
static uint8_t *volume_fill(const uint8_t *made, int left)
{
    struct file wide, f;
    uint8_t *full = memory(disk_bytes);
    uint32_t at = 0, len;

    row = "held";
    step = "fill";
    npromises = 0;
    disk_load(made);
    went(volume_mount(&vfs_ext3_type, 0, ""), "the mount");
    went(file_create(&f, 2), "a create");
    went(file_write(&f, 0, 60 * 1024), "a write");
    file_close(&f);
    went(file_create(&wide, FILES), "a create");
    memset(back, 0x11, sizeof(back));
    while (ext2_free_blocks(em) > (uint32_t)left) {
        len = ((uint32_t)ext2_free_blocks(em) - (uint32_t)left) * 1024;
        len = len > sizeof(back) ? sizeof(back) : len;
        OPS->lock_node(&mnt, wide.node);
        went(OPS->write(&mnt, wide.open, back, len, at), "a write");
        OPS->unlock_node(&mnt, wide.node);
        at += len;
    }
    file_close(&wide);
    went(volume_unmount(), "the unmount");
    memcpy(full, disk, disk_bytes);
    return full;
}

/**
 * Blocks that an operation took and gives back are given out again before the
 * commit, on the volume `full`: no file had them, and what the operation wrote
 * into them as a directory's is in no log. Each write is a stop, after which
 * the file that has them next has its own bytes.
 */
static void unnamed_row(const uint8_t *full)
{
    ext2_blk_t first = 0;
    struct ext2_meta m;
    struct ext2_tx tx;
    struct file f;
    int i, count, n;

    memset(known, 0, sizeof(known));
    known[2].may = known[2].must = 1;
    known[2].least = known[2].most = 60 * 1024;
    row_begin(full, "held");
    step = "take what an operation gave back";
    went(volume_mount(&vfs_ext3_type, 0, ""), "the mount");
    went(ext2_tx_begin(em, &tx, 12, 0), "a handle");
    count = ext2_alloc_run(em, em->first_data, EXT2_ALLOC_LOW, 4, &first);
    check(count > 0, "no block is taken: %d", count);
    for (i = 0; i < count; i++) {
        went(ext2_meta_get_node(em, META_DIR, mnt.root, first + (uint32_t)i, META_NEW, &m),
             "a new block");
        memset(m.data, 0x5A, em->block_size);
        went(ext2_meta_put(&m, 1), "a change of it");
        freed[i] = (uint32_t)first + (uint32_t)i;
    }
    nfreed = count;
    while (count > 0) {
        ext2_block_unwind(em, first + (uint32_t)--count);
    }
    ext2_tx_end(&tx);
    check(!ext2_held_any(em), "blocks that no file had are held back");
    ext2_count_blocks(em, 0, first);
    went(file_create(&f, 4), "a create");
    went(file_write(&f, 0, 5 * 1024), "a write");
    n = file_blocks(&f, taken, 256);
    check(n == 5 && blocks_shared(taken, n, freed, nfreed) == nfreed,
          "only %d of %d blocks given back are given out", blocks_shared(taken, n, freed, nfreed),
          nfreed);
    went(file_sync(&f, 5 * 1024), "an fsync");
    file_close(&f);
    step = "unmount";
    went(volume_unmount(), "the unmount");
    past_judge(full);
}

/**
 * A block freed is not given out in the same transaction, nor in the next while
 * the first commits, and is after the commit. The volume is so full that the
 * freed blocks are most of those there are, and a write that needs them waits
 * for the commit. Each write is a stop, after which the removed file, where it
 * is there again, has its own bytes.
 */
static void held_rows(void)
{
    uint8_t *made = volume_make(&shapes[0]), *full;
    struct file f, same, later, last;
    int n;

    memset(known, 0, sizeof(known));
    full = volume_fill(made, 24);
    memset(known, 0, sizeof(known));
    known[2].may = known[2].must = 1;
    known[2].least = known[2].most = 60 * 1024;
    row_begin(full, "held");
    step = "free";
    went(volume_mount(&vfs_ext3_type, 0, ""), "the mount");
    went(OPS->lookup(&mnt, mnt.root, name_of(2), &f.node), "a look-up");
    nfreed = file_blocks(&f, freed, 256);
    check(nfreed == 60, "the file has %d blocks", nfreed);
    OPS->put(&mnt, f.node);
    went(file_remove(2), "an unlink");
    check(ext2_held_any(em), "nothing is held back");
    step = "take in the same transaction";
    went(file_create(&same, 0), "a create");
    went(file_write(&same, 0, 5 * 1024), "a write");
    apart_judge(&same, 5, "in the same transaction");
    step = "take while it commits";
    in_commit = beside_make;
    went(OPS->sync(&mnt), "a sync");
    check(!in_commit, "no work inside the commit");
    step = "take after the commit";
    went(OPS->sync(&mnt), "a sync");
    check(!ext2_held_any(em), "blocks are held back after the commit");
    known[2].may = 0;
    promise();
    went(file_create(&later, 4), "a create");
    went(file_write(&later, 0, 40 * 1024), "a write");
    n = file_blocks(&later, taken, 256);
    check(n == 40 && blocks_shared(taken, n, freed, nfreed) > 20,
          "only %d of %d blocks were freed ones", blocks_shared(taken, n, freed, nfreed), n);
    step = "take what waits for a commit";
    went(file_sync(&later, 40 * 1024), "an fsync");
    file_close(&later);
    went(file_remove(4), "an unlink");
    went(file_create(&last, 5), "a create");
    n = file_write(&last, 0, 50 * 1024);
    check(n == 50 * 1024, "a write of blocks that wait for a commit: %d: %.200s", n, records);
    file_close(&last);
    file_close(&same);
    file_close(&beside);
    step = "unmount";
    went(volume_unmount(), "the unmount");
    past_judge(full);
    unnamed_row(full);
    free(full);
    free(made);
}

/** Change the places of the first block of the journal and of the block bitmap
 * of the first group, which is at `to`, in the volume `v` of 1 KiB blocks. */
static void journal_move(uint8_t *v, uint32_t to)
{
    uint8_t *gd = v + (uint64_t)(rd32(v + SB + 20) + 1) * 1024, keep[1024];
    uint32_t from = v_map(v, 8, 0);

    check(rd32(gd) == to, "the bitmap is at %u", rd32(gd));
    memcpy(keep, v + (uint64_t)from * 1024, 1024);
    memcpy(v + (uint64_t)from * 1024, v + (uint64_t)to * 1024, 1024);
    memcpy(v + (uint64_t)to * 1024, keep, 1024);
    wr32(gd, from);
    wr32(v_inode(v, 8) + 40, to);
    journal_find(v);
}

/**
 * A life with its stops on a volume of 1 KiB blocks whose journal begins in
 * the cache's buffer of the superblock, which writes it past the cache: no
 * write of the superblock puts back what the buffer has of the journal's own.
 */
static void near_rows(void)
{
    uint8_t *made = volume_make(&shapes[0]), was[4];
    const char *said;
    int rc;

    journal_move(made, 3);
    row = "near";
    said = fsck(made, "-fn", &rc);
    check(rc == 0, "e2fsck says %d: %.250s", rc, said);
    memcpy(was, v_journal(made) + 24, 4);
    memset(known, 0, sizeof(known));
    row_begin(made, "near");
    life(&vfs_ext3_type);
    check(memcmp(v_journal(disk) + 24, was, 4) != 0,
          "the log begins again at the number it had, which its old blocks have");
    past_judge(made);
    free(made);
}

static struct file late; /* closed by `late_close` */

/** The last close of a removed file by another process, while the journal
 * closes. */
static void late_close(void)
{
    check(em->log.ending && !em->journal, "the journal does not close yet");
    cpu_table[0].current = &rival;
    file_close(&late);
    cpu_table[0].current = &proc;
}

/**
 * Last puts at the end of a mount's writes. One of a removed file that comes
 * while the journal closes at a shutdown frees nothing, and leaves the file on
 * the volume for the next mount to end. One of a file with a change, made while
 * the final puts are held back, leaves its node to the settle, which stores it.
 */
static void late_rows(void)
{
    int i;

    for (i = 0; i < SHAPES; i++) {
        uint8_t *made = volume_make(&shapes[i]), *left = memory(disk_bytes);
        struct file kept;

        memset(known, 0, sizeof(known));
        row_begin(made, shapes[i].name);
        recording = 0;
        step = "a put held back";
        went(volume_mount(shapes[i].type, 0, ""), "the mount");
        went(file_create(&late, 0), "a create");
        went(file_write(&late, 0, 60000), "a write");
        went(file_create(&kept, 1), "a create");
        went(file_write(&kept, 0, 30000), "a write");
        ext2_em_close(em);
        ext2_em_hold(em);
        ((struct ext2_node *)kept.node)->unstored |= EXT2_MARKED;
        file_close(&kept);
        check(em->reap != 0, "no put was held back");
        went(ext2_nodes_settle(em, 1), "the settle");
        check(em->reap == 0 && em->writers == 0, "the settle passed a node over");
        ext2_em_open(em);
        known[1].must = 1;
        known[1].least = 30000;
        step = "a shutdown";
        went(file_remove(0), "an unlink of an open file");
        known[0].may = 0;
        went(OPS->sync(&mnt), "a sync");
        in_commit = late_close;
        went(OPS->shutdown(&mnt, 0), "the shutdown");
        check(!in_commit, "nothing was written as the journal closed");
        in_commit = 0;
        memcpy(left, disk, disk_bytes);
        ext2_em_open(em);
        ext2_em_reap(em);
        (void)volume_unmount();
        step = "after it";
        cut_judge(left, known, "the end");
        free(left);
        free(made);
    }
}

/** Memory that is short when a transaction begins is waited for: the change is
 * made, and the call that asks for it is not refused. */
static void memory_rows(void)
{
    uint8_t *made = volume_make(&shapes[0]);
    struct vfs_stat st;
    struct file f;
    int rc;

    memset(known, 0, sizeof(known));
    row_begin(made, "memory");
    step = "a transaction without memory";
    went(volume_mount(&vfs_ext3_type, 0, ""), "the mount");
    went(file_create(&f, 0), "a create");
    went(OPS->sync(&mnt), "a sync");
    memset(&st, 0, sizeof(st));
    st.mode = 0640;
    kheap_host_fail_in = 1;
    rc = OPS->setattr(&mnt, f.node, VFS_SET_MODE, &st);
    check(kheap_host_fail_in == 0, "no allocation failed");
    went(rc, "a change of the mode");
    file_close(&f);
    step = "unmount";
    went(volume_unmount(), "the unmount");
    free(made);
}

/* ---- an abort ---- */

/**
 * The life of a volume on a disk that fails one write or one flush, each in its
 * turn. A failure that the mount cannot go on from stops it, and nothing is
 * written in place from then on (`disk_write`). Whatever is on the disk after
 * the unmount is judged as a stop, with the marks that a replay needs.
 */
static void abort_rows(void)
{
    int i, stops = 0;
    long n, most;

    tolerant = 1;
    for (i = 0; i < SHAPES; i += 3) {
        uint8_t *made = volume_make(&shapes[i]);

        for (n = 0, most = 1; n < most; n++) {
            static char name[64];

            snprintf(name, sizeof(name), "%s, failure %ld", shapes[i].name, n);
            memset(known, 0, sizeof(known));
            row_begin(made, name);
            recording = 0;
            asked = 0;
            fail_at = n;
            failed = 0;
            life(shapes[i].type);
            most = failed ? n + 2 : 0;
            fail_at = -1;
            if (failed) {
                step = "after it";
                stops += v_needs(disk);
                cut_judge(disk, known, "the end");
            }
        }
        check(n > 60, "only %ld writes and flushes", n);
        free(made);
    }
    tolerant = 0;
    check(stops > 40, "only %d failures left a journal to replay", stops);
}

/** Have debugfs do the requests `asks`, one on a line, to the volume `v` in its
 * place. */
static void debugfs_ask(uint8_t *v, const char *asks)
{
    const char *path = fix_path("marked.img"), *file = fix_path("marks");
    const char *argv[] = {host_tool_path("debugfs"), "-w", "-f", file, path, 0};
    static char out[4096];
    uint64_t bytes;
    uint8_t *made;
    void *f = fopen(file, "w");

    if (!f) {
        printf("ext2_journal_hosttest: %s did not open\n", file);
        exit(1);
    }
    fputs(asks, f);
    fclose(f);
    image_write(path, v);
    if (host_command(argv, 0, "/dev/null", out, sizeof(out)) != 0) {
        printf("ext2_journal_hosttest: debugfs failed: %s\n", out);
        exit(1);
    }
    made = image_read(path, &bytes);
    memcpy(v, made, disk_bytes);
    free(made);
}

/** Set the error bit in the superblock of the volume `v`, in its place, and
 * `count` errors with a first and a last one, each at a time, an inode, a block
 * and a line of its own. The last is past 2106, so that its time has a high
 * byte, which lies apart from the rest. */
static void debugfs_error(uint8_t *v, int count)
{
    char asks[1024];

    snprintf(asks, sizeof(asks),
             "ssv state 3\nssv error_count %d\nssv first_error_time 20011122334455\n"
             "ssv first_error_ino 12\nssv first_error_block 3456\nssv first_error_line 78\n"
             "ssv last_error_time 21501122334455\nssv last_error_ino 13\n"
             "ssv last_error_block 6543\nssv last_error_line 87\n",
             count);
    debugfs_ask(v, asks);
}

extern void (*rtc_hook)(void); /* called by the next `rtc_realtime` */

/** The volume `made` of the shape `s`, which is freed, as it is once it has
 * stopped with files 0 and 1 removed and open, two orphans. The disk has its
 * size. */
static uint8_t *orphans_left(uint8_t *made, const struct shape *s)
{
    uint8_t *stopped = memory(disk_bytes);
    struct file f[2];
    int i;

    memset(known, 0, sizeof(known));
    row_begin(made, s->name);
    recording = 0;
    step = "a life to stop";
    went(volume_mount(s->type, 0, ""), "the mount");
    for (i = 0; i < 2; i++) {
        went(file_create(&f[i], i), "a create");
        went(file_write(&f[i], 0, 90000), "a write");
        went(file_sync(&f[i], 90000), "an fsync");
        went(file_remove(i), "an unlink");
        known[i].may = 0;
    }
    went(OPS->sync(&mnt), "a sync");
    memcpy(stopped, disk, disk_bytes);
    file_close(&f[0]);
    file_close(&f[1]);
    went(volume_unmount(), "the unmount");
    free(made);
    return stopped;
}

/** `orphans_left` of a new volume. */
static uint8_t *orphans_made(const struct shape *s)
{
    return orphans_left(volume_make(s), s);
}

static int abort_in; /* the removals of a mount up to the one inside which its journal stops */

/** Stop the journal, as its thread does after a commit that failed. The clock
 * is read for the time an inode is deleted at. */
static void ends_abort(void)
{
    struct ext2_mount *now = mnt.priv;

    if (now && now->journal && --abort_in == 0) {
        jbd2_abort(now->journal, -EIO);
    } else {
        rtc_hook = ends_abort;
    }
}

/**
 * A mount under `errors=continue` whose journal stops while it ends one orphan
 * or the other is refused, with no orphan called damaged for it, and never
 * answers 0 for a mount that has failed. The next mount writes.
 */
static void ends_failed(const struct shape *s)
{
    uint8_t *stopped = orphans_made(s);
    int i, rc;

    for (i = 1; i <= 2; i++) {
        row = s->name;
        step = "a mount that ends orphans";
        disk_load(stopped);
        abort_in = i;
        rtc_hook = ends_abort;
        rc = volume_mount(s->type, 0, "errors=continue");
        check(abort_in == 0, "the journal did not stop");
        check(rc == -EIO, "the mount: %d: %.300s", rc, records);
        check(!strstr(records, "orphan inode"), "an orphan is called bad: %.300s", records);
        rtc_hook = 0;
        if (rc == 0) {
            (void)volume_unmount();
        }
        step = "the next mount";
        went(volume_mount(s->type, 0, ""), "the mount");
        check(em->mode == EXT2_MODE_RW, "it does not write: %.300s", records);
        went(volume_unmount(), "its unmount");
    }
    free(stopped);
}

/** The orphans of a stop, ended by a mount that meets a failure. */
static void ends_rows(void)
{
    ends_failed(&shapes[0]);
    ends_failed(&shapes[2]);
}

/** The write-back of what the last commit changed, of which the disk refuses
 * the first write. */
static void beside_write(void)
{
    asked = 0;
    fail_at = 0;
    failed = 0;
    (void)bcache_sync(&dev);
    fail_at = -1;
}

/**
 * A block of the volume's own that waited in the cache for the write to its
 * place fails to be written while a file loses its name, between the removal of
 * the entry and the change of the inode. The mount refuses the rest of the
 * call's changes, so what its handle has made is half of an unlink, and the
 * next commit must leave it out: the volume is as the last commit left it, with
 * the file.
 */
static void half_rows(void)
{
    static const int sizes[FILES] = {3000, 9000, -1, -1, -1, -1, -1, -1, -1, -1};
    int i;

    for (i = 0; i < SHAPES; i++) {
        uint8_t *made = volume_make(&shapes[i]);
        struct file f, other;

        memset(known, 0, sizeof(known));
        row_begin(made, "half");
        recording = 0;
        went(volume_mount(shapes[i].type, 0, ""), "the mount");
        went(file_create(&f, 0), "a create");
        went(file_write(&f, 0, 3000), "a write");
        file_close(&f);
        went(file_create(&other, 1), "a create");
        went(file_write(&other, 0, 9000), "a write");
        went(all_sync(sizes), "a sync");
        step = "a write fails in an unlink";
        tolerant = 1;
        rtc_hook = beside_write;
        (void)file_remove(0);
        check(!rtc_hook && failed && mnt.write_error, "void: no write failed");
        known[0].must = 1; /* nothing after the last sync is on the disk */
        check(jbd2_sync(em->journal) != 0, "half of an unlink is committed: %.300s", records);
        file_close(&other);
        (void)volume_unmount();
        dev.flags &= ~(uint32_t)BLOCK_WRITE_FAILED;
        step = "after it";
        cut_judge(disk, known, "the end");
        tolerant = 0;
        free(made);
    }
}

extern void (*host_spin_hook)(struct spinlock *lock); /* called before each take of a lock */
extern int host_spin_held;                            /* the locks held now */

static uint64_t unread_next[2]; /* the sectors `unread_turn` makes unreadable */
static int unread_in;           /* the takes of a lock until it does */

/** Give every clean buffer back at the take of a lock whose turn it is, and
 * have the reads of `unread_next` fail from there on. */
static void unread_turn(struct spinlock *lock)
{
    uint32_t freed = 0;

    (void)lock;
    if (host_spin_held || --unread_in > 0) {
        return;
    }
    host_spin_hook = 0;
    (void)bcache_shrink(bcache_resident(), 0, &freed);
    memcpy(unread, unread_next, sizeof(unread));
}

/** The inode `name` in `dir` leads to, with its link count in `*links`, or 0
 * for none. */
static uint32_t name_ino(void *dir, const char *name, uint32_t *links)
{
    void *node = 0;
    uint32_t ino = 0;

    *links = 0;
    if (OPS->lookup(&mnt, dir, name, &node) == 0 && node) {
        ino = ((struct ext2_node *)node)->ino;
        *links = ((struct ext2_node *)node)->nlink;
        OPS->put(&mnt, node);
    }
    return ino;
}

/** Make `name` in `dir`, an empty file or a directory with `is_dir`. */
static void unread_make(void *dir, const char *name, int is_dir)
{
    if (is_dir) {
        OPS->lock_node(&mnt, dir);
        went(OPS->mkdir(&mnt, dir, name, 0755), "a mkdir");
        OPS->unlock_node(&mnt, dir);
    } else {
        name_make(dir, name, 0);
    }
}

/** Give the file `node` long names in `dir` until that has `blocks` blocks. */
static void unread_fill(void *dir, void *node, uint32_t blocks)
{
    static int made;
    char name[204];
    int rc = 0;

    memset(name, 'n', sizeof(name) - 1);
    name[sizeof(name) - 1] = 0;
    OPS->lock_node(&mnt, dir);
    while (rc == 0 && ((struct ext2_node *)dir)->size < (uint64_t)blocks * em->block_size) {
        snprintf(name, 8, "%07d", ++made);
        name[7] = 'n';
        rc = OPS->link(&mnt, dir, name, node);
    }
    OPS->unlock_node(&mnt, dir);
    went(rc, "a link");
}

/** The index of the block of `dir` that has `name`. */
static uint32_t name_block(void *dir, const char *name)
{
    struct ext2_scan sc;
    uint32_t at = 0, prev;

    OPS->lock_node(&mnt, dir);
    check(ext2_dir_find(em, dir, name, &at, &prev, &sc) == 1, "%s is not there", name);
    OPS->unlock_node(&mnt, dir);
    return at >> em->block_shift;
}

/* What the renames of `unread_rename` cannot read, and the volume for each. */
enum { UNREAD_BLOCK, UNREAD_INDEX, UNREAD_MAP };
static const struct shape unread_kinds[] = {
    {"no index", 4096, 10, "^resize_inode,^dir_index", &vfs_ext3_type},
    {"an index", 4096, 10, "^resize_inode", &vfs_ext3_type},
    {"a pointer block", 4096, 10, "^resize_inode,^dir_index", &vfs_ext3_type}};

/** Put "from" and a file or a directory of the name returned in two blocks of
 * `dir`, beside the names of `node`: the first two, two leaves of an index, or
 * two that a pointer block maps, as `what` says. */
static const char *unread_names(void *dir, void *node, int what, int is_dir)
{
    static char to[16];
    int i;

    if (what == UNREAD_MAP) {
        unread_fill(dir, node, 13);
    }
    unread_make(dir, "from", is_dir);
    unread_fill(dir, node, what == UNREAD_MAP ? 14 : 2);
    for (i = 0; i < 50; i++) {
        snprintf(to, sizeof(to), "to%d", i);
        unread_make(dir, to, is_dir);
        if (name_block(dir, to) != name_block(dir, "from")) {
            break;
        }
        name_remove(dir, to, is_dir);
    }
    check(i < 50, "no name in another block than the old one's");
    return to;
}

/** Note as `unread_next` what `what` names in `dir`: the block of "from", with
 * the root of the index too, or the pointer block. */
static void unread_choose(void *dir, int what)
{
    uint32_t ino = ((struct ext2_node *)dir)->ino;

    unread_next[0] = what == UNREAD_MAP ? rd32(v_inode(disk, ino) + 40 + 48)
                                        : v_map(disk, ino, name_block(dir, "from"));
    unread_next[1] = what == UNREAD_INDEX ? v_map(disk, ino, 0) : 0;
    unread_next[0] *= em->block_size / 512;
    unread_next[1] *= em->block_size / 512;
}

/** Mount a volume made for `what` with the names of `unread_names` in its
 * directory "d", held as `*dir`, beside those of `*node`, held too. Returns the
 * name beside "from", and the volume in `*made`. */
static const char *unread_begin(int what, int is_dir, uint8_t **made, void **dir, void **node)
{
    *made = volume_make(&unread_kinds[what]);
    memset(known, 0, sizeof(known));
    row_begin(*made, unread_kinds[what].name);
    recording = 0;
    went(volume_mount(unread_kinds[what].type, 0, ""), "the mount");
    unread_make(mnt.root, "d", 1);
    unread_make(mnt.root, "f", 0);
    went(OPS->lookup(&mnt, mnt.root, "d", dir), "a lookup");
    went(OPS->lookup(&mnt, mnt.root, "f", node), "a lookup");
    return unread_names(*dir, *node, what, is_dir);
}

/** Give back what `unread_begin` gave and judge the volume. */
static void unread_end(uint8_t *made, void *dir, void *node)
{
    OPS->put(&mnt, node);
    if (dir) {
        OPS->put(&mnt, dir);
    }
    went(volume_unmount(), "the unmount");
    busy_judge("the end");
    free(made);
}

/** Rename "from" in `dir` to `name`, or exchange the two with `swap`, while
 * what `what` names cannot be read from take `k` of a lock on. All is on the
 * disk before. The rename's answer. */
static int unread_try(void *dir, const char *name, int what, int swap, int k)
{
    int rc;

    went(OPS->sync(&mnt), "a sync");
    went(bcache_sync(&dev), "a write-back");
    unread_choose(dir, what);
    unread_in = k;
    host_spin_hook = unread_turn;
    OPS->lock_node(&mnt, dir);
    rc = swap ? OPS->rename_flags(&mnt, dir, "from", dir, name, VFS_RENAME_EXCHANGE)
              : OPS->rename(&mnt, dir, "from", dir, name);
    OPS->unlock_node(&mnt, dir);
    host_spin_hook = 0;
    memset(unread, 0, sizeof(unread));
    return rc;
}

/** Take from `dir` the name `name` of a directory that has another, and lower
 * its count, as e2fsck would. */
static void unread_mend(void *dir, const char *name)
{
    struct ext2_node *node = 0;
    struct ext2_scan sc;
    struct ext2_tx tx;
    uint32_t at, prev;

    went(OPS->lookup(&mnt, dir, name, (void **)&node), "a lookup");
    OPS->lock_node(&mnt, dir);
    OPS->lock_node(&mnt, node);
    check(ext2_dir_find(em, dir, name, &at, &prev, &sc) == 1, "%s is not there", name);
    went(ext2_tx_begin(em, &tx, 8, 0), "a handle");
    went(ext2_dir_remove_at(em, dir, at, prev, &sc, 0), "a removal");
    ext2_node_nlink_set(node, node->nlink - 1);
    went(ext2_inode_store(em, node), "a store");
    ext2_tx_end(&tx);
    OPS->unlock_node(&mnt, node);
    OPS->unlock_node(&mnt, dir);
    OPS->put(&mnt, node);
}

/**
 * Rename "from", a directory with `is_dir`, to a name in another block of its
 * directory, and `over` another of that name. What `what` names cannot be read
 * from one take of a lock on, each in its turn. The rename is done, or fails
 * with the read's error and leaves each name as it was; some fail with the new
 * name written, which the next commit shows, since it has their two changes of
 * that name's block. Where the pointer block cannot be read a new name that was
 * free cannot be taken back, and both stay with a count for each: a removal of
 * one leaves a file to the other, and a directory has neither removed.
 */
static void unread_rename(int what, int is_dir, int over)
{
    uint32_t was, other, from, to, links, had;
    int k, rc = -EIO, back = 0, twice = 0;
    const char *name;
    uint8_t *made;
    void *dir = 0, *node = 0;

    step = is_dir ? "a directory's rename" : "a file's rename";
    name = unread_begin(what, is_dir, &made, &dir, &node);
    if (!over) {
        name_remove(dir, name, is_dir);
    }
    was = name_ino(dir, "from", &had);
    other = name_ino(dir, name, &links);
    for (k = 1; rc != 0 && k < 4000; k++) {
        long before;

        rc = unread_try(dir, name, what, 0, k);
        before = written;
        went(OPS->sync(&mnt), "a sync");
        back += rc != 0 && written != before;
        from = name_ino(dir, "from", &links);
        to = name_ino(dir, name, &links);
        if (what == UNREAD_MAP && !over && rc == -EIO && from == was && to == was) {
            check(links == had + 1, "turn %d: two names and a count of %u", k, links);
            twice++;
            if (is_dir) {
                rc = name_removal(dir, name, 1);
                check(rc == -EIO && name_ino(dir, "from", &links) == was,
                      "turn %d: rc %d for an rmdir of one of two names", k, rc);
                unread_mend(dir, name);
                rc = -EIO;
            } else {
                name_remove(dir, name, 0);
            }
            to = name_ino(dir, name, &links);
            from = name_ino(dir, "from", &links);
            check(links == had, "turn %d: one name and a count of %u", k, links);
        }
        check(rc == 0 ? from == 0 && to == was : rc == -EIO && from == was && to == other,
              "turn %d: rc %d, inode %u under the old name, %u under the new", k, rc, from, to);
    }
    check(rc == 0 && back > 0 && (what != UNREAD_MAP || over || twice > 0),
          "rc %d after %d turns, %d with the new name written, %d with both", rc, k, back, twice);
    unread_end(made, dir, node);
}

/**
 * Exchange "from" with the file of another block of its directory, as
 * `unread_rename` renames it. The exchange is done, or fails with the read's
 * error and leaves each name as it was.
 */
static void unread_exchange(int what)
{
    uint32_t was, other, from, to, links;
    int k, rc = -EIO;
    const char *name;
    uint8_t *made;
    void *dir = 0, *node = 0;

    step = "an exchange";
    name = unread_begin(what, 0, &made, &dir, &node);
    was = name_ino(dir, "from", &links);
    other = name_ino(dir, name, &links);
    for (k = 1; rc != 0 && k < 4000; k++) {
        rc = unread_try(dir, name, what, 1, k);
        from = name_ino(dir, "from", &links);
        to = name_ino(dir, name, &links);
        check(rc == 0 ? from == other && to == was : rc == -EIO && from == was && to == other,
              "turn %d: rc %d, inode %u under the first name, %u under the second", k, rc, from,
              to);
    }
    check(rc == 0, "rc %d after %d turns", rc, k);
    unread_end(made, dir, node);
}

/** The inode that `..` of the directory `d` names. */
static uint32_t unread_parent(struct ext2_node *d)
{
    struct ext2_scan sc;
    uint32_t at, prev;
    int rc;

    OPS->lock_node(&mnt, d);
    rc = ext2_dir_find(em, d, "..", &at, &prev, &sc);
    OPS->unlock_node(&mnt, d);
    check(rc == 1, "a look for '..': %d", rc);
    return rc == 1 ? sc.ino : 0;
}

/**
 * Move the directory "from" of "a" to the name "to" of "b", which is free, or
 * with `how` 1 an empty directory, or with 2 one to exchange. The map of "from"
 * has a leaf, and neither that nor the block of "a" can be read from one take
 * of a lock on, each in its turn. The move is done, or fails with the read's
 * error, and each directory's `..` names the parent that has its name.
 */
static void unread_move(int how)
{
    static const char *const hows[] = {"a move", "a move over another", "an exchange of parents"};
    const struct shape *s = &fours[8];
    uint8_t *made = volume_make(s);
    void *a = 0, *b = 0, *n = 0, *other = 0, *beside = 0, *f = 0;
    uint32_t links, i, from, to, was, had, ups[2];
    int k, rc = -EIO, undone = 0;

    memset(known, 0, sizeof(known));
    row_begin(made, s->name);
    recording = 0;
    step = hows[how];
    went(volume_mount(s->type, 0, ""), "the mount");
    unread_make(mnt.root, "a", 1);
    unread_make(mnt.root, "b", 1);
    unread_make(mnt.root, "beside", 1);
    unread_make(mnt.root, "f", 0);
    went(OPS->lookup(&mnt, mnt.root, "a", &a), "a lookup");
    went(OPS->lookup(&mnt, mnt.root, "b", &b), "a lookup");
    went(OPS->lookup(&mnt, mnt.root, "beside", &beside), "a lookup");
    went(OPS->lookup(&mnt, mnt.root, "f", &f), "a lookup");
    unread_make(a, "from", 1);
    went(OPS->lookup(&mnt, a, "from", &n), "a lookup");
    if (how != 0) {
        unread_make(b, "to", 1);
        went(OPS->lookup(&mnt, b, "to", &other), "a lookup");
    }
    for (i = 2; i < 12; i++) {
        unread_fill(n, f, i);
        unread_fill(beside, f, i);
    }
    went(OPS->sync(&mnt), "a sync");
    went(bcache_sync(&dev), "a write-back");
    was = ((struct ext2_node *)n)->ino;
    had = name_ino(b, "to", &links);
    unread_next[0] = rd32(v_inode(disk, was) + 40 + 16);
    unread_next[1] = v_map(disk, ((struct ext2_node *)a)->ino, 0);
    check(rd16(v_inode(disk, was) + 40 + 6) == 1, "the directory's tree has no leaf");
    unread_next[0] *= em->block_size / 512;
    unread_next[1] *= em->block_size / 512;
    for (k = 1; rc != 0 && k < 4000; k++) {
        long before = written;

        went(OPS->sync(&mnt), "a sync");
        went(bcache_sync(&dev), "a write-back");
        undone += rc != 0 && k > 1 && written != before;
        records[0] = 0;
        unread_in = k;
        host_spin_hook = unread_turn;
        OPS->lock_node(&mnt, a);
        OPS->lock_node(&mnt, b);
        sleep_lock_take(&mnt.rename);
        rc = how == 2 ? OPS->rename_flags(&mnt, a, "from", b, "to", VFS_RENAME_EXCHANGE)
                      : OPS->rename(&mnt, a, "from", b, "to");
        sleep_lock_give(&mnt.rename);
        OPS->unlock_node(&mnt, b);
        OPS->unlock_node(&mnt, a);
        host_spin_hook = 0;
        memset(unread, 0, sizeof(unread));
        from = name_ino(a, "from", &links);
        to = name_ino(b, "to", &links);
        ups[0] = unread_parent(n);
        ups[1] = how == 2 ? unread_parent(other) : 0;
        check(rc == 0 ? from == (how == 2 ? had : 0) && to == was
                      : rc == -EIO && from == was && to == had,
              "turn %d: rc %d, inode %u under the old name, %u under the new", k, rc, from, to);
        check(ups[0] == ((struct ext2_node *)(rc == 0 ? b : a))->ino &&
                  (how != 2 || ups[1] == ((struct ext2_node *)(rc == 0 ? a : b))->ino),
              "turn %d: rc %d, '..' of the first is %u, of the other %u: %.200s", k, rc, ups[0],
              ups[1], records);
    }
    check(rc == 0 && undone > 0, "rc %d after %d turns, %d undone", rc, k, undone);
    if (other) {
        OPS->put(&mnt, other);
    }
    OPS->put(&mnt, n);
    OPS->put(&mnt, beside);
    OPS->put(&mnt, b);
    OPS->put(&mnt, a);
    unread_end(made, 0, f);
}

/** Rename each of many long names of a file in one directory with an index,
 * whose blocks split as it grows, so that the new name of some moves the old
 * one to another block: each rename is done all the same. */
static void split_renames(void)
{
    uint8_t *made = volume_make(&shapes[1]);
    char from[204], to[204];
    void *dir = 0, *node = 0;
    uint32_t links, i;

    memset(known, 0, sizeof(known));
    row_begin(made, "a split");
    recording = 0;
    step = "a rename";
    went(volume_mount(shapes[1].type, 0, ""), "the mount");
    unread_make(mnt.root, "d", 1);
    unread_make(mnt.root, "f", 0);
    went(OPS->lookup(&mnt, mnt.root, "d", &dir), "a lookup");
    went(OPS->lookup(&mnt, mnt.root, "f", &node), "a lookup");
    memset(from, 'a', sizeof(from) - 1);
    memset(to, 'b', sizeof(to) - 1);
    from[sizeof(from) - 1] = to[sizeof(to) - 1] = 0;
    for (i = 0; i < 300; i++) {
        snprintf(from, 8, "%07u", i);
        snprintf(to, 8, "%07u", i);
        from[7] = to[7] = '-';
        OPS->lock_node(&mnt, dir);
        went(OPS->link(&mnt, dir, from, node), "a link");
        went(OPS->rename(&mnt, dir, from, dir, to), "the rename");
        OPS->unlock_node(&mnt, dir);
        check(name_ino(dir, from, &links) == 0 && name_ino(dir, to, &links) != 0 && links == i + 2,
              "name %u: a count of %u", i, links);
    }
    OPS->put(&mnt, node);
    OPS->put(&mnt, dir);
    went(volume_unmount(), "the unmount");
    busy_judge("the end");
    free(made);
}

/** `unread_rename` of a file and of a directory, to a free name and over
 * another, in a directory without an index and in one with it, and where the
 * pointer block goes; `unread_exchange` in each of the three; `unread_move` in
 * its three ways; and `split_renames`. */
static void unread_rows(void)
{
    int i;

    for (i = 0; i < 8; i++) {
        unread_rename(i >> 2, i & 1, i >> 1 & 1);
    }
    for (i = 0; i < 4; i++) {
        unread_rename(UNREAD_MAP, i & 1, i >> 1);
    }
    for (i = UNREAD_BLOCK; i <= UNREAD_MAP; i++) {
        unread_exchange(i);
    }
    for (i = 0; i < 3; i++) {
        unread_move(i);
    }
    split_renames();
}

/* ---- the types, the options and the marks a mount meets ---- */

/* The volume a row mounts, and what is changed on it before. */
#define V_CLEAN   0
#define V_STOPPED 1    /* it needs a replay */
#define V_DEVICE  2    /* the device takes no write */
#define V_INVALID 4    /* its valid bit is clear */
#define V_ERRNO   8    /* the journal has an earlier mount's error */
#define V_BROKEN  0x10 /* the journal's inode is no file */
#define V_JDATA   0x20 /* the superblock asks for data=journal */
#define V_SMALL   0x40 /* the cache has no room for the journal */

/* A mount: what it is of, what it answers, the mode it has then, a piece of its
 * log, whether it wrote, and what a remount writable answers. */
struct mounted {
    const char *name;
    int volume;
    const struct vfs_type *type;
    uint32_t flags;
    const char *options;
    int rc, mode;
    const char *says;
    int wrote, again;
};

/** Make the volume of the row `r` in `v` out of `clean` or `stopped`. */
static void volume_change(uint8_t *v, const struct mounted *r, const uint8_t *clean,
                          const uint8_t *stopped)
{
    memcpy(v, r->volume & V_STOPPED ? stopped : clean, disk_bytes);
    if (r->volume & V_INVALID) {
        v[SB + 58] &= (uint8_t)~1u;
    }
    if (r->volume & V_ERRNO) {
        memset(v_journal(v) + 32, 0xff, 3);
        v_journal(v)[35] = 0xfb;
    }
    if (r->volume & V_BROKEN) {
        v_inode(v, 8)[1] = 0;
    }
    if (r->volume & V_JDATA) {
        v[SB + 256] |= 0x20;
    }
}

/** Mount as `r` says and judge the answer, the mode, the log and the marks. */
static void mount_row(const struct mounted *r, const uint8_t *clean, const uint8_t *stopped)
{
    uint8_t *v = memory(disk_bytes);
    int rc;

    row = r->name;
    step = "mount";
    volume_change(v, r, clean, stopped);
    disk_load(v);
    if (r->volume & V_DEVICE) {
        dev.flags |= BLOCK_READ_ONLY;
    }
    bcache_set_limit(r->volume & V_SMALL ? 256 : 8192);
    written = 0;
    rc = volume_mount(r->type, r->flags, r->options);
    check(rc == r->rc, "the mount answers %d, not %d: %.200s", rc, r->rc, records);
    check(strstr(records, r->says) != 0, "the log has no \"%s\": %.300s", r->says, records);
    if (rc == 0) {
        check(em->mode == r->mode, "the mode is %d", em->mode);
        check(((mnt.flags & VFS_MS_RDONLY) != 0) == (r->mode == EXT2_MODE_RO),
              "the mount's flags are %x", mnt.flags);
        if (r->mode == EXT2_MODE_RW) {
            marks_judge(1);
        }
        check(!(r->volume & V_ERRNO) || (v_error(disk) && rd32(v_journal(disk) + 32) == 0),
              "the journal's error is not in the state alone");
        if (r->again <= 0) {
            step = "remount writable";
            rc = OPS->remount(&mnt, 0, "");
            check(rc == r->again, "it answers %d, not %d: %.200s", rc, r->again, records);
            if (rc == 0) {
                marks_judge(1);
                mnt.flags &= ~VFS_MS_RDONLY;
            }
        }
        step = "unmount";
        rc = volume_unmount();
        check(rc == 0, "it answers %d: %.200s", rc, records);
    }
    check((written != 0) == r->wrote, "%ld writes", written);
    check(r->wrote || memcmp(disk, v, disk_bytes) == 0, "the volume changed");
    if (rc == 0 && r->wrote) {
        const char *said = fsck(disk, "-fn", &rc);

        check(rc == 0 || (r->volume & (V_INVALID | V_BROKEN)), "e2fsck says %d: %.250s", rc, said);
        check(!v_needs(disk), "needs_recovery is set");
    }
    bcache_set_limit(8192);
    free(v);
}

/** What a damage met by a writable mount does by each policy: with
 * `errors=continue` the state has it on the medium, and with the others, a
 * removable disk's panic among them, the mount stops as after an abort. */
static void policy_rows(const uint8_t *clean)
{
    static const struct {
        const char *name, *options;
        int disk_asks, stops;
    } rows[] = {{"errors=continue", "errors=continue", 2, 0},
                {"errors=remount-ro", "errors=remount-ro", 1, 1},
                {"a removable disk's panic", "", 3, 1}};
    uint8_t *v = memory(disk_bytes);
    struct file f;
    unsigned i;
    int rc;

    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        memset(known, 0, sizeof(known));
        memcpy(v, clean, disk_bytes);
        v[SB + 60] = (uint8_t)rows[i].disk_asks;
        disks_one.removable = 1;
        row_begin(v, rows[i].name);
        recording = 0;
        went(volume_mount(&vfs_ext3_type, 0, rows[i].options), "the mount");
        went(file_create(&f, 0), "a create");
        went(file_write(&f, 0, 5000), "a write");
        went(file_sync(&f, 5000), "an fsync");
        step = "damage";
        ext2_mark_error(em);
        work_one_run();
        check((mnt.write_error != 0) == rows[i].stops, "the mount %s: %.200s",
              rows[i].stops ? "goes on" : "stops", records);
        rc = file_write(&f, 5000, 100);
        check(rows[i].stops ? rc == -EROFS : rc >= 0, "a write answers %d", rc);
        file_close(&f);
        rc = volume_unmount();
        check((rc != 0) == rows[i].stops, "the unmount answers %d", rc);
        check(v_needs(disk) == rows[i].stops, "needs_recovery is %d", !rows[i].stops);
        check(v_error(disk), "the damage is not on the disk");
        disks_one.removable = 0;
        if (rows[i].stops) {
            cut_judge(disk, known, "after it");
        } else {
            (void)fsck(disk, "-fn", &rc);
            check(rc == 0, "e2fsck says %d", rc);
        }
    }
    free(v);
}

/** Whether the superblocks `a` and `b` say the same of the volume's errors but
 * for the bit: their count, the first and the last. */
static int errors_same(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a + EXT2_SB_ERRORS, b + EXT2_SB_ERRORS, EXT2_SB_ERRORS_BYTES) == 0 &&
           memcmp(a + EXT2_SB_ERRORS_MORE, b + EXT2_SB_ERRORS_MORE, 4) == 0;
}

/**
 * The errors of a superblock that was written in its place, as Linux and
 * debugfs write them, on a volume whose log has an older image of the block:
 * the bit, and the count with what is known of the first and the last. No write
 * of the block by the replay, nor by the mount after it, to write or to read,
 * is without them, so that no second stop loses them and e2fsck checks the
 * volume. An image that counts more errors than the disk keeps its own.
 */
static void error_rows(void)
{
    int i, k;

    for (i = 0; i < 8; i++) {
        const struct shape *s = i % 4 < 2 ? &shapes[0] : &fours[FOUR_LIST];
        int reads = i % 2, more = i >= 4, seen = 0;
        uint8_t *made = volume_make(s), *stopped, sb[1024];

        if (more) {
            debugfs_error(made, 5);
            memcpy(sb, made + SB, sizeof(sb));
        }
        stopped = orphans_left(made, s);
        row = s->name;
        step = more ? "a log with more errors" : reads ? "a mount to read" : "a mount to write";
        check(v_needs(stopped) && v_error(stopped) == more,
              "void: no volume to replay, or one with an error");
        debugfs_error(stopped, 3);
        if (!more) {
            memcpy(sb, stopped + SB, sizeof(sb));
        }
        check(rd32(sb + EXT2_SB_ERRORS) == (more ? 5 : 3), "void: debugfs set no count");
        disk_load(stopped);
        recording = 1;
        went(volume_mount(s->type, reads ? VFS_MS_RDONLY : 0, ""), "the mount");
        recording = 0;
        check(strstr(records, "journal: replayed: ") != 0, "no replay: %.300s", records);
        check(strstr(records, "the volume has errors: run e2fsck") != 0, "nothing says so: %.300s",
              records);
        for (k = 0; k < events; k++) {
            const uint8_t *at = past[k].bytes + SB - past[k].lba * 512;

            if (past[k].bytes && past[k].lba * 512 <= SB &&
                (past[k].lba + past[k].count) * 512 >= SB + sizeof(sb)) {
                seen++;
                check((rd16(at + 58) & 2) != 0, "write %d of the superblock has no error", seen);
                check(errors_same(at, sb), "write %d of the superblock counts %u errors", seen,
                      (unsigned)rd32(at + EXT2_SB_ERRORS));
            }
        }
        check(seen >= 2, "void: the superblock was written %d times", seen);
        went(volume_unmount(), "the unmount");
        check(v_error(disk) && errors_same(disk + SB, sb),
              "the disk has lost the errors after the unmount");
        free(stopped);
    }
}

/**
 * Damage that a mount to read meets is on the disk once a remount has made it
 * writable. A check of the volume by e2fsck in between, which clears the bit
 * the disk had when it was mounted, or mends what the mount met, is not undone.
 */
static void error_again_rows(void)
{
    static const char *const names[] = {"an error met by a mount to read",
                                        "an error e2fsck cleared",
                                        "an error met, and a check by e2fsck since"};
    uint8_t *made = volume_make(&shapes[0]);
    int i;

    for (i = 0; i < 3; i++) {
        memset(known, 0, sizeof(known));
        row_begin(made, names[i]);
        recording = 0;
        step = "a mount to read";
        if (i == 1) {
            disk[SB + 58] |= 2;
        }
        went(volume_mount(&vfs_ext3_type, VFS_MS_RDONLY, ""), "the mount");
        if (i == 1) {
            disk[SB + 58] &= (uint8_t)~2u;
        } else {
            ext2_mark_error(em);
            work_one_run();
            check(!v_error(disk), "void: a mount to read has written the error");
        }
        if (i == 2) {
            wr32(disk + SB + 64, rd32(disk + SB + 64) + 1); /* s_lastcheck */
        }
        step = "remount writable";
        went(OPS->remount(&mnt, 0, ""), "the remount");
        mnt.flags &= ~VFS_MS_RDONLY;
        check(v_error(disk) == !i, "the error on the disk is %d", v_error(disk));
        went(volume_unmount(), "the unmount");
        check(v_error(disk) == !i, "the error after the unmount is %d", v_error(disk));
    }
    free(made);
}

/* What `spoil` changes on a volume that says it is clean. */
#define SPOILT_DESC    0 /* a count in the descriptor of group 0 */
#define SPOILT_ORPHANS 1 /* the orphan file's inode is no file */
#define SPOILT_JOURNAL 2 /* the journal's inode is no file */
#define SPOILT_KIND    3 /* none: the journal is of a kind that is not written */

/** Change `what` on the volume `v`. */
static void spoil(uint8_t *v, int what)
{
    if (what == SPOILT_DESC) {
        v[(v_block(v) == 1024 ? 2048 : v_block(v)) + 14] ^= 1;
    } else if (what == SPOILT_ORPHANS) {
        v_inode(v, rd32(v + SB + 640))[1] = 0;
    } else if (what == SPOILT_JOURNAL) {
        v_inode(v, 8)[1] = 0;
    } else {
        v_journal(v)[43] |= 4; /* JBD2_INCOMPAT_ASYNC_COMMIT */
    }
}

/**
 * Damage for which a mount that was to write only reads is on the disk as the
 * volume's error, by which init and e2fsck know that it is to be checked: the
 * superblock said that it is clean. `e2fsck -p` then leaves it whole. A mount
 * to read writes nothing, nor does one of a volume that is sound and only not
 * written.
 */
static void damage_rows(void)
{
    static const struct {
        const char *name;
        int shape, what;
    } rows[] = {{"a descriptor", 0, SPOILT_DESC},
                {"a descriptor, 1 KiB", 1, SPOILT_DESC},
                {"the orphan file", 0, SPOILT_ORPHANS},
                {"the orphan file, no sums", FOUR_SUMLESS, SPOILT_ORPHANS},
                {"the journal's inode", 0, SPOILT_JOURNAL},
                {"the journal's inode, no sums", FOUR_SUMLESS, SPOILT_JOURNAL},
                {"a kind of journal", FOUR_SUMLESS, SPOILT_KIND}};
    unsigned i;

    for (i = 0; i < sizeof(rows) / sizeof(rows[0]) * 2; i++) {
        const struct shape *s = &fours[rows[i / 2].shape];
        int reads = i % 2, what = rows[i / 2].what, rc;
        int marked = !reads && what != SPOILT_KIND;
        uint8_t *v = volume_make(s), *mended;
        const char *said;
        uint64_t bytes;

        spoil(v, what);
        row_begin(v, rows[i / 2].name);
        recording = 0;
        step = reads ? "a mount to read" : "a mount to write";
        written = 0;
        went(volume_mount(s->type, reads ? VFS_MS_RDONLY : 0, ""), "the mount");
        check(em->mode == EXT2_MODE_RO, "the mode is %d: %.300s", em->mode, records);
        check(reads || strstr(records, "mounted read-only: ") != 0, "no reason is given: %.300s",
              records);
        went(volume_unmount(), "the unmount");
        check(((rd16(disk + SB + 58) & 2) != 0) == marked, "the error on the disk is %d", !marked);
        check((written != 0) == marked, "%ld writes", written);
        if (marked) {
            said = fsck(disk, "-p", &rc);
            check(rc == 1, "e2fsck -p says %d: %.250s", rc, said);
            mended = image_read(fix_path("judged.img"), &bytes);
            said = fsck(mended, "-fn", &rc);
            check(rc == 0, "e2fsck -p left faults: %d: %.250s", rc, said);
            free(mended);
        }
        free(v);
    }
}

/** An orphan file with a block whose magic or checksum is wrong refuses a mount
 * to write and one to read, with nothing written but the superblock, whose
 * error bit then sends the volume to e2fsck: `e2fsck -p` leaves it whole. A
 * device that takes no write gets none, and `noload` reads the volume. */
static void orphan_damage_rows(void)
{
    static const char *const asks[] = {"a mount to write", "a mount to read", "a device to read",
                                       "noload"};
    static const int at[] = {8, 4}; /* the magic's and the checksum's place from the end */
    int i;

    for (i = 0; i < 16; i++) {
        const struct shape *s = i >> 3 ? &shapes[3] : &fours[0];
        int ask = i & 3, wrong = i >> 2 & 1, reads = ask == 3 || (wrong && i >> 3), rc, clean;
        uint8_t *v = volume_make(s), *mended;
        uint32_t bs = v_block(v), k = v_map(v, rd32(v + SB + 640), 1);
        const char *said;
        uint64_t bytes;

        v[(uint64_t)(k + 1) * bs - (uint32_t)at[wrong]] ^= 1;
        row_begin(v, s->name);
        recording = 0;
        step = asks[ask];
        written = 0;
        dev.flags |= ask == 2 ? BLOCK_READ_ONLY : 0;
        rc = volume_mount(s->type, ask == 1 || ask == 3 ? VFS_MS_RDONLY : 0,
                          ask == 3 ? "noload" : "");
        check(rc == (reads ? 0 : -EIO), "damage %d: %d: %.300s", wrong, rc, records);
        check(reads || strstr(records, wrong ? "bad checksum" : "bad magic") != 0,
              "damage %d: no reason is given: %.300s", wrong, records);
        check(reads || ask == 0 || strstr(records, "ro,noload") != 0, "no way out is given");
        if (rc == 0) {
            went(volume_unmount(), "the unmount");
        }
        dev.flags &= ~(uint32_t)BLOCK_READ_ONLY;
        clean = reads || ask == 2;
        check(v_error(disk) == !clean, "damage %d: the error on the disk is %d", wrong,
              v_error(disk));
        check(!(ask >= 2) || written == 0, "%ld writes", written);
        check(memcmp(disk + 4096, v + 4096, disk_bytes - 4096) == 0 || reads,
              "damage %d: a block changed", wrong);
        if (!clean) {
            said = fsck(disk, "-p", &rc);
            check(rc == 1, "e2fsck -p says %d: %.250s", rc, said);
            mended = image_read(fix_path("judged.img"), &bytes);
            said = fsck(mended, "-fn", &rc);
            check(rc == 0, "e2fsck -p left faults: %d: %.250s", rc, said);
            free(mended);
        }
        free(v);
    }
}

/** Meet damage on a mount with `errors=panic`. Whether the kernel stopped. */
static int panicked(void)
{
    if (__builtin_setjmp(panic_to) != 0) {
        return 1;
    }
    panic_waited = 1;
    ext2_mark_error(em);
    panic_waited = 0;
    return 0;
}

/**
 * A kernel that `errors=panic` stops at damage has the error on the disk by
 * then, though no thread runs any more that could commit it, and the mount
 * after that keeps it over its replay.
 */
static void panic_rows(void)
{
    int i;

    for (i = 0; i < 2; i++) {
        const struct shape *s = i ? &fours[FOUR_LIST] : &shapes[0];
        uint8_t *made = volume_make(s), *stopped = memory(disk_bytes);
        struct file f;

        memset(known, 0, sizeof(known));
        row_begin(made, s->name);
        recording = 0;
        step = "a panic";
        went(volume_mount(s->type, 0, "errors=panic"), "the mount");
        went(file_create(&f, 0), "a create");
        went(file_write(&f, 0, 5000), "a write");
        went(file_sync(&f, 5000), "an fsync");
        check(panicked(), "the kernel goes on");
        memcpy(stopped, disk, disk_bytes);
        check((rd16(stopped + SB + 58) & 2) != 0, "the disk has no error: %.300s", records);
        ext2_journal_let(em); /* the hold the panic left */
        file_close(&f);
        (void)volume_unmount();
        step = "the next mount";
        disk_load(stopped);
        went(volume_mount(s->type, 0, ""), "the mount");
        check(strstr(records, "the volume has errors: run e2fsck") != 0, "nothing says so: %.300s",
              records);
        went(volume_unmount(), "the unmount");
        check(v_error(disk), "the disk has lost the error");
        cut_judge(stopped, known, "the panic");
        free(stopped);
        free(made);
    }
}

/** Every way to ask for a volume with a journal, and what it answers. */
static void options_rows(void)
{
    static const struct mounted rows[] = {
        {"ext2", V_CLEAN, &vfs_ext2_type, 0, "", 0, EXT2_MODE_RO, "which ext2 does not write", 0,
         -EROFS},
        {"ext2, to replay", V_STOPPED, &vfs_ext2_type, 0, "", -EINVAL, 0, "refused", 0, 1},
        {"ext2, to replay, ro", V_STOPPED, &vfs_ext2_type, VFS_MS_RDONLY, "", -EINVAL, 0, "refused",
         0, 1},
        {"ro", V_CLEAN, &vfs_ext3_type, VFS_MS_RDONLY, "", 0, EXT2_MODE_RO, "read-only", 1, 0},
        {"ro, to replay", V_STOPPED, &vfs_ext3_type, VFS_MS_RDONLY, "", 0, EXT2_MODE_RO,
         "journal: replayed: ", 1, 0},
        {"a device to read", V_DEVICE, &vfs_ext3_type, 0, "", 0, EXT2_MODE_RO, "read-only", 0, 1},
        {"a device to read, to replay", V_DEVICE | V_STOPPED, &vfs_ext3_type, VFS_MS_RDONLY, "",
         -EROFS, 0, "try ro,noload", 0, 1},
        {"a device to read, ro,noload", V_DEVICE | V_STOPPED, &vfs_ext4_type, VFS_MS_RDONLY,
         "noload", 0, EXT2_MODE_RO, "noload", 0, -EROFS},
        {"ro,noload, to replay", V_STOPPED, &vfs_ext3_type, VFS_MS_RDONLY, "norecovery", 0,
         EXT2_MODE_RO, "noload", 0, -EROFS},
        {"noload", V_CLEAN, &vfs_ext3_type, 0, "noload", 0, EXT2_MODE_RO, "noload", 0, -EROFS},
        {"noload, to replay", V_STOPPED, &vfs_ext3_type, 0, "noload", -EINVAL, 0,
         "noload without ro", 0, 1},
        {"data=journal", V_CLEAN, &vfs_ext3_type, 0, "data=journal", -EINVAL, 0,
         "refused: data=journal", 0, 1},
        {"data=writeback", V_CLEAN, &vfs_ext4_type, 0, "data=writeback", -EINVAL, 0,
         "refused: data=writeback", 0, 1},
        {"data=ordered", V_CLEAN, &vfs_ext4_type, 0, "noatime,data=ordered", 0, EXT2_MODE_RW,
         "mounted", 1, 1},
        {"the superblock's data=journal", V_JDATA, &vfs_ext3_type, 0, "", 0, EXT2_MODE_RW,
         "asks for data=journal: mounted data=ordered", 1, 1},
        {"no valid bit", V_INVALID, &vfs_ext3_type, 0, "", 0, EXT2_MODE_RO, "run e2fsck", 0,
         -EROFS},
        {"the journal's error", V_ERRNO, &vfs_ext3_type, 0, "", 0, EXT2_MODE_RW,
         "stopped with error -5", 1, 1},
        {"the journal's error, to replay", V_STOPPED | V_ERRNO, &vfs_ext3_type, 0, "", 0,
         EXT2_MODE_RW, "stopped with error -5", 1, 1},
        {"no journal's inode", V_BROKEN, &vfs_ext3_type, 0, "", 0, EXT2_MODE_RO,
         "its journal cannot be used", 1, -EROFS},
        {"no journal's inode, to replay", V_BROKEN | V_STOPPED, &vfs_ext3_type, 0, "", -EUCLEAN, 0,
         "journal: cannot be used", 0, 1},
        {"a small cache", V_SMALL, &vfs_ext3_type, 0, "", 0, EXT2_MODE_RO, "no room", 0, 1},
        {"a small cache, the journal's error, to replay", V_SMALL | V_STOPPED | V_ERRNO,
         &vfs_ext3_type, 0, "", 0, EXT2_MODE_RO, "no room", 1, 1}};
    uint8_t *clean = volume_make(&shapes[0]), *stopped = memory(disk_bytes);
    struct file f;
    long before = 0;
    unsigned i;
    int pass;

    memset(known, 0, sizeof(known));
    row_begin(clean, "options");
    recording = 0;
    went(volume_mount(&vfs_ext3_type, 0, ""), "the mount");
    went(file_create(&f, 0), "a create");
    went(file_write(&f, 0, 9000), "a write");
    went(file_sync(&f, 9000), "an fsync");
    memcpy(stopped, disk, disk_bytes);
    file_close(&f);
    went(volume_unmount(), "the unmount");
    for (pass = 0; pass < 2; pass++) {
        before = kheap_host_blocks;
        for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
            mount_row(&rows[i], clean, stopped);
        }
    }
    check(kheap_host_blocks == before, "the second time round %ld blocks of the heap are lost",
          kheap_host_blocks - before);
    policy_rows(clean);
    free(clean);
    free(stopped);
}

static int lost_stops; /* the looks of a group at a stop that found old bytes */
#include "ext2_lost_rows.h"

/** Run the groups, or with --NAME-only the one of that name. */
int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } groups[] = {{"--life-only", life_rows},
                  {"--life-orphan-only", life_orphan_rows},
                  {"--again-only", again_rows},
                  {"--replay-only", replay_rows},
                  {"--held-only", held_rows},
                  {"--late-only", late_rows},
                  {"--near-only", near_rows},
                  {"--moved-only", moved_rows},
                  {"--taken-only", taken_rows},
                  {"--first-only", first_rows},
                  {"--memory-only", memory_rows},
                  {"--abort-only", abort_rows},
                  {"--ends-only", ends_rows},
                  {"--half-only", half_rows},
                  {"--unread-only", unread_rows},
                  {"--error-only", error_rows},
                  {"--error-again-only", error_again_rows},
                  {"--damage-only", damage_rows},
                  {"--orphan-damage-only", orphan_damage_rows},
                  {"--panic-only", panic_rows},
                  {"--options-only", options_rows},
                  {"--four-only", four_rows},
                  {"--four-list-only", four_list_rows},
                  {"--four-small-only", four_small_rows},
                  {"--each-only", each_rows},
                  {"--tail-only", tail_rows},
                  {"--busy-only", busy_rows},
                  {"--changed-only", changed_rows},
                  {"--large-only", large_rows},
                  {"--owner-only", owner_rows},
                  {"--sums-only", sums_rows},
                  {"--far-only", far_rows},
                  {"--lost-over-only", lost_over_rows},
                  {"--lost-new-only", lost_new_rows},
                  {"--lost-close-only", lost_close_rows},
                  {"--lost-pieces-only", lost_pieces_rows},
                  {"--lost-full-only", lost_full_rows},
                  {"--lost-other-only", lost_other_rows}};
    unsigned i, ran = 0;

    host_command_server();
    setenv("E2FSPROGS_FAKE_TIME", "1000000000", 1);
    blockmax_flush_hook = disk_flush;
    blockmax_sending = disk_sent;
    blockmax_several(1);
    bcache_set_limit(8192);
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        if (argc < 2 || strcmp(argv[1], groups[i].name) == 0) {
            groups[i].run();
            ran++;
        }
    }
    if (ran == 0) {
        printf("ext2_journal_hosttest: usage: ext2_journal_hosttest [--NAME-only]\n");
        return 2;
    }
    past_forget();
    printf("ext2_journal_hosttest: %s: %ld stops, %ld of them to replay\n", fails ? "FAIL" : "pass",
           cuts, replays);
    if (fails == 0) {
        fix_passed();
    }
    return fails != 0;
}
