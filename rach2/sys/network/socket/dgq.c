/*
 * dgq.c: the queue of received datagrams a UDP, raw or packet socket keeps,
 * as socket.h describes it (`struct sock_dgq`), and which of the ICMP errors
 * it may queue are fatal.
 */

#include "socket.h"
#include "../../lib/kstring.h"
#include "../../mm/kheap.h"
#include "../../rtc.h"
#include "../core/rxblock.h"
#include "../ip/icmp.h"
#include "../ip6/icmp6.h"

/** The codes are Linux's icmp_err_convert and its tab_unreach of ICMPv6: of
 * IPv4's unreachables, the net and the host, with and without a type of
 * service, and a failed source route are not fatal, nor is a code past the
 * last, 15; of IPv6's, no route, beyond scope and address unreachable. */
int net_rxerror_fatal(const struct net_rxerror *e)
{
    if (e->origin == NET_ERR_ICMP6) {
        return e->type == ICMP6_PARAM_PROB || e->type == ICMP6_PACKET_TOO_BIG ||
               (e->type == ICMP6_DST_UNREACH && e->code != ICMP6_DST_NOROUTE &&
                e->code != ICMP6_DST_SCOPE && e->code != ICMP6_DST_ADDR);
    }
    return e->type == ICMP_PARAM_PROBLEM ||
           (e->type == ICMP_UNREACHABLE && e->code <= 15 && e->code != ICMP_NET_UNREACH &&
            e->code != ICMP_HOST_UNREACH && e->code != 5 && e->code != 11 && e->code != 12);
}

/**
 * Append `d`, a block of `held` bytes with the datagram's `len` bytes `at`
 * bytes into it, to `q`, with `meta`'s fields. The record is charged with its
 * datagram, so that many small datagrams spend the budget by the heap they hold
 * and not by their bytes alone, as Linux charges a buffer's true size. It is
 * stamped with the time it was queued, which SO_TIMESTAMP reports. Returns `d`.
 */
static struct sock_dgram *dgq_add(struct sock_dgq *q, struct sock_dgram *d,
                                  const struct sock_dgram *meta, uint32_t at, uint32_t len,
                                  uint32_t held)
{
    *d = *meta;
    d->next = NULL;
    d->len = len;
    d->at = at;
    d->held = held;
    {
        int64_t sec, nsec;

        rtc_realtime(&sec, &nsec);
        d->info.tsec = sec;
        d->info.tnsec = (int32_t)nsec;
    }
    if (q->tail) {
        q->tail->next = d;
    } else {
        q->head = d;
    }
    q->tail = d;
    q->count++;
    q->bytes += len;
    q->held += held;
    return d;
}

/** Append a copy of the datagram in the block `d` of its size, unless `d` is
 * NULL, which is returned. */
static struct sock_dgram *dgq_copy(struct sock_dgq *q, struct sock_dgram *d,
                                   const struct sock_dgram *meta, const uint8_t *data, uint32_t len)
{
    if (!d) {
        return NULL;
    }
    k_memcpy(d + 1, data, len);
    return dgq_add(q, d, meta, (uint32_t)sizeof(*d), len, (uint32_t)sizeof(*d) + len);
}

struct sock_dgram *sock_dgq_put(struct sock_dgq *q, int rcvbuf, const struct sock_dgram *meta,
                                const uint8_t *data, uint32_t len)
{
    if (q->held > (uint32_t)rcvbuf) {
        return NULL;
    }
    return dgq_copy(q, kmalloc(sizeof(struct sock_dgram) + len), meta, data, len);
}

struct sock_dgram *sock_dgq_keep(struct sock_dgq *q, int rcvbuf, const struct sock_dgram *meta,
                                 const uint8_t *data, uint32_t len)
{
    uint32_t need = (uint32_t)sizeof(struct sock_dgram) + len, size = rx_block_size(data);
    struct sock_dgram *d = NULL;

    if (q->held > (uint32_t)rcvbuf) {
        return NULL;
    }
    if (size == 0 || size / 2 > need) {
        d = size ? kmalloc(need) : rx_block_alloc(need);
    }
    if (d || size == 0) {
        return dgq_copy(q, d, meta, data, len);
    }
    d = rx_block_take();
    return dgq_add(q, d, meta, (uint32_t)(data - (const uint8_t *)d), len, size);
}

struct sock_dgram *sock_dgq_pop(struct sock_dgq *q)
{
    struct sock_dgram *d = q->head;

    if (!d) {
        return NULL;
    }
    q->head = d->next;
    if (!q->head) {
        q->tail = NULL;
    }
    q->count--;
    q->bytes -= d->len;
    q->held -= d->held;
    return d;
}

void sock_dgq_flush(struct sock_dgq *q)
{
    struct sock_dgram *d;

    while ((d = sock_dgq_pop(q)) != NULL) {
        kfree(d);
    }
}

int sock_dgq_peek(const struct sock_dgq *q, uint32_t offset, uint8_t *buf, int len)
{
    const struct sock_dgram *d = q->head;
    uint32_t n;

    if (!d) {
        return -1;
    }
    if (len <= 0 || offset >= d->len) {
        return 0;
    }
    n = d->len - offset;
    if (n > (uint32_t)len) {
        n = (uint32_t)len;
    }
    k_memcpy(buf, (const uint8_t *)d + d->at + offset, n);
    return (int)n;
}
