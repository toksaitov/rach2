/* The name cache of dcache.h: a hash of (mount, directory, name) to a held
 * node or to no entry, with a list from the newest entry to the oldest, and
 * the counts of the changes of names. */

#include "dcache.h"
#include "ext2.h"
#include "overlay/overlay.h"
#include "vfs.h"
#include "walkseq.h"
#include "../lib/kerrno.h"
#include "../lib/kirq.h"
#include "../lib/kstring.h"
#include "../lib/rcu.h"
#include "../arch/arch.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../proc/process.h"

#define DCACHE_BUCKETS        4096u /* a power of two, half of DCACHE_LEAST */
#define DCACHE_PAGES          2u    /* the heap's pages for each name kept */
#define DCACHE_FORGETS        256u  /* the entries one hold of the lock forgets */
#define DCACHE_SECOND_CHANCES 16u

struct dentry;

/* A chain of entries and a count of changes: of the names that hash to a
 * chain of `buckets`, which move it whether or not the cache keeps them
 * (`dcache_change_begin`), and of a chain of `dirs`, the forgets of all the
 * names of a directory (`forget_where`), whose `active` stays zero. */
struct name_chain {
    struct dentry *first;
    struct walk_count changes;
};

/* An entry's place on a chain of `dirs` or of `nodes`. */
struct chain_link {
    struct dentry *next;
    struct dentry **at; /* the link that points at the entry; NULL off a chain */
};

struct dentry {
    struct rcu_head rcu;  /* first, so that the callback's head is the block */
    struct dentry *hnext; /* the bucket's chain, left as it was once out, for a walk on it */
    struct dentry *out;   /* the next on the list the entry left the cache for */
    struct dentry *newer;
    struct dentry *older;
    struct chain_link by_dir;  /* on the chain of `dirs` of its directory */
    struct chain_link by_node; /* on the chain of `nodes` of its node, if any */
    struct vfs_mount *mnt;     /* a mount's base */
    void *dir;                 /* held */
    void *node;                /* held; NULL for a negative entry */
    uint32_t hash;
    uint32_t len;
    uint64_t tables; /* the tables' sequence before `lookup_name` was asked */
    int recent;      /* set by a hit with no lock, cleared on a pass of the age list */
    int node_put;    /* the hold on `node` is given back, the entry out of the cache */
    int entered;     /* out of the cache with an operation on `mnt` for its puts */
    char name[1];    /* `len` bytes and a NUL */
};

/* Where a walk over a directory's chain of `dirs`, or with `ages` over the
 * list of ages, goes on once it has the lock again (`forget_where`): the
 * next entry, which whoever takes that entry off the chain or the list moves
 * to the one after it. On `places` for as long as the walk lasts. */
struct place {
    struct dentry *next;
    struct place *link;
    int ages;
};

/* Guards the writers of the chains and their counts, the lists, `pending`,
 * `places`, the entry counts and `mounts_forgotten`. A reader of a bucket
 * takes no lock: it reads the chain under RCU, as Linux's `__d_lookup_rcu`
 * does (fs/dcache.c:2283), an entry is whole before a chain has it and is
 * freed a grace period after it left, with its place on the chain as it was. A
 * type's `put`, which may sleep, runs after the lock is let go of. */
static struct spinlock dcache_lock = SPINLOCK_INIT;

/* The three tables in the image, of DCACHE_BUCKETS chains each, which
 * `dcache_init` replaces by larger ones on a machine with more memory. */
static struct name_chain first_chains[2][DCACHE_BUCKETS];
static struct dentry *first_nodes[DCACHE_BUCKETS];
static uint32_t chain_mask = DCACHE_BUCKETS - 1; /* a table's chains, less one */
static uint32_t limit = DCACHE_LEAST;            /* the most entries kept */

static struct name_chain *buckets = first_chains[0];
/* The entries by their directory, for a forget of all of one directory's
 * (`forget_where`), and the positive ones by their node, for the name of a
 * directory in its parent (`dcache_name_of`), as Linux's dentries keep
 * their children and their parent; so neither reads the whole cache. */
static struct name_chain *dirs = first_chains[1];
static struct dentry **nodes = first_nodes;
static struct dentry *newest;
static struct dentry *oldest;

/* Entries out of the cache whose holds wait for a caller that holds no
 * other mount's namespace lock (`release`). */
static struct dentry *pending;
static struct place *places;

static uint32_t entries;
static uint32_t negatives;
/* The hits of the threads of one processor, which alone add to it, with no
 * lock: a thread leaves its processor only where it sleeps. */
struct hit_count {
    volatile uint32_t value;
} __attribute__((aligned(64)));
static struct hit_count hits[NR_CPUS];
static uint32_t misses;

/* The forgets of all the names of a mount, which a lookup compares as it
 * does the counts of its chains (`struct lookup_note`). */
static uint32_t mounts_forgotten;

void dcache_init(uint32_t heap_pages)
{
    uint32_t most = heap_pages / DCACHE_PAGES;
    uint32_t size = DCACHE_BUCKETS;
    struct name_chain *chains;
    struct dentry **table;

    if (most <= DCACHE_LEAST || entries > 0) {
        return;
    }
    if (most > DCACHE_MOST) {
        most = DCACHE_MOST;
    }
    while (size * 2 < most) {
        size *= 2;
    }
    chains = kzalloc(2 * sizeof(*chains) * size);
    table = kzalloc(sizeof(*table) * size);
    if (!chains || !table) {
        kfree(chains);
        kfree(table);
        return;
    }
    buckets = chains;
    dirs = chains + size;
    nodes = table;
    chain_mask = size - 1;
    limit = most;
}

/** Whether the names of `mnt` are asked of its type each time and counted by
 * their directory (VFS_NAMES_ASKED). */
static int asked(const struct vfs_mount *mnt)
{
    return mnt->type->name_cache == VFS_NAMES_ASKED;
}

/** Whether `mnt` keeps its names in the cache: a type that sets
 * `name_cache`, with a lookup, and whose `hold` and `hold_unless_gone` keep a
 * node, with `put_unless_last`. */
static int cacheable(const struct vfs_mount *mnt)
{
    const struct vfs_ops *ops = mnt->type->ops;

    return mnt->type->name_cache && !asked(mnt) && (ops->lookup || ops->lookup_name) && ops->hold &&
           ops->hold_unless_gone && ops->put && ops->put_unless_last;
}

/** Whether `e` names what a table of /proc, /sys or /dev held before a change
 * of one, so that it is no answer any more. */
static int stale(const struct dentry *e)
{
    return e->mnt->type->ops->lookup_name && !vfs_tables_still(e->tables);
}

/** Whether `name` is "." or "..", which the cache never keeps: the first
 * costs nothing and the second changes when its directory moves. */
static int dot_name(const char *name)
{
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

/** The hash of `dir` and `name`, with the name's length into `*len`. */
static uint32_t hash_of(const void *dir, const char *name, uint32_t *len)
{
    *len = (uint32_t)k_strlen(name);
    return k_bytes_hash((uintptr_t)dir, name, *len);
}

/** The number of the chain of `dirs` or `nodes` for the pointer `key`. */
static uint32_t chain_of(const void *key)
{
    uint32_t h = (uint32_t)((uintptr_t)key >> 4) * 2654435761u;

    return (h ^ (h >> 16)) & chain_mask;
}

/** The link of `e` on the chains of `nodes`, with `by_node`, or of
 * `dirs`. */
static struct chain_link *link_of(struct dentry *e, int by_node)
{
    return by_node ? &e->by_node : &e->by_dir;
}

/** Put `e` first on `chain` by its link of `by_node`. */
static void chain_push(struct dentry **chain, struct dentry *e, int by_node)
{
    struct chain_link *l = link_of(e, by_node);

    l->next = *chain;
    if (*chain) {
        link_of(*chain, by_node)->at = &l->next;
    }
    *chain = e;
    l->at = chain;
}

/** Move the walks that would go on at `e` on to `next`, as `e` leaves the
 * list of ages, with `ages`, or its chain of `dirs`. */
static void places_move(const struct dentry *e, struct dentry *next, int ages)
{
    struct place *at;

    for (at = places; at; at = at->link) {
        if (at->next == e && at->ages == ages) {
            at->next = next;
        }
    }
}

/** Take `e` off the chain it is on by its link of `by_node`, if any. */
static void chain_drop(struct dentry *e, int by_node)
{
    struct chain_link *l = link_of(e, by_node);

    if (!l->at) {
        return;
    }
    if (!by_node) {
        places_move(e, l->next, 0);
    }
    *l->at = l->next;
    if (l->next) {
        link_of(l->next, by_node)->at = l->at;
    }
    l->next = 0;
    l->at = 0;
}

/** The entry of `name` in `dir` of `mnt`, or NULL. The caller holds
 * `dcache_lock` or is in an RCU read section. */
static struct dentry *find(const struct vfs_mount *mnt, const void *dir, const char *name,
                           uint32_t len, uint32_t h)
{
    struct dentry *e;

    for (e = rcu_dereference(struct dentry, buckets[h & chain_mask].first); e;
         e = rcu_dereference(struct dentry, e->hnext)) {
        if (e->hash != h || e->mnt != mnt || e->dir != dir || e->len != len) {
            continue;
        }
        if (k_bytes_same(e->name, name, len)) {
            return e;
        }
    }
    return 0;
}

/** Take `e` off the list of ages. */
static void age_unlink(struct dentry *e)
{
    places_move(e, e->newer, 1);
    if (e->newer) {
        e->newer->older = e->older;
    } else {
        newest = e->older;
    }
    if (e->older) {
        e->older->newer = e->newer;
    } else {
        oldest = e->newer;
    }
    e->newer = e->older = 0;
}

/** Put `e` at the newest end of the list of ages. */
static void age_push(struct dentry *e)
{
    e->newer = 0;
    e->older = newest;
    if (newest) {
        newest->newer = e;
    } else {
        oldest = e;
    }
    newest = e;
}

/** Tell the type of `mnt` of a hold on `node` that an entry has taken, or
 * with `delta` -1 is about to lose, `made` for a name a call has just made
 * (`ext2_name_held`). The type is asked by its name, since ext2 alone acts on
 * the last close of a node that the cache still holds. The caller holds
 * `dcache_lock`. */
static void hold_count(const struct vfs_mount *mnt, void *node, int delta, int made)
{
    if (mnt->type == &vfs_ext2_type) {
        ext2_name_held(node, delta, made);
    }
}

/** Take `e` out of the cache: its bucket, the list of ages, its chains and
 * the counts. Its holds stay until `release`. The caller holds
 * `dcache_lock`. */
static void take_out(struct dentry *e)
{
    struct dentry **pp = &buckets[e->hash & chain_mask].first;

    while (*pp != e) {
        pp = &(*pp)->hnext;
    }
    rcu_assign_pointer(*pp, e->hnext);
    age_unlink(e);
    chain_drop(e, 0);
    chain_drop(e, 1);
    entries--;
    hold_count(e->mnt, e->dir, -1, 0);
    if (e->node) {
        hold_count(e->mnt, e->node, -1, 0);
    } else {
        negatives--;
    }
}

/** Free an entry a grace period after it left the cache (`put_entry`). */
static void entry_free(struct rcu_head *head)
{
    kfree(head);
}

/** Put the holds of `e`, out of the cache, and free it a grace period later,
 * since a walk may still read it, as Linux's `dentry_free` does
 * (fs/dcache.c:429-444). May sleep. */
static void put_entry(struct dentry *e)
{
    const struct vfs_ops *ops = e->mnt->type->ops;

    if (e->node && !e->node_put) {
        ops->put(e->mnt, e->node);
    }
    ops->put(e->mnt, e->dir);
    call_rcu(&e->rcu, entry_free);
}

/** `put_entry` where neither hold is the last, which takes no lock
 * (`put_unless_last`): 1, or 0 with what is left for `put_entry`. The entry
 * keeps its node's address, since a walk may still read it. */
static int put_entry_light(struct dentry *e)
{
    const struct vfs_ops *ops = e->mnt->type->ops;

    if (e->node && !e->node_put) {
        e->node_put = ops->put_unless_last(e->mnt, e->node);
    }
    if ((e->node && !e->node_put) || !ops->put_unless_last(e->mnt, e->dir)) {
        return 0;
    }
    call_rcu(&e->rcu, entry_free);
    return 1;
}

/** Leave the puts of `e`, out of the cache, for `drain`. The caller holds
 * `dcache_lock`. */
static void put_later(struct dentry *e)
{
    e->out = pending;
    pending = e;
}

/**
 * Put the holds of `e`, out of the cache, now, or later when the caller
 * holds a file lock or the namespace lock of another mount: a type's `put`
 * takes its own mount's lock, and two callers that each held one mount's lock
 * and waited for the other's would wait for good. A put that is not the last
 * takes none and is made at once, as that of a name about to be removed, whose
 * node and directory the caller holds. An operation begun on the mount for the
 * entry (`take_to_put`) ends after the puts, or once the entry is on `pending`,
 * where the mount's unmount finds it.
 */
static void release(struct dentry *e)
{
    struct vfs_mount *mnt = e->mnt;
    int entered = e->entered;
    uint32_t flags;

    if (!vfs_ns_held_other(mnt)) {
        put_entry(e);
    } else if (!put_entry_light(e)) {
        flags = spin_lock_irqsave(&dcache_lock);
        put_later(e);
        spin_unlock_irqrestore(&dcache_lock, flags);
    }
    if (entered) {
        vfs_leave_own(mnt);
    }
}

/** `release` each entry of the list `out`, out of the cache. May sleep. */
static void release_list(struct dentry *out)
{
    struct dentry *e, *next;

    for (e = out; e; e = next) {
        next = e->out;
        release(e);
    }
}

/** Put what `release` and `take_to_put` left for later, as far as the
 * caller's locks let it: the entries the caller may put leave the list under
 * the lock, and are put after it, since a put may sleep, each with an
 * operation on its mount meanwhile, as `take_to_put` says; an entry whose mount
 * is being unmounted stays. When `mnt` is not NULL, every entry of that mount
 * goes, for its unmount. */
static void drain(const struct vfs_mount *mnt)
{
    struct dentry **pp;
    struct dentry *e;
    struct dentry *out = 0;
    uint32_t flags = spin_lock_irqsave(&dcache_lock);

    pp = &pending;
    while ((e = *pp) != 0) {
        if (mnt ? e->mnt != mnt : vfs_ns_held_other(e->mnt) || vfs_enter_own(e->mnt) != 0) {
            pp = &e->out;
            continue;
        }
        e->entered = !mnt;
        *pp = e->out;
        e->out = out;
        out = e;
    }
    spin_unlock_irqrestore(&dcache_lock, flags);
    while ((e = out) != 0) {
        struct vfs_mount *entered = e->entered ? e->mnt : 0;

        out = e->out;
        put_entry(e);
        if (entered) {
            vfs_leave_own(entered);
        }
    }
}

/**
 * Take `e`, an entry of any mount, out of the cache, onto the list `*out` for
 * `release_list`, with an operation begun on its mount (`vfs_enter_own`): once
 * the entry is out, nothing else keeps an unmount from freeing the mount and
 * its nodes before the puts, as Linux takes a volume's `s_umount` by a try
 * before it prunes the volume's dentries (`super_cache_scan`,
 * fs/super.c:178-197). An entry whose mount is being unmounted goes to
 * `pending`, where the unmount finds it, since it forgets the mount's names,
 * under `dcache_lock`, before it takes the mount's entries from there
 * (`dcache_forget_mount`). The caller holds `dcache_lock`.
 */
static void take_to_put(struct dentry *e, struct dentry **out)
{
    take_out(e);
    if (vfs_enter_own(e->mnt) != 0) {
        put_later(e);
        return;
    }
    e->entered = 1;
    e->out = *out;
    *out = e;
}

/** Whether `e` was hit since the last call for it, whose mark this clears.
 * The caller holds `dcache_lock`. */
static int take_recent(struct dentry *e)
{
    int recent = *(volatile int *)&e->recent;

    if (recent) {
        *(volatile int *)&e->recent = 0;
    }
    return recent;
}

/** Take old entries out while there are more than `limit`, onto
 * the list `*out` for `release_list`. Give recently hit entries up to
 * DCACHE_SECOND_CHANCES passes to the newest end. The caller holds
 * `dcache_lock`. */
static void trim(struct dentry **out)
{
    struct dentry *e;
    unsigned int chances = DCACHE_SECOND_CHANCES;

    while (entries > limit && oldest) {
        e = oldest;
        if (take_recent(e) && chances) {
            chances--;
            age_unlink(e);
            age_push(e);
            continue;
        }
        take_to_put(e, out);
    }
}

/** Whether a put of the held `node` of `mnt`, were it the last, would write
 * nothing, as one of a node from a table never does. */
static int put_writes_nothing(const struct vfs_mount *mnt, const void *node)
{
    if (mnt->type == &vfs_ext2_type) {
        return ext2_put_writes_nothing(mnt, node);
    }
    return mnt->type != &vfs_overlay_type || overlay_put_writes_nothing(node);
}

uint32_t dcache_shrink(uint32_t scan, uint32_t *scanned)
{
    struct dentry *e, *out = 0;
    uint32_t seen, given = 0;
    uint32_t flags = spin_lock_irqsave(&dcache_lock);

    for (seen = 0; seen < scan && entries > DCACHE_LEAST; seen++) {
        e = oldest;
        if (take_recent(e) || !put_writes_nothing(e->mnt, e->dir) ||
            (e->node && !put_writes_nothing(e->mnt, e->node))) {
            age_unlink(e);
            age_push(e);
            continue;
        }
        take_to_put(e, &out);
        given++;
    }
    spin_unlock_irqrestore(&dcache_lock, flags);
    release_list(out);
    *scanned = seen;
    return given;
}

/* The text and hash of the component a lookup seeks. */
struct lookup_key {
    const char *name;
    uint32_t len;
    uint32_t hash;
};

/* What a lookup that goes to the type has read before it asks: the changes
 * of its name's chain, whether none was under way, the forgets of its
 * directory's chain and those of mounts. The answer is kept only while all
 * stand (`keep`), since one that a change came between may be the old one. */
struct lookup_note {
    int calm;
    int table_calm; /* no change of a table was under way */
    uint32_t moves;
    uint32_t dir_forgets;
    uint32_t mount_forgets;
    uint64_t tables; /* the tables' sequence, for the entry to keep */
};

/** Read what `n` says for the name `key` of `dir`. Under `dcache_lock`. */
static void note_take(struct lookup_note *n, const void *dir, const struct lookup_key *key)
{
    int calm = vfs_tables_read(&n->tables);

    n->calm = walk_count_read(&buckets[key->hash & chain_mask].changes, &n->moves);
    n->dir_forgets = dirs[chain_of(dir)].changes.moves;
    n->mount_forgets = mounts_forgotten;
    n->table_calm = calm;
}

/** Whether what `n` says of the name `key` of `dir` still stands. Under
 * `dcache_lock`. */
static int note_still(const struct lookup_note *n, const void *dir, const struct lookup_key *key)
{
    return n->calm && walk_count_still(&buckets[key->hash & chain_mask].changes, n->moves) &&
           n->dir_forgets == dirs[chain_of(dir)].changes.moves &&
           n->mount_forgets == mounts_forgotten;
}

/** A new entry of `key` in `dir` of `mnt`, a negative one, not in the cache
 * and with no hold, or NULL without memory. May sleep. */
static struct dentry *entry_new(struct vfs_mount *mnt, void *dir, const struct lookup_key *key)
{
    struct dentry *e = kmalloc(sizeof(*e) + key->len);

    if (!e) {
        return 0;
    }
    e->mnt = mnt;
    e->dir = dir;
    e->node = 0;
    e->hash = key->hash;
    e->len = key->len;
    e->tables = 0;
    e->recent = 0;
    e->node_put = 0;
    e->entered = 0;
    k_memcpy(e->name, key->name, key->len + 1);
    e->by_node.next = 0;
    e->by_node.at = 0;
    return e;
}

/** Make the negative entry `e` one of `node`, which the caller holds, `made`
 * as for `hold_count`. A lookup that reads the entry meanwhile finds either
 * answer. The caller holds `dcache_lock`, under which the type's `hold`
 * runs (`name_cache`). */
static void entry_name(struct dentry *e, void *node, int made)
{
    e->mnt->type->ops->hold(e->mnt, node);
    hold_count(e->mnt, node, 1, made);
    chain_push(&nodes[chain_of(node)], e, 1);
    rcu_assign_pointer(e->node, node);
}

/** Put `e` of `entry_new` in the cache as the newest, with `node`, or NULL
 * for a negative entry, and with its holds. The caller holds
 * `dcache_lock`. */
static void put_in(struct dentry *e, void *node, int made)
{
    struct dentry **chain = &buckets[e->hash & chain_mask].first;

    e->mnt->type->ops->hold(e->mnt, e->dir);
    hold_count(e->mnt, e->dir, 1, 0);
    if (node) {
        entry_name(e, node, made);
    } else {
        negatives++;
    }
    chain_push(&dirs[chain_of(e->dir)].first, e, 0);
    e->hnext = *chain;
    rcu_assign_pointer(*chain, e);
    age_push(e);
    entries++;
}

/**
 * Keep the answer of a lookup of `key` in `dir` of `mnt`, `node` or NULL
 * for none, when nothing `n` read before the lookup has moved and no other
 * walk kept one meanwhile; one a change of a table made stale gives way.
 * kmalloc may sleep, so both are judged after it, under the lock. A directory
 * that has lost its name gets no entry, as in Linux's `__lookup_slow`: nothing
 * would forget it, and its hold would keep the directory's inode and blocks
 * from being freed after its last user. An rmdir marks the directory before
 * its last forget, so one that runs beside this is seen by the mark or by `n`.
 */
static void keep(struct vfs_mount *mnt, void *dir, const struct lookup_key *key, void *node,
                 const struct lookup_note *n)
{
    const struct vfs_ops *ops = mnt->type->ops;
    struct dentry *e = entry_new(mnt, dir, key);
    struct dentry *was, *out = 0;
    uint32_t flags;

    if (!e) {
        return;
    }
    e->tables = n->tables;
    flags = spin_lock_irqsave(&dcache_lock);
    was = find(mnt, dir, key->name, key->len, key->hash);
    if (was && stale(was)) {
        take_to_put(was, &out);
        was = 0;
    }
    if (!note_still(n, dir, key) || was || (ops->dir_removed && ops->dir_removed(dir))) {
        spin_unlock_irqrestore(&dcache_lock, flags);
        kfree(e);
        release_list(out);
        return;
    }
    put_in(e, node, 0);
    trim(&out);
    spin_unlock_irqrestore(&dcache_lock, flags);
    release_list(out);
}

/**
 * The entry of `key` in `dir` of `mnt`, in the caller's RCU read section: 0
 * with its node in `*node`, not held, -ENOENT for a negative entry, or
 * -EAGAIN when there is none, or a stale one. A hit marks the entry recent,
 * which writes to its line once for each pass of the age list. The node is
 * read once, since a negative entry may be given one meanwhile
 * (`dcache_set`).
 */
static int peek(struct vfs_mount *mnt, void *dir, const struct lookup_key *key, void **node)
{
    struct dentry *e = find(mnt, dir, key->name, key->len, key->hash);

    if (!e || stale(e)) {
        return -EAGAIN;
    }
    if (!*(volatile int *)&e->recent) {
        *(volatile int *)&e->recent = 1;
    }
    *node = rcu_dereference(void, e->node);
    return *node ? 0 : -ENOENT;
}

/**
 * `peek` for `dcache_lookup`, with the node held and the hit counted. The
 * read section keeps the memory of the entry and its node; a node whose last
 * hold has gone since is no answer (`hold_unless_gone`), as Linux takes a
 * reference on a name only while it lives (`lockref_get_not_dead`,
 * fs/namei.c:777).
 */
static int hit(struct vfs_mount *mnt, void *dir, const struct lookup_key *key, void **node)
{
    void *found = NULL;
    int rc;

    rcu_read_lock();
    rc = peek(mnt, dir, key, &found);
    if (rc == 0 && !mnt->type->ops->hold_unless_gone(mnt, found)) {
        rc = -EAGAIN;
    }
    rcu_read_unlock();
    if (rc == 0) {
        *node = found;
    }
    if (rc != -EAGAIN) {
        dcache_count_hits(1);
    }
    return rc;
}

/** Ask the type of `mnt` for the name of `key` in `dir`, into `*node`, and
 * keep the answer, unless the type says it may not be kept (`lookup_name`) or
 * something `n` noted has moved. The lookup's result. May sleep. */
static int ask(struct vfs_mount *mnt, void *dir, const struct lookup_key *key, void **node,
               const struct lookup_note *n)
{
    const struct vfs_ops *ops = mnt->type->ops;
    int rc;

    if (ops->lookup_name) {
        rc = ops->lookup_name(mnt, dir, key->name, node);
        if (rc == 0 && n->table_calm) {
            keep(mnt, dir, key, *node, n);
        }
        return rc == VFS_NAME_ONCE ? 0 : rc;
    }
    rc = ops->lookup(mnt, dir, key->name, node);
    if (rc == 0 || rc == -ENOENT) {
        keep(mnt, dir, key, rc == 0 ? *node : 0, n);
    }
    return rc;
}

int dcache_lookup(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    const struct vfs_ops *ops = mnt->type->ops;
    struct lookup_key key;
    struct lookup_note note;
    uint32_t flags;
    int rc;

    if (!cacheable(mnt) || dot_name(name)) {
        return ops->lookup(mnt, dir, name, node);
    }
    if (pending) {
        drain(0);
    }
    if (!dir) {
        dir = mnt->root;
    }
    key.name = name;
    key.hash = hash_of(dir, name, &key.len);
    rc = hit(mnt, dir, &key, node);
    if (rc != -EAGAIN) {
        return rc;
    }
    flags = spin_lock_irqsave(&dcache_lock);
    misses++;
    note_take(&note, dir, &key);
    spin_unlock_irqrestore(&dcache_lock, flags);
    return ask(mnt, dir, &key, node, &note);
}

int dcache_lookup_cached(struct vfs_mount *mnt, void *dir, const char *name, void **node)
{
    struct lookup_key key;

    if (dot_name(name)) {
        return mnt->type->ops->lookup(mnt, dir, name, node);
    }
    if (!cacheable(mnt)) {
        return mnt->dev ? -EAGAIN : mnt->type->ops->lookup(mnt, dir, name, node);
    }
    if (!dir) {
        dir = mnt->root;
    }
    key.name = name;
    key.hash = hash_of(dir, name, &key.len);
    return hit(mnt, dir, &key, node);
}

/** Note in `s` the chain of the hash `h`, as `dcache_seen` says. */
static __inline__ int seen_add(struct walk_seen *s, uint32_t h)
{
    struct walk_seen_name *at = &s->names[s->n];

    if (s->ask != WALK_ASK_PATH) {
        return 1;
    }
    if (s->n == WALK_SEEN_NAMES) {
        s->full = 1;
        return 0;
    }
    at->chain = h & chain_mask;
    if (!walk_count_read(&buckets[at->chain].changes, &at->moves)) {
        s->raced = 1;
        return 0;
    }
    s->n++;
    return 1;
}

/** The hash of the chain whose count tells of a change of `name` in the
 * directory `dir` of `mnt`: the name's, or its directory's (`asked`). */
static uint32_t count_hash(const struct vfs_mount *mnt, const void *dir, const char *name)
{
    uint32_t len;

    return hash_of(dir, asked(mnt) ? "" : name, &len);
}

int dcache_seen(struct walk_seen *s, const struct vfs_mount *mnt, const void *dir, const char *name)
{
    return seen_add(s, count_hash(mnt, dir, name));
}

int dcache_seen_still(const struct walk_seen *s)
{
    uint32_t i;

    for (i = 0; i < s->n; i++) {
        if (!walk_count_still(&buckets[s->names[i].chain].changes, s->names[i].moves)) {
            return 0;
        }
    }
    return 1;
}

int dcache_step_rcu(struct vfs_mount *mnt, void *dir, const char *name, uint32_t len, void **node,
                    struct walk_seen *s)
{
    struct lookup_key key;
    uint32_t n = s->n;
    int rc;

    if (asked(mnt)) {
        return -EAGAIN;
    }
    key.name = name;
    key.len = len;
    key.hash = k_bytes_hash((uintptr_t)dir, name, len);
    rc = seen_add(s, key.hash) ? peek(mnt, dir, &key, node) : -EBUSY;
    if (rc != 0 && rc != -ENOENT) {
        s->n = n;
    }
    return rc;
}

int dcache_lookup_rcu(struct vfs_mount *mnt, void *dir, const char *name, void **node,
                      struct walk_seen *s)
{
    struct lookup_key key;

    if (asked(mnt) && !dot_name(name)) {
        return !s || dcache_seen(s, mnt, dir, name) ? -EAGAIN : -EBUSY;
    }
    if (!cacheable(mnt) || dot_name(name)) {
        return -EAGAIN;
    }
    key.name = name;
    key.hash = hash_of(dir, name, &key.len);
    return !s || seen_add(s, key.hash) ? peek(mnt, dir, &key, node) : -EBUSY;
}

void dcache_count_hits(uint32_t n)
{
    if (n != 0) {
        hits[arch_cpu_id()].value += n;
    }
}

/** The count of a change of `name` in `dir`, or in the root of `mnt` for
 * NULL (`count_hash`). */
static struct walk_count *changes_of(const struct vfs_mount *mnt, const void *dir, const char *name)
{
    return &buckets[count_hash(mnt, dir ? dir : mnt->root, name) & chain_mask].changes;
}

void dcache_change_begin(const struct vfs_mount *mnt, const void *dir, const char *name)
{
    struct walk_count *c = changes_of(mnt, dir, name);
    uint32_t flags = spin_lock_irqsave(&dcache_lock);

    walk_count_begin(c);
    spin_unlock_irqrestore(&dcache_lock, flags);
}

void dcache_change_end(const struct vfs_mount *mnt, const void *dir, const char *name)
{
    struct walk_count *c = changes_of(mnt, dir, name);
    uint32_t flags = spin_lock_irqsave(&dcache_lock);

    walk_count_end(c);
    spin_unlock_irqrestore(&dcache_lock, flags);
}

/** Take the entry of `name` in `dir`, a directory, of `mnt` out of the
 * cache, under the lock; the entry, for `release`, or NULL. */
static struct dentry *take_name(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct dentry *e = 0;
    uint32_t len, h;
    uint32_t flags = spin_lock_irqsave(&dcache_lock);

    if (entries > 0) {
        h = hash_of(dir, name, &len);
        e = find(mnt, dir, name, len, h);
        if (e) {
            take_out(e);
        }
    }
    spin_unlock_irqrestore(&dcache_lock, flags);
    return e;
}

void dcache_forget(struct vfs_mount *mnt, void *dir, const char *name)
{
    struct dentry *e;

    if (!cacheable(mnt)) {
        return;
    }
    e = take_name(mnt, dir ? dir : mnt->root, name);
    if (e) {
        release(e);
    }
}

void dcache_set(struct vfs_mount *mnt, void *dir, const char *name, void *node)
{
    struct lookup_key key;
    struct dentry *e, *was, *out = 0;
    uint32_t flags;

    if (!cacheable(mnt) || dot_name(name)) {
        return;
    }
    if (!dir) {
        dir = mnt->root;
    }
    key.name = name;
    key.hash = hash_of(dir, name, &key.len);
    flags = spin_lock_irqsave(&dcache_lock);
    e = find(mnt, dir, name, key.len, key.hash);
    if (e && !e->node) {
        if (node) {
            negatives--;
            entry_name(e, node, 1);
        }
        spin_unlock_irqrestore(&dcache_lock, flags);
        return;
    }
    spin_unlock_irqrestore(&dcache_lock, flags);
    e = entry_new(mnt, dir, &key);
    flags = spin_lock_irqsave(&dcache_lock);
    was = find(mnt, dir, name, key.len, key.hash);
    if (was) {
        take_out(was);
        was->out = 0;
        out = was;
    }
    if (e) {
        put_in(e, node, 1);
        trim(&out);
    }
    spin_unlock_irqrestore(&dcache_lock, flags);
    release_list(out);
}

/** Take every entry of `mnt` for which `dir` is NULL or the directory out
 * of the cache, and put them: a directory's from its chain of `dirs`, a
 * mount's from the list of ages. The lock is let go of for a moment after
 * each DCACHE_FORGETS entries, so that interrupts are not held off for the
 * length of the list, with the place kept on `places`. May sleep. */
static void forget_where(struct vfs_mount *mnt, const void *dir)
{
    struct dentry *out = 0;
    struct dentry *e;
    struct place at, **pp;
    uint32_t seen = 0;
    uint32_t flags = spin_lock_irqsave(&dcache_lock);

    if (dir) {
        dirs[chain_of(dir)].changes.moves++;
    } else {
        mounts_forgotten++;
    }
    at.next = dir ? dirs[chain_of(dir)].first : oldest;
    at.ages = !dir;
    at.link = places;
    places = &at;
    while ((e = at.next) != 0) {
        at.next = dir ? e->by_dir.next : e->newer;
        if (e->mnt == mnt && (!dir || e->dir == dir)) {
            take_out(e);
            e->out = out;
            out = e;
        }
        if (++seen % DCACHE_FORGETS == 0) {
            spin_unlock_irqrestore(&dcache_lock, flags);
            flags = spin_lock_irqsave(&dcache_lock);
        }
    }
    for (pp = &places; *pp != &at; pp = &(*pp)->link) {
    }
    *pp = at.link;
    spin_unlock_irqrestore(&dcache_lock, flags);
    release_list(out);
}

void *dcache_forget_victim(struct vfs_mount *mnt, void *dir, const char *name)
{
    const struct vfs_ops *ops = mnt->type->ops;
    struct dentry *e;
    void *node = 0;

    if (!cacheable(mnt) || dot_name(name)) {
        return 0;
    }
    if (!dir) {
        dir = mnt->root;
    }
    e = take_name(mnt, dir, name);
    if (e) {
        node = e->node;
    } else if (entries == 0) {
        return 0;
    } else if (ops->lookup(mnt, dir, name, &node) == 0) {
        ops->put(mnt, node);
    } else {
        node = 0;
    }
    if (node && entries > 0) {
        forget_where(mnt, node);
    }
    if (e) {
        release(e);
    }
    return node;
}

/** The positive entry of `mnt` that names `node`, in the directory `dir` or
 * with NULL in any, its name shorter than `cap`, copied to `name`; or NULL.
 * Under the cache lock. */
static struct dentry *naming(const struct vfs_mount *mnt, const void *dir, const void *node,
                             char *name, uint32_t cap)
{
    struct dentry *e;
    uint32_t i;

    for (e = nodes[chain_of(node)]; e; e = e->by_node.next) {
        if (e->node == node && (!dir || e->dir == dir) && e->mnt == mnt && e->len < cap) {
            for (i = 0; i <= e->len; i++) {
                name[i] = e->name[i];
            }
            return e;
        }
    }
    return 0;
}

/** Copy a positive entry's name under the cache lock. See dcache.h. */
int dcache_name_of(const struct vfs_mount *mnt, const void *dir, const void *node, char *name,
                   uint32_t cap)
{
    struct dentry *e;
    uint32_t flags;
    int rc;

    if (!node || entries == 0) {
        return -ENOENT;
    }
    flags = spin_lock_irqsave(&dcache_lock);
    e = naming(mnt, dir, node, name, cap);
    rc = e ? (int)e->len : -ENOENT;
    spin_unlock_irqrestore(&dcache_lock, flags);
    return rc;
}

/** The entry holds its directory while it is in the cache, so that the hold
 * for the caller is taken under the cache lock. See dcache.h. */
int dcache_parent_of(const struct vfs_mount *mnt, const void *node, void **dir, char *name,
                     uint32_t cap)
{
    struct dentry *e;
    uint32_t flags;
    int rc = -ENOENT;

    if (!node || entries == 0) {
        return -ENOENT;
    }
    flags = spin_lock_irqsave(&dcache_lock);
    e = naming(mnt, 0, node, name, cap);
    if (e) {
        e->mnt->type->ops->hold(e->mnt, e->dir);
        *dir = e->dir;
        rc = (int)e->len;
    }
    spin_unlock_irqrestore(&dcache_lock, flags);
    return rc;
}

void dcache_forget_dir(struct vfs_mount *mnt, void *key)
{
    if (key && cacheable(mnt)) {
        forget_where(mnt, key);
    }
}

void dcache_forget_mount(struct vfs_mount *mnt)
{
    if (!cacheable(mnt)) {
        return;
    }
    forget_where(mnt, 0);
    drain(mnt);
}

void dcache_drain(void)
{
    if (pending && !(current_proc && current_proc->device_io > 0)) {
        drain(0);
    }
}

void dcache_counts(struct dcache_counts *c)
{
    uint32_t flags = spin_lock_irqsave(&dcache_lock);
    unsigned int i;

    c->hits = 0;
    for (i = 0; i < NR_CPUS; i++) {
        c->hits += hits[i].value;
    }
    c->misses = misses;
    c->entries = entries;
    c->negative = negatives;
    spin_unlock_irqrestore(&dcache_lock, flags);
}
