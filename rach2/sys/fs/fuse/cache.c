/* What a FUSE mount keeps between requests: names until they expire, the
 * pages of files, and the daemon's notifications that drop or fill them. */

#include "fusefs.h"

#include "../../lib/kerrno.h"
#include "../../lib/kstring.h"
#include "../../lib/rcu.h"
#include "../../lib/spinlock.h"
#include "../../mm/kheap.h"
#include "../../mm/paging.h"
#include "../../mm/pressure.h"
#include "../../mm/usercopy.h"
#include "../../proc/refusal.h"
#include "../../rtc.h"

/* The longest validity counted, in seconds, about 126 years; a longer one
 * never ends. It keeps a deadline in nanoseconds within 63 bits. */
#define FUSE_VALID_MOST 4000000000ull
#define FUSE_TIME_NEVER 0x7fffffffffffffffll

/* The buckets of the table of every mount's pages, a power of two. */
#define FUSE_PAGE_BUCKETS 4096u

/* The most pages one miss reads, readahead included, and the most READs it
 * has with the daemon at once. */
#define FUSE_FILL_MOST 64u
#define FUSE_FILL_REQS 8u

/* The pages of a file that an index names, up to 16 TiB; bytes past them go to
 * and from the daemon and are not kept. */
#define FUSE_PAGES_NAMED 0x100000000ull

int64_t fuse_expiry(uint64_t sec, uint32_t nsec)
{
    if (!sec && !nsec) {
        return 0;
    }
    if (nsec > 999999999u) {
        nsec = 999999999u;
    }
    if (sec >= FUSE_VALID_MOST) {
        return FUSE_TIME_NEVER;
    }
    return rtc_monotonic_ns() + (int64_t)(sec * 1000000000ull) + (int64_t)nsec;
}

int fuse_fresh(int64_t until)
{
    return until != 0 && (until == FUSE_TIME_NEVER || rtc_monotonic_ns() < until);
}

/* ---- The cache of names ---- */

/* One answer of LOOKUP, a node or the name's absence. The name and its NUL
 * follow the record. */
struct fuse_entry {
    struct fuse_entry *next;          /* the bucket */
    struct fuse_entry *older, *newer; /* the mount's order of use */
    struct fuse_node *dir;            /* held */
    struct fuse_node *node;           /* held; NULL for an absent name */
    int64_t until;
    uint32_t hash;
};

/** The name of the entry `e`. */
static const char *entry_name(const struct fuse_entry *e)
{
    return (const char *)(e + 1);
}

/** Whether two terminated names differ. */
static int names_differ(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a != *b;
}

/** A hash of `name` in the directory `dir`. */
static uint32_t name_hash(const struct fuse_node *dir, const char *name)
{
    uint32_t h = (uint32_t)(uintptr_t)dir >> 4;

    while (*name) {
        h = h * 31u + (unsigned char)*name++;
    }
    return h;
}

/** The link that holds the entry of `name` in `dir` with hash `h`, or the
 * link at the end of its bucket. */
static struct fuse_entry **entry_slot(struct fuse_fs *fs, const struct fuse_node *dir,
                                      const char *name, uint32_t h)
{
    struct fuse_entry **at = &fs->names[h & (FUSE_NAME_BUCKETS - 1u)];

    while (*at && ((*at)->hash != h || (*at)->dir != dir || names_differ(entry_name(*at), name))) {
        at = &(*at)->next;
    }
    return at;
}

/** Take `e` out of the order of use. */
static void use_unlink(struct fuse_fs *fs, struct fuse_entry *e)
{
    if (e->older) {
        e->older->newer = e->newer;
    } else {
        fs->oldest = e->newer;
    }
    if (e->newer) {
        e->newer->older = e->older;
    } else {
        fs->newest = e->older;
    }
}

/** Put `e` at the newest end of the order of use. */
static void use_append(struct fuse_fs *fs, struct fuse_entry *e)
{
    e->older = fs->newest;
    e->newer = NULL;
    if (fs->newest) {
        fs->newest->newer = e;
    } else {
        fs->oldest = e;
    }
    fs->newest = e;
}

/** Remove the entry at `*at` and give back its holds, which may free nodes
 * and send FORGET; no other entry moves. */
static void entry_free(struct fuse_fs *fs, struct fuse_entry **at)
{
    struct fuse_entry *e = *at;

    *at = e->next;
    use_unlink(fs, e);
    fs->name_count--;
    if (e->node) {
        fuse_put(NULL, e->node);
    }
    fuse_put(NULL, e->dir);
    kfree(e);
}

/** Remove the entry `e`, found in no particular bucket position. */
static void entry_remove(struct fuse_fs *fs, struct fuse_entry *e)
{
    entry_free(fs, entry_slot(fs, e->dir, entry_name(e), e->hash));
}

int fuse_name_find(struct fuse_node *dir, const char *name, struct fuse_node **node)
{
    struct fuse_fs *fs = dir->fs;
    struct fuse_entry **at = entry_slot(fs, dir, name, name_hash(dir, name));
    struct fuse_entry *e = *at;

    if (!e) {
        return -EAGAIN;
    }
    if (!fuse_fresh(e->until) || (e->node && e->node->stale)) {
        entry_free(fs, at);
        return -EAGAIN;
    }
    use_unlink(fs, e);
    use_append(fs, e);
    if (!e->node) {
        return 0;
    }
    fuse_hold(NULL, e->node);
    *node = e->node;
    return 1;
}

void fuse_name_keep(struct fuse_node *dir, const char *name, struct fuse_node *node, int64_t until,
                    uint32_t epoch)
{
    struct fuse_fs *fs = dir->fs;
    uint32_t h = name_hash(dir, name), len = (uint32_t)k_strlen(name);
    struct fuse_entry **at, *e;

    if (epoch != fs->names_epoch || name[0] == '\0') {
        return;
    }
    if (node) {
        fuse_gone_back(node, dir->id, name);
    }
    if (!fuse_fresh(until)) {
        return;
    }
    e = kmalloc(sizeof(*e) + len + 1u);
    if (!e) {
        return;
    }
    at = entry_slot(fs, dir, name, h);
    if (*at) {
        entry_free(fs, at);
    }
    if (fs->name_count >= FUSE_NAMES_KEPT) {
        entry_remove(fs, fs->oldest);
    }
    e->dir = dir;
    e->node = node;
    e->until = until;
    e->hash = h;
    k_memcpy((char *)(e + 1), name, len + 1u);
    fuse_hold(NULL, dir);
    if (node) {
        fuse_hold(NULL, node);
    }
    at = &fs->names[h & (FUSE_NAME_BUCKETS - 1u)];
    e->next = *at;
    *at = e;
    use_append(fs, e);
    fs->name_count++;
}

void fuse_name_drop(struct fuse_node *dir, const char *name)
{
    struct fuse_fs *fs = dir->fs;
    struct fuse_entry **at = entry_slot(fs, dir, name, name_hash(dir, name));

    fs->names_epoch++;
    if (*at) {
        entry_free(fs, at);
    }
}

void fuse_names_drop(struct fuse_fs *fs)
{
    fs->names_epoch++;
    while (fs->oldest) {
        entry_remove(fs, fs->oldest);
    }
}

void fuse_names_drop_dir(struct fuse_node *dir)
{
    struct fuse_fs *fs = dir->fs;
    struct fuse_entry *e, *older;

    fs->names_epoch++;
    for (e = fs->newest; e; e = older) {
        older = e->older;
        if (e->dir == dir) {
            entry_remove(fs, e);
        }
    }
}

/* ---- The cache of pages ---- */

/* The table, the order of use and the totals below are every mount's, under
 * `page_lock`, which is taken last and held for no sleep. A page joins them
 * and leaves them under its connection's lock too, so that whoever holds that
 * lock may use a page of the connection that it found with `page_lock` let
 * go; the node's list and the marks of a page are under it alone. */
static struct spinlock page_lock = SPINLOCK_INIT_NAMED("fuse_pages");

/* One page of a regular file in a frame of its own. */
struct fuse_page {
    struct fuse_page *next;                  /* the bucket */
    struct fuse_page *sibling, **sibling_at; /* the node's list */
    struct fuse_page *older, *newer;         /* the order of use of every mount */
    struct fuse_node *node;
    uint32_t index;
    uintptr_t phys;
    int dirty; /* written here, with the writeback cache, and not yet sent */
    /* Dirty when the write-back under way began (`fuse_cache_mark`), which
     * sends it before it ends. */
    int towrite;
    /* In a WRITE the daemon has yet to answer (`fuse_cache_take`): the page
     * stays, since the daemon may still give its older bytes, as a page
     * under write-back stays on Linux. */
    int sending;
};

static struct fuse_page **page_table;
static struct fuse_page *page_oldest, *page_newest;
static uint32_t page_total;
static uint32_t page_dirty_total;
/* Reclaim asked for frames that only dirty pages held: the writers write
 * their pages back until none is left dirty (`fuse_cache_over`). */
static int page_pressed;

/** The most pages kept, an eighth of memory, which reclaim takes back the
 * least recently used first. */
static uint32_t pages_most(void)
{
    return (uint32_t)(frame_total_count() / 8u);
}

/** The most pages kept dirty, a 64th of memory, as Linux holds a FUSE
 * mount's dirty pages to a strict share of its own. */
static uint32_t pages_dirty_most(void)
{
    return (uint32_t)(frame_total_count() / 64u);
}

/** The bucket of page `index` of `n`. */
static struct fuse_page **page_bucket(const struct fuse_node *n, uint32_t index)
{
    uint32_t h = ((uint32_t)(uintptr_t)n >> 4) ^ (index * 2654435761u);

    return &page_table[(h ^ (h >> 16)) & (FUSE_PAGE_BUCKETS - 1u)];
}

/** Page `index` of `n` if it is kept, or NULL. Under the connection's lock,
 * which keeps the page. */
static struct fuse_page *page_find(const struct fuse_node *n, uint32_t index)
{
    struct fuse_page *p;
    uint32_t flags;

    if (!page_table || !n->pages) {
        return NULL;
    }
    flags = spin_lock_irqsave(&page_lock);
    for (p = *page_bucket(n, index); p && (p->node != n || p->index != index); p = p->next) {
    }
    spin_unlock_irqrestore(&page_lock, flags);
    return p;
}

/** Take `p` out of the order of use. Under `page_lock`. */
static void page_unuse(struct fuse_page *p)
{
    if (p->older) {
        p->older->newer = p->newer;
    } else {
        page_oldest = p->newer;
    }
    if (p->newer) {
        p->newer->older = p->older;
    } else {
        page_newest = p->older;
    }
}

/** Put `p` at the newest end of the order of use. Under `page_lock`. */
static void page_use(struct fuse_page *p)
{
    p->older = page_newest;
    p->newer = NULL;
    if (page_newest) {
        page_newest->newer = p;
    } else {
        page_oldest = p;
    }
    page_newest = p;
}

/** The page `p`, just read or written, is the most recently used one. */
static void page_used(struct fuse_page *p)
{
    uint32_t flags = spin_lock_irqsave(&page_lock);

    page_unuse(p);
    page_use(p);
    spin_unlock_irqrestore(&page_lock, flags);
}

/** Take the page `p` out of the table, its node's list and the order of use.
 * Under the connection's lock and `page_lock`. */
static void page_unlink(struct fuse_page *p)
{
    struct fuse_page **at = page_bucket(p->node, p->index);

    while (*at != p) {
        at = &(*at)->next;
    }
    *at = p->next;
    *p->sibling_at = p->sibling;
    if (p->sibling) {
        p->sibling->sibling_at = p->sibling_at;
    }
    page_unuse(p);
    if (p->dirty) {
        p->node->dirty_count--;
        page_pressed = --page_dirty_total ? page_pressed : 0;
    }
    p->node->page_count--;
    page_total--;
}

/** Free the record of the unlinked page `p` and give its frame back, or
 * leave it to a reader that holds a reference on it. */
static void page_release(struct fuse_page *p)
{
    free_frame(p->phys);
    kfree(p);
}

/** Drop the page `p`, under the connection's lock. */
static void page_free(struct fuse_page *p)
{
    uint32_t flags = spin_lock_irqsave(&page_lock);

    page_unlink(p);
    spin_unlock_irqrestore(&page_lock, flags);
    page_release(p);
}

/** Whether the daemon has the bytes of `p`, so that the page may go. */
static int page_clean(const struct fuse_page *p)
{
    return !p->dirty && !p->sending;
}

/* The most pages one hold of `page_lock` looks at for reclaim. */
#define FUSE_TAKE_LOOKS 64u

/**
 * Unlink up to `want` clean pages from the least recently used up, looking at
 * FUSE_TAKE_LOOKS at most, and put them on `*list`, linked by `next`: their
 * count. A page that is not clean, or whose connection another thread is at
 * work on, goes to the newest end, so that the next turn looks further. A page
 * in the table keeps its node, and the node its mount and the connection
 * whose record a read section keeps after that (`fuse_conn_put`), so that its
 * lock may be let go here. */
static uint32_t pages_unlink(uint32_t want, struct fuse_page **list)
{
    struct fuse_page *p, *newer;
    struct fuse_conn *fc;
    uint32_t flags, looked = 0, taken = 0;

    rcu_read_lock();
    flags = spin_lock_irqsave(&page_lock);
    for (p = page_oldest; p && taken < want && looked < FUSE_TAKE_LOOKS; looked++) {
        newer = p->newer;
        fc = p->node->fs->conn;
        if (page_clean(p) && fuse_conn_enter_now(fc)) {
            if (page_clean(p)) {
                page_unlink(p);
                p->next = *list;
                *list = p;
                taken++;
            }
            fuse_conn_leave(fc);
        } else {
            page_unuse(p);
            page_use(p);
        }
        p = newer;
    }
    spin_unlock_irqrestore(&page_lock, flags);
    rcu_read_unlock();
    return taken;
}

/** Drop up to `want` of the least recently used clean pages of every mount,
 * after a look at each page once at most: their count. A thread that holds a
 * connection's lock may lose pages of that connection. */
static uint32_t pages_take(uint32_t want)
{
    uint32_t taken = 0, looks = page_total / FUSE_TAKE_LOOKS + 1u;
    struct fuse_page *list, *p;

    for (; taken < want && looks; looks--) {
        list = NULL;
        taken += pages_unlink(want - taken, &list);
        while ((p = list) != NULL) {
            list = p->next;
            page_release(p);
        }
    }
    return taken;
}

/** Mark the page `p` dirty, or clean for `dirty` 0. */
static void page_mark(struct fuse_page *p, int dirty)
{
    uint32_t flags = spin_lock_irqsave(&page_lock);

    if (p->dirty != dirty) {
        p->dirty = dirty;
        p->node->dirty_count += dirty ? 1u : (uint32_t)-1;
        page_dirty_total += dirty ? 1u : (uint32_t)-1;
    }
    if (!page_dirty_total) {
        page_pressed = 0;
    }
    spin_unlock_irqrestore(&page_lock, flags);
}

/** Copy `len` bytes from `src` into the frame `phys` at `at`, clearing the
 * rest of the frame from there when `clear` is set. */
static void frame_fill(uintptr_t phys, uint32_t at, const void *src, uint32_t len, int clear)
{
    uint32_t flags;
    char *va = kmap_cpu(phys, &flags);

    k_memcpy(va + at, src, len);
    if (clear && at + len < FUSE_PAGE) {
        k_memset(va + at + len, 0, FUSE_PAGE - at - len);
    }
    kunmap_cpu(va, flags);
}

/** Make the table of pages, for the first page any mount keeps: 1, or 0
 * without memory for it. */
static int table_made(void)
{
    struct fuse_page **table;
    uint32_t flags;

    if (page_table) {
        return 1;
    }
    table = kzalloc(FUSE_PAGE_BUCKETS * sizeof(*table));
    if (!table) {
        return 0;
    }
    flags = spin_lock_irqsave(&page_lock);
    if (!page_table) {
        page_table = table;
        table = NULL;
    }
    spin_unlock_irqrestore(&page_lock, flags);
    kfree(table);
    return 1;
}

/** Put the new page `p` in the table, its node's list and the order of
 * use. */
static void page_link(struct fuse_page *p)
{
    struct fuse_node *n = p->node;
    uint32_t flags = spin_lock_irqsave(&page_lock);
    struct fuse_page **at = page_bucket(n, p->index);

    p->next = *at;
    *at = p;
    p->sibling = n->pages;
    p->sibling_at = &n->pages;
    if (n->pages) {
        n->pages->sibling_at = &p->sibling;
    }
    n->pages = p;
    page_use(p);
    n->page_count++;
    page_total++;
    spin_unlock_irqrestore(&page_lock, flags);
}

/**
 * Keep `len` bytes of `src` as page `index` of `n`, the rest of the page
 * zero, replacing a page kept already: the page, or NULL when memory or the
 * heap has no room, since the cache of clean pages only saves requests. The
 * least recently used clean page goes when the cache is full; a dirty one
 * stays.
 */
static struct fuse_page *page_keep(struct fuse_node *n, uint32_t index, const void *src,
                                   uint32_t len)
{
    struct fuse_page *p = page_find(n, index);
    uintptr_t phys;

    if (p) {
        page_used(p);
        frame_fill(p->phys, 0, src, len, 1);
        return p;
    }
    if (!table_made()) {
        return NULL;
    }
    if (page_total >= pages_most()) {
        (void)pages_take(1);
    }
    phys = alloc_frame();
    if (!phys) {
        return NULL;
    }
    p = kzalloc(sizeof(*p));
    if (!p) {
        free_frame(phys);
        return NULL;
    }
    frame_fill(phys, 0, src, len, 1);
    p->node = n;
    p->index = index;
    p->phys = phys;
    page_link(p);
    return p;
}

/** Count a change of the pages of `n` from page `first` to page `last`, kept
 * or not, and tell the writers that are reading one of them. */
static void pages_changed(struct fuse_node *n, uint64_t first, uint64_t last)
{
    struct fuse_base *b;

    n->pages_epoch++;
    for (b = n->bases; b; b = b->next) {
        if (b->index >= first && b->index <= last) {
            b->stale = 1;
        }
    }
}

/** Drop the clean pages of `n` from page `first` to page `last`, and every
 * other one too when `dirty` is set, and count a change of the pages. */
static void pages_drop(struct fuse_node *n, uint64_t first, uint64_t last, int dirty)
{
    struct fuse_page *p, *sibling;

    pages_changed(n, first, last);
    for (p = n->pages; p && last >= first; p = sibling) {
        sibling = p->sibling;
        if (p->index >= first && p->index <= last && (dirty || page_clean(p))) {
            page_free(p);
        }
    }
}

void fuse_cache_drop(struct fuse_node *n, uint64_t from, uint64_t to)
{
    pages_drop(n, from / FUSE_PAGE, to ? (to - 1u) / FUSE_PAGE : ~0ull, 0);
    if (from == 0 && to == 0) {
        kfree(n->link_target);
        n->link_target = NULL;
    }
}

void fuse_cache_cut(struct fuse_node *n, uint64_t size)
{
    struct fuse_page *p;
    uint32_t at = (uint32_t)size & FUSE_PAGE_MASK;

    pages_changed(n, size / FUSE_PAGE, ~0ull);
    pages_drop(n, (size + FUSE_PAGE_MASK) / FUSE_PAGE, ~0ull, 1);
    if (at && size / FUSE_PAGE <= 0xffffffffull &&
        (p = page_find(n, (uint32_t)(size / FUSE_PAGE))) != NULL) {
        frame_fill(p->phys, at, NULL, 0, 1);
    }
}

void fuse_cache_free(struct fuse_node *n)
{
    pages_drop(n, 0, ~0ull, 1);
    kfree(n->link_target);
    n->link_target = NULL;
}

int fuse_cache_has(const struct fuse_node *n, uint32_t index)
{
    return page_find(n, index) != NULL;
}

int fuse_cache_dirty(struct fuse_node *n, uint32_t index, uint32_t at, const void *src,
                     uint32_t len, const void *base)
{
    struct fuse_page *p = page_find(n, index);

    pages_changed(n, index, index);
    if (!p) {
        p = page_keep(n, index, base, base ? FUSE_PAGE : 0u);
        if (!p) {
            return -ENOMEM;
        }
    } else {
        page_used(p);
    }
    frame_fill(p->phys, at, src, len, 0);
    page_mark(p, 1);
    return 0;
}

uint32_t fuse_cache_mark(struct fuse_node *n, uint32_t first, uint32_t last)
{
    struct fuse_page *p;
    uint32_t marked = 0;

    for (p = n->pages; p; p = p->sibling) {
        p->towrite = p->dirty && p->index >= first && p->index <= last;
        marked += (uint32_t)p->towrite;
    }
    return marked;
}

uint32_t fuse_cache_run(const struct fuse_node *n, uint32_t most, uint32_t last, uint32_t *first)
{
    const struct fuse_page *p, *low = NULL;
    uint32_t k;

    for (p = n->pages; p && n->dirty_count; p = p->sibling) {
        if (p->towrite && (!low || p->index < low->index)) {
            low = p;
        }
    }
    if (!low) {
        return 0;
    }
    *first = low->index;
    p = low;
    for (k = 0; k < most && p && p->dirty; p = page_find(n, *first + k)) {
        k++;
        if (*first + k - 1u >= last) {
            break;
        }
    }
    return k;
}

void fuse_cache_take(struct fuse_node *n, uint32_t first, uint32_t pages, char *buf, uint32_t len)
{
    struct fuse_page *p;
    uint32_t k, at, part, flags;
    uint64_t pos;
    char *va;

    for (k = 0; k < pages; k++) {
        at = k * FUSE_PAGE;
        part = buf && at < len ? (len - at < FUSE_PAGE ? len - at : FUSE_PAGE) : 0u;
        p = page_find(n, first + k);
        if (!p) {
            if (part) {
                k_memset(buf + at, 0, part);
            }
            continue;
        }
        p->towrite = 0;
        if (part) {
            va = kmap_cpu(p->phys, &flags);
            k_memcpy(buf + at, va, part);
            kunmap_cpu(va, flags);
            p->sending = 1;
        }
        /* A writer that grew the file into the page since `len` was fixed
         * left bytes this WRITE does not carry. */
        pos = (uint64_t)(first + k) * FUSE_PAGE + part;
        if (!buf || part == FUSE_PAGE || n->attr.size <= pos) {
            page_mark(p, 0);
        }
    }
}

void fuse_cache_sent(struct fuse_node *n, uint32_t first, uint32_t pages)
{
    struct fuse_page *p;
    uint32_t k;

    for (k = 0; k < pages; k++) {
        p = page_find(n, first + k);
        if (p) {
            p->sending = 0;
        }
    }
}

int fuse_cache_over(void)
{
    return page_pressed || page_dirty_total >= pages_dirty_most();
}

/**
 * Copy `len` bytes at `at` of the kept page `p` to `dst`, a user address
 * when `user`: the bytes copied, fewer only at a fault. The frame is held
 * across the user copy, which may sleep, with the connection's lock let go,
 * while reclaim or an invalidation drops the page; `p` is not used once the
 * copy begins.
 */
static uint32_t page_copy_out(const struct fuse_page *p, uint32_t at, char *dst, uint32_t len,
                              int user)
{
    struct fuse_conn *fc = p->node->fs->conn;
    uintptr_t phys = p->phys;
    char chunk[256];
    uint32_t done = 0, flags;
    int depth;
    char *va;

    if (!user) {
        va = kmap_cpu(phys, &flags);
        k_memcpy(dst, va + at, len);
        kunmap_cpu(va, flags);
        return len;
    }
    frame_ref(phys);
    depth = fuse_conn_pause(fc);
    while (done < len) {
        uint32_t n = len - done < sizeof(chunk) ? len - done : (uint32_t)sizeof(chunk);

        va = kmap_cpu(phys, &flags);
        k_memcpy(chunk, va + at + done, n);
        kunmap_cpu(va, flags);
        n -= (uint32_t)copy_to_user_left((char __user *)dst + done, chunk, n);
        done += n;
        if (n < sizeof(chunk) && done < len) {
            break;
        }
    }
    free_frame(phys);
    fuse_conn_resume(fc, depth);
    return done;
}

void fuse_cache_written(struct fuse_node *n, const void *buf, uint32_t len, uint64_t off)
{
    const char *src = buf;
    uint64_t end = off + len;

    if (!len) {
        return;
    }
    pages_changed(n, off / FUSE_PAGE, (end - 1u) / FUSE_PAGE);
    while (off < end) {
        uint32_t index = (uint32_t)(off / FUSE_PAGE), at = (uint32_t)off & FUSE_PAGE_MASK;
        uint32_t part = end - off < FUSE_PAGE - at ? (uint32_t)(end - off) : FUSE_PAGE - at;
        struct fuse_page *p = page_find(n, index);

        if (off / FUSE_PAGE > 0xffffffffull) {
            break;
        }
        if (p) {
            frame_fill(p->phys, at, src, part, 0);
        } else if (part == FUSE_PAGE) {
            page_keep(n, index, src, part);
        }
        src += part;
        off += part;
    }
}

/** Set `args` and its input `in` for a READ of `size` bytes at `pos` of the
 * file open as `f` into `dst`. */
static void read_args(struct fuse_file *f, struct fuse_args *args, struct fuse_io_in *in,
                      uint64_t pos, char *dst, uint32_t size)
{
    k_memset(in, 0, sizeof(*in));
    in->fh = f->fh;
    in->offset = pos;
    in->size = size;
    in->flags = f->flags;
    k_memset(args, 0, sizeof(*args));
    args->in = in;
    args->len = fuse_conn_minor(f->node->fs->conn) < 9 ? FUSE_COMPAT_IO_SIZE : sizeof(*in);
    args->out = dst;
    args->max = size;
}

/* The bytes that a READ brings to a user address with no heap at all. */
#define READ_SMALL 256u

/** One READ of at most READ_SMALL of the `len` bytes at `pos` to the user
 * address `dst`, for `read_spans`: the bytes, with `*short_read` set when the
 * daemon gave fewer, or a negative errno. The connection's spare is given back
 * before the copy, whose fault may ask for memory or for a page of this mount,
 * and so for the spare. */
static int read_small(struct fuse_file *f, uint64_t pos, char *dst, uint32_t len, int *short_read)
{
    struct fuse_conn *fc = f->node->fs->conn;
    struct fuse_args args;
    struct fuse_io_in in;
    char small[READ_SMALL];
    uint32_t size = len < READ_SMALL ? len : READ_SMALL, left;
    int depth, rc;

    read_args(f, &args, &in, pos, small, size);
    args.spare = 1;
    rc = fuse_call(fc, FUSE_READ, f->node->id, &args);
    if (rc < 0) {
        return rc;
    }
    *short_read = (uint32_t)rc < size;
    if (rc == 0) {
        return 0;
    }
    depth = fuse_conn_pause(fc);
    left = (uint32_t)copy_to_user_left((void __user *)dst, small, (uint32_t)rc);
    fuse_conn_resume(fc, depth);
    return left == (uint32_t)rc ? -EFAULT : rc - (int)left;
}

/* The READs that `read_spans` has out at once. */
struct read_batch {
    int user;      /* whether they go to a user address */
    uint32_t most; /* the most bytes of each */
    struct fuse_args args[FUSE_FILL_REQS];
    struct fuse_request *sent[FUSE_FILL_REQS];
};

/** Send the READs of the batch `b` for the `len` bytes at `pos` of the file
 * open as `f` to `dst`: how many went out, or the errno of the first when none
 * did. */
static int batch_submit(struct fuse_file *f, uint64_t pos, char *dst, uint32_t len,
                        struct read_batch *b)
{
    struct fuse_conn *fc = f->node->fs->conn;
    uint32_t batch = (fuse_conn_flags(fc, 0) & FUSE_ASYNC_READ) ? FUSE_FILL_REQS : 1u;
    uint32_t at = 0, i;
    struct fuse_io_in in;

    for (i = 0; i < batch && at < len; i++) {
        uint32_t size = len - at < b->most ? len - at : b->most;
        int rc;

        read_args(f, &b->args[i], &in, pos + at, dst + at, size);
        b->args[i].out_user = b->user;
        b->args[i].spare = i == 0 && !b->user;
        rc = fuse_submit(fc, FUSE_READ, f->node->id, &b->args[i], &b->sent[i]);
        if (rc < 0) {
            return i ? (int)i : rc;
        }
        at += size;
    }
    return (int)i;
}

/**
 * Read `len` bytes at `pos` of the file open as `f` into `dst`, a user
 * address when `user`, in READs of at most the size INIT and the mount's
 * max_read allow, several at once when the daemon took FUSE_ASYNC_READ, as
 * Linux sends a readahead's: the bytes the daemon gave before its first
 * short answer, which marks the end of the file, or the first READ's error.
 * `*short_read` is set when an answer was short. The bytes of `dst` past
 * those returned for an error or a short answer stay as they were, whatever
 * the later READs of the batch answered. The first READ of a batch that finds
 * no memory is made again for less, which needs none (`spare`, `read_small`),
 * since the caller would take the bytes before it for all there are.
 */
static int32_t read_spans(struct fuse_file *f, uint64_t pos, char *dst, uint32_t len, int user,
                          int *short_read)
{
    struct fuse_fs *fs = f->node->fs;
    struct fuse_conn *fc = fs->conn;
    uint32_t per = fuse_conn_max_io(fc), done = 0;
    struct read_batch b;
    int32_t error = 0;

    if (fs->max_read < per) {
        per = fs->max_read;
    }
    b.user = user;
    b.most = per;
    *short_read = 0;
    while (done < len && !error && !*short_read) {
        struct call_marks was;
        int count, rc, i;

        call_marks_keep(&was);
        count = batch_submit(f, pos + done, dst + done, len - done, &b);
        if (count == -ENOMEM && user) {
            call_marks_put(&was); /* the call goes on, refused nothing */
            rc = read_small(f, pos + done, dst + done, len - done, short_read);
            error = rc < 0 ? rc : 0;
            done += rc < 0 ? 0 : (uint32_t)rc;
            continue;
        }
        if (count == -ENOMEM && b.most > FUSE_SPARE_DATA && len - done > FUSE_SPARE_DATA) {
            call_marks_put(&was);
            b.most = FUSE_SPARE_DATA;
            continue;
        }
        b.most = per;
        error = count < 0 ? count : 0;
        for (i = 0; i < count; i++) {
            int ended = error || *short_read;

            rc = fuse_finish(fc, b.sent[i], ended ? NULL : &b.args[i]);
            if (ended) {
                continue;
            }
            if (rc < 0) {
                error = rc;
            } else {
                done += (uint32_t)rc;
                *short_read = (uint32_t)rc < b.args[i].max;
            }
        }
    }
    return done ? (int32_t)done : error;
}

int32_t fuse_direct_read(struct fuse_file *f, void *buf, uint32_t count, uint64_t offset, int user)
{
    int short_read;

    return read_spans(f, offset, buf, count, user, &short_read);
}

/** Put `len` zeros at `dst`, a user address when `user`, which is written
 * with the lock of `fc` let go: 0, or -EFAULT. */
static int zeros_out(struct fuse_conn *fc, char *dst, uint32_t len, int user)
{
    static const char zeros[256];
    uint32_t done, part;
    int depth, rc = 0;

    if (!user) {
        k_memset(dst, 0, len);
        return 0;
    }
    depth = fuse_conn_pause(fc);
    for (done = 0; done < len && rc == 0; done += part) {
        part = len - done < sizeof(zeros) ? len - done : (uint32_t)sizeof(zeros);
        if (copy_to_user_left((char __user *)dst + done, zeros, part) != 0) {
            rc = -EFAULT;
        }
    }
    fuse_conn_resume(fc, depth);
    return rc;
}

/** The part of `cache_fill` without heap for the pages: up to `want` bytes
 * at `pos` of the file open as `f`, and at most the `room` up to the first
 * page kept, straight into `dst`. With the writeback cache a short answer is
 * a hole here too. */
static int32_t fill_direct(struct fuse_file *f, uint64_t pos, uint32_t want, uint32_t room,
                           char *dst, int user)
{
    int short_read;
    int32_t got;

    want = want < room ? want : room;
    got = read_spans(f, pos, dst, want, user, &short_read);
    if (got < 0 || !short_read || !fuse_wb_on(f->node)) {
        return got;
    }
    if (zeros_out(f->node->fs->conn, dst + got, want - (uint32_t)got, user) != 0) {
        return got ? got : -EFAULT;
    }
    return (int32_t)want;
}

/** Copy `len` bytes of the kernel buffer `src` to `dst`, a user address when
 * `user`, which is written with the lock of `fc` let go: the bytes copied, or
 * -EFAULT for none. */
static int32_t bytes_out(struct fuse_conn *fc, char *dst, const char *src, int32_t len, int user)
{
    int depth;

    if (!user) {
        k_memcpy(dst, src, (uint32_t)len);
        return len;
    }
    depth = fuse_conn_pause(fc);
    len -= (int32_t)copy_to_user_left((char __user *)dst, src, (uint32_t)len);
    fuse_conn_resume(fc, depth);
    return len ? len : -EFAULT;
}

/**
 * Read the page `first` of the file open as `f`, at which `want` bytes of
 * the caller's read begin `in` bytes into the page, and the pages after it
 * that a readahead window and the read itself take, up to the first page
 * kept, the end of the file and the last page an index names, past which an
 * index is of the file's start, into the cache; copy the caller's part to
 * `dst`. Returns the bytes copied, 0 at the end of the file, or a negative
 * errno; without heap for the pages, the caller's part is read past the
 * cache, up to the first page kept, which may hold bytes the daemon has yet
 * to take. Pages read while a change of the file was counted are not kept,
 * since the answer may predate the change, and a short answer shortens the
 * file's size unless its attributes changed meanwhile; with the writeback
 * cache, whose size the kernel keeps, a short answer is a hole before bytes
 * not yet written back, and reads as zeros, as Linux's `fuse_short_read`.
 */
static int32_t cache_fill(struct fuse_file *f, uint32_t first, uint32_t in, uint32_t want,
                          char *dst, int user)
{
    struct fuse_node *n = f->node;
    uint64_t pos = (uint64_t)first * FUSE_PAGE, size = n->attr.size;
    uint32_t pages = (in + want + FUSE_PAGE_MASK) / FUSE_PAGE;
    uint32_t window = fuse_conn_readahead(n->fs->conn) / FUSE_PAGE, epoch = n->pages_epoch, k;
    uint64_t version = n->attr_version;
    int32_t got, copied;
    int short_read;
    char *bounce;

    if (pos + in == f->next_read || first == 0) {
        pages = pages > window ? pages : window;
    }
    if (pages > FUSE_FILL_MOST) {
        pages = FUSE_FILL_MOST;
    }
    if ((size - pos + FUSE_PAGE_MASK) / FUSE_PAGE < pages) {
        pages = (uint32_t)((size - pos + FUSE_PAGE_MASK) / FUSE_PAGE);
    }
    if (pages > FUSE_PAGES_NAMED - first) {
        pages = (uint32_t)(FUSE_PAGES_NAMED - first);
    }
    for (k = 1; k < pages; k++) {
        if (page_find(n, first + k)) {
            pages = k;
        }
    }
    bounce = kmalloc(pages * FUSE_PAGE);
    if (!bounce) {
        return fill_direct(f, pos + in, want, pages * FUSE_PAGE - in, dst, user);
    }
    got = read_spans(f, pos, bounce, pages * FUSE_PAGE, 0, &short_read);
    if (got < 0) {
        kfree(bounce);
        return got;
    }
    if (short_read && fuse_wb_on(n)) {
        k_memset(bounce + got, 0, pages * FUSE_PAGE - (uint32_t)got);
        got = (int32_t)(pages * FUSE_PAGE);
        short_read = 0;
    } else if (short_read) {
        fuse_read_update_size(n, pos + (uint32_t)got, version);
    }
    if (epoch == n->pages_epoch) {
        for (k = 0; k * FUSE_PAGE < (uint32_t)got; k++) {
            uint32_t len = (uint32_t)got - k * FUSE_PAGE;

            if (len >= FUSE_PAGE || short_read) {
                page_keep(n, first + k, bounce + k * FUSE_PAGE, len < FUSE_PAGE ? len : FUSE_PAGE);
            }
        }
    }
    copied = (uint32_t)got > in ? got - (int32_t)in : 0;
    if ((uint32_t)copied > want) {
        copied = (int32_t)want;
    }
    if (pos + in + (uint32_t)copied > n->attr.size) {
        copied = n->attr.size > pos + in ? (int32_t)(n->attr.size - pos - in) : 0;
    }
    if (copied > 0) {
        copied = bytes_out(n->fs->conn, dst, bounce + in, copied, user);
    }
    kfree(bounce);
    return copied;
}

int32_t fuse_cache_read(struct fuse_file *f, void *buf, uint32_t count, uint64_t offset, int user)
{
    struct fuse_node *n = f->node;
    uint32_t done = 0;
    int rc;

    if ((fuse_conn_flags(n->fs->conn, 0) & FUSE_AUTO_INVAL_DATA) || !n->attr_known ||
        offset + count > n->attr.size) {
        rc = fuse_attr_update(n);
        if (rc < 0) {
            return rc;
        }
    }
    while (done < count) {
        uint64_t at = offset + done;
        uint32_t want = count - done, in = (uint32_t)at & FUSE_PAGE_MASK;
        struct fuse_page *p;
        int32_t got;

        if (at >= n->attr.size) {
            break;
        }
        if (n->attr.size - at < want) {
            want = (uint32_t)(n->attr.size - at);
        }
        if (at / FUSE_PAGE > 0xffffffffull) {
            got = fuse_direct_read(f, (char *)buf + done, want, at, user);
        } else if ((p = page_find(n, (uint32_t)(at / FUSE_PAGE))) != NULL) {
            uint32_t part = want < FUSE_PAGE - in ? want : FUSE_PAGE - in;

            page_used(p);
            got = (int32_t)page_copy_out(p, in, (char *)buf + done, part, user);
            if (got < (int32_t)part) {
                done += (uint32_t)got;
                f->next_read = offset + done;
                return done ? (int32_t)done : -EFAULT;
            }
        } else {
            got = cache_fill(f, (uint32_t)(at / FUSE_PAGE), in, want, (char *)buf + done, user);
        }
        if (got <= 0) {
            if (got < 0 && !done) {
                return got;
            }
            break;
        }
        done += (uint32_t)got;
    }
    f->next_read = offset + done;
    return (int32_t)done;
}

/** Give back up to `want` frames of the least recently used clean pages,
 * for reclaim. A dirty page, or one being sent, is never dropped; when
 * clean ones do not give enough, the writers write theirs back
 * (`fuse_cache_over`), since a write to the daemon from reclaim could wait
 * on the daemon's own allocation. Does not sleep: the pages of a connection
 * that another thread is at work on stay. */
static uint32_t cache_shrink(struct mem_shrinker *s, uint32_t want, int may_sleep)
{
    uint32_t freed;

    (void)s;
    if (!may_sleep) {
        return 0;
    }
    freed = pages_take(want);
    if (freed < want && page_dirty_total) {
        page_pressed = 1;
    }
    return freed;
}

static struct mem_shrinker cache_shrinker = MEM_SHRINKER_INIT("fuse", cache_shrink, NULL, NULL);

void fuse_cache_register(void)
{
    mem_shrinker_register(&cache_shrinker);
}

/* ---- The daemon's notifications ---- */

/** The node `id` that a notification changes or reads, not held, or NULL. One
 * that nothing but its failure keeps (`fuse_put`) has no attributes and takes
 * no pages, as if it had ended. */
static struct fuse_node *notified(struct fuse_fs *fs, uint64_t id)
{
    struct fuse_node *n = fuse_node_find(fs, id);

    return n && !n->kept ? n : NULL;
}

/** INVAL_INODE: the node's attributes expire, and with an offset of 0 or
 * more its pages of the range go, all from there for a length of 0 or
 * less, and a link's target kept with its first page, as Linux's
 * `fuse_reverse_inval_inode`. */
static int inval_inode(struct fuse_fs *fs, const struct fuse_notify_inval_inode_out *o)
{
    struct fuse_node *n = notified(fs, o->ino);
    uint64_t from, to;

    if (!n) {
        return -ENOENT;
    }
    fuse_attr_changed(n);
    if (o->off >= 0) {
        from = (uint64_t)o->off;
        to = o->len <= 0 || from + (uint64_t)o->len < from ? 0 : from + (uint64_t)o->len;
        fuse_cache_drop(n, from, to);
        if (from < FUSE_PAGE) {
            kfree(n->link_target);
            n->link_target = NULL;
        }
    }
    return 0;
}

/** Take `name` in `dir` from `n` at the daemon's DELETE. A change made here
 * may have taken it already (`fuse_gone_told`). The last name that `n` counts
 * stays counted while the cache has another one that still stands: the daemon
 * has then given the count of links after the removal and before it told of
 * it. */
static void child_deleted(struct fuse_node *n, const struct fuse_node *dir, const char *name)
{
    const struct fuse_entry *e = n->attr.nlink == 1 ? n->fs->newest : NULL;

    while (e && (e->node != n || !fuse_fresh(e->until) ||
                 (e->dir == dir && !names_differ(entry_name(e), name)))) {
        e = e->older;
    }
    if (!fuse_gone_told(n, dir->id, name) && !e) {
        fuse_name_gone(n);
    }
    fuse_attr_changed(n);
}

/**
 * INVAL_ENTRY and DELETE: the parent's attributes expire and the name goes
 * from the cache; DELETE's child, unless the cache has the name for another
 * node, which is -ENOENT, has a name less (`child_deleted`) and its attributes
 * expire too, as in Linux's `fuse_reverse_inval_entry`, which finds no name
 * that a change made here has taken. A parent the mount does not keep is
 * -ENOENT, and one that only the name held goes with it.
 */
static int inval_entry(struct fuse_fs *fs, uint64_t parent, uint64_t child, const char *name)
{
    struct fuse_node *dir = fuse_node_find(fs, parent), *n = NULL;
    int rc = 0;

    if (!dir) {
        return -ENOENT;
    }
    fuse_hold(NULL, dir);
    if (fuse_name_find(dir, name, &n) <= 0 && child && (n = fuse_node_find(fs, child)) != NULL) {
        fuse_hold(NULL, n);
    }
    if (n) {
        if (child && n->id != child) {
            rc = -ENOENT;
        } else if (child) {
            child_deleted(n, dir, name);
        }
        fuse_put(NULL, n);
    }
    if (rc == 0) {
        dir->attr_until = 0;
        fuse_name_drop(dir, name);
    }
    fuse_put(NULL, dir);
    return rc;
}

/**
 * STORE: put the daemon's bytes into the node's pages, as Linux's
 * `fuse_notify_store`: a page the bytes fill from its start, whole or to
 * the end of the file, is kept, and a page kept already takes the bytes it
 * shares with them; the file's size grows to their end.
 */
static int store(struct fuse_fs *fs, const struct fuse_notify_store_out *o)
{
    struct fuse_node *n = notified(fs, o->nodeid);
    const char *src = (const char *)(o + 1);
    uint64_t off = o->offset, end = o->offset + o->size;

    if (!n) {
        return -ENOENT;
    }
    if (n->type != FUSE_MODE_REG || end < off) {
        return n->type != FUSE_MODE_REG ? 0 : -EINVAL;
    }
    if (end > n->attr.size) {
        n->attr.size = end;
        fuse_attr_changed(n);
    }
    if (off < end) {
        pages_changed(n, off / FUSE_PAGE, (end - 1u) / FUSE_PAGE);
    }
    while (off < end && off / FUSE_PAGE <= 0xffffffffull) {
        uint32_t index = (uint32_t)(off / FUSE_PAGE), at = (uint32_t)off & FUSE_PAGE_MASK;
        uint32_t part = end - off < FUSE_PAGE - at ? (uint32_t)(end - off) : FUSE_PAGE - at;
        struct fuse_page *p = page_find(n, index);

        if (p) {
            frame_fill(p->phys, at, src, part, 0);
        } else if (at == 0 && (part == FUSE_PAGE || off + part == n->attr.size)) {
            page_keep(n, index, src, part);
        }
        src += part;
        off += part;
    }
    return 0;
}

/**
 * RETRIEVE: send the daemon NOTIFY_REPLY, under the identity it chose, with
 * the bytes of the node's pages from the offset it gave while they are
 * kept, at most its count, a WRITE's size and the file's end, as Linux's
 * `fuse_retrieve`.
 */
static int retrieve(struct fuse_fs *fs, const struct fuse_notify_retrieve_out *o)
{
    struct fuse_node *n = notified(fs, o->nodeid);
    struct fuse_notify_retrieve_in in;
    struct fuse_args args = {0};
    uint32_t num = o->size, total = 0, limit = fuse_conn_max_write(fs->conn);
    uint64_t off = o->offset;
    char *data = NULL;
    int rc;

    if (!n) {
        return -ENOENT;
    }
    if (num > limit) {
        num = limit;
    }
    if (off > n->attr.size) {
        num = 0;
    } else if (n->attr.size - off < num) {
        num = (uint32_t)(n->attr.size - off);
    }
    if (num) {
        data = kmalloc(num);
        if (!data) {
            return -ENOMEM;
        }
    }
    while (total < num && off / FUSE_PAGE <= 0xffffffffull) {
        uint32_t at = (uint32_t)off & FUSE_PAGE_MASK;
        uint32_t part = num - total < FUSE_PAGE - at ? num - total : FUSE_PAGE - at;
        struct fuse_page *p = page_find(n, (uint32_t)(off / FUSE_PAGE));

        if (!p) {
            break;
        }
        page_copy_out(p, at, data + total, part, 0);
        total += part;
        off += part;
    }
    k_memset(&in, 0, sizeof(in));
    in.offset = o->offset;
    in.size = total;
    args.in = &in;
    args.len = sizeof(in);
    args.data = data;
    args.data_len = total;
    rc = fuse_send_as(fs->conn, FUSE_NOTIFY_REPLY, o->nodeid, &args, o->notify_unique);
    kfree(data);
    return rc;
}

int fuse_notify(void *argument, int code, const void *body, uint32_t len)
{
    struct fuse_fs *fs = argument;
    const struct fuse_notify_inval_entry_out *ie = body;
    const struct fuse_notify_delete_out *de = body;

    (void)len;
    switch (code) {
    case FUSE_NOTIFY_INVAL_INODE:
        return inval_inode(fs, body);
    case FUSE_NOTIFY_INVAL_ENTRY:
        return inval_entry(fs, ie->parent, 0, (const char *)(ie + 1));
    case FUSE_NOTIFY_DELETE:
        return inval_entry(fs, de->parent, de->child, (const char *)(de + 1));
    case FUSE_NOTIFY_STORE:
        return store(fs, body);
    case FUSE_NOTIFY_RETRIEVE:
        return retrieve(fs, body);
    default:
        return 0;
    }
}

/* ---- Directories without FUSE_PARALLEL_DIROPS ---- */

/** Whether the directory `argument` is free for a lookup or a read. */
static int dir_free(void *argument)
{
    const struct fuse_node *n = argument;

    return !n->dir_busy;
}

int fuse_dir_lock(struct fuse_node *n)
{
    if (fuse_conn_flags(n->fs->conn, 0) & FUSE_PARALLEL_DIROPS) {
        return 0;
    }
    while (n->dir_busy) {
        if (fuse_conn_wait(n->fs->conn, &n->fs->dirs, dir_free, n, FUSE_WAIT_KILL,
                           "fuse_dir_lock") != 0) {
            return -EINTR;
        }
    }
    n->dir_busy = 1;
    return 1;
}

void fuse_dir_unlock(struct fuse_node *n, int locked)
{
    if (locked > 0) {
        n->dir_busy = 0;
        wq_wake_all(&n->fs->dirs);
    }
}
