/**
 * jbd2_revoke.c: the revokes of a journal: the blocks that no older
 * transaction may write again at a replay, since they were freed.
 */
#include "jbd2.h"
#include "../lib/kdef.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"

#define TABLE_PAGE 4096u

/* The number no block has: a record whose revoke was taken back. */
#define NO_BLOCK (~(uint64_t)0)

/* One revoked block. */
struct revoke {
    uint64_t blk;
    struct revoke *next; /* in its list of `heads`, or among the dead ones */
};

/* The records of a page, in the order they were made. */
#define PAGE_REVOKES ((TABLE_PAGE - sizeof(void *)) / sizeof(struct revoke))

struct revoke_page {
    struct revoke_page *next;
    struct revoke r[PAGE_REVOKES];
};

/* The revokes of a transaction, in pages, since a heap that has run for long
 * has free pages and no long run of them. The order of the pages is the order
 * of `jbd2_revoke_list`; the lists of `heads`, a page of them, find a block. */
struct revoke_table {
    struct revoke **heads;
    struct revoke_page *first, *last;
    uint32_t used;       /* the records of `last` in use, the dead ones too */
    struct revoke *dead; /* taken back, to be used again */
};

#define HEADS (TABLE_PAGE / sizeof(struct revoke *))

/** The list of `t` for `blk`. The low bits of the number are mixed with higher
 * ones, since the blocks a removal frees lie at even distances. */
static struct revoke **head_of(const struct revoke_table *t, uint64_t blk)
{
    uint32_t mixed = ((uint32_t)blk ^ (uint32_t)(blk >> 32)) * 0x9e3779b1u;

    return &t->heads[(mixed >> 16) & (HEADS - 1u)];
}

/** The table of `tx`, made at its first revoke, or NULL without memory. */
static struct revoke_table *table_of(struct jbd2_tx *tx)
{
    struct revoke_table *t = tx->revokes;

    if (t) {
        return t;
    }
    t = kzalloc(sizeof(*t));
    if (!t) {
        return 0;
    }
    t->heads = kalloc_pages(1, 0);
    if (!t->heads) {
        kfree(t);
        return 0;
    }
    k_memset(t->heads, 0, TABLE_PAGE);
    tx->revokes = t;
    return t;
}

/** A record of `t` for a new revoke, or NULL without memory. */
static struct revoke *record_new(struct revoke_table *t)
{
    struct revoke *r = t->dead;
    struct revoke_page *page;

    if (r) {
        t->dead = r->next;
        return r;
    }
    if (!t->last || t->used == PAGE_REVOKES) {
        page = kalloc_pages(1, 0);
        if (!page) {
            return 0;
        }
        page->next = 0;
        if (t->last) {
            t->last->next = page;
        } else {
            t->first = page;
        }
        t->last = page;
        t->used = 0;
    }
    return &t->last->r[t->used++];
}

/* A block revoked already stays so once, for `jbd2_revoke_cancel`. The caller
 * has `j->lock`. */
int jbd2_revoke_add(struct jbd2_tx *tx, uint64_t blk)
{
    struct revoke_table *t = table_of(tx);
    struct revoke **head;
    struct revoke *r;

    if (!t) {
        return -ENOMEM;
    }
    head = head_of(t, blk);
    for (r = *head; r; r = r->next) {
        if (r->blk == blk) {
            return 0;
        }
    }
    r = record_new(t);
    if (!r) {
        return -ENOMEM;
    }
    r->blk = blk;
    r->next = *head;
    *head = r;
    tx->nrevokes++;
    return 0;
}

/* The caller has `j->lock`. */
int jbd2_revoke_cancel(struct jbd2_tx *tx, uint64_t blk)
{
    struct revoke_table *t = tx->revokes;
    struct revoke **link;

    if (!t || tx->nrevokes == 0) {
        return 0;
    }
    for (link = head_of(t, blk); *link; link = &(*link)->next) {
        struct revoke *r = *link;

        if (r->blk == blk) {
            *link = r->next;
            r->blk = NO_BLOCK;
            r->next = t->dead;
            t->dead = r;
            tx->nrevokes--;
            return 1;
        }
    }
    return 0;
}

/* `tx` commits, so nobody changes its table. */
uint32_t jbd2_revoke_list(const struct jbd2_tx *tx, uint32_t *at, uint64_t *out, uint32_t cap)
{
    const struct revoke_table *t = tx->revokes;
    const struct revoke_page *page = t ? t->first : 0;
    uint32_t i = *at, n = 0;

    while (page && i >= PAGE_REVOKES) {
        i -= PAGE_REVOKES;
        page = page->next;
    }
    while (page && n < cap) {
        if (i == (page->next ? PAGE_REVOKES : t->used)) {
            page = page->next;
            i = 0;
            continue;
        }
        if (page->r[i].blk != NO_BLOCK) {
            out[n++] = page->r[i].blk;
        }
        i++;
        (*at)++;
    }
    return n;
}

void jbd2_revoke_free(struct jbd2_tx *tx)
{
    struct revoke_table *t = tx->revokes;

    if (t) {
        while (t->first) {
            struct revoke_page *page = t->first;

            t->first = page->next;
            kfree_pages(page, 1);
        }
        kfree_pages(t->heads, 1);
        kfree(t);
    }
    tx->revokes = 0;
    tx->nrevokes = 0;
}
