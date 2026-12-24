/*
 * sysfs.c: the table of the /sys entries drivers add at run time and of the
 * PCI functions they report, as sysfs.h describes them.
 */

#include "sysfs.h"

#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../network/socket/netlink.h"
#include "../proc/mutex.h"
#include "../proc/smp.h"
#include "../proc/wait_queue.h"
#include "synthfs.h"
#include "walkseq.h"

#define SLOT_BITS    16
#define SLOT_MASK    ((1 << SLOT_BITS) - 1)
#define SLOTS_FIRST  512 /* the table's first size, doubled when full */
#define ANCHOR_HEADS 64  /* lists of anchors, a power of two */

typedef char sysfs_slots_fit[SYSFS_NODES_MAX == (1 << SLOT_BITS) ? 1 : -1];

/* An entry, from the heap; `parent` is the slot of its directory, -1 for an
 * entry off the table and for an anchor, which has its fixed node and key in
 * `node` and `key`. A directory
 * and an anchor have a list of their entries, in the order of the slots. */
struct sysfs_node {
    int kind; /* SYSFS_NODE_* */
    int parent;
    int first; /* the slot of its first entry, or -1 */
    int count; /* its entries */
    int next;  /* the slot after it on its directory's list or its anchors' one, or -1 */
    char name[SYSFS_NAME_MAX];
    int node, key; /* an anchor's */
    uint32_t mode; /* an attribute's permission bits and its marks, SYSFS_* */
    sysfs_show_t show;
    sysfs_store_t store;
    void *obj;
    int arg;
    int target;              /* a link's: the handle of its directory */
    int uevent;              /* 1: a `uevent` file, whose writes send uevents */
    int active;              /* the calls of a `show` or a `store` marked free under way */
    struct sysfs_node *gone; /* the next of a removal's list, off the table */
};

/* Guards the table: the entries and all they hold, the slots, the anchors'
 * lists, and the PCI functions reported and bound, as
 * Linux's kernfs_rwsem and kernfs_idr_lock guard kernfs's. No call is made
 * under it but the heap's kfree, and it is the last lock taken. Whoever adds
 * and removes the same entries orders that by a lock of its own. */
static struct spinlock table_lock = SPINLOCK_INIT_NAMED("sysfs");

/* The removed entries with a counted call still under way, each freed by the
 * last of its calls, and where a removal waits until there is none. */
static int calls_left;
static wait_queue_t call_wq;

/* The entries by slot, from the heap, `slots` of them, NULL for a free
 * one; and each slot's generation, the handle's bits above SLOT_BITS, never
 * 0 once the slot is used. Both grow together and never shrink. */
static struct sysfs_node **nodes;
static uint32_t *gens;
static int slots;
static int free_from; /* no slot below this one is free */

/* The slot of the first anchor of each list, by `anchor_head`, plus one, so
 * that 0 is an empty list. */
static int anchor_heads[ANCHOR_HEADS];

struct pci_virtual {
    int used;
    int key;
    struct sysfs_pci_ident id;
};

static struct pci_virtual pci_virtuals[SYSFS_PCI_VIRTUAL_MAX];

/* A function shown bound: its key, its driver, and the handles of its
 * `driver` link and of the driver's link back to it. */
struct pci_bound {
    const char *driver; /* NULL for a free slot */
    int key;
    int link, back;
};

static struct pci_bound pci_bounds[SYSFS_PCI_BOUND_MAX];

/* Linux's UEVENT_BUFFER_SIZE: the most bytes of one uevent's variables,
 * from ACTION to SEQNUM; its header, ACTION@DEVPATH, is apart. */
#define UEVENT_MAX 2048u

/* The number of the last uevent sent, and the mutex it changes under, held to
 * the end of the uevent's sending, so that they go out in its order, as with
 * Linux's `uevent_sock_mutex`. */
static uint32_t uevent_seqnum;
static struct mutex uevent_mutex = {0,
                                    -1,
                                    0,
                                    {0}
#ifdef RACH2_LOCKDEP
                                    ,
                                    LOCKDEP_MAP_STATIC("uevent_mutex")
#endif
};

/** The entry of `handle`, or NULL when it is gone or never was. This and the
 * helpers below it run under `table_lock`. */
static struct sysfs_node *node_of(int handle)
{
    int slot = handle & SLOT_MASK;

    if (handle <= 0 || slot >= slots || !nodes[slot] ||
        (uint32_t)(handle >> SLOT_BITS) != gens[slot]) {
        return NULL;
    }
    return nodes[slot];
}

/** The handle of the entry in `slot`. */
static int handle_of(int slot)
{
    return (int)(gens[slot] << SLOT_BITS) | slot;
}

/** Whether `n` is named by the `len` bytes at `name`. */
static int named(const struct sysfs_node *n, const char *name, int len)
{
    int i;

    for (i = 0; i < len && n->name[i] == name[i]; i++) {
    }
    return i == len && n->name[len] == '\0';
}

/** Whether `n` is a directory entries may be added below. */
static int is_dir(const struct sysfs_node *n)
{
    return n && (n->kind == SYSFS_NODE_DIR || n->kind == SYSFS_NODE_ANCHOR);
}

/** Double the table, from SLOTS_FIRST up to SYSFS_NODES_MAX slots, keeping
 * every slot and generation: 0, also when another call grew it meanwhile, or
 * -ENOSPC at the most, or -ENOMEM. It takes `table_lock` itself, once it has
 * its memory. */
static int grow(void)
{
    int had = slots, more = had ? had * 2 : SLOTS_FIRST;
    struct sysfs_node **n, **old_nodes;
    uint32_t *g, *old_gens, flags;

    if (more > SYSFS_NODES_MAX) {
        return -ENOSPC;
    }
    n = kzalloc((size_t)more * sizeof(*n));
    g = kzalloc((size_t)more * sizeof(*g));
    if (!n || !g) {
        kfree(n);
        kfree(g);
        return -ENOMEM;
    }
    flags = spin_lock_irqsave(&table_lock);
    if (slots == had) {
        old_nodes = nodes;
        old_gens = gens;
        if (had) {
            k_memcpy(n, nodes, (size_t)had * sizeof(*n));
            k_memcpy(g, gens, (size_t)had * sizeof(*g));
        }
        nodes = n;
        gens = g;
        slots = more;
    } else {
        old_nodes = n;
        old_gens = g;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    kfree(old_nodes);
    kfree(old_gens);
    return 0;
}

/** The list of the anchor of the fixed directory `node` of the device `key`. */
static int *anchor_head(int node, int key)
{
    uint32_t h = ((uint32_t)node * 31u + (uint32_t)key) * 0x9E3779B1u;

    return &anchor_heads[(h >> 16) & (ANCHOR_HEADS - 1u)];
}

/** Put the entry in `slot` on its directory's list, before the first of a
 * higher slot. */
static void link_entry(int slot)
{
    struct sysfs_node *n = nodes[slot], *dir = nodes[n->parent];
    int *at = &dir->first;

    while (*at >= 0 && *at < slot) {
        at = &nodes[*at]->next;
    }
    n->next = *at;
    *at = slot;
    dir->count++;
}

/** Take the entry in `slot` off its directory's list. */
static void unlink_entry(int slot)
{
    struct sysfs_node *dir = nodes[nodes[slot]->parent];
    int *at = &dir->first;

    while (*at != slot) {
        at = &nodes[*at]->next;
    }
    *at = nodes[slot]->next;
    dir->count--;
}

/** Take the lowest free slot for `n`, whose `kind` is set: its handle, or
 * -ENOSPC or -ENOMEM. When none is free it grows the table, for which it
 * gives up `table_lock`, taken with `*flags`, and takes it again, so that
 * the caller judges the table after it. */
static int take_slot(struct sysfs_node *n, uint32_t *flags)
{
    int slot, rc;

    for (;;) {
        for (slot = free_from; slot < slots && nodes[slot]; slot++) {
        }
        free_from = slot;
        if (slot < slots) {
            break;
        }
        spin_unlock_irqrestore(&table_lock, *flags);
        rc = grow();
        *flags = spin_lock_irqsave(&table_lock);
        if (rc < 0) {
            return rc;
        }
    }
    if (gens[slot] == 0 || gens[slot] >= (0x7FFFFFFFu >> SLOT_BITS)) {
        gens[slot] = 1;
    }
    nodes[slot] = n;
    return handle_of(slot);
}

/** Free the slot `slot`, whose entry is on no list and is the caller's to
 * free. */
static void drop_slot(int slot)
{
    nodes[slot] = NULL;
    gens[slot]++;
    if (slot < free_from) {
        free_from = slot;
    }
}

/** `sysfs_anchor_find` under `table_lock`. */
static int anchor_find(int node, int key)
{
    int slot;

    for (slot = *anchor_head(node, key) - 1; slot >= 0; slot = nodes[slot]->next) {
        if (nodes[slot]->node == node && nodes[slot]->key == key) {
            return handle_of(slot);
        }
    }
    return 0;
}

int sysfs_anchor(int node, int key)
{
    int *head = anchor_head(node, key);
    struct sysfs_node *n;
    int made, h = sysfs_anchor_find(node, key);
    uint32_t flags;

    if (h > 0) {
        return h;
    }
    n = kzalloc(sizeof(*n));
    if (!n) {
        return -ENOMEM;
    }
    n->kind = SYSFS_NODE_ANCHOR;
    n->parent = n->first = -1;
    n->node = node;
    n->key = key;
    flags = spin_lock_irqsave(&table_lock);
    made = take_slot(n, &flags);
    h = made < 0 ? made : anchor_find(node, key); /* made while the heap slept */
    if (made > 0 && h > 0) {
        drop_slot(made & SLOT_MASK);
    } else if (made > 0) {
        n->next = *head - 1;
        *head = (made & SLOT_MASK) + 1;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    if (h == 0) {
        return made;
    }
    kfree(n);
    return h;
}

int sysfs_anchor_find(int node, int key)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int h = anchor_find(node, key);

    spin_unlock_irqrestore(&table_lock, flags);
    return h;
}

/** The entry below `d`, a directory, named by the `len` bytes at `name`: its
 * slot, or -1. */
static int child_slot(const struct sysfs_node *d, const char *name, int len)
{
    int slot;

    for (slot = d->first; slot >= 0 && !named(nodes[slot], name, len); slot = nodes[slot]->next) {
    }
    return slot;
}

/** An entry of `kind` from the heap named `name`, for the caller to fill and
 * give to `add_node`: 0 with it in `*out`, -EINVAL for no name,
 * -ENAMETOOLONG or -ENOMEM. */
static int new_node(const char *name, int kind, struct sysfs_node **out)
{
    uint32_t len = name ? (uint32_t)k_strlen(name) : 0;
    struct sysfs_node *n;

    if (len == 0 || len >= SYSFS_NAME_MAX) {
        return len == 0 ? -EINVAL : -ENAMETOOLONG;
    }
    n = kzalloc(sizeof(*n));
    if (!n) {
        return -ENOMEM;
    }
    n->kind = kind;
    n->first = -1;
    k_memcpy(n->name, name, len + 1);
    *out = n;
    return 0;
}

/** Put the filled entry `n` below `parent`, inside a change of what paths
 * name (`vfs_seq_begin_as`): its handle, or -errno as `sysfs_add_dir` with
 * `n` freed. */
static int add_node(int parent, struct sysfs_node *n)
{
    int len = (int)k_strlen(n->name), h, rc = 0;
    struct sysfs_node *p;
    uint32_t flags;

    vfs_seq_begin_as(WALK_TABLES);
    flags = spin_lock_irqsave(&table_lock);
    h = take_slot(n, &flags);
    if (h < 0) {
        rc = h;
    } else {
        p = node_of(parent);
        if (!is_dir(p)) {
            rc = -ENOENT;
        } else if (child_slot(p, n->name, len) >= 0) {
            rc = -EEXIST;
        } else {
            n->parent = parent & SLOT_MASK;
            link_entry(h & SLOT_MASK);
        }
        if (rc < 0) {
            drop_slot(h & SLOT_MASK);
        }
    }
    spin_unlock_irqrestore(&table_lock, flags);
    vfs_seq_end_as(WALK_TABLES);
    if (rc < 0) {
        kfree(n);
        return rc;
    }
    return h;
}

int sysfs_add_dir(int parent, const char *name)
{
    struct sysfs_node *n;
    int rc = new_node(name, SYSFS_NODE_DIR, &n);

    return rc < 0 ? rc : add_node(parent, n);
}

/** `sysfs_add_attr`, of a `uevent` file when `uevent`. */
static int add_attr(int parent, const struct sysfs_attr *attr, void *obj, int arg, int uevent)
{
    struct sysfs_node *n;
    int rc = new_node(attr->name, SYSFS_NODE_ATTR, &n);

    if (rc < 0) {
        return rc;
    }
    n->mode = attr->mode &
              (0777u | SYSFS_SHOW_FREE | SYSFS_STORE_FREE | SYSFS_SHOW_OWN | SYSFS_STORE_OWN);
    n->show = attr->show;
    n->store = attr->store;
    n->obj = obj;
    n->arg = arg;
    n->uevent = uevent;
    return add_node(parent, n);
}

int sysfs_add_attr(int parent, const struct sysfs_attr *attr, void *obj, int arg)
{
    return add_attr(parent, attr, obj, arg, 0);
}

int sysfs_add_uevent(int dir, sysfs_show_t show, void *obj, int arg)
{
    struct sysfs_attr attr;

    attr.name = "uevent";
    attr.mode = 0644u | SYSFS_SHOW_FREE;
    attr.show = show;
    attr.store = NULL;
    return add_attr(dir, &attr, obj, arg, 1);
}

int sysfs_add_link(int parent, const char *name, int target)
{
    int kind = sysfs_node_kind(target), rc;
    struct sysfs_node *n;

    if (kind != SYSFS_NODE_DIR && kind != SYSFS_NODE_ANCHOR) {
        return -ENOENT;
    }
    rc = new_node(name, SYSFS_NODE_LINK, &n);
    if (rc < 0) {
        return rc;
    }
    n->target = target;
    return add_node(parent, n);
}

/** Take the entry in `slot` and everything below it off the table, under
 * `table_lock`: onto the list `*gone`, for the caller to free, but for one
 * that has a counted call under way, which goes in `calls_left`. */
static void unlink_tree(int slot, struct sysfs_node **gone)
{
    struct sysfs_node *n = nodes[slot];

    while (n->first >= 0) {
        unlink_tree(n->first, gone);
    }
    unlink_entry(slot);
    drop_slot(slot);
    n->parent = -1;
    if (n->active) {
        calls_left++;
    } else {
        n->gone = *gone;
        *gone = n;
    }
}

/** Whether no removed entry has a counted call under way. */
static int calls_ended(void *arg)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int ended = calls_left == 0;

    (void)arg;
    spin_unlock_irqrestore(&table_lock, flags);
    return ended;
}

/** As Linux's __kernfs_remove, which takes every entry off its tree and waits
 * in kernfs_drain for the calls under way. This one waits for those of every
 * removed entry: another removal, of a directory above, may have taken this
 * entry's files away and be waiting for them itself. */
void sysfs_remove(int handle)
{
    struct sysfs_node *gone = NULL, *n;
    uint32_t flags;

    vfs_seq_begin_as(WALK_TABLES);
    flags = spin_lock_irqsave(&table_lock);
    n = node_of(handle);
    if (n && n->kind != SYSFS_NODE_ANCHOR) {
        unlink_tree(handle & SLOT_MASK, &gone);
    }
    spin_unlock_irqrestore(&table_lock, flags);
    vfs_seq_end_as(WALK_TABLES);
    while ((n = gone) != NULL) {
        gone = n->gone;
        kfree(n);
    }
    if (!calls_ended(NULL)) {
        (void)wq_wait_event_nointr(&call_wq, calls_ended, NULL);
    }
}

/** Whether a link leads to the entry `h`. */
static int linked_to(int h)
{
    int slot;

    for (slot = 0; slot < slots; slot++) {
        if (nodes[slot] && nodes[slot]->kind == SYSFS_NODE_LINK && nodes[slot]->target == h) {
            return 1;
        }
    }
    return 0;
}

void sysfs_anchor_release(int node, int key)
{
    int *at = anchor_head(node, key), h, slot, own;
    struct sysfs_node *n = NULL;
    uint32_t flags;

    vfs_seq_begin_as(WALK_TABLES);
    flags = spin_lock_irqsave(&table_lock);
    h = anchor_find(node, key);
    own = h & SLOT_MASK;
    if (h > 0 && nodes[own]->first < 0 && !linked_to(h)) {
        n = nodes[own];
        if (*at == own + 1) {
            *at = n->next + 1;
        } else {
            for (slot = *at - 1; nodes[slot]->next != own; slot = nodes[slot]->next) {
            }
            nodes[slot]->next = n->next;
        }
        drop_slot(own);
    }
    spin_unlock_irqrestore(&table_lock, flags);
    vfs_seq_end_as(WALK_TABLES);
    kfree(n);
}

/** The entry `handle` in `*out`, a copy, or zeros for one that is gone: 1, or
 * 0. Its pointers to other entries and `active` mean nothing there. */
static int node_copy(int handle, struct sysfs_node *out)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    const struct sysfs_node *n = node_of(handle);

    if (n) {
        *out = *n;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    if (!n) {
        k_memset(out, 0, sizeof(*out));
    }
    return n != NULL;
}

int sysfs_node_kind(int handle)
{
    struct sysfs_node n;

    (void)node_copy(handle, &n);
    return n.kind;
}

int sysfs_node_child(int dir, const char *name, int len)
{
    uint32_t flags;
    struct sysfs_node *d;
    int slot = -1, h;

    if (len <= 0 || len >= SYSFS_NAME_MAX) {
        return 0;
    }
    flags = spin_lock_irqsave(&table_lock);
    d = node_of(dir);
    if (is_dir(d)) {
        slot = child_slot(d, name, len);
    }
    h = slot >= 0 ? handle_of(slot) : 0;
    spin_unlock_irqrestore(&table_lock, flags);
    return h;
}

int sysfs_node_count(int dir)
{
    struct sysfs_node n;

    (void)node_copy(dir, &n);
    return n.count;
}

int sysfs_node_nth(int dir, int n)
{
    uint32_t flags;
    struct sysfs_node *d;
    int slot = -1, h;

    if (n < 0) {
        return 0;
    }
    flags = spin_lock_irqsave(&table_lock);
    d = node_of(dir);
    if (is_dir(d)) {
        for (slot = d->first; slot >= 0 && n > 0; slot = nodes[slot]->next) {
            n--;
        }
    }
    h = slot >= 0 ? handle_of(slot) : 0;
    spin_unlock_irqrestore(&table_lock, flags);
    return h;
}

int sysfs_node_entry(int dir, int n, struct sysfs_entry *out)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    const struct sysfs_node *d = node_of(dir);
    int slot = is_dir(d) ? d->first : -1, h = 0;

    out->count = is_dir(d) ? d->count : 0;
    while (slot >= 0 && n > 0) {
        slot = nodes[slot]->next;
        n--;
    }
    if (slot >= 0) {
        h = handle_of(slot);
        out->kind = nodes[slot]->kind;
        k_memcpy(out->name, nodes[slot]->name, SYSFS_NAME_MAX);
    }
    spin_unlock_irqrestore(&table_lock, flags);
    return h;
}

void sysfs_node_name(int handle, char out[SYSFS_NAME_MAX])
{
    struct sysfs_node n;

    (void)node_copy(handle, &n);
    k_memcpy(out, n.name, SYSFS_NAME_MAX);
}

int sysfs_node_parent(int handle)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    struct sysfs_node *n = node_of(handle);
    int h = n && n->parent >= 0 ? handle_of(n->parent) : 0;

    spin_unlock_irqrestore(&table_lock, flags);
    return h;
}

void sysfs_node_anchor(int handle, int *node, int *key)
{
    struct sysfs_node n;
    int anchor;

    (void)node_copy(handle, &n);
    anchor = n.kind == SYSFS_NODE_ANCHOR;
    *node = anchor ? n.node : -1;
    *key = anchor ? n.key : 0;
}

int sysfs_node_target(int handle)
{
    struct sysfs_node n;

    (void)node_copy(handle, &n);
    return n.target;
}

uint32_t sysfs_node_mode(int handle)
{
    struct sysfs_node n;

    (void)node_copy(handle, &n);
    return n.mode & 0777u;
}

int sysfs_node_readable(int handle)
{
    struct sysfs_node n;

    (void)node_copy(handle, &n);
    return n.show && (n.mode & 0444u);
}

int sysfs_node_writable(int handle)
{
    struct sysfs_node n;

    (void)node_copy(handle, &n);
    return (n.store || n.uevent) && (n.mode & 0222u);
}

/** Begin a call of the `show` or the `store` of `handle`, copied to `*n`
 * with its entry: the entry, which a removal waits for until `call_end`, or
 * NULL for one that is gone or that lacks the mark `free`, SYSFS_SHOW_FREE or
 * SYSFS_STORE_FREE. A call with no mark runs under the big lock, which keeps
 * the removals of its driver away until it sleeps, and one marked
 * SYSFS_SHOW_OWN or SYSFS_STORE_OWN under its driver's own lock. */
static struct sysfs_node *call_begin(int handle, struct sysfs_node *n, uint32_t free)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    struct sysfs_node *live = node_of(handle);

    if (live) {
        *n = *live;
    } else {
        k_memset(n, 0, sizeof(*n));
    }
    if (live && (live->mode & free)) {
        live->active++;
    } else {
        live = NULL;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    return live;
}

/** End the call `call_begin` began on `live`: the last on a removed entry
 * frees it and wakes the removals. */
static void call_end(struct sysfs_node *live)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int last = --live->active == 0 && live->parent < 0;

    if (last) {
        calls_left--;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    if (last) {
        wq_wake(&call_wq, WQ_DATA);
        kfree(live);
    }
}

int32_t sysfs_node_show(int handle, char *buf, uint32_t cap)
{
    struct sysfs_node n, *live;
    int32_t rc;
    int big;

    (void)node_copy(handle, &n);
    big = n.show && !(n.mode & (SYSFS_SHOW_FREE | SYSFS_SHOW_OWN)) && !bkl_held();
    if (big) {
        bkl_enter();
    }
    live = call_begin(handle, &n, SYSFS_SHOW_FREE);
    rc = n.kind != SYSFS_NODE_ATTR ? -ENOENT : n.show ? n.show(n.obj, n.arg, buf, cap) : -EACCES;
    if (live) {
        call_end(live);
    }
    if (big) {
        bkl_exit();
    }
    return rc;
}

int32_t sysfs_node_store(int handle, const char *buf, uint32_t len)
{
    struct sysfs_node n, *live;
    int32_t rc;
    int big;

    if (node_copy(handle, &n) && n.uevent) {
        return sysfs_uevent_write(sysfs_node_parent(handle), buf, len);
    }
    big = n.store && !(n.mode & (SYSFS_STORE_FREE | SYSFS_STORE_OWN)) && !bkl_held();
    if (big) {
        bkl_enter();
    }
    live = call_begin(handle, &n, SYSFS_STORE_FREE);
    rc = n.kind != SYSFS_NODE_ATTR ? -ENOENT : n.store ? n.store(n.obj, n.arg, buf, len) : -EACCES;
    if (live) {
        call_end(live);
    }
    if (big) {
        bkl_exit();
    }
    return rc;
}

/** The names are put at the end of `out` from the last back, under one hold
 * of the lock, and moved behind the anchor's path once that is written, which
 * is made outside it. */
void sysfs_node_path(int handle, char *out, int cap)
{
    uint32_t flags, len;
    const struct sysfs_node *n;
    int at = cap - 1, node = -1, key = 0, pos;

    if (cap <= 0) {
        return;
    }
    out[at] = '\0';
    flags = spin_lock_irqsave(&table_lock);
    for (n = node_of(handle); n && n->kind != SYSFS_NODE_ANCHOR; n = nodes[n->parent]) {
        len = (uint32_t)k_strlen(n->name);
        if ((int)len + 1 > at) {
            n = NULL;
            break;
        }
        at -= (int)len;
        k_memcpy(out + at, n->name, len);
        out[--at] = '/';
    }
    if (n) {
        node = n->node;
        key = n->key;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    if (node < 0 || at == 0) {
        k_strncpy(out, "/sys", (uint32_t)cap - 1);
        out[cap - 1] = '\0';
        return;
    }
    if (at == cap - 1) {
        synth_sys_path(node, key, out, cap);
        return;
    }
    synth_sys_path(node, key, out, at);
    pos = (int)k_strlen(out);
    while (at < cap) {
        out[pos++] = out[at++];
    }
}

int sysfs_link_text(int handle, char *out, int cap)
{
    char from[256], to[256];
    int f = 0, t = 0, common = 0, n = 0, i, last = 0;
    int target = sysfs_node_target(handle), kind = sysfs_node_kind(target);

    if (kind != SYSFS_NODE_DIR && kind != SYSFS_NODE_ANCHOR) {
        return -ENOENT;
    }
    sysfs_node_path(sysfs_node_parent(handle), from, (int)sizeof(from));
    sysfs_node_path(target, to, (int)sizeof(to));
    /* The longest run of whole components the two paths share. */
    while (from[f] != '\0' && from[f] == to[t]) {
        f++;
        t++;
        if ((from[f] == '/' || from[f] == '\0') && (to[t] == '/' || to[t] == '\0')) {
            common = f;
        }
    }
    /* As kernfs, climb to an ancestor of the target's parent, so that a
     * link to a directory above it still names that directory. */
    for (i = 0; to[i] != '\0'; i++) {
        if (to[i] == '/') {
            last = i;
        }
    }
    if (common > last) {
        common = last;
    }
    t = common;
    for (i = common; from[i] != '\0'; i++) {
        if (from[i] != '/') {
            continue;
        }
        if (n > 0 && n < cap) {
            out[n++] = '/';
        }
        if (n + 2 <= cap) {
            out[n++] = '.';
            out[n++] = '.';
        }
    }
    if (to[t] == '/') {
        t++;
    }
    if (to[t] != '\0' && n > 0 && n < cap) {
        out[n++] = '/';
    }
    for (; to[t] != '\0' && n < cap; t++) {
        out[n++] = to[t];
    }
    return n;
}

int sysfs_pci_virtual_add(int key, const struct sysfs_pci_ident *id)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int i, free = -1, rc = 0;

    for (i = 0; i < SYSFS_PCI_VIRTUAL_MAX; i++) {
        if (pci_virtuals[i].used && pci_virtuals[i].key == key) {
            rc = -EEXIST;
        }
        if (!pci_virtuals[i].used && free < 0) {
            free = i;
        }
    }
    if (rc == 0 && free < 0) {
        rc = -ENOSPC;
    }
    if (rc == 0) {
        pci_virtuals[free].used = 1;
        pci_virtuals[free].key = key;
        pci_virtuals[free].id = *id;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    return rc;
}

void sysfs_pci_virtual_remove(int key)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int i;

    for (i = 0; i < SYSFS_PCI_VIRTUAL_MAX; i++) {
        if (pci_virtuals[i].used && pci_virtuals[i].key == key) {
            pci_virtuals[i].used = 0;
        }
    }
    spin_unlock_irqrestore(&table_lock, flags);
}

int sysfs_pci_virtual(int key, struct sysfs_pci_ident *id)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int i, found = 0;

    for (i = 0; i < SYSFS_PCI_VIRTUAL_MAX && !found; i++) {
        if (pci_virtuals[i].used && pci_virtuals[i].key == key) {
            if (id) {
                *id = pci_virtuals[i].id;
            }
            found = 1;
        }
    }
    spin_unlock_irqrestore(&table_lock, flags);
    return found;
}

int sysfs_pci_virtual_nth(int n)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int i, key = -1;

    for (i = 0; i < SYSFS_PCI_VIRTUAL_MAX; i++) {
        if (pci_virtuals[i].used && n-- == 0) {
            key = pci_virtuals[i].key;
            break;
        }
    }
    spin_unlock_irqrestore(&table_lock, flags);
    return key;
}

/** The slot of `key` among the functions shown bound, or -1, under
 * `table_lock`. */
static int pci_bound_find(int key)
{
    int i;

    for (i = 0; i < SYSFS_PCI_BOUND_MAX; i++) {
        if (pci_bounds[i].driver && pci_bounds[i].key == key) {
            return i;
        }
    }
    return -1;
}

/** Whether the NUL-ended names `a` and `b` are the same text. */
static int name_same(const char *a, const char *b)
{
    while (*a != '\0' && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/** `sysfs_dir_at`, whose `*made`, when `made` is not NULL and `*made` is 0,
 * takes the handle of a directory this call made. */
static int dir_made(int parent, const char *name, int *made)
{
    int len = (int)k_strlen(name), h;

    if (parent <= 0) {
        return parent < 0 ? parent : -ENOENT;
    }
    do {
        h = sysfs_node_child(parent, name, len);
        if (h > 0) {
            return h;
        }
        h = sysfs_add_dir(parent, name);
    } while (h == -EEXIST);
    if (h > 0 && made && *made == 0) {
        *made = h;
    }
    return h;
}

int sysfs_dir_at(int parent, const char *name)
{
    return dir_made(parent, name, NULL);
}

/** The anchor of /sys, which stays, is not counted in `*made`; a failure
 * removes the highest directory made, which takes those below it. */
int sysfs_module_dir(const char *module, int *made)
{
    int dir = sysfs_anchor(SYSFS_ROOT, 0);

    *made = 0;
    dir = dir < 0 ? dir : dir_made(dir, "module", made);
    dir = dir < 0 ? dir : dir_made(dir, module, made);
    if (dir < 0 && *made) {
        sysfs_remove(*made);
        *made = 0;
    }
    return dir;
}

int sysfs_module_params(const char *module, int *made)
{
    int dir = sysfs_module_dir(module, made);

    dir = dir < 0 ? dir : dir_made(dir, "parameters", made);
    if (dir < 0 && *made) {
        sysfs_remove(*made);
        *made = 0;
    }
    return dir;
}

void sysfs_module_params_undo(int made, const int *added, int n)
{
    if (made) {
        sysfs_remove(made);
        return;
    }
    while (n-- > 0) {
        sysfs_remove(added[n]);
    }
}

/** Take a slot of the functions shown bound for `key` and `driver`: 0 with
 * the slot in `*slot`, or -1 there when `driver` has the function already;
 * -EBUSY when another has it, or -ENOSPC. */
static int pci_bound_take(int key, const char *driver, int *slot)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int i = pci_bound_find(key), rc = 0;

    *slot = -1;
    if (i >= 0) {
        rc = name_same(pci_bounds[i].driver, driver) ? 0 : -EBUSY;
    } else {
        for (i = 0; i < SYSFS_PCI_BOUND_MAX && pci_bounds[i].driver; i++) {
        }
        if (i < SYSFS_PCI_BOUND_MAX) {
            pci_bounds[i].driver = driver;
            pci_bounds[i].key = key;
            pci_bounds[i].link = 0;
            pci_bounds[i].back = 0;
            *slot = i;
        } else {
            rc = -ENOSPC;
        }
    }
    spin_unlock_irqrestore(&table_lock, flags);
    return rc;
}

/** Make the links of the function `key` and its driver `driver`, whose slot
 * the caller has: 0 with their handles, or -errno with neither there. */
static int pci_bound_links(int key, const char *driver, int *link, int *back)
{
    char name[SYSFS_NAME_MAX];
    int dev = sysfs_anchor(SYSFS_PCI_DEVICE, key), dir;

    if (dev < 0) {
        return dev;
    }
    dir = dir_made(dir_made(sysfs_anchor(SYSFS_BUS_PCI, 0), "drivers", NULL), driver, NULL);
    if (dir < 0) {
        return dir;
    }
    synth_sys_device_name(SYSFS_PCI_DEVICE, key, name, sizeof(name));
    *link = sysfs_add_link(dev, "driver", dir);
    if (*link < 0) {
        return *link;
    }
    *back = sysfs_add_link(dir, name, dev);
    if (*back < 0) {
        sysfs_remove(*link);
        return *back;
    }
    return 0;
}

/** Give the slot `i` its links' handles, or free it with a NULL `driver`. */
static void pci_bound_set(int i, const char *driver, int link, int back)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);

    pci_bounds[i].driver = driver;
    pci_bounds[i].link = link;
    pci_bounds[i].back = back;
    spin_unlock_irqrestore(&table_lock, flags);
}

int sysfs_pci_bind(int key, const char *driver)
{
    int slot, link, back, rc = pci_bound_take(key, driver, &slot);

    if (rc != 0 || slot < 0) {
        return rc;
    }
    rc = pci_bound_links(key, driver, &link, &back);
    if (rc != 0) {
        pci_bound_set(slot, NULL, 0, 0);
        return rc;
    }
    pci_bound_set(slot, driver, link, back);
    return 0;
}

/** The slot is freed once the links are gone, so that a bind that finds it
 * free finds their names free too. */
void sysfs_pci_unbind(int key)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int i = pci_bound_find(key), link = 0, back = 0;

    if (i >= 0) {
        link = pci_bounds[i].link;
        back = pci_bounds[i].back;
    }
    spin_unlock_irqrestore(&table_lock, flags);
    if (i >= 0) {
        sysfs_remove(link);
        sysfs_remove(back);
        pci_bound_set(i, NULL, 0, 0);
    }
}

const char *sysfs_pci_driver(int key)
{
    uint32_t flags = spin_lock_irqsave(&table_lock);
    int i = pci_bound_find(key);
    const char *driver = i >= 0 ? pci_bounds[i].driver : NULL;

    spin_unlock_irqrestore(&table_lock, flags);
    return driver;
}

/* A uevent being built: its bytes and their count, the most it may hold,
 * and whether one did not fit. */
struct uevent_msg {
    char *buf;
    uint32_t len;
    uint32_t cap;
    int full;
};

/** Append the `n` bytes at `s` to `m`. */
static void ue_put(struct uevent_msg *m, const char *s, uint32_t n)
{
    if (m->full || n > m->cap - m->len) {
        m->full = 1;
        return;
    }
    k_memcpy(m->buf + m->len, s, n);
    m->len += n;
}

/** Append the string `s` to `m`. */
static void ue_str(struct uevent_msg *m, const char *s)
{
    ue_put(m, s, (uint32_t)k_strlen(s));
}

/** Append the decimal `v` to `m`. */
static void ue_u32(struct uevent_msg *m, uint32_t v)
{
    char digits[11];
    int n = 0;

    do {
        digits[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    while (n > 0) {
        ue_put(m, &digits[--n], 1);
    }
}

/** Append the `len` bytes of `text`, lines of `KEY=value`, to `m` as
 * variables, each ended by a NUL; empty lines make none. */
static void ue_lines(struct uevent_msg *m, const char *text, uint32_t len)
{
    uint32_t start = 0, i;

    for (i = 0; i <= len; i++) {
        if (i == len || text[i] == '\n' || text[i] == '\0') {
            if (i > start) {
                ue_put(m, text + start, i - start);
                ue_put(m, "", 1);
            }
            start = i + 1;
        }
    }
}

int32_t sysfs_uevent_path(const char *path, const char *subsystem, const char *action,
                          const char *env, const char *vars, uint32_t vars_len)
{
    struct uevent_msg m;
    uint32_t head;

    path += 4; /* "/sys" */
    head = (uint32_t)k_strlen(action) + 1 + (uint32_t)k_strlen(path) + 1;
    m.buf = kmalloc(head + UEVENT_MAX);
    if (!m.buf) {
        return -ENOMEM;
    }
    m.len = 0;
    m.cap = head + UEVENT_MAX;
    m.full = 0;
    ue_str(&m, action);
    ue_str(&m, "@");
    ue_str(&m, path);
    ue_put(&m, "", 1);
    ue_str(&m, "ACTION=");
    ue_str(&m, action);
    ue_put(&m, "", 1);
    ue_str(&m, "DEVPATH=");
    ue_str(&m, path);
    ue_put(&m, "", 1);
    if (subsystem) {
        ue_str(&m, "SUBSYSTEM=");
        ue_str(&m, subsystem);
        ue_put(&m, "", 1);
    }
    if (env) {
        ue_lines(&m, env, (uint32_t)k_strlen(env));
    }
    if (vars) {
        ue_lines(&m, vars, vars_len);
    }
    mutex_lock(&uevent_mutex);
    ue_str(&m, "SEQNUM=");
    ue_u32(&m, uevent_seqnum + 1);
    ue_put(&m, "", 1);
    if (!m.full) {
        uevent_seqnum++;
        netlink_uevent((const uint8_t *)m.buf, m.len);
    }
    mutex_unlock(&uevent_mutex);
    kfree(m.buf);
    return m.full ? -E2BIG : 0;
}

int32_t sysfs_uevent(int dir, const char *action, const char *env)
{
    char path[256], link[256];
    char *vars;
    int sub, attr, n, i;
    int32_t got, rc;

    if (sysfs_node_kind(dir) != SYSFS_NODE_DIR && sysfs_node_kind(dir) != SYSFS_NODE_ANCHOR) {
        return -ENOENT;
    }
    vars = kmalloc(UEVENT_MAX);
    if (!vars) {
        return -ENOMEM;
    }
    sysfs_node_path(dir, path, (int)sizeof(path));
    sub = sysfs_node_child(dir, "subsystem", 9);
    n = sub > 0 ? sysfs_link_text(sub, link, (int)sizeof(link) - 1) : -1;
    for (i = n; i > 0 && link[i - 1] != '/'; i--) {
    }
    if (n > 0) {
        link[n] = '\0';
    }
    attr = sysfs_node_child(dir, "uevent", 6);
    got = attr > 0 ? sysfs_node_show(attr, vars, UEVENT_MAX) : 0;
    rc = got > (int32_t)UEVENT_MAX
             ? -E2BIG
             : sysfs_uevent_path(path, n > 0 ? link + i : NULL, action, env, got > 0 ? vars : NULL,
                                 got > 0 ? (uint32_t)got : 0);
    kfree(vars);
    return rc;
}

/** Whether the `len` bytes at `s` are the word `w`. */
static int word_is(const char *s, uint32_t len, const char *w)
{
    uint32_t i;

    for (i = 0; i < len && w[i] == s[i]; i++) {
    }
    return i == len && w[i] == '\0';
}

/** The number of the uevent action named by the `len` bytes at `s` in
 * `actions`, or -1. */
static int action_of(const char *const *actions, const char *s, uint32_t len)
{
    int i;

    for (i = 0; actions[i]; i++) {
        if (word_is(s, len, actions[i])) {
            return i;
        }
    }
    return -1;
}

/** Append the argument word of `len` bytes at `s`, the `nth` after the
 * action, to `env` of SYSFS_SYNTH_ENV_MAX bytes at `*n`: the first is the
 * UUID, 36 characters, and the rest `KEY=value`. 0, or -EINVAL. */
static int32_t synth_arg(char *env, uint32_t *n, uint32_t nth, const char *s, uint32_t len)
{
    const char *prefix = nth == 1 ? "SYNTH_UUID=" : "SYNTH_ARG_";
    uint32_t plen = (uint32_t)k_strlen(prefix), i;

    for (i = 0; i < len && s[i] != '='; i++) {
    }
    if ((nth == 1 && len != 36) || (nth > 1 && (i == 0 || i == len)) ||
        *n + plen + len + 2 > SYSFS_SYNTH_ENV_MAX) {
        return -EINVAL;
    }
    k_memcpy(env + *n, prefix, plen);
    *n += plen;
    k_memcpy(env + *n, s, len);
    *n += len;
    env[(*n)++] = '\n';
    return 0;
}

int32_t sysfs_uevent_parse(const char *buf, uint32_t len, char *action, char *env)
{
    static const char *const actions[] = {"add",     "remove", "change", "move", "online",
                                          "offline", "bind",   "unbind", 0};
    uint32_t at = 0, start, n = 0, words = 0;
    int a = -1;

    while (at < len) {
        while (at < len && (buf[at] == ' ' || buf[at] == '\n' || buf[at] == '\t')) {
            at++;
        }
        start = at;
        while (at < len && buf[at] != ' ' && buf[at] != '\n' && buf[at] != '\t') {
            at++;
        }
        if (at == start) {
            break;
        }
        if (words == 0) {
            a = action_of(actions, buf + start, at - start);
        } else if (synth_arg(env, &n, words, buf + start, at - start) != 0) {
            return -EINVAL;
        }
        if (a < 0) {
            return -EINVAL;
        }
        words++;
    }
    if (a < 0) {
        return -EINVAL;
    }
    if (words == 1) {
        k_memcpy(env, "SYNTH_UUID=0\n", 13);
        n = 13;
    }
    env[n] = '\0';
    k_strncpy(action, actions[a], 7);
    action[7] = '\0';
    return 0;
}

int32_t sysfs_uevent_write(int dir, const char *buf, uint32_t len)
{
    char env[SYSFS_SYNTH_ENV_MAX], action[8];
    int32_t rc = sysfs_uevent_parse(buf, len, action, env);

    if (rc == 0) {
        rc = sysfs_uevent(dir, action, env);
    }
    return rc < 0 ? rc : (int32_t)len;
}

uint32_t sysfs_uevent_seqnum(void)
{
    return uevent_seqnum;
}
