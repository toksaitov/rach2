/*
 * idset.c: a set of small numbers that grows, a bit for each (idset.h).
 */

#include "idset.h"
#include "kerrno.h"
#include "kstring.h"
#include "../mm/kheap.h"

/** The word of `s` with the numbers from 32 * `w`, 0 past its last. */
static uint32_t word_at(const struct idset *s, uint32_t w)
{
    const struct idset_more *m;

    if (w == 0) {
        return *(volatile const uint32_t *)&s->low;
    }
    m = rcu_dereference(struct idset_more, s->more);
    return m && w <= m->words ? *(volatile const uint32_t *)&m->bits[w - 1u] : 0;
}

int idset_has(const struct idset *s, uint32_t id)
{
    return (int)((word_at(s, id / 32u) >> (id % 32u)) & 1u);
}

/** The words of `s`, with the one in the set itself. */
static uint32_t words_of(const struct idset *s)
{
    const struct idset_more *m = rcu_dereference(struct idset_more, s->more);

    return m ? m->words + 1u : 1u;
}

int idset_same(const struct idset *a, const struct idset *b)
{
    uint32_t an = words_of(a), bn = words_of(b), w;

    for (w = 0; w < an || w < bn; w++) {
        if (word_at(a, w) != word_at(b, w)) {
            return 0;
        }
    }
    return 1;
}

/** Free a block a grace period after no set has it. */
static void more_free(struct rcu_head *head)
{
    kfree(head);
}

/** Give `s` a block of at least `need` words with what its old one has: 0, or
 * -ENOMEM with `s` as it was. */
static int grow(struct idset *s, uint32_t need)
{
    struct idset_more *was = s->more, *m;
    uint32_t words = was ? was->words : 1u;

    while (words < need) {
        words *= 2u;
    }
    m = kzalloc(sizeof(*m) + (words - 1u) * sizeof(m->bits[0]));
    if (!m) {
        return -ENOMEM;
    }
    m->words = words;
    if (was) {
        k_memcpy(m->bits, was->bits, was->words * sizeof(m->bits[0]));
    }
    rcu_assign_pointer(s->more, m);
    if (was) {
        call_rcu(&was->rcu, more_free);
    }
    return 0;
}

int idset_add(struct idset *s, uint32_t id)
{
    uint32_t w = id / 32u;

    if (idset_has(s, id)) {
        return 0;
    }
    if (w == 0) {
        s->low |= 1u << id;
    } else {
        if (w >= words_of(s) && grow(s, w) != 0) {
            return -ENOMEM;
        }
        s->more->bits[w - 1u] |= 1u << (id % 32u);
    }
    s->count++;
    return 0;
}

void idset_del(struct idset *s, uint32_t id)
{
    if (!idset_has(s, id)) {
        return;
    }
    if (id < 32u) {
        s->low &= ~(1u << id);
    } else {
        s->more->bits[id / 32u - 1u] &= ~(1u << (id % 32u));
    }
    s->count--;
}

uint32_t idset_first_free(const struct idset *s)
{
    uint32_t w = 0, bit = 0, word;

    while ((word = word_at(s, w)) == 0xFFFFFFFFu) {
        w++;
    }
    while ((word >> bit) & 1u) {
        bit++;
    }
    return w * 32u + bit;
}

void idset_free(struct idset *s)
{
    struct idset_more *was = s->more;

    s->low = 0;
    s->count = 0;
    rcu_assign_pointer(s->more, NULL);
    if (was) {
        call_rcu(&was->rcu, more_free);
    }
}
