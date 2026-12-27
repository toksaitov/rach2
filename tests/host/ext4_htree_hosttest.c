/*
 * ext4_htree_hosttest.c: the indexed directories of rach2/sys/fs/ext4_htree.c
 * and ext2_dir.c, and the hashes of names of ext4_hash.c, under the ext2 driver
 * and the buffer cache, on volumes that the host's mke2fs makes.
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
 * host-deps: rach2/sys/fs/ext2_fresh.c
 * host-deps: rach2/sys/fs/ext2_seek.c
 * host-deps: rach2/sys/fs/ext2_admit.c rach2/sys/fs/ext2_inode.c
 * host-deps: rach2/sys/fs/ext2_map.c rach2/sys/fs/ext2_meta.c
 * host-deps: rach2/sys/fs/ext2_names.c rach2/sys/fs/ext2_order.c
 * host-deps: rach2/sys/fs/ext2_super.c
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
 * The rows change one directory, `d`, name by name. In place of ext2_tx.c
 * stands a model of the journal: a handle counts the blocks it changes against
 * the room it asked for, and its end is a commit of its own, so that the disk
 * is at each moment what a stop there would leave. A reader of the test's own
 * judges the directory on the disk: every name that should be there once and no
 * other, each block sound, each reached by the index once, each name in the
 * block where its hash belongs, and the checksums, by a CRC of its own. e2fsck
 * judges the volume.
 *
 * The groups run alone with --NAME-only: hash, made, own, fill, deep, collide,
 * list, seek, damage, sums, full, memory and path. The test includes no hosted
 * header, as ext2_hosttest.c does not.
 */
#include "../../rach2/sys/fs/ext2_internal.h"
#include "../../rach2/sys/fs/jbd2.h"
#include "../../rach2/sys/proc/tgroup.h"
#include "command_host.h"
#include "ext2_journal_model.h"
#include "fixdir_host.h"

extern int printf(const char *fmt, ...);
extern int snprintf(char *s, unsigned long n, const char *fmt, ...);
extern int vsnprintf(char *s, unsigned long n, const char *fmt, __builtin_va_list ap);
extern int sscanf(const char *s, const char *fmt, ...);
extern int mkdir(const char *path, unsigned mode);
extern int remove(const char *path);
extern int setenv(const char *name, const char *value, int overwrite);
extern void exit(int status);
extern void *fopen(const char *path, const char *mode);
extern int fprintf(void *f, const char *fmt, ...);
extern int fseek(void *f, long off, int whence);
extern long ftell(void *f);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);
extern char *strstr(const char *s, const char *needle);
extern unsigned long strlen(const char *s);
extern unsigned long strtoul(const char *s, char **end, int base);
extern int strcmp(const char *a, const char *b);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *to, const void *from, unsigned long n);
extern void *memset(void *p, int c, unsigned long n);
extern void *calloc(unsigned long n, unsigned long size);
extern void free(void *p);

static int fails;
static const char *row = "";

/** Count and print a failed check of the row. */
static int check(int ok, const char *fmt, ...)
{
    __builtin_va_list ap;
    char text[512];

    if (ok) {
        return 1;
    }
    __builtin_va_start(ap, fmt);
    vsnprintf(text, sizeof(text), fmt, ap);
    __builtin_va_end(ap);
    if (++fails <= 30) {
        printf("FAIL: %s: %s\n", row, text);
    }
    return 0;
}

/** Memory that a test cannot go on without. */
static void *memory(unsigned long bytes)
{
    void *p = calloc(1, bytes);

    if (!p) {
        printf("ext4_htree_hosttest: no memory\n");
        exit(1);
    }
    return p;
}

static uint32_t dice = 1;

/** The next number below `n` of a fixed series. */
static uint32_t roll(uint32_t n)
{
    dice = dice * 1103515245u + 12345u;
    return (dice >> 8) % n;
}

/* ---- the kernel around the driver ---- */

static struct tgroup group;
static const struct cred root_cred = {.refs = 1, .id = 1};
static struct fs_struct proc_fs; /* a creation takes its umask, 0 */
static process_t proc = {.tg = &group, .cred = &root_cred, .fs = &proc_fs};
struct percpu cpu_table[NR_CPUS] = {{.current = &proc}};

static char record[256];      /* the last one */
static const char *said = ""; /* a part of the one waited for, */
static int heard;             /* and whether it came */

/** Print the panic's message and exit with status 3. */
void k_panic(const char *s)
{
    printf("ext4_htree_hosttest: %s: panic: %s\nthe last record: %s\n", row, s, record);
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
    heard |= strstr(record, said) != 0;
}

/** No program's page is met here. */
int vm_prefault_part(uintptr_t addr, uintptr_t len, int write)
{
    (void)addr;
    (void)len;
    (void)write;
    return 1;
}

/* ---- the disk ---- */

static uint8_t *disk;
static uint64_t disk_bytes;
static long reads;

/** Read from the disk. */
static int disk_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    if ((lba + count) * 512 > disk_bytes) {
        return -EIO;
    }
    reads++;
    memcpy(buf, disk + lba * 512, (unsigned long)count * 512);
    return 0;
}

/** Write to the disk, never a sector that a transaction keeps. */
static int disk_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    if ((lba + count) * 512 > disk_bytes) {
        return -EIO;
    }
    bcache_journal_check(d, lba, count);
    memcpy(disk + lba * 512, buf, (unsigned long)count * 512);
    return 0;
}

static block_device_t dev = {
    .sector_size = 512, .flags = BLOCK_FAULT_SAFE, .read = disk_read, .write = disk_write};

int block_request(block_device_t *d, int write, uint64_t lba, uint32_t count, void *data)
{
    return write ? d->write(d, lba, count, data) : d->read(d, lba, count, data);
}

/* ---- the journal's model, in place of ext2_tx.c ---- */

static struct ext2_mount *em; /* the mounted volume */
static struct vfs_mount mnt;

#define TX_BLOCKS 256

/* The caller's handle: how deep it is joined, the blocks it has room for and
 * those it has leave to change, and which of them changed. `loose` is a handle
 * nobody opened, of the free bits that the driver without a journal keeps for
 * later. */
static struct {
    int depth, loose;
    uint32_t room, used;
    uint64_t blk[TX_BLOCKS];
    int changed[TX_BLOCKS];
} h;
static struct jbd2 journal;
static uint32_t widest; /* the most blocks one handle had */
static long handles;

/** The place of block `blk` in the handle, or its count. */
static uint32_t tx_find(uint64_t blk)
{
    uint32_t i;

    for (i = 0; i < h.used && h.blk[i] != blk; i++) {
    }
    return i;
}

/** Commit the handle: its changed blocks go to the disk, but not once the
 * journal has stopped. */
static void handle_end(void)
{
    uint32_t i, bs = em->block_size;
    int rc;

    h.loose = 1;
    if (em->lates) {
        (void)ext2_late_free(em);
    }
    h.loose = 0;
    widest = h.used > widest ? h.used : widest;
    handles++;
    for (i = 0; i < h.used; i++) {
        uint64_t off = h.blk[i] * bs;
        struct bbuf *b;

        if (!h.changed[i]) {
            continue;
        }
        b = bcache_get_status(&dev, off / BCACHE_BLOCK_BYTES, 0, &rc);
        if (!b) {
            k_panic("a block of a transaction is not in the cache");
        }
        if (!journal.error) {
            memcpy(disk + off, b->data + off % BCACHE_BLOCK_BYTES, bs);
        }
        bcache_journal_drop(b, (uint32_t)(off % BCACHE_BLOCK_BYTES), bs);
        bcache_release(b);
    }
    h.used = 0;
}

int ext2_tx_begin(struct ext2_mount *m, struct ext2_tx *t, uint32_t blocks, uint32_t revokes)
{
    (void)revokes;
    t->em = 0;
    if (!m->journal || journal.error) {
        return m->journal ? journal.error : 0;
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
    (void)revokes;
    h.room += m->journal ? blocks : 0;
    return 0;
}

int ext2_tx_room(struct ext2_mount *m, uint32_t blocks, uint32_t revokes)
{
    (void)revokes;
    if (m->journal && h.room - h.used < blocks) {
        h.room = h.used + blocks;
    }
    return 0;
}

void ext2_tx_end(struct ext2_tx *t)
{
    if (t->em && --h.depth == 0) {
        proc.fs_tx = 0;
        handle_end();
        ext2_held_drop(t->em, 1);
    }
    t->em = 0;
}

int ext2_tx_access(struct ext2_mount *m, struct bbuf *b, uint32_t at, uint32_t len, int fresh)
{
    uint64_t blk = (b->blk * BCACHE_BLOCK_BYTES + at) / m->block_size;
    void *note; /* the journal's own of a block it did not have */

    (void)len;
    (void)fresh;
    if (!m->journal || h.loose) {
        return 0;
    }
    if (journal.error) {
        return journal.error;
    }
    if (h.depth == 0 && blk == 1024 / m->block_size) {
        return -EIO; /* a reader's mark of an error, which has no handle */
    }
    if (tx_find(blk) < h.used) {
        return 0;
    }
    note = kmalloc(16);
    if (!note) {
        return -ENOMEM;
    }
    kfree(note);
    if (h.depth == 0 || h.used == h.room || h.used == TX_BLOCKS) {
        check(0, "block %lu changed by a handle of %u with %u taken", (unsigned long)blk,
              h.depth ? h.room : 0, h.used);
        return -ENOSPC;
    }
    h.changed[h.used] = 0;
    h.blk[h.used++] = blk;
    return 0;
}

int ext2_tx_dirty(struct ext2_mount *m, struct bbuf *b, uint32_t at, uint32_t len)
{
    uint32_t i, first = at & ~(m->block_size - 1);

    (void)len;
    if (!m->journal) {
        return 0;
    }
    i = tx_find((b->blk * BCACHE_BLOCK_BYTES + first) / m->block_size);
    if (check(i < h.used || h.loose, "a block changed without leave") && i < h.used) {
        h.changed[i] = 1;
        bcache_journal_hold(b, first, m->block_size);
    }
    return 1;
}

int ext2_tx_forget(struct ext2_mount *m, ext2_blk_t blk)
{
    (void)m;
    (void)blk;
    return 0;
}

int ext2_tx_untake(struct ext2_mount *m, ext2_blk_t blk)
{
    return ext2_tx_forget(m, blk);
}

int ext2_tx_data(struct ext2_mount *m, const struct ext2_node *n, uint64_t from, uint64_t len)
{
    (void)m;
    (void)n;
    (void)from;
    (void)len;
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
    (void)m;
    (void)n;
    (void)data;
}

/** Each handle's changes are whole at its end, so all have one number. */
uint32_t ext2_tx_tid(const struct ext2_mount *m)
{
    (void)m;
    return 1;
}

int ext2_tx_wait(struct ext2_mount *m, uint32_t tid)
{
    (void)m;
    (void)tid;
    return 0;
}

/** Take note of a write's end, which the model does not need. */
static void wrote(void *arg, struct bbuf *b, uint32_t sectors, uint64_t version, int rc)
{
    (void)arg;
    (void)b;
    (void)sectors;
    (void)version;
    (void)rc;
}

/* ---- a reader of its own ---- */

#define SB           1024 /* the superblock's place on the volume */
#define HAS_JOURNAL  4u   /* a bit of its compatible features, at 92 */
#define DIR_INDEX    0x20u
#define CHECKSUMS    0x400u /* and of those a reader may not know, at 100 */
#define INDEXED      0x1000u
#define HASH_VERSION (SB + 252)
#define HASH_SIGN    (SB + 352) /* 1 for signed bytes, 2 for unsigned */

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

/** The block size of the volume on the disk. */
static uint32_t v_block(void)
{
    return 1024u << rd32(disk + SB + 24);
}

/** The slot of inode `ino`. */
static uint8_t *v_inode(uint32_t ino)
{
    uint32_t bs = v_block(), ipg = rd32(disk + SB + 40), g = (ino - 1) / ipg;
    const uint8_t *gd = disk + (uint64_t)(rd32(disk + SB + 20) + 1) * bs + g * 32;

    return disk + (uint64_t)rd32(gd + 8) * bs + (uint64_t)((ino - 1) % ipg) * rd16(disk + SB + 88);
}

/** The block that the pointer at `p` names. */
static uint8_t *v_named(const uint8_t *p)
{
    uint32_t b = p ? rd32(p) : 0;

    return b && b < rd32(disk + SB + 4) ? disk + (uint64_t)b * v_block() : 0;
}

/** Block `i` of inode `ino`, by its pointers. */
static uint8_t *v_data(uint32_t ino, uint32_t i)
{
    const uint8_t *slot = v_inode(ino) + 40, *map;
    uint32_t per = v_block() / 4;

    if (i < 12) {
        return v_named(slot + i * 4);
    }
    i -= 12;
    if (i < per) {
        map = v_named(slot + 48);
    } else {
        i -= per;
        map = v_named(slot + 52);
        map = v_named(map ? map + i / per * 4 : 0);
    }
    return v_named(map ? map + i % per * 4 : 0);
}

/** The CRC-32C of `len` bytes after `crc`, a bit at a time. */
static uint32_t crc_of(uint32_t crc, const uint8_t *p, uint32_t len)
{
    int bit;

    for (; len > 0; len--) {
        crc ^= *p++;
        for (bit = 0; bit < 8; bit++) {
            crc = crc >> 1 ^ (crc & 1 ? 0x82F63B78u : 0);
        }
    }
    return crc;
}

/* ---- the names ---- */

#define NAMES 60000

static uint8_t there[NAMES]; /* whether the directory should have each */
static uint8_t seen[NAMES];
static uint32_t have;        /* how many it should have */
static uint32_t filler;      /* the most bytes a name has behind its number, */
static int filled;           /* which all of them have */
static char *special[NAMES]; /* a name of its own for some */

/** Name `i`: its number, a byte that no digit is, and in every third of the
 * rows' longer ones bytes from 128 on. */
static const char *name_of(uint32_t i)
{
    static char name[EXT2_NAME_MAX + 1];
    uint32_t n, more = filled ? filler : filler ? (i * 2654435761u >> 8) % (filler + 1) : 0, k;

    if (special[i]) {
        return special[i];
    }
    n = (uint32_t)snprintf(name, sizeof(name), "%u%s", i, more ? "-" : "");
    more = more > 1 ? more - 1 : 0;
    for (k = 0; k < more && n < EXT2_NAME_MAX; k++) {
        name[n++] = (char)(i % 3 == 0 && k % 5 == 0 ? 200 + k % 50 : 'a' + (i + k) % 26);
    }
    name[n] = 0;
    return name;
}

/** The number of the `len` bytes of a name, or NAMES for one there is not. */
static uint32_t name_number(const char *bytes, uint32_t len)
{
    char name[EXT2_NAME_MAX + 1];
    uint32_t i;

    memcpy(name, bytes, len);
    name[len] = 0;
    i = (uint32_t)strtoul(name, 0, 10);
    return i < NAMES && strcmp(name, name_of(i)) == 0 ? i : NAMES;
}

/* What a judge counts of a directory. */
static uint32_t dir_ino, dir_depth, dir_leaves;
static uint8_t reached[1 << 16];
static struct ext4_hash_seed sorted_by;

/** The checksum of block `b` of the directory, whose tail is at `*at`, and the
 * byte where it belongs into `*at`. */
static uint32_t sum_of(const uint8_t *b, uint32_t *at, uint32_t covered)
{
    uint8_t raw[8];
    uint32_t crc = crc_of(~0u, disk + SB + 104, 16);

    wr32(raw, dir_ino);
    wr32(raw + 4, rd32(v_inode(dir_ino) + 100));
    crc = crc_of(crc_of(crc, raw, 8), b, covered);
    if (*at != v_block() - 12) {
        memset(raw, 0, 8);
        crc = crc_of(crc, raw, 8);
        *at -= 4; /* four bytes of 0, then the checksum */
    }
    *at += 8;
    return crc;
}

/** Judge the checksum of block `b` of the directory, whose tail is at `at`. */
static void sum_judge(const uint8_t *b, uint32_t i, uint32_t at, uint32_t covered)
{
    uint32_t crc = sum_of(b, &at, covered);

    check(rd32(b + at) == crc, "block %u has checksum %x, not %x", i, rd32(b + at), crc);
}

/** Judge block `i` of the directory as one of names whose hashes, all even, are
 * from `low` on, whose lowest bit says that the block before has some of the
 * same, and below `high`. */
static void leaf_judge(uint32_t i, uint32_t low, uint32_t high)
{
    const uint8_t *b = v_data(dir_ino, i);
    uint32_t bs = v_block(), at, len, k;
    int sums = (rd32(disk + SB + 100) & CHECKSUMS) != 0;
    struct ext4_name_hash hash;

    if (!check(b != 0, "block %u is a hole", i)) {
        return;
    }
    for (at = 0; at < bs; at += len) {
        len = rd16(b + at + 4);
        if (!check(len >= 8 && len % 4 == 0 && at + len <= bs && b[at + 6] + 8u <= len,
                   "block %u, byte %u: a record of %u", i, at, len)) {
            return;
        }
        if (rd32(b + at) == 0 || (i == 0 && at < 24)) {
            continue;
        }
        k = name_number((const char *)b + at + 8, b[at + 6]);
        if (!check(k < NAMES, "block %u, byte %u: a name nobody gave", i, at)) {
            continue;
        }
        seen[k]++;
        (void)ext4_name_hash(&sorted_by, sorted_by.version, (const char *)b + at + 8, b[at + 6],
                             &hash);
        check(hash.major >= (low & ~1u) && hash.major < high,
              "name %u of hash %x is in block %u, from %x to %x", k, hash.major, i, low, high);
    }
    if (sums) {
        check(rd32(b + bs - 12) == 0 && rd32(b + bs - 8) == 0xDE00000Cu, "block %u has no tail", i);
        sum_judge(b, i, bs - 12, bs - 12);
    }
    dir_leaves++;
}

/** Judge index block `i` at `level` and what is below it. */
static void index_judge(uint32_t i, uint32_t level, uint32_t low, uint32_t high)
{
    const uint8_t *b = v_data(dir_ino, i), *e = b + (level ? 8 : 32);
    uint32_t bs = v_block(), count = rd16(e + 2), limit = rd16(e), k;
    uint32_t sums = (rd32(disk + SB + 100) & CHECKSUMS) != 0;

    check(limit == (bs - (level ? 8 : 32) - sums * 8) / 8 && count > 0 && count <= limit,
          "index block %u has %u of %u entries", i, count, limit);
    for (k = 0; k < count && k < limit; k++) {
        uint32_t below = rd32(e + k * 8 + 4);
        uint32_t from = k ? rd32(e + k * 8) : low, to = k + 1 < count ? rd32(e + k * 8 + 8) : high;

        if (!check(below > 0 && below < rd32(v_inode(dir_ino) + 4) / bs && !reached[below]++,
                   "index block %u names block %u, again or past the end", i, below)) {
            continue;
        }
        check(from <= to, "index block %u is out of order at %u: %x, %x", i, k, from, to);
        if (level + 1 < dir_depth) {
            check(rd32(v_data(dir_ino, below)) == 0 && rd16(v_data(dir_ino, below) + 4) == bs,
                  "index block %u does not begin with an empty record", below);
            index_judge(below, level + 1, from, to);
        } else {
            leaf_judge(below, from, to);
        }
    }
    if (sums) {
        sum_judge(b, i, (uint32_t)(e - b) + limit * 8, (uint32_t)(e - b) + count * 8);
    }
}

/** Judge the directory on the disk: the names, the blocks and the index. */
static void dir_judge(const char *where)
{
    const uint8_t *slot = v_inode(dir_ino), *root = v_data(dir_ino, 0);
    uint32_t bs = v_block(), blocks = rd32(slot + 4) / bs, i, had = (uint32_t)fails, count = 0;

    memset(seen, 0, sizeof(seen));
    memset(reached, 0, sizeof(reached));
    dir_leaves = dir_depth = 0;
    sorted_by = em->hash;
    if (rd32(slot + 32) & INDEXED) {
        sorted_by.version = root[28];
        dir_depth = root[30] + 1u;
        check(rd16(root + 4) == 12 && rd16(root + 16) == bs - 12 && root[29] == 8 && root[31] == 0,
              "the root is none");
        index_judge(0, 0, 0, 0xFFFFFFFFu);
        for (i = 1; i < blocks; i++) {
            check(reached[i] == 1, "block %u of %u is not in the index", i, blocks);
        }
    } else {
        for (i = 0; i < blocks; i++) {
            leaf_judge(i, 0, 0xFFFFFFFFu);
        }
    }
    for (i = 0; i < NAMES; i++) {
        count += there[i];
        if (seen[i] != there[i]) {
            check(0, "name %u is there %u times, not %u", i, seen[i], there[i]);
            break;
        }
    }
    check(count == have, "%u names, not %u", count, have);
    if (fails != (int)had) {
        printf("      %s, with %u names in %u blocks\n", where, have, blocks);
    }
}

/* ---- volumes ---- */

#define FILES 8

static struct ext2_node *dir, *file[FILES];
static uint32_t own; /* the names that mke2fs made, each of a file of its own */

/** Read the file `path` whole into new memory, its length into `*bytes`. */
static uint8_t *image_read(const char *path, uint64_t *bytes)
{
    void *f = fopen(path, "rb");
    uint8_t *p;

    if (!f || fseek(f, 0, 2) != 0) {
        printf("ext4_htree_hosttest: %s did not open\n", path);
        exit(1);
    }
    *bytes = (uint64_t)ftell(f);
    p = memory(*bytes);
    if (fseek(f, 0, 0) != 0 || fread(p, 1, *bytes, f) != *bytes) {
        printf("ext4_htree_hosttest: %s was not read\n", path);
        exit(1);
    }
    fclose(f);
    return p;
}

/** Write the `disk_bytes` at `v` to `path`, its pages of zeros as holes. */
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
        printf("ext4_htree_hosttest: %s was not written\n", path);
        exit(1);
    }
}

/** Run the tool `argv[0]`, which must end with 0 or `also`. */
static void tool(const char *const argv[], int also)
{
    static char out[8192];
    int rc;

    out[0] = 0;
    rc = host_command(argv, 0, "/dev/null", out, sizeof(out));
    if (rc != 0 && rc != also) {
        printf("ext4_htree_hosttest: %s ends with %d: %.900s\n", argv[0], rc, out);
        exit(1);
    }
}

/** Make the tree of a volume: eight files and the directory `d`, with `names`
 * empty files in it. */
static const char *tree_make(uint32_t names)
{
    static uint32_t trees;
    const char *top;
    char name[16], path[600];
    uint32_t i;

    snprintf(name, sizeof(name), "tree%u", trees++);
    top = fix_path(name);
    mkdir(top, 0755);
    for (i = 0; i < FILES + names; i++) {
        void *f;

        if (i == 0) {
            snprintf(path, sizeof(path), "%s/d", top);
            mkdir(path, 0755);
        }
        if (i < FILES) {
            snprintf(path, sizeof(path), "%s/f%u", top, i);
        } else {
            snprintf(path, sizeof(path), "%s/d/%s", top, name_of(i - FILES));
        }
        f = fopen(path, "wb");
        if (!f || fclose(f) != 0) {
            printf("ext4_htree_hosttest: %s was not made\n", path);
            exit(1);
        }
    }
    return top;
}

/** Make a volume of `mib` MiB with blocks of `block` bytes and the features
 * `features` beside those of ext3, that holds `tree` with its `names` names in
 * `d`; with `index` its directories get their indexes from e2fsck. It is on the
 * disk. */
static void volume_make(int block, int mib, const char *features, const char *tree, uint32_t names,
                        int index)
{
    const char *path = fix_path("made.img");
    char bs[16], size[16], inodes[16];
    const char *make[] = {host_tool_path("mke2fs"),
                          "-q",
                          "-F",
                          "-t",
                          "ext3",
                          "-b",
                          bs,
                          "-O",
                          features,
                          "-I",
                          "256",
                          "-N",
                          inodes,
                          "-J",
                          block == 1024 ? "size=1" : "size=4",
                          "-U",
                          "01234567-89ab-cdef-0123-456789abcdef",
                          "-E",
                          "hash_seed=fedcba98-7654-3210-fedc-ba9876543210,root_owner=0:0",
                          "-d",
                          tree,
                          path,
                          size,
                          0};
    const char *sort[] = {host_tool_path("e2fsck"), "-fyD", path, 0};

    snprintf(bs, sizeof(bs), "%d", block);
    snprintf(size, sizeof(size), "%dM", mib);
    snprintf(inodes, sizeof(inodes), "%u", names + 128);
    remove(path);
    tool(make, 0);
    if (index) {
        tool(sort, 1);
    }
    free(disk);
    disk = image_read(path, &disk_bytes);
    dev.sector_count = disk_bytes / 512;
    own = names;
}

static int plain; /* the next mount is one of ext2, without a journal */

/** Mount the volume on the disk for the row `name`, with the model as its
 * journal unless `plain` is set, and hold `d` and the files. The features that
 * the mount does not know, and its journal, are put aside for it. */
static void volume_mount(const char *name)
{
    uint32_t compat = rd32(disk + SB + 92), ro = rd32(disk + SB + 100), i;
    char path[8];
    void *node = 0;
    int rc;

    row = name;
    wr32(disk + SB + 92, compat & ~HAS_JOURNAL);
    wr32(disk + SB + 100, ro & 3);
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    memset(&mnt, 0, sizeof(mnt));
    mnt.type = &vfs_ext2_type;
    mnt.dev = &dev;
    rc = vfs_ext2_type.mount(&mnt, &dev, 0, "errors=continue");
    if (rc != 0) {
        printf("ext4_htree_hosttest: %s: a volume did not mount: %d: %s\n", row, rc, record);
        exit(1);
    }
    em = mnt.priv;
    em->mode = EXT2_MODE_RW;
    mnt.flags &= ~VFS_MS_RDONLY;
    bcache_sync(&dev);
    memset(&journal, 0, sizeof(journal));
    if (!plain) {
        if (bcache_journal(&dev, wrote, 0) != 0) {
            k_panic("no journal");
        }
        ext2_journal_model(em, &journal);
        em->compat = compat;
    }
    wr32(disk + SB + 92, compat);
    wr32(disk + SB + 100, ro);
    if (ro & CHECKSUMS) {
        em->csum.on = 1;
        em->csum.seed = crc_of(~0u, disk + SB + 104, 16);
    }
    for (i = 0; i <= FILES; i++) {
        snprintf(path, sizeof(path), i < FILES ? "f%u" : "d", i);
        rc = ext2_lookup(&mnt, mnt.root, path, &node);
        if (rc != 0) {
            printf("ext4_htree_hosttest: %s: %s is not there: %d: %s\n", row, path, rc, record);
            exit(1);
        }
        if (i < FILES) {
            file[i] = node;
        } else {
            dir = node;
        }
    }
    dir_ino = dir->ino;
}

/** Unmount the volume, whose disk nobody judges any more, and forget the
 * names. */
static void volume_drop(void)
{
    uint32_t i;

    ext2_put(&mnt, dir);
    for (i = 0; i < FILES; i++) {
        ext2_put(&mnt, file[i]);
    }
    memset(there, 0, sizeof(there));
    have = 0;
    for (i = 0; i < NAMES; i++) {
        if (special[i]) {
            free(special[i]);
            special[i] = 0;
        }
    }
    ext2_journal_model(em, 0);
    if (bcache_journal(&dev, 0, 0) != 0) {
        k_panic("the journal did not go");
    }
    (void)vfs_ext2_type.ops->prepare_unmount(&mnt);
    ext2_put(&mnt, mnt.root);
    vfs_ext2_type.ops->unmount(&mnt);
    em = 0;
}

/** Give each file the count of its names, and hear what e2fsck says of the
 * volume, whose counts of what is free are written at an unmount alone. */
static void sound(const char *where)
{
    static char out[16384];
    uint32_t links[FILES], i, g, first = rd32(disk + SB + 20), bs = v_block(), sums[2];
    const char *path = fix_path("judged.img"), *last;
    const char *argv[] = {host_tool_path("e2fsck"), "-fn", path, 0};
    uint8_t *copy = memory(disk_bytes);
    int rc;

    for (i = 0; i < FILES; i++) {
        links[i] = 1;
    }
    for (i = own; i < NAMES; i++) {
        links[i % FILES] += there[i];
    }
    memcpy(copy, disk, disk_bytes);
    for (i = 0; i < FILES; i++) {
        wr16(copy + (v_inode(file[i]->ino) - disk) + 26, links[i]);
    }
    wr16(copy + SB + 58, 1);
    sums[0] = sums[1] = 0;
    for (g = 0; g < em->groups; g++) {
        const uint8_t *gd = copy + (uint64_t)(first + 1) * bs + g * 32;

        sums[0] += rd16(gd + 12);
        sums[1] += rd16(gd + 14);
    }
    wr32(copy + SB + 12, sums[0]);
    wr32(copy + SB + 16, sums[1]);
    image_write(path, copy);
    free(copy);
    out[0] = 0;
    rc = host_command(argv, 0, "/dev/null", out, sizeof(out));
    last = strstr(out, "Pass 1");
    check(rc == 0, "%s: e2fsck says %d: %.400s", where, rc, last ? last : out);
}

/* ---- the changes ---- */

/** Bring name `i` into the directory, or out of it for `in` 0, as the calls of
 * ext2_names.c do. 0 or -errno. */
static int name_turn(uint32_t i, int in)
{
    char name[EXT2_NAME_MAX + 1];
    uint32_t at, prev_at, len = (uint32_t)strlen(name_of(i));
    struct ext2_room room;
    struct ext2_scan sc;
    struct ext2_tx t;
    int rc;

    memcpy(name, name_of(i), len + 1);
    ext2_node_lock(dir);
    rc = ext2_tx_begin(em, &t, EXT2_DIR_ADD_ROOM + 1, 0);
    if (rc != 0) {
        ext2_node_unlock(dir);
        return rc;
    }
    if (in) {
        rc = ext2_dir_find_room(em, dir, name, len, &room);
        rc = rc > 0 ? -EEXIST : rc;
        rc = rc == 0 ? ext2_dir_add(em, dir, name, file[i % FILES], DIR_BACK, &room) : rc;
    } else {
        rc = ext2_dir_find(em, dir, name, &at, &prev_at, &sc);
        rc = rc == 0 ? -ENOENT : rc < 0 ? rc : ext2_dir_remove_at(em, dir, at, prev_at, &sc, 0);
    }
    ext2_tx_end(&t);
    ext2_node_unlock(dir);
    if (rc == 0) {
        have += in ? 1 : -1u;
        there[i] = (uint8_t)in;
    }
    return rc;
}

/** Whether the directory has name `i`: 1, 0 or -errno. */
static int name_find(uint32_t i)
{
    char name[EXT2_NAME_MAX + 1];
    uint32_t at, prev_at;
    struct ext2_scan sc;
    int rc;

    memcpy(name, name_of(i), strlen(name_of(i)) + 1);
    ext2_node_lock_shared(dir);
    rc = ext2_dir_find(em, dir, name, &at, &prev_at, &sc);
    ext2_node_unlock_shared(dir);
    return rc;
}

/** Look for every name below `most`: each is found or not as it should be. */
static void names_find(uint32_t most)
{
    uint32_t i;

    for (i = 0; i < most; i++) {
        int rc = name_find(i);

        if (!check(rc == there[i], "name %u of %u is found with %d", i, have, rc)) {
            break;
        }
    }
}

/** Make `turns` random changes of the names below `most`, which bring in
 * `more` of 16. */
static void names_turn(uint32_t turns, uint32_t most, uint32_t more)
{
    while (turns-- > 0) {
        uint32_t i = roll(most);
        int in = roll(16) < more, was = there[i], rc = name_turn(i, in);

        if (!check(rc == (in != was ? 0
                          : in      ? -EEXIST
                                    : -ENOENT),
                   "name %u goes %s with %d", i, in ? "in" : "out", rc)) {
            break;
        }
    }
}

/* ---- the walk for a file's name ---- */

/* The changes that another process makes in the directory each time the walk
 * lets it go. */
static uint32_t between;

/** `ext2_node_unlock`, and then those changes. */
static void unlock_changed(struct ext2_node *n)
{
    ext2_node_unlock(n);
    if (n == dir) {
        names_turn(between, 3000, 9);
    }
}

#define ext2_node_unlock unlock_changed
#include "../../rach2/sys/fs/ext2_path.c"
#undef ext2_node_unlock

/* ---- the listing ---- */

/* An open directory and what was read from it. */
static struct {
    void *open;
    uint32_t cursor;
    uint32_t most, got; /* names a call takes, and took */
    uint32_t dots;
    int loose; /* the directory is damaged: any answer will do */
} ls;
static uint8_t given[NAMES], stayed[NAMES]; /* since the listing began */
static uint32_t behind[NAMES];              /* the position after each */

/** Take an entry, when the call has room for it. */
static int ls_put(void *arg, const struct vfs_dirent *ent, uint32_t next)
{
    uint32_t i;

    (void)arg;
    if (ls.got == ls.most) {
        return 1;
    }
    ls.got++;
    check(next <= 0x7FFFFFFFu, "a position of %x", next);
    if (strcmp(ent->name, ".") == 0 || strcmp(ent->name, "..") == 0) {
        ls.dots++;
        return 0;
    }
    i = name_number(ent->name, (uint32_t)strlen(ent->name));
    if (check(i < NAMES || ls.loose, "a listing gives a name nobody gave") && i < NAMES) {
        given[i]++;
        behind[i] = next;
    }
    return 0;
}

/** Begin a listing. */
static void ls_open(void)
{
    memset(&ls, 0, sizeof(ls));
    memset(given, 0, sizeof(given));
    memcpy(stayed, there, sizeof(stayed));
    if (ext2_open(&mnt, dir, 0, &ls.open) != 0) {
        k_panic("the directory did not open");
    }
}

/** Read up to `most` names. Return those read, 0 at the end. */
static uint32_t ls_read(uint32_t most)
{
    struct vfs_dirent ent;
    int rc;

    ls.most = most;
    ls.got = 0;
    if (most == 1) {
        rc = ext2_readdir(&mnt, ls.open, &ls.cursor, &ent);
        if (rc == 1) {
            (void)ls_put(0, &ent, ls.cursor);
            rc = 0;
        }
    } else {
        rc = ext2_iterate(&mnt, ls.open, &ls.cursor, ls_put, 0);
    }
    check(rc == 0 || (ls.loose && rc == -EIO), "a listing ends with %d", rc);
    return rc == 0 ? ls.got : 0;
}

/** Note that some of the names that were there may have gone. */
static void ls_changed(void)
{
    uint32_t i;

    for (i = 0; i < NAMES; i++) {
        stayed[i] &= there[i];
    }
}

/** End the listing: each name that was there all the time was given once, and
 * no other more than that. */
static void ls_close(void)
{
    uint32_t i;

    for (i = 0; i < NAMES; i++) {
        if (given[i] > 1 || given[i] < stayed[i]) {
            check(0, "a listing gives name %u, %s all the time, %u times", i,
                  stayed[i] ? "there" : "not there", given[i]);
            break;
        }
    }
    check(ls.dots == 2, "a listing gives %u of '.' and '..'", ls.dots);
    ext2_release(&mnt, ls.open);
}

/** List the directory whole, `most` names a call. */
static void ls_all(uint32_t most)
{
    ls_open();
    while (ls_read(most) > 0) {
    }
    ls_close();
}

/* ---- the hashes ---- */

#define HASHED 300

/** A name of `len` bytes that a line of debugfs's commands can have, with bytes
 * from 128 on in every other one. */
static void name_any(char *name, uint32_t len)
{
    static const char plain[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+";
    int high = (int)roll(2);
    uint32_t i;

    for (i = 0; i < len; i++) {
        name[i] = (char)(high && roll(3) == 0 ? 128 + roll(128) : (uint32_t)plain[roll(65)]);
    }
    name[len] = 0;
}

/** Each hash of names of every length, with the default seed and with another,
 * is debugfs's, which counts the three with unsigned bytes from 3 on and takes
 * a hash it does not know for 0. */
static void hash_rows(void)
{
    static const char *const uuid[2] = {"00000000-0000-0000-0000-000000000000",
                                        "01234567-89ab-cdef-fedc-ba9876543210"};
    static const uint8_t raw[16] = {0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD, 0xEF,
                                    0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54, 0x32, 0x10};
    static char names[HASHED][EXT2_NAME_MAX + 1], out[HASHED * 1024];
    static uint8_t super[1024];
    const char *path = fix_path("hashes"), *at;
    const char *argv[] = {host_tool_path("debugfs"), "-f", path, 0};
    struct ext4_hash_seed seed;
    struct ext4_name_hash hash;
    unsigned major, minor;
    uint32_t i, k, s;

    row = "hash";
    for (i = 0; i < HASHED; i++) {
        name_any(names[i], i < 255 ? i + 1 : 1 + roll(40));
    }
    for (s = 0; s < 2; s++) {
        for (i = 0; i < 16; i++) {
            super[236 + i] = s ? raw[i] : 0;
        }
        for (k = 0; k < 6; k++) {
            void *f = fopen(path, "wb");

            for (i = 0; f && i < HASHED; i++) {
                fprintf(f, "dx_hash -h %u -s %s %s\n", k, uuid[s], names[i]);
            }
            if (!f || fclose(f) != 0 || host_command(argv, 0, "/dev/null", out, sizeof(out))) {
                printf("ext4_htree_hosttest: debugfs did not run\n");
                exit(1);
            }
            super[252] = (uint8_t)(k % 3);
            super[352] = k < 3 ? 1 : 2;
            ext4_hash_seed_read(&seed, super);
            for (i = 0, at = out; i < HASHED; i++) {
                at = strstr(at, "\nHash of ");
                at = at ? strstr(at, " is 0x") : 0;
                if (!at || sscanf(at, " is 0x%x (minor 0x%x)", &major, &minor) != 2) {
                    check(0, "debugfs printed %u of %u hashes", i, HASHED);
                    break;
                }
                check(ext4_name_hash(&seed, seed.version, names[i], (uint32_t)strlen(names[i]),
                                     &hash) == 0 &&
                          hash.major == major && hash.minor == minor,
                      "hash %u of %u bytes, seed %u: %x and %x, debugfs has %x and %x", k,
                      (unsigned)strlen(names[i]), s, hash.major, hash.minor, major, minor);
            }
        }
    }
    check(ext4_name_hash(&seed, 3, "a", 1, &hash) == -EINVAL, "a hash there is none of");
}

/* ---- the groups ---- */

/** The directories that mke2fs fills and e2fsck indexes: each name is found and
 * no other, in few reads, and changes go on from there. */
static void made_rows(void)
{
    static const struct {
        const char *name;
        int block, index;
        uint32_t names, filler;
    } rows[] = {{"made: an index of 4 KiB blocks", 4096, 1, 12000, 40},
                {"made: an index of two levels", 1024, 1, 6000, 200},
                {"made: an index of a few blocks", 1024, 1, 100, 60},
                {"made: blocks without an index", 1024, 0, 600, 30}};
    uint32_t r, i;

    for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        long most = 0;

        filler = rows[r].filler;
        volume_make(rows[r].block, 64, "dir_index", tree_make(rows[r].names), rows[r].names,
                    rows[r].index);
        volume_mount(rows[r].name);
        for (i = 0; i < rows[r].names; i++) {
            there[i] = 1;
        }
        have = rows[r].names;
        dir_judge("as it was made");
        check((dir_depth > 0) == rows[r].index, "its index has %u levels", dir_depth);
        names_find(rows[r].names + 2000);
        for (i = 0; i < 40 && rows[r].index; i++) {
            if (bcache_invalidate(&dev) != 0) {
                k_panic("the cache did not empty");
            }
            reads = 0;
            (void)name_find(roll(rows[r].names * 2));
            most = reads > most ? reads : most;
        }
        /* the index's blocks, the leaf and the three pointer blocks to them */
        check(most <= dir_depth + 1 + 3, "a name costs %ld reads", most);
        ls_all(100);
        for (i = 0; i < 4000; i++) {
            uint32_t k = rows[r].names + roll(3000);
            int rc = name_turn(k, !there[k]);

            if (!check(rc == 0, "name %u goes with %d", k, rc)) {
                break;
            }
        }
        dir_judge("changed");
        names_find(rows[r].names + 3000);
        ls_all(1);
        sound("changed");
        volume_drop();
    }
}

/** Directories as this driver leaves them on a volume without a journal, which
 * then gets one, as `tune2fs -j` does it: every name is found, and changes go
 * on. One of a single block gets its index when it is full, and one of more
 * never does. */
static void own_rows(void)
{
    static const struct {
        const char *name;
        uint32_t among; /* the names that come and go */
        int index;
    } rows[] = {{"own: a block of ext2's", 36, 1}, {"own: blocks of ext2's", 3000, 0}};
    static uint8_t kept[NAMES];
    uint32_t r, count, compat;

    filler = 80;
    for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        volume_make(4096, 32, "dir_index", tree_make(0), 0, 0);
        compat = rd32(disk + SB + 92);
        plain = 1;
        volume_mount(rows[r].name);
        plain = 0;
        names_turn(4000, rows[r].among, 8);
        if (bcache_sync(&dev) != 0) {
            k_panic("the cache was not written");
        }
        dir_judge("as ext2 left it");
        check((rd32(v_inode(dir_ino) + 4) == 4096) == rows[r].index, "it has %u bytes",
              rd32(v_inode(dir_ino) + 4));
        memcpy(kept, there, sizeof(kept));
        count = have;
        volume_drop();
        wr32(disk + SB + 92, compat);
        volume_mount(rows[r].name);
        memcpy(there, kept, sizeof(kept));
        have = count;
        names_find(rows[r].among);
        ls_all(7);
        names_turn(3000, 2000, 10);
        dir_judge("changed with a journal");
        check((dir_depth > 0) == rows[r].index, "its index has %u levels", dir_depth);
        names_find(rows[r].among);
        ls_all(100);
        sound("changed with a journal");
        volume_drop();
    }
}

/** A directory that starts empty, filled and emptied at random: with each hash,
 * with 1 KiB and 4 KiB blocks, with short and long names, and on a volume
 * without the feature. */
static void fill_rows(void)
{
    static const struct {
        const char *name;
        int block;
        const char *features;
        uint32_t version, sign, filler, most;
    } rows[] = {{"fill: half MD4, 1 KiB", 1024, "dir_index", 1, 1, 60, 6000},
                {"fill: TEA, 1 KiB, long names", 1024, "dir_index", 2, 2, 245, 4000},
                {"fill: legacy, 4 KiB", 4096, "dir_index", 0, 2, 30, 20000},
                {"fill: half MD4, 4 KiB, long names", 4096, "dir_index", 1, 2, 245, 6000},
                {"fill: no feature", 1024, "^dir_index", 1, 1, 60, 1500},
                {"fill: a hash there is none of", 1024, "dir_index", 6, 1, 60, 1500}};
    uint32_t r, k;

    for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        int index = r < 4;

        filler = rows[r].filler;
        volume_make(rows[r].block, 64, rows[r].features, tree_make(0), 0, 0);
        disk[HASH_VERSION] = (uint8_t)rows[r].version;
        wr32(disk + HASH_SIGN, rows[r].sign);
        volume_mount(rows[r].name);
        for (k = 0; k < 60 && !fails; k++) {
            names_turn(k < 20 ? 40 : rows[r].most / 25, rows[r].most, k / 15 % 2 ? 3 : 13);
            dir_judge("filled");
            if (k % 20 == 19) {
                names_find(rows[r].most);
                ls_all(50);
                sound("filled");
            }
        }
        check((dir_depth > 0) == index, "its index has %u levels", dir_depth);
        volume_drop();
    }
    printf("      %ld handles, of %u blocks at most of the %u asked for\n", handles, widest,
           EXT2_DIR_ADD_ROOM + 1);
}

/** The longest names on the smallest blocks, until the index of two levels is
 * full: -ENOSPC then, with every name still there, and room again for a name in
 * a leaf that has it. */
static void deep_rows(void)
{
    uint32_t i, k;
    int rc = 0;

    filler = 250;
    filled = 1;
    volume_make(1024, 128, "dir_index", tree_make(0), 0, 0);
    volume_mount("deep");
    for (i = 0; i < NAMES && rc == 0; i++) {
        rc = name_turn(i, 1);
        if (i % 4000 == 0) {
            dir_judge("filled");
        }
    }
    check(rc == -ENOSPC, "the index takes %u names and ends with %d", i, rc);
    check(strstr(record, "index is full") != 0, "the record is: %s", record);
    printf("      the index was full at %u names\n", have);
    dir_judge("full");
    check(dir_depth == 2, "the full index has %u levels", dir_depth);
    names_find(have + 100);
    ls_all(200);
    sound("full");
    for (k = 0; k < i - 1; k += 2) {
        rc = name_turn(k, 0);
        check(rc == 0, "name %u goes out with %d", k, rc);
    }
    for (k = i; k < i + 3000 && k < NAMES; k++) {
        (void)name_turn(k, 1);
    }
    dir_judge("half emptied and filled again");
    sound("half emptied and filled again");
    volume_drop();
    filled = 0;
}

#define SAME 30 /* the names made to share one of three hashes */

/** Take the two words `state` of the hash EXT4_HASH_LEGACY, of unsigned bytes,
 * on by the `len` bytes `name`. */
static void legacy_go(uint32_t state[2], const char *name, uint32_t len)
{
    uint32_t i;

    for (i = 0; i < len; i++) {
        uint32_t hash = state[1] + (state[0] ^ (uint32_t)(uint8_t)name[i] * 7152373u);

        hash -= hash >> 31 ? 0x7FFFFFFFu : 0;
        state[1] = state[0];
        state[0] = hash;
    }
}

/** Make name `i` one of `len` bytes whose legacy hash is `wanted`, of 31 bits:
 * the last byte is solved for, and those before it are tried. */
static void name_collide(uint32_t i, uint32_t len, uint32_t wanted)
{
    char *name = memory(EXT2_NAME_MAX + 1);
    uint32_t begun[2] = {0x12A3FE2Du, 0x37ABE8F9u}, state[2], tried, k, inverse = 1;
    uint32_t n = (uint32_t)snprintf(name, 16, "%u-", i);

    for (k = 0; k < 5; k++) {
        inverse *= 2 - 7152373u * inverse;
    }
    for (; n < len - 6; n++) {
        name[n] = (char)('a' + (i + n) % 26);
    }
    legacy_go(begun, name, n);
    for (tried = 0; tried < 1u << 20; tried++) {
        for (k = 0; k < 4; k++) {
            name[n + k] = (char)('A' + (tried >> k * 5 & 31u));
        }
        memcpy(state, begun, sizeof(state));
        legacy_go(state, name + n, 4);
        for (k = 1; k < 256; k++) {
            uint32_t hash = state[1] + (state[0] ^ k * 7152373u), last;

            hash -= hash >> 31 ? 0x7FFFFFFFu : 0;
            last = (hash ^ (wanted - state[0])) * inverse;
            if (last > 255) {
                last = (hash ^ (wanted + 0x7FFFFFFFu - state[0])) * inverse;
            }
            if (last > 0 && last < 256 && last != '/' && k != '/') {
                name[n + 4] = (char)k;
                name[n + 5] = (char)last;
                memcpy(state, begun, sizeof(state));
                legacy_go(state, name + n, 6);
                if (state[0] == wanted) {
                    special[i] = name;
                    return;
                }
            }
        }
    }
    printf("ext4_htree_hosttest: no name found for a hash\n");
    exit(1);
}

/** Names that share a hash, more than a block has room for: each is found, the
 * others beside them too, and a listing gives each once while they come and
 * go. */
static void collide_rows(void)
{
    static const uint32_t wanted[3] = {0x12345678u, 1u, 0x7FFFFFFEu};
    uint32_t i, k;

    filler = 100;
    volume_make(1024, 64, "dir_index", tree_make(0), 0, 0);
    disk[HASH_VERSION] = 0;
    wr32(disk + HASH_SIGN, 2);
    volume_mount("collide");
    for (i = 0; i < SAME; i++) {
        struct ext4_name_hash hash;

        name_collide(i, i % 2 ? 250 : 60, wanted[i % 3]);
        (void)ext4_name_hash(&em->hash, 0, special[i], (uint32_t)strlen(special[i]), &hash);
        check(hash.major == wanted[i % 3] << 1, "name %u hashes to %x", i, hash.major);
    }
    for (k = 0; k < 400; k++) {
        names_turn(1, SAME, 12);
        names_turn(2, 1500, 12);
        if (k % 20 == 0) {
            dir_judge("filled");
            names_find(1500);
        }
    }
    check(dir_depth > 0, "no index");
    for (k = 0; k < 20; k++) {
        ls_open();
        while (ls_read(1 + roll(3)) > 0) {
            names_turn(1, SAME, 8);
            ls_changed();
        }
        ls_close();
    }
    dir_judge("listed");
    names_find(1500);
    sound("listed");
    volume_drop();
}

/** A listing while 10,000 names come and go, which splits the blocks it reads:
 * from a directory of one block, and from one with an index of either depth,
 * a name, a few and many a call. */
static void list_rows(void)
{
    static const struct {
        const char *name;
        int block;
        uint32_t names, most, call, turns;
    } rows[] = {{"list: from one block", 1024, 12, 4000, 1, 60},
                {"list: from an index", 4096, 4000, 8000, 50, 120},
                {"list: from two levels", 1024, 9000, 14000, 300, 350},
                {"list: from one block of 4 KiB", 4096, 60, 9000, 7, 80}};
    uint32_t r, i, changes;

    for (r = 0; r < sizeof(rows) / sizeof(rows[0]); r++) {
        filler = 60;
        volume_make(rows[r].block, 64, "dir_index", tree_make(0), 0, 0);
        volume_mount(rows[r].name);
        for (i = 0; i < rows[r].names; i++) {
            (void)name_turn(i * (rows[r].most / rows[r].names), 1);
        }
        changes = 0;
        ls_open();
        while (ls_read(rows[r].call) > 0) {
            names_turn(rows[r].turns, rows[r].most, 11);
            changes += rows[r].turns;
            ls_changed();
        }
        ls_close();
        printf("      %s: %u changes, %u names there all the time\n", row, changes, rows[r].names);
        dir_judge("listed");
        sound("listed");
        volume_drop();
    }
}

/** A position goes on to be good after splits: a listing taken back to where it
 * was gives every name that came behind that place. */
static void seek_rows(void)
{
    static uint8_t later[NAMES];
    uint32_t i, k, position, turn;

    filler = 60;
    volume_make(1024, 64, "dir_index", tree_make(0), 0, 0);
    volume_mount("seek");
    for (turn = 0; turn < 12; turn++) {
        names_turn(turn < 3 ? 6 : 300, 6000, 14);
        ls_open();
        for (i = roll(have + 1) / 7; i > 0 && ls_read(7) > 0; i--) {
        }
        position = ls.cursor;
        memset(given, 0, sizeof(given));
        while (ls_read(100) > 0) {
        }
        memcpy(later, given, sizeof(later));
        names_turn(turn < 3 ? 6 : 1500, 6000, 9);
        for (k = 0; k < 2; k++) {
            memset(given, 0, sizeof(given));
            ls.cursor = position;
            while (ls_read(k ? 1 : 100) > 0) {
            }
            for (i = 0; i < NAMES; i++) {
                if (given[i] > 1 || (later[i] && there[i] && !given[i])) {
                    check(0, "turn %u: a listing from %x gives name %u %u times", turn, position, i,
                          given[i]);
                    break;
                }
            }
        }
        ls.cursor = 0;
        memset(given, 0, sizeof(given));
        memcpy(stayed, there, sizeof(stayed));
        ls.dots = 0;
        while (ls_read(64) > 0) {
        }
        ls_close();
    }
    volume_drop();
}

#define OWN 0xFFFFFFFBu /* the number of the block that the change is in */

/* A change of a sound index on the disk. */
static const struct {
    const char *name;
    int node;    /* whether of the first lower block, not of the root */
    uint32_t at; /* the byte in it */
    uint32_t len, value;
    int cut;          /* 1: a search may miss names, and a listing leave some out;
                       * 2: a search may, and a listing gives them all */
    const char *said; /* a part of the record, or NULL for none */
} damages[] = {
    {"damage: the root's limit", 0, 32, 2, 123, 0, "wrong count"},
    {"damage: the root's count of 0", 0, 34, 2, 0, 0, "wrong count"},
    {"damage: the root's count past its limit", 0, 34, 2, 125, 0, "wrong count"},
    {"damage: the largest count", 0, 34, 2, 0xFFFF, 0, "wrong count"},
    {"damage: the root names itself", 0, 36, 4, 0, 0, "past its end"},
    {"damage: a block past the end", 0, 36, 4, 0x0FFFFFFF, 0, "past its end"},
    {"damage: a leaf for an index block", 0, 36, 4, 1, 0, "names a block of names"},
    {"damage: an unknown hash", 0, 28, 1, 9, 0, "unknown kind"},
    {"damage: an unknown length", 0, 29, 1, 12, 0, "unknown kind"},
    {"damage: a third level", 0, 30, 1, 2, 0, "unknown kind"},
    {"damage: unknown flags", 0, 31, 1, 1, 0, "unknown kind"},
    {"damage: a reserved word", 0, 24, 4, 7, 0, "unknown kind"},
    {"damage: a short '..'", 0, 16, 2, 12, 1, "begin with"},
    {"damage: another name for '..'", 0, 21, 1, 'x', 1, "begin with"},
    {"damage: a lower limit", 1, 8, 2, 126, 0, "wrong count"},
    {"damage: a lower count of 0", 1, 10, 2, 0, 0, "wrong count"},
    {"damage: a lower count past the limit", 1, 10, 2, 128, 0, "wrong count"},
    {"damage: a lower block names the root", 1, 12, 4, 0, 0, "past its end"},
    {"damage: a lower block names a block past the end", 1, 12, 4, 60000, 0, "past its end"},
    {"damage: a lower block names itself for a leaf", 1, 20, 4, OWN, 0, "below itself"},
    {"damage: a level too few", 0, 30, 1, 0, 1, 0},
    {"damage: a hash out of order", 1, 40, 4, 0xFFFFFFF0u, 1, 0},
    {"damage: a hash that no name has", 1, 40, 4, 0xFFFFFFFEu, 2, "out of order"},
    {"damage: a lower block names a later leaf twice", 1, 20, 4, 3, 2, "not where its index"},
    {"damage: a lower block names an earlier leaf twice", 1, 52, 4, 3, 2, "not where its index"},
};

/** Empty the block `i` of the directory `ino` on the disk. */
static void leaf_empty(uint32_t ino, uint32_t i)
{
    memset(v_data(ino, i), 0, v_block());
    wr16(v_data(ino, i) + 4, v_block());
}

/** An index whose hashes go back, behind two leaves that are empty, where a
 * batch of a listing begins: going on at the hash that is read there would give
 * the same names for ever. The way down to that place meets none of them. */
static void damage_back(void)
{
    uint32_t ino = dir_ino, i;
    uint8_t *e = v_data(ino, rd32(v_data(ino, 0) + 36)) + 8;
    uint32_t middle = 1 + (rd16(e + 2) - 1) / 2;

    leaf_empty(ino, rd32(e + (middle - 1) * 8 + 4));
    leaf_empty(ino, rd32(e + middle * 8 + 4));
    wr32(e + (middle + 1) * 8, rd32(e + 8));
    wr32(e + (middle + 2) * 8, rd32(e + 8));
    volume_mount("damage: hashes that go back");
    said = "out of order";
    heard = 0;
    ls_open();
    ls.loose = 1;
    for (i = 0; i < 1000 && ls_read(10) > 0; i++) {
    }
    check(i < 1000 && heard, "a listing goes on after %u calls", i);
    ext2_release(&mnt, ls.open);
}

/** A leaf with a second ".", read a name a call: the position after the first
 * is not 0, from where a listing would begin again for ever. */
static void damage_dot(void)
{
    uint32_t ino = dir_ino, i;
    uint8_t *e = v_data(ino, rd32(v_data(ino, 0) + 36)) + 8;
    uint8_t *leaf = v_data(ino, rd32(e + 4));

    leaf[6] = 1;
    leaf[8] = '.';
    volume_mount("damage: a second '.'");
    said = "";
    ls_open();
    ls.loose = 1;
    for (i = 0; i < 4000 && ls_read(1) > 0; i++) {
    }
    check(i < 4000 && ls.dots == 3, "a listing goes on after %u calls, with %u dots", i, ls.dots);
    ext2_release(&mnt, ls.open);
}

/** Make the mounted directory's changes of a row that begins with damage on a
 * volume with checksums: names go in, or are refused with EIO. Every name that
 * was found before is found after them, read again from the disk, and so is
 * each that went in. How many did. */
static uint32_t damage_changes(void)
{
    static uint8_t found[NAMES];
    uint32_t i, in = 0;

    for (i = 0; i < NAMES; i++) {
        found[i] = i < 3000 && name_find(i) == 1;
    }
    for (i = 5000; i < 7000; i++) {
        int rc = name_turn(i, 1);

        check(rc == 0 || rc == -EIO, "name %u goes in with %d", i, rc);
        found[i] = rc == 0;
        in += rc == 0;
    }
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    for (i = 0; i < NAMES; i++) {
        int rc = found[i] ? name_find(i) : 1;

        if (!check(rc == 1, "name %u, found before, is found with %d", i, rc)) {
            break;
        }
    }
    return in;
}

/** An index on a volume with checksums and without the feature: the names are
 * looked for in every block, and none goes into a block of the index, where it
 * would leave the checksum without a place. */
static void damage_feature(void)
{
    wr32(disk + SB + 92, rd32(disk + SB + 92) & ~DIR_INDEX);
    volume_mount("damage: an index without the feature");
    said = "";
    check(name_find(1) == 1 && name_find(2999) == 1, "its names are not found");
    check(damage_changes() == 0, "names go into a directory whose index stays");
    check(rd32(v_inode(dir_ino) + 32) & INDEXED, "the index is given up");
}

/** An index block that names another for one of names, with the right checksum:
 * no name goes over the entries there. */
static void damage_other(void)
{
    uint32_t root = 32, node = 8, at;
    uint8_t *b = v_data(dir_ino, rd32(v_data(dir_ino, 0) + root + 4));
    uint32_t count = rd16(b + node + 2);

    wr32(b + node + count / 2 * 8 + 4, rd32(v_data(dir_ino, 0) + root + 12));
    at = node + rd16(b + node) * 8;
    count = sum_of(b, &at, node + count * 8);
    wr32(b + at, count);
    volume_mount("damage: an index block for one of names");
    said = "one of names";
    heard = 0;
    check(damage_changes() > 0, "no name goes in beside the damage");
    check(heard, "no record has '%s'", said);
}

/** Each damage of an index that a reader can see leaves every name found and
 * listed, by the scan, and names go on to come and go, after the index is given
 * up when its root is damaged; with the others each call ends. */
static void damage_rows(void)
{
    const char *tree;
    uint32_t r, i;

    filler = 200;
    tree = tree_make(3000);
    volume_make(1024, 32, "dir_index", tree, 3000, 1);
    {
        uint8_t *made = memory(disk_bytes);

        memcpy(made, disk, disk_bytes);
        volume_mount("damage: none");
        for (r = 0; r < sizeof(damages) / sizeof(damages[0]); r++) {
            uint32_t ino = dir_ino, block, value = damages[r].value;
            uint8_t *b;

            volume_drop();
            memcpy(disk, made, disk_bytes);
            block = damages[r].node ? rd32(v_data(ino, 0) + 36) : 0;
            value = value == OWN ? block : value;
            b = v_data(ino, block) + damages[r].at;
            for (i = 0; i < damages[r].len; i++) {
                b[i] = (uint8_t)(value >> 8 * i);
            }
            volume_mount(damages[r].name);
            for (i = 0; i < 3000; i++) {
                there[i] = 1;
            }
            have = 3000;
            said = damages[r].said ? damages[r].said : "";
            heard = 0;
            for (i = 0; i < 3300; i += damages[r].cut ? 1 : 7) {
                int rc = name_find(i);

                if (!check(damages[r].cut ? rc >= -EIO : rc == there[i], "name %u is found with %d",
                           i, rc)) {
                    break;
                }
            }
            check(!damages[r].said || heard || damages[r].cut == 2, "no record has '%s'", said);
            ls_open();
            ls.loose = damages[r].cut == 1;
            for (i = 0; i < 100 && ls_read(100) > 0; i++) {
            }
            check(i < 100, "a listing goes on after %u calls", i);
            if (damages[r].cut == 2) {
                check(heard, "no record of a listing has '%s'", said);
                ls_close();
                continue;
            }
            if (damages[r].cut) {
                ext2_release(&mnt, ls.open);
                for (i = 0; i < NAMES && given[i] < 2; i++) {
                }
                check(i == NAMES, "a listing gives name %u twice", i);
                continue;
            }
            ls_close();
            i = name_turn(5000, 1);
            check(i == 0, "a name goes in with %d", (int)i);
            check(damages[r].node || damages[r].at >= 36 ||
                      !(rd32(v_inode(dir_ino) + 32) & INDEXED),
                  "the index is still named");
            check(name_find(5000) == 1 && name_turn(7, 0) == 0 && name_find(7) == 0 &&
                      name_find(8) == 1,
                  "names do not come and go without the index");
        }
        volume_drop();
        memcpy(disk, made, disk_bytes);
        damage_back();
        volume_drop();
        memcpy(disk, made, disk_bytes);
        damage_dot();
        volume_drop();
        free(made);
    }
    volume_make(1024, 32, "dir_index,metadata_csum", tree, 3000, 1);
    {
        uint8_t *made = memory(disk_bytes);

        memcpy(made, disk, disk_bytes);
        damage_feature();
        volume_drop();
        memcpy(disk, made, disk_bytes);
        damage_other();
        volume_drop();
        said = "";
        free(made);
    }
}

/** On a volume with checksums each block of a directory has its own right one
 * after every change, the first block that mkdir makes, the first index and
 * the splits among them, and one that is wrong refuses the block. */
static void sums_rows(void)
{
    uint32_t k, bad = 0;
    uint8_t *b;
    void *node = 0;

    filler = 100;
    volume_make(1024, 64, "dir_index,metadata_csum", tree_make(2500), 2500, 1);
    volume_mount("sums: made");
    for (k = 0; k < 2500; k++) {
        there[k] = 1;
    }
    have = 2500;
    dir_judge("as it was made");
    names_find(2600);
    ls_all(100);
    b = v_data(dir_ino, 1);
    for (k = 0; k < 2000; k++) {
        uint32_t i = 2500 + roll(3000);

        check(name_turn(i, !there[i]) == 0, "name %u does not go", i);
    }
    dir_judge("changed");
    b = v_data(dir_ino, rd32(v_data(dir_ino, rd32(v_data(dir_ino, 0) + 36)) + 12));
    b[8] ^= 1;
    if (bcache_invalidate(&dev) != 0) {
        k_panic("the cache did not empty");
    }
    for (k = 0; k < 5500; k++) {
        int rc = name_find(k);

        bad += rc == -EIO;
        check(rc == there[k] || rc == -EIO, "name %u is found with %d", k, rc);
    }
    check(bad > 0 && bad < 60, "a block with a wrong checksum refuses %u names", bad);
    volume_drop();

    volume_make(1024, 64, "dir_index,metadata_csum", tree_make(0), 0, 0);
    volume_mount("sums: filled");
    vfs_ext2_type.ops->lock_node(&mnt, mnt.root);
    check(ext2_mkdir(&mnt, 0, "new", 0755) == 0, "no directory was made");
    vfs_ext2_type.ops->unlock_node(&mnt, mnt.root);
    ext2_put(&mnt, dir);
    check(ext2_lookup(&mnt, mnt.root, "new", &node) == 0, "the new directory is not there");
    dir = node;
    dir_ino = dir->ino;
    dir_judge("as mkdir made it");
    for (k = 0; k < 40 && !fails; k++) {
        names_turn(k < 10 ? 5 : 300, 6000, k / 10 % 2 ? 4 : 13);
        dir_judge("filled");
    }
    names_find(6000);
    ls_all(1);
    volume_drop();
}

/** A volume that gets full: a name that finds no block is refused, with the
 * directory as it was, and goes in once others have left. */
static void full_rows(void)
{
    uint32_t i, k, refused = 0;
    int rc;

    filler = 200;
    volume_make(1024, 3, "dir_index", tree_make(0), 0, 0);
    volume_mount("full");
    for (k = 0; k < 6; k++) {
        for (i = 0; i < 20000; i++) {
            if (there[i]) {
                continue;
            }
            rc = name_turn(i, 1);
            if (rc != 0) {
                check(rc == -ENOSPC, "name %u goes in with %d", i, rc);
                refused++;
                if (refused % 8 == 0) {
                    break;
                }
            }
        }
        dir_judge("full");
        names_find(have + 200);
        sound("full");
        for (i = k % 2; i < 20000; i += 2 + k % 3) {
            if (there[i]) {
                rc = name_turn(i, 0);
                check(rc == 0, "name %u goes out with %d", i, rc);
            }
        }
        dir_judge("emptied");
    }
    check(refused >= 40, "%u names refused", refused);
    volume_drop();
}

extern long kheap_host_fail_in;

/** An allocation that fails refuses the name and leaves the directory as it
 * was, no block is lost, and the journal goes on. */
static void memory_rows(void)
{
    uint32_t k, refused = 0, i;

    filler = 200;
    volume_make(1024, 16, "dir_index", tree_make(0), 0, 0);
    volume_mount("memory");
    for (k = 0; k < 12000; k++) {
        int rc;

        i = roll(9000);
        if (there[i]) {
            continue;
        }
        kheap_host_fail_in = 1 + (long)roll(16);
        rc = name_turn(i, 1);
        kheap_host_fail_in = 0;
        if (rc == 0) {
            continue;
        }
        refused++;
        check(rc == -ENOMEM, "name %u goes in with %d", i, rc);
        if (!check(!journal.error, "name %u stops the journal: %d", i, journal.error)) {
            break;
        }
        check(name_find(i) == 0, "a refused name is there");
        if (refused % 16 == 0) {
            dir_judge("a name refused");
        }
    }
    check(refused > 100, "%u names refused", refused);
    dir_judge("at the end");
    ls_open();
    while (ls_read(10) > 0) {
        struct vfs_dirent ent;
        uint32_t cursor = ls.cursor;
        int rc;

        kheap_host_fail_in = 1;
        rc = ext2_readdir(&mnt, ls.open, &cursor, &ent);
        kheap_host_fail_in = 0;
        if (rc == 1) {
            ls.most = ls.got + 1;
            (void)ls_put(0, &ent, cursor);
            ls.cursor = cursor;
        }
    }
    ls_close();
    sound("at the end");
    volume_drop();
}

/** A walk of the volume for the name of a file passes through the directory
 * while names come and go there, with an index and without one: it ends, finds
 * a name that stays and takes nothing for damage. */
static void path_rows(void)
{
    static const char *const features[2] = {"dir_index", "^dir_index"};
    static char path[4096];
    uint32_t r, i;

    filler = 100;
    for (r = 0; r < 2; r++) {
        volume_make(1024, 64, features[r], tree_make(0), 0, 0);
        volume_mount(r ? "path: no index" : "path: an index");
        names_turn(3000, 3000, 13);
        between = r ? 200 : 3;
        i = (uint32_t)-ext2_file_path(em, em->inodes + 1, path, sizeof(path));
        check(i == ENOENT, "a file that is not there is looked for with -%u", i);
        for (i = 0; i < FILES; i++) {
            int rc;

            file[i]->parent_hint = 0;
            rc = ext2_path(&mnt, file[i], path, sizeof(path));
            check(rc == 0, "a name of file %u is looked for with %d", i, rc);
        }
        between = 0;
        check(!(em->state & EXT2_ERROR_FS), "damage was reported: %s", record);
        dir_judge("walked");
        sound("walked");
        volume_drop();
    }
}

/** Run the groups, or with --NAME-only the one of that name. */
int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } groups[] = {
        {"--hash-only", hash_rows}, {"--made-only", made_rows}, {"--own-only", own_rows},
        {"--fill-only", fill_rows}, {"--deep-only", deep_rows}, {"--collide-only", collide_rows},
        {"--list-only", list_rows}, {"--seek-only", seek_rows}, {"--damage-only", damage_rows},
        {"--sums-only", sums_rows}, {"--full-only", full_rows}, {"--memory-only", memory_rows},
        {"--path-only", path_rows}};
    unsigned i, ran = 0;

    host_command_server();
    for (i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        if (argc < 2 || strcmp(argv[1], groups[i].name) == 0) {
            groups[i].run();
            ran++;
        }
    }
    if (ran == 0) {
        printf("ext4_htree_hosttest: usage: ext4_htree_hosttest [--NAME-only]\n");
        return 2;
    }
    printf("ext4_htree_hosttest: %s\n", fails ? "FAIL" : "pass");
    if (fails == 0) {
        fix_passed();
    }
    return fails != 0;
}
