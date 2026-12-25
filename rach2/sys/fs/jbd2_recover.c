/*
 * jbd2_recover.c: the replay of a journal of ext3 and ext4, as jbd2_recover.h
 * describes it.
 */

#include "jbd2_recover.h"
#include "crc32c.h"
#include "../lib/kdef.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"

#define PAGE_BYTES   4096u
#define TABLE_RUNS   (PAGE_BYTES / (uint32_t)sizeof(struct jbd2_run))
#define TABLE_LEAVES (PAGE_BYTES / (uint32_t)sizeof(void *))

#define MODE_TYPE    0xf000u /* the bits of i_mode for a file's type */
#define MODE_REGULAR 0x8000u
#define FLAG_ENCRYPT 0x800u /* i_flags: the file's bytes are encrypted */

/* ---- numbers on the disk ---- */

/** The 16-bit number at `p`. */
static uint32_t be16(const uint8_t *p)
{
    return (uint32_t)p[0] << 8 | p[1];
}

/** The 32-bit number at `p`. */
static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/** The 64-bit number at `p`. */
static uint64_t be64(const uint8_t *p)
{
    return (uint64_t)be32(p) << 32 | be32(p + 4);
}

/** Store `v` at `p`. */
static void be32_put(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/** The CRC-32C from `seed` over the `size` bytes at `p` with the four at `at`,
 * the checksum's own, taken as zeros. */
static uint32_t sum_without(uint32_t seed, const uint8_t *p, uint32_t size, uint32_t at)
{
    static const uint8_t none[4];

    seed = crc32c(seed, p, at);
    seed = crc32c(seed, none, 4);
    return crc32c(seed, p + at + 4, size - at - 4);
}

/* ---- tables ---- */

/** The page of records that holds record `i`, whose page is there. */
static struct jbd2_run *run_leaf(const struct jbd2_table *t, uint32_t i)
{
    return t->root[i / TABLE_RUNS / TABLE_LEAVES][i / TABLE_RUNS % TABLE_LEAVES];
}

struct jbd2_run *jbd2_table_at(const struct jbd2_table *t, uint32_t i)
{
    return &run_leaf(t, i)[i % TABLE_RUNS];
}

/** A page of zeros for the table while it has fewer than `most`: 0, -EFBIG or
 * -ENOMEM. */
static int run_page(struct jbd2_table *t, uint32_t most, void **page)
{
    if (t->pages >= most) {
        return -EFBIG;
    }
    *page = kalloc_pages(1, NULL);
    if (*page == NULL) {
        return -ENOMEM;
    }
    k_memset(*page, 0, PAGE_BYTES);
    t->pages++;
    return 0;
}

int jbd2_table_add(struct jbd2_table *t, const struct jbd2_run *run, uint32_t most)
{
    uint32_t leaf = t->count / TABLE_RUNS;
    void *page;
    int rc;

    if (leaf / TABLE_LEAVES >= TABLE_LEAVES) {
        return -EFBIG;
    }
    if (t->root == NULL) {
        rc = run_page(t, most, &page);
        if (rc != 0) {
            return rc;
        }
        t->root = page;
    }
    if (t->root[leaf / TABLE_LEAVES] == NULL) {
        rc = run_page(t, most, &page);
        if (rc != 0) {
            return rc;
        }
        t->root[leaf / TABLE_LEAVES] = page;
    }
    if (t->root[leaf / TABLE_LEAVES][leaf % TABLE_LEAVES] == NULL) {
        rc = run_page(t, most, &page);
        if (rc != 0) {
            return rc;
        }
        t->root[leaf / TABLE_LEAVES][leaf % TABLE_LEAVES] = page;
    }
    *jbd2_table_at(t, t->count) = *run;
    t->count++;
    return 0;
}

int jbd2_table_same(const struct jbd2_table *a, const struct jbd2_table *b)
{
    uint32_t i, same = a->count == b->count;

    for (i = 0; same && i < a->count; i++) {
        const struct jbd2_run *p = jbd2_table_at(a, i), *q = jbd2_table_at(b, i);

        same = p->phys == q->phys && p->count == q->count && p->block == q->block;
    }
    return (int)same;
}

void jbd2_table_free(struct jbd2_table *t)
{
    uint32_t i, k;

    for (i = 0; t->root != NULL && i < TABLE_LEAVES && t->root[i] != NULL; i++) {
        for (k = 0; k < TABLE_LEAVES && t->root[i][k] != NULL; k++) {
            kfree_pages(t->root[i][k], 1);
        }
        kfree_pages(t->root[i], 1);
    }
    if (t->root != NULL) {
        kfree_pages(t->root, 1);
    }
    k_memset(t, 0, sizeof *t);
}

/** Whether `a` comes before `b`: by its place, then by its block. */
static int run_before(const struct jbd2_run *a, const struct jbd2_run *b)
{
    return a->phys != b->phys ? a->phys < b->phys : a->block < b->block;
}

/** Move record `i` down the heap of the first `count` records until neither
 * of its children comes after it. */
static void table_sift(struct jbd2_table *t, uint32_t i, uint32_t count)
{
    struct jbd2_run moved = *jbd2_table_at(t, i);
    uint32_t child;

    while (i < count / 2) {
        child = 2 * i + 1;
        if (child + 1 < count && run_before(jbd2_table_at(t, child), jbd2_table_at(t, child + 1))) {
            child++;
        }
        if (!run_before(&moved, jbd2_table_at(t, child))) {
            break;
        }
        *jbd2_table_at(t, i) = *jbd2_table_at(t, child);
        i = child;
    }
    *jbd2_table_at(t, i) = moved;
}

/* A heap sort, which no order a disk can choose makes slow. */
void jbd2_table_sort(struct jbd2_table *t)
{
    struct jbd2_run last;
    uint32_t i;

    for (i = 1; i < t->count && !run_before(jbd2_table_at(t, i), jbd2_table_at(t, i - 1)); i++) {
    }
    if (i >= t->count) {
        return;
    }
    for (i = t->count / 2; i-- > 0;) {
        table_sift(t, i, t->count);
    }
    for (i = t->count; i-- > 1;) {
        last = *jbd2_table_at(t, i);
        *jbd2_table_at(t, i) = *jbd2_table_at(t, 0);
        *jbd2_table_at(t, 0) = last;
        table_sift(t, 0, i);
    }
}

struct jbd2_run *jbd2_table_find(const struct jbd2_table *t, uint64_t phys)
{
    uint32_t low = 0, high = t->count, mid;

    while (low < high) {
        mid = low + (high - low) / 2;
        if (jbd2_table_at(t, mid)->phys <= phys) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low == 0 ? NULL : jbd2_table_at(t, low - 1);
}

/* ---- the journal's blocks ---- */

/** The whole blocks of `size` bytes, or 0 when they are too many for 32
 * bits. */
static uint32_t size_blocks(uint64_t size, uint32_t block_size)
{
    uint32_t high = (uint32_t)(size >> 32), low = (uint32_t)size;

    if (high >= block_size) {
        return 0;
    }
    /* The block size is a power of two of 1,024 or more, and the product is
     * below 2^32 since `high` is below the block size. */
    return high * (0xffffffffu / block_size + 1u) + low / block_size;
}

/** Judge the run of `count` blocks at `phys` by itself: NULL, or the rule it
 * breaks. */
static const char *run_judge(const struct jbd2_volume *vol, const struct jbd2_inode *ino,
                             uint64_t phys, uint32_t count)
{
    if (phys == 0 || phys < vol->first || phys >= vol->blocks || count > vol->blocks - phys) {
        return "a journal outside its volume";
    }
    if (ino->owned != NULL && ino->owned(ino->arg, phys, count)) {
        return "a journal in the volume's own tables";
    }
    return NULL;
}

/** Read the runs of the file into `log->by_block`, joining those that follow
 * each other. */
static int log_read_runs(struct jbd2_log *log, const struct jbd2_volume *vol,
                         const struct jbd2_inode *ino, const char **why)
{
    struct jbd2_run run, *last = NULL;
    uint32_t at, count;
    uint64_t phys;
    int rc;

    for (at = 0; at < log->blocks; at += count) {
        phys = 0;
        count = log->blocks - at;
        rc = ino->map(ino->arg, at, &phys, &count);
        if (rc < 0) {
            *why = "a journal whose map cannot be read";
            return rc;
        }
        if (rc != 0 || count == 0) {
            *why = rc == JBD2_MAP_UNWRITTEN ? "a journal with an unwritten block"
                                            : "a journal with a hole";
            return -EUCLEAN;
        }
        if (count > log->blocks - at) {
            count = log->blocks - at;
        }
        *why = run_judge(vol, ino, phys, count);
        if (*why != NULL) {
            return -EUCLEAN;
        }
        if (last != NULL && last->phys + last->count == phys) {
            last->count += count;
            continue;
        }
        run.phys = phys;
        run.block = at;
        run.count = count;
        rc = jbd2_table_add(&log->by_block, &run, vol->pages / 2);
        if (rc != 0) {
            *why = "a journal in too many pieces";
            return rc;
        }
        last = jbd2_table_at(&log->by_block, log->by_block.count - 1);
    }
    return 0;
}

/** Sort a copy of the runs by their place, and find a block that two have. */
static int log_sort_runs(struct jbd2_log *log, const struct jbd2_volume *vol, const char **why)
{
    const struct jbd2_run *run, *last;
    uint32_t i;
    int rc;

    for (i = 0; i < log->by_block.count; i++) {
        rc = jbd2_table_add(&log->by_phys, jbd2_table_at(&log->by_block, i), vol->pages / 2);
        if (rc != 0) {
            *why = "a journal in too many pieces";
            return rc;
        }
    }
    jbd2_table_sort(&log->by_phys);
    for (i = 1; i < log->by_phys.count; i++) {
        last = jbd2_table_at(&log->by_phys, i - 1);
        run = jbd2_table_at(&log->by_phys, i);
        if (run->phys - last->phys < last->count) {
            *why = "a journal with a block twice";
            return -EUCLEAN;
        }
    }
    return 0;
}

/** Find and judge the journal's blocks, as jbd2_recover.h says. */
int jbd2_log_open(struct jbd2_log *log, const struct jbd2_volume *vol, const struct jbd2_inode *ino,
                  const char **why)
{
    int rc;

    k_memset(log, 0, sizeof *log);
    *why = NULL;
    log->blocks = size_blocks(ino->size, vol->block_size);
    if ((ino->mode & MODE_TYPE) != MODE_REGULAR) {
        *why = "a journal that is no regular file";
    } else if (ino->links == 0) {
        *why = "a journal that is a removed file";
    } else if (ino->flags & FLAG_ENCRYPT) {
        *why = "an encrypted journal";
    } else if (log->blocks > vol->blocks) {
        *why = "a journal longer than its volume";
    } else if (log->blocks < JBD2_MIN_BLOCKS) {
        *why = "a journal of a wrong length";
    }
    if (*why != NULL) {
        return -EUCLEAN;
    }
    rc = log_read_runs(log, vol, ino, why);
    if (rc == 0) {
        rc = log_sort_runs(log, vol, why);
    }
    if (rc != 0) {
        jbd2_log_close(log);
    }
    return rc;
}

/** Give back the log's tables. */
void jbd2_log_close(struct jbd2_log *log)
{
    jbd2_table_free(&log->by_block);
    jbd2_table_free(&log->by_phys);
    log->blocks = 0;
}

/** Find block `block` of the journal, as jbd2_recover.h says. */
uint32_t jbd2_log_block(const struct jbd2_log *log, uint32_t block, uint64_t *phys)
{
    uint32_t low = 0, high = log->by_block.count, mid;
    const struct jbd2_run *run;

    if (block >= log->blocks) {
        return 0;
    }
    while (high - low > 1) {
        mid = low + (high - low) / 2;
        if (jbd2_table_at(&log->by_block, mid)->block <= block) {
            low = mid;
        } else {
            high = mid;
        }
    }
    run = jbd2_table_at(&log->by_block, low);
    *phys = run->phys + (block - run->block);
    return run->count - (block - run->block);
}

/** Whether block `phys` of the volume is one of the journal's. */
int jbd2_log_holds(const struct jbd2_log *log, uint64_t phys)
{
    const struct jbd2_run *run = jbd2_table_find(&log->by_phys, phys);

    return run != NULL && phys - run->phys < run->count;
}

/* ---- the superblock ---- */

/** Judge the features of a superblock of version 2: 0, or a negative errno
 * with the reason. */
static int super_features(const uint8_t *raw, const struct jbd2_super *super, const char **why)
{
    const uint32_t known = JBD2_INCOMPAT_REVOKE | JBD2_INCOMPAT_64BIT | JBD2_INCOMPAT_ASYNC_COMMIT |
                           JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3 |
                           JBD2_INCOMPAT_FAST_COMMIT;
    uint32_t sums = super->incompat & (JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3);

    *why = NULL;
    if (be32(raw + JBD2_S_RO_COMPAT) != 0 || (super->incompat & ~known) != 0) {
        *why = "a journal with unknown features";
    } else if (super->incompat & JBD2_INCOMPAT_FAST_COMMIT) {
        *why = "a journal with fast commits";
    } else if (super->incompat & JBD2_INCOMPAT_ASYNC_COMMIT) {
        *why = "a journal with asynchronous commits";
    } else if (be32(raw + JBD2_S_NR_USERS) > 1) {
        *why = "a journal of more than one volume";
    }
    if (*why != NULL) {
        return -EOPNOTSUPP;
    }
    if (sums == 0) {
        return 0;
    }
    if (sums == (JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3) ||
        (super->compat & JBD2_COMPAT_CHECKSUM)) {
        *why = "a journal with two kinds of checksum";
        return -EUCLEAN;
    }
    if (raw[JBD2_S_CHECKSUM_TY] != JBD2_CRC32C_CHKSUM) {
        *why = "a journal with an unknown kind of checksum";
        return -EUCLEAN;
    }
    if (be32(raw + JBD2_S_CHECKSUM) != sum_without(~0u, raw, JBD2_SUPER_BYTES, JBD2_S_CHECKSUM)) {
        *why = "a journal superblock with a wrong checksum";
        return -EBADMSG;
    }
    return 0;
}

/** The bytes of a tag by the journal's features. */
static uint32_t super_tag_bytes(const struct jbd2_super *super)
{
    uint32_t bytes = 8;

    if (super->incompat & JBD2_INCOMPAT_CSUM_V3) {
        return 16;
    }
    if (super->incompat & JBD2_INCOMPAT_CSUM_V2) {
        bytes += 2;
    }
    if (super->incompat & JBD2_INCOMPAT_64BIT) {
        bytes += 4;
    }
    return bytes;
}

/** Read and judge a journal's superblock, as jbd2_recover.h says. */
int jbd2_super_read(const uint8_t *raw, uint32_t block_size, uint32_t blocks,
                    struct jbd2_super *super, const char **why)
{
    uint32_t type = be32(raw + 4);
    int rc;

    k_memset(super, 0, sizeof *super);
    if (be32(raw) != JBD2_MAGIC || (type != JBD2_SUPER_V1 && type != JBD2_SUPER_V2)) {
        *why = "a journal without a superblock";
        return -EUCLEAN;
    }
    if (be32(raw + JBD2_S_BLOCKSIZE) != block_size) {
        *why = "a journal of another block size";
        return -EUCLEAN;
    }
    super->version = type == JBD2_SUPER_V1 ? 1 : 2;
    if (super->version == 2) {
        super->compat = be32(raw + JBD2_S_COMPAT);
        super->incompat = be32(raw + JBD2_S_INCOMPAT);
        rc = super_features(raw, super, why);
        if (rc != 0) {
            return rc;
        }
    }
    super->first = be32(raw + JBD2_S_FIRST);
    super->last = be32(raw + JBD2_S_MAXLEN);
    super->sequence = be32(raw + JBD2_S_SEQUENCE);
    super->start = be32(raw + JBD2_S_START);
    super->error = be32(raw + JBD2_S_ERRNO);
    /* Linux wants JBD2_MIN_BLOCKS from s_first on, less the superblock. */
    if (super->last > blocks || super->last < JBD2_MIN_BLOCKS || super->first == 0 ||
        super->first > super->last - (JBD2_MIN_BLOCKS - 1)) {
        *why = "a journal superblock with a wrong length";
        return -EUCLEAN;
    }
    if (super->start != 0 && (super->start < super->first || super->start >= super->last)) {
        *why = "a journal that starts outside itself";
        return -EUCLEAN;
    }
    super->tag_bytes = super_tag_bytes(super);
    if (super->incompat & (JBD2_INCOMPAT_CSUM_V2 | JBD2_INCOMPAT_CSUM_V3)) {
        super->tail = 4;
        super->seed = crc32c(~0u, raw + JBD2_S_UUID, 16);
    }
    return 0;
}

/** Store the next transaction's ID and the log's start, as jbd2_recover.h
 * says. */
void jbd2_super_tail(uint8_t *raw, const struct jbd2_super *super, uint32_t sequence,
                     uint32_t start)
{
    be32_put(raw + JBD2_S_SEQUENCE, sequence);
    be32_put(raw + JBD2_S_START, start);
    if (super->tail != 0) {
        be32_put(raw + JBD2_S_CHECKSUM, sum_without(~0u, raw, JBD2_SUPER_BYTES, JBD2_S_CHECKSUM));
    }
}

/* ---- reading the log ---- */

#define WINDOW_BYTES 131072u /* read at once where the log is read in order */
#define PEEK_BLOCKS  4u      /* and after a jump over copied blocks */

/*
 * A replay under way. A position is a count of blocks from the start of the
 * log on, which goes round at the journal's end; a pass that has come to
 * `length` has seen every block once, and ends whatever the blocks say.
 */
struct replay {
    const struct jbd2_volume *vol;
    const struct jbd2_log *log;
    struct jbd2_recovery *out;
    struct jbd2_super super;
    uint32_t length;
    uint8_t *head;             /* a copy of the descriptor being read */
    uint8_t *window;           /* blocks of the log read ahead */
    uint32_t window_pages;     /* its size, for kfree_pages */
    uint32_t window_most;      /* the blocks it has room for */
    uint32_t held_at, held;    /* the position and the count it holds */
    struct jbd2_table revokes; /* `block` is the transaction, from 0 */
    uint32_t transactions;     /* the whole ones, by the first pass */
    int damaged;               /* the one after them has a wrong checksum */
    uint32_t *crc_table;       /* for JBD2_COMPAT_CHECKSUM */
};

/* A block of the log that its header says belongs to the transaction. */
struct record {
    uint32_t type; /* JBD2_DESCRIPTOR, _COMMIT or _REVOKE */
    uint32_t at;   /* the position after it */
    int sound;     /* its checksum is right, or it has none */
};

/** The pages of a block. */
static uint32_t block_pages(const struct replay *r)
{
    return (r->vol->block_size + PAGE_BYTES - 1) / PAGE_BYTES;
}

/** The block of the journal at position `at`, below the length. */
static uint32_t log_place(const struct replay *r, uint32_t at)
{
    uint32_t to_end = r->super.last - r->super.start;

    return at < to_end ? r->super.start + at : r->super.first + (at - to_end);
}

/** Point `*block` at the block at position `at`, below the length; it stays
 * there until the next call. A read of several that fails is made again for
 * the one alone, since the others may never be needed. */
static int log_get(struct replay *r, uint32_t at, uint8_t **block)
{
    uint32_t place = log_place(r, at), count, run;
    uint64_t phys;
    int rc;

    if (at - r->held_at >= r->held) {
        count = at - r->held_at <= 2 * r->window_most ? r->window_most : PEEK_BLOCKS;
        run = jbd2_log_block(r->log, place, &phys);
        if (run == 0) {
            r->out->why = "a journal that starts outside itself";
            return -EUCLEAN;
        }
        count = count < r->window_most ? count : r->window_most;
        count = count < r->length - at ? count : r->length - at;
        count = count < r->super.last - place ? count : r->super.last - place;
        count = count < run ? count : run;
        r->held = 0;
        rc = r->vol->read(r->vol->arg, phys, count, r->window);
        if (rc != 0 && count > 1) {
            count = 1;
            rc = r->vol->read(r->vol->arg, phys, 1, r->window);
        }
        if (rc != 0) {
            r->out->why = "a block of the journal that cannot be read";
            return rc;
        }
        r->held_at = at;
        r->held = count;
    }
    *block = r->window + (at - r->held_at) * r->vol->block_size;
    return 0;
}

/** Read the block at position `at` as a record of transaction `n`, counted
 * from the first of the log. Returns 1 with `*rec`, whose block is in
 * `r->head`; 0 when it is none, which ends the log; or a negative errno. */
static int record_get(struct replay *r, uint32_t at, uint32_t n, struct record *rec)
{
    uint32_t size = r->vol->block_size;
    uint8_t *block;
    int rc;

    if (at >= r->length) {
        return 0;
    }
    rc = log_get(r, at, &block);
    if (rc != 0) {
        return rc;
    }
    rec->type = be32(block + 4);
    rec->at = at + 1;
    rec->sound = 1;
    if (be32(block) != JBD2_MAGIC || be32(block + 8) != r->super.sequence + n ||
        (rec->type != JBD2_DESCRIPTOR && rec->type != JBD2_COMMIT && rec->type != JBD2_REVOKE)) {
        return 0;
    }
    if (r->super.tail != 0 && rec->type != JBD2_COMMIT) {
        rec->sound = be32(block + size - 4) == sum_without(r->super.seed, block, size, size - 4);
    }
    k_memcpy(r->head, block, size);
    return 1;
}

/* A tag of a descriptor. */
struct tag {
    uint64_t blk;
    uint32_t flags;
    uint32_t sum;
};

/** Read the tag at byte `*at` of the descriptor in `r->head`, and move `*at`
 * to the next. Returns 0 when no whole tag is left in the block. */
static int tag_get(const struct replay *r, uint32_t *at, struct tag *tag)
{
    const uint8_t *p = r->head + *at;

    if (*at + r->super.tag_bytes > r->vol->block_size - r->super.tail) {
        return 0;
    }
    tag->blk = be32(p);
    if (r->super.incompat & JBD2_INCOMPAT_64BIT) {
        tag->blk |= (uint64_t)be32(p + 8) << 32;
    }
    tag->flags = be16(p + 6);
    tag->sum = r->super.incompat & JBD2_INCOMPAT_CSUM_V3 ? be32(p + 12) : be16(p + 4);
    *at += r->super.tag_bytes;
    if (!(tag->flags & JBD2_TAG_SAME_UUID)) {
        *at += 16;
    }
    if (tag->flags & JBD2_TAG_LAST) {
        *at = r->vol->block_size;
    }
    return 1;
}

/** The tags of the descriptor in `r->head`, one for each block after it. */
static uint32_t tags_count(const struct replay *r)
{
    uint32_t at = JBD2_HEADER, count = 0;
    struct tag tag;

    while (tag_get(r, &at, &tag)) {
        count++;
    }
    return count;
}

/* ---- the first pass: where the log ends ---- */

void jbd2_crc_be_fill(uint32_t *table)
{
    uint32_t i, c;
    int k;

    for (i = 0; i < 256; i++) {
        c = i << 24;
        for (k = 0; k < 8; k++) {
            c = (c & 0x80000000u) ? (c << 1) ^ 0x04c11db7u : c << 1;
        }
        table[i] = c;
    }
}

uint32_t jbd2_crc_be(const uint32_t *table, uint32_t crc, const uint8_t *p, uint32_t len)
{
    while (len-- > 0u) {
        crc = (crc << 8) ^ table[(crc >> 24) ^ *p++];
    }
    return crc;
}

/** Carry the older checksum over the descriptor in `r->head` and the `count`
 * blocks it describes from position `at` on. */
static int scan_sum(struct replay *r, uint32_t at, uint32_t count, uint32_t *crc)
{
    uint8_t *block;
    int rc;

    *crc = jbd2_crc_be(r->crc_table, *crc, r->head, r->vol->block_size);
    for (; count > 0 && at < r->length; count--, at++) {
        rc = log_get(r, at, &block);
        if (rc != 0) {
            return rc;
        }
        *crc = jbd2_crc_be(r->crc_table, *crc, block, r->vol->block_size);
    }
    return 0;
}

/** Whether the commit block in `r->head` has the right checksum: the older
 * one against `crc`, taken over the transaction, or none; or the block's own.
 * A disk may have written only the sector with the commit's fields, so the
 * block is also right when it is with zeros after them. */
static int commit_sound(const struct replay *r, uint32_t crc)
{
    static const uint8_t zeros[64];
    const uint8_t *p = r->head;
    uint32_t found = be32(p + JBD2_C_CHKSUM), sum, at;

    if (r->super.compat & JBD2_COMPAT_CHECKSUM) {
        if (p[JBD2_C_CHKSUM_TYPE] == JBD2_CRC32_CHKSUM && p[JBD2_C_CHKSUM_SIZE] == 4) {
            return found == crc;
        }
        return p[JBD2_C_CHKSUM_TYPE] == 0 && p[JBD2_C_CHKSUM_SIZE] == 0 && found == 0;
    }
    if (r->super.tail == 0 ||
        found == sum_without(r->super.seed, p, r->vol->block_size, JBD2_C_CHKSUM)) {
        return 1;
    }
    sum = sum_without(r->super.seed, p, JBD2_C_BYTES, JBD2_C_CHKSUM);
    for (at = JBD2_C_BYTES; at < r->vol->block_size; at += sizeof zeros) {
        sum = crc32c(sum, zeros, sizeof zeros);
    }
    return found == sum;
}

/** Find the end of the log and count its whole transactions. */
static int scan(struct replay *r)
{
    uint32_t at = 0, n = 0, crc = ~0u, count;
    uint64_t time, last_time = 0;
    int rc, stale = 0; /* a record of the transaction has a wrong checksum */
    struct record rec;

    while ((rc = record_get(r, at, n, &rec)) == 1) {
        at = rec.at;
        stale |= !rec.sound;
        if (rec.type == JBD2_DESCRIPTOR) {
            count = tags_count(r);
            if ((r->super.compat & JBD2_COMPAT_CHECKSUM) != 0) {
                rc = scan_sum(r, at, count, &crc);
                if (rc != 0) {
                    return rc;
                }
            }
            if (count >= r->length - at) {
                break; /* no room for a commit block */
            }
            at += count;
        } else if (rec.type == JBD2_COMMIT) {
            time = be64(r->head + JBD2_C_SEC);
            if (stale || !commit_sound(r, crc)) {
                if (time < last_time) {
                    break; /* left over from an older use of the log */
                }
                if (stale) {
                    r->out->why = "a journal record with a wrong checksum";
                    return -EBADMSG;
                }
                r->damaged = 1;
                break;
            }
            last_time = time;
            crc = ~0u;
            r->transactions = ++n;
        }
    }
    return rc < 0 ? rc : 0;
}

/* ---- the second pass: the revokes, and where the tags lead ---- */

/** Sort the revokes and keep the latest of each block. */
static void revokes_settle(struct jbd2_table *t)
{
    uint32_t i, kept = 0;

    jbd2_table_sort(t);
    for (i = 0; i < t->count; i++) {
        if (kept > 0 && jbd2_table_at(t, kept - 1)->phys == jbd2_table_at(t, i)->phys) {
            kept--;
        }
        *jbd2_table_at(t, kept) = *jbd2_table_at(t, i);
        kept++;
    }
    t->count = kept;
}

/** Keep the revokes of the block in `r->head`, of transaction `n`. One of a
 * block outside the volume says nothing, since no tag may name it. */
static int revokes_add(struct replay *r, uint32_t n)
{
    uint32_t most = r->vol->pages, end = be32(r->head + JBD2_R_COUNT), at, before;
    uint32_t bytes = r->super.incompat & JBD2_INCOMPAT_64BIT ? 8 : 4;
    struct jbd2_run run;
    int rc;

    if (end > r->vol->block_size - r->super.tail) {
        r->out->why = "a revoke block with a wrong count";
        return -EUCLEAN;
    }
    run.block = n;
    run.count = 0;
    for (at = JBD2_R_HEADER; at + bytes <= end; at += bytes) {
        run.phys = bytes == 8 ? be64(r->head + at) : be32(r->head + at);
        r->out->revokes++;
        if (run.phys < r->vol->first || run.phys >= r->vol->blocks) {
            continue;
        }
        rc = jbd2_table_add(&r->revokes, &run, most);
        if (rc == -EFBIG) {
            /* The room is used again only when half of it comes free, so
             * that the sorting stays in proportion to the records. */
            before = r->revokes.count;
            revokes_settle(&r->revokes);
            if (before > 0 && r->revokes.count <= before / 2) {
                rc = jbd2_table_add(&r->revokes, &run, most);
            }
        }
        if (rc != 0) {
            r->out->why = "a journal whose revokes need too much memory";
            return rc;
        }
    }
    return 0;
}

/** Whether a copy of `blk` in transaction `n` is revoked by it or a later
 * one. */
static int revoked(const struct replay *r, uint64_t blk, uint32_t n)
{
    const struct jbd2_run *run = jbd2_table_find(&r->revokes, blk);

    return run != NULL && run->phys == blk && run->block >= n;
}

/** Check that every tag of the descriptor in `r->head` names a block of the
 * volume that is not the journal's, and count them. The superblock, the
 * bitmaps and the inode tables are what a journal is for, and may be
 * named. */
static int targets_check(struct replay *r, uint32_t *count)
{
    uint32_t at = JBD2_HEADER;
    struct tag tag;

    for (*count = 0; tag_get(r, &at, &tag); (*count)++) {
        if (tag.blk < r->vol->first || tag.blk >= r->vol->blocks) {
            r->out->why = "a journal that writes outside its volume";
            return -EUCLEAN;
        }
        if (jbd2_log_holds(r->log, tag.blk)) {
            r->out->why = "a journal that writes over itself";
            return -EUCLEAN;
        }
    }
    return 0;
}

/* ---- the third pass: the blocks to their places ---- */

/** Whether `block`, the copy of transaction `n` that `tag` describes, has the
 * right checksum. */
static int copy_sound(const struct replay *r, const struct tag *tag, const uint8_t *block,
                      uint32_t n)
{
    uint8_t sequence[4];
    uint32_t sum;

    if (r->super.tail == 0) {
        return 1;
    }
    be32_put(sequence, r->super.sequence + n);
    sum = crc32c(crc32c(r->super.seed, sequence, 4), block, r->vol->block_size);
    return tag->sum == (r->super.incompat & JBD2_INCOMPAT_CSUM_V3 ? sum : sum & 0xffffu);
}

/** Write the blocks that the descriptor in `r->head` describes, which begin at
 * position `*at`, and move it past them. A copy that cannot be read or is
 * damaged is left out, as Linux leaves it, and the first such fault goes to
 * `*fault`; a write that fails is returned. */
static int blocks_put(struct replay *r, uint32_t n, uint32_t *at, int *fault)
{
    uint32_t byte = JBD2_HEADER;
    struct tag tag;
    uint8_t *block;
    int rc;

    for (; tag_get(r, &byte, &tag); (*at)++) {
        if (revoked(r, tag.blk, n)) {
            r->out->revoked++;
            continue;
        }
        rc = log_get(r, *at, &block);
        if (rc == 0 && !copy_sound(r, &tag, block, n)) {
            r->out->why = "a copied block with a wrong checksum";
            rc = -EBADMSG;
        }
        if (rc != 0) {
            *fault = *fault != 0 ? *fault : rc;
            continue;
        }
        if (tag.flags & JBD2_TAG_ESCAPE) {
            be32_put(block, JBD2_MAGIC);
        }
        rc = r->vol->write(r->vol->arg, tag.blk, block);
        if (rc != 0) {
            r->out->why = "a block that cannot be written to its place";
            return rc;
        }
        r->out->written++;
    }
    return 0;
}

/** Go over the whole transactions again: with `put` 0 gather the revokes and
 * check the tags, writing nothing, and with 1 write the blocks. */
static int walk(struct replay *r, int put)
{
    uint32_t at = 0, n = 0, count;
    struct record rec;
    int rc, fault = 0;

    r->held_at = r->held = 0;
    while (n < r->transactions) {
        rc = record_get(r, at, n, &rec);
        if (rc == 0 || (rc == 1 && !rec.sound)) {
            r->out->why = "a journal that reads differently each time";
            rc = -EIO;
        }
        if (rc < 0) {
            return rc;
        }
        at = rec.at;
        rc = 0;
        if (rec.type == JBD2_COMMIT) {
            n++;
        } else if (rec.type == JBD2_DESCRIPTOR && put) {
            rc = blocks_put(r, n, &at, &fault);
        } else if (rec.type == JBD2_DESCRIPTOR) {
            rc = targets_check(r, &count);
            at += count;
        } else if (!put) {
            rc = revokes_add(r, n);
        }
        if (rc != 0) {
            return rc;
        }
    }
    return fault;
}

/* ---- the whole ---- */

/** Get the memory of a replay: -ENOMEM, or 0. */
static int replay_memory(struct replay *r)
{
    uint32_t least = block_pages(r);

    r->head = kalloc_pages(least, NULL);
    r->window_pages = WINDOW_BYTES / PAGE_BYTES;
    while (r->window == NULL && r->window_pages > least) {
        r->window = kalloc_pages_try(r->window_pages, NULL);
        if (r->window == NULL) {
            r->window_pages /= 2;
        }
    }
    if (r->window == NULL) {
        r->window_pages = least;
        r->window = kalloc_pages(least, NULL);
    }
    r->window_most = r->window_pages * PAGE_BYTES / r->vol->block_size;
    return r->head == NULL || r->window == NULL ? -ENOMEM : 0;
}

/** Give a replay's memory back. */
static void replay_free(struct replay *r)
{
    if (r->head != NULL) {
        kfree_pages(r->head, block_pages(r));
    }
    if (r->window != NULL) {
        kfree_pages(r->window, r->window_pages);
    }
    kfree(r->crc_table);
    jbd2_table_free(&r->revokes);
    kfree(r);
}

/** Read the superblock into `r->head`. */
static int replay_super(struct replay *r, uint64_t *phys)
{
    int rc;

    if (jbd2_log_block(r->log, 0, phys) == 0) {
        r->out->why = "a journal of no blocks";
        return -EUCLEAN;
    }
    rc = r->vol->read(r->vol->arg, *phys, 1, r->head);
    if (rc != 0) {
        r->out->why = "a journal superblock that cannot be read";
        return rc;
    }
    return jbd2_super_read(r->head, r->vol->block_size, r->log->blocks, &r->super, &r->out->why);
}

/** Flush the volume. */
static int replay_flush(struct replay *r)
{
    int rc = r->vol->flush(r->vol->arg);

    if (rc != 0 && r->out->why == NULL) {
        r->out->why = "a flush that failed";
    }
    return rc;
}

/** Write the superblock in `r->head`, whose log starts at `start` and goes on
 * with the transaction `sequence`, to its place `phys`, and flush it. */
static int super_put(struct replay *r, uint64_t phys, uint32_t sequence, uint32_t start)
{
    int rc;

    jbd2_super_tail(r->head, &r->super, sequence, start);
    rc = r->vol->write(r->vol->arg, phys, r->head);
    if (rc != 0) {
        r->out->why = "a journal superblock that cannot be written";
        return rc;
    }
    return replay_flush(r);
}

/** Make the log empty on the disk. The next transaction's ID passes over the
 * one that ended the log, whose blocks may still lie there; and when that one
 * was damaged, over every ID the log may hold after it. */
static int replay_empty(struct replay *r)
{
    uint64_t phys;
    int rc;

    r->out->sequence = r->super.sequence + r->transactions + 1;
    if (r->damaged) {
        r->out->sequence += r->length;
    }
    rc = replay_super(r, &phys);
    return rc != 0 ? rc : super_put(r, phys, r->out->sequence, 0);
}

/** The second pass and the third, and the flush of what the third wrote, made
 * after a fault too, so that no write of it is left waiting. */
static int replay_put(struct replay *r)
{
    int rc = walk(r, 0), flushed;

    if (rc != 0) {
        return rc;
    }
    revokes_settle(&r->revokes);
    rc = walk(r, 1);
    flushed = replay_flush(r);
    if (rc == 0) {
        rc = flushed;
    }
    if (rc == 0 && r->damaged) {
        r->out->why = "a commit block with a wrong checksum";
        rc = -EBADMSG;
    }
    return rc;
}

/** A replay with its memory taken. */
static int replay_run(struct replay *r, int how)
{
    uint64_t phys;
    int rc = replay_super(r, &phys);

    if (rc != 0) {
        return rc;
    }
    if (how == JBD2_CLEAR) {
        be32_put(r->head + JBD2_S_ERRNO, 0);
        return super_put(r, phys, r->super.sequence, r->super.start);
    }
    r->out->error = r->super.error;
    r->out->sequence = r->super.sequence + 1;
    if (r->super.start == 0) {
        return 0;
    }
    r->length = r->super.last - r->super.first;
    if (r->super.compat & JBD2_COMPAT_CHECKSUM) {
        r->crc_table = kmalloc(256 * sizeof *r->crc_table);
        if (r->crc_table == NULL) {
            return -ENOMEM;
        }
        jbd2_crc_be_fill(r->crc_table);
    }
    rc = scan(r);
    if (rc == -EBADMSG && how == JBD2_WIPE) {
        r->damaged = 1; /* no harm to a log that is thrown away */
        r->out->why = NULL;
        rc = 0;
    }
    if (rc != 0) {
        return rc;
    }
    r->out->transactions = r->transactions;
    if (how == JBD2_REPLAY) {
        rc = replay_put(r);
    }
    return rc != 0 ? rc : replay_empty(r);
}

/** Replay the journal or make it empty, as jbd2_recover.h says. */
int jbd2_recover(const struct jbd2_volume *vol, const struct jbd2_log *log, int how,
                 struct jbd2_recovery *out)
{
    struct replay *r;
    int rc;

    k_memset(out, 0, sizeof *out);
    r = kzalloc(sizeof *r);
    if (r == NULL) {
        out->why = "no memory for its replay";
        return -ENOMEM;
    }
    r->vol = vol;
    r->log = log;
    r->out = out;
    rc = replay_memory(r);
    if (rc == 0) {
        rc = replay_run(r, how);
    }
    if (rc == -ENOMEM && out->why == NULL) {
        out->why = "no memory for its replay";
    }
    replay_free(r);
    return rc;
}

/** Choose what a mount does about a journal, as jbd2_recover.h says. */
int jbd2_mount_choice(int needs, int read_only, int device_read_only, int noload)
{
    if (noload) {
        return needs && !read_only ? -EINVAL : JBD2_LEAVE;
    }
    if (needs) {
        return device_read_only ? -EROFS : JBD2_REPLAY;
    }
    return read_only || device_read_only ? JBD2_LEAVE : JBD2_WIPE;
}
