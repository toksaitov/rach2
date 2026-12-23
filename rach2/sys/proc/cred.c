/* The credentials of threads and the lists of groups they share (cred.h). */
#include "cred.h"
#include "ns.h"
#include "process.h"

#include "../lib/kirq.h"
#include "../lib/refcount.h"
#include "../lib/kstring.h"
#include "../lib/spinlock.h"
#include "../mm/kheap.h"
#include "../mm/mm.h"

struct cred init_cred = {1,   1,   0,   0,   0,   0, 0,    0, 0,    0,    0,           0,
                         {0}, {0}, {0}, {0}, {0}, 0, NULL, 0, NULL, NULL, {NULL, NULL}};

/* The last identity given out, and its lock, since a 64-bit increment is two
 * on a 32-bit processor. */
static uint64_t last_id = 1;
static struct spinlock id_lock = SPINLOCK_INIT_NAMED("cred_id");

/** Move `a[root]` down the heap of the first `n` entries of `a` until no
 * child is greater. */
static void groups_sift(uint32_t *a, uint32_t root, uint32_t n)
{
    for (;;) {
        uint32_t big = root, child = 2u * root + 1u, t;

        if (child < n && a[child] > a[big]) {
            big = child;
        }
        if (child + 1u < n && a[child + 1u] > a[big]) {
            big = child + 1u;
        }
        if (big == root) {
            return;
        }
        t = a[root];
        a[root] = a[big];
        a[big] = t;
        root = big;
    }
}

struct group_list *proc_groups_alloc(uint32_t n)
{
    struct group_list *list;

    if (n > NGROUPS_MAX) {
        return NULL;
    }
    list = kmalloc(offsetof(struct group_list, gid) + (n ? n : 1u) * sizeof(uint32_t));
    if (list) {
        list->refs = 1;
        list->n = n;
    }
    return list;
}

void proc_groups_sort(struct group_list *list)
{
    uint32_t *a = list->gid;
    uint32_t i, t;

    /* A heap sort, as Linux's groups_sort, which takes no memory and has
     * no worst case past n log n. */
    for (i = list->n / 2u; i > 0; i--) {
        groups_sift(a, i - 1u, list->n);
    }
    for (i = list->n; i > 1; i--) {
        t = a[0];
        a[0] = a[i - 1u];
        a[i - 1u] = t;
        groups_sift(a, 0, i - 1u);
    }
}

void proc_groups_put(struct group_list *list)
{
    if (list && ref_put(&list->refs)) {
        kfree(list);
    }
}

void cred_groups_set(struct cred *c, struct group_list *list)
{
    proc_groups_put(c->group_list);
    c->group_list = list;
    c->ngroups = list ? list->n : 0;
    c->groups = list && list->n ? list->gid : NULL;
}

/** The count of `c`, which its holders change though none may change the
 * rest of a record. */
static volatile unsigned int *cred_refs(const struct cred *c)
{
    return (volatile unsigned int *)((uintptr_t)c + offsetof(struct cred, refs));
}

const struct cred *cred_get(const struct cred *c)
{
    ref_get(cred_refs(c));
    return c;
}

const struct cred *proc_cred_get(const process_t *p)
{
    const struct cred *c;

    rcu_read_lock();
    do {
        c = proc_cred(p);
    } while (!ref_get_live(cred_refs(c))); /* replaced meanwhile */
    rcu_read_unlock();
    return c;
}

/** Free the record `head` is in, with its holds on its groups and its user
 * namespace, which a reader may have reached through it until now. */
static void cred_free(struct rcu_head *head)
{
    struct cred *c = (struct cred *)(void *)((char *)head - offsetof(struct cred, rcu));

    proc_groups_put(c->group_list);
    if (c->userns) {
        ns_put(&c->userns->c);
    }
    kfree(c);
}

void cred_put(const struct cred *c)
{
    if (c && ref_put(cred_refs(c))) {
        call_rcu((struct rcu_head *)((uintptr_t)c + offsetof(struct cred, rcu)), cred_free);
    }
}

struct cred *cred_copy(const struct cred *from)
{
    struct cred *c = kmalloc(sizeof(*c));
    uint32_t flags;

    if (!c) {
        return NULL;
    }
    k_memcpy(c, from, sizeof(*c));
    c->refs = 1;
    if (c->group_list) {
        ref_get(&c->group_list->refs);
    }
    if (c->userns) {
        ns_get(&c->userns->c);
    }
    flags = spin_lock_irqsave(&id_lock);
    c->id = ++last_id;
    spin_unlock_irqrestore(&id_lock, flags);
    return c;
}

struct cred *cred_prepare(void)
{
    return cred_copy(current_proc->cred);
}

void cred_set(process_t *p, const struct cred *c)
{
    const struct cred *old = p->cred;

    k_barrier(); /* a reader under RCU finds the record whole */
    p->cred = c;
    cred_put(old);
}

void cred_commit(struct cred *c)
{
    const struct cred *old = current_proc->cred;

    if (old->euid != c->euid || old->egid != c->egid || cred_fsuid(old) != cred_fsuid(c) ||
        cred_fsgid(old) != cred_fsgid(c)) {
        if (current_proc->mm) {
            current_proc->mm->dumpable = 0;
        }
        current_proc->pdeath_signal = 0;
    }
    cred_set(current_proc, c);
}
