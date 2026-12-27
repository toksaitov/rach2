/*
 * rxblock.h: the block of the heap that holds a packet being received, which
 * whoever keeps the packet takes over in place of a copy.
 *
 * What a program sends to its own machine, or by a veth or a TAP, was copied
 * into a block of the heap in the sender's call, which waits for memory. A
 * second copy, made where the packet is delivered, could find none when nobody
 * is left to wait, and the packet would be lost after the send had returned.
 * So the block itself goes on: to the queue of a UDP socket, to the loopback
 * backlog for a bridge's next port, to the fragments of a datagram, or to the
 * packets that wait for a neighbour's address, as Linux queues the sk_buff it
 * was given.
 *
 * The running processor's context (`ip_tx_context`, ip/ip.h) names the block
 * as `rx.in` while the packet in it is read, and as `rx.spare` once the packet
 * has been copied out of it. A datagram that waits for a neighbour's address
 * is sent in the delivery of the answer, where nobody can wait for memory
 * either: its own block, or blocks set aside with it for its fragments, are
 * the spare ones of that send. Every call here is made in the bracket of the
 * delivery, with interrupts off.
 */
#ifndef _RXBLOCK_H_
#define _RXBLOCK_H_

#include "../ethernet/ethernet.h"
#include "../ip/ip.h"
#include "../socket/socket.h"
#include "../../mm/kheap.h"

/* The bytes before a datagram that waits for a neighbour's address, in a block
 * that its frame can then be queued in. */
#define RX_HELD_HEAD (RX_BLOCK_HEAD + ETH_HDR_SIZE)

/* The block after `mem` in a list of spare blocks (`struct rx_blocks`), or NULL
 * at its end. */
#define RX_NEXT(mem) (*(uint8_t **)(void *)(mem))

/** The bytes of the block that holds the packet at `data`, or 0 when the packet
 * lies elsewhere, as in a card's ring or in a hook's copy. */
static __inline__ uint32_t rx_block_size(const uint8_t *data)
{
    const struct rx_block *in = &ip_tx_here()->rx.in;

    return in->mem && data >= in->mem && data < in->mem + in->size ? in->size : 0;
}

/** The packet at `data` as bytes that may be changed, when it lies in the block
 * being received, whose only reader is this delivery; else NULL. */
static __inline__ uint8_t *rx_block_bytes(const uint8_t *data)
{
    struct rx_block *in = &ip_tx_here()->rx.in;

    return rx_block_size(data) ? in->mem + (data - in->mem) : (uint8_t *)0;
}

/** Take the block that holds the packet being received, which `rx_block_size`
 * has found: the caller frees it with `kfree`, may use the bytes before the
 * packet, and once another processor can free it neither the caller nor those
 * that called it read the packet again. */
static __inline__ void *rx_block_take(void)
{
    struct rx_block *in = &ip_tx_here()->rx.in;
    void *mem = in->mem;

    in->mem = 0;
    return mem;
}

/** The packet being received has been copied out of its block and is read no
 * more, so that `rx_block_alloc` may give the block away. */
static __inline__ void rx_block_done(void)
{
    struct rx_blocks *rx = &ip_tx_here()->rx;

    if (rx->in.mem) {
        RX_NEXT(rx->in.mem) = 0;
        rx->spare = rx->in;
        rx->in.mem = 0;
    }
}

/** A block of `size` bytes from the heap, or, when that has none, a spare one
 * of this delivery, if they are large enough; NULL when neither can be had. */
static __inline__ void *rx_block_alloc(uint32_t size)
{
    struct rx_block *spare = &ip_tx_here()->rx.spare;
    void *mem = kmalloc(size);

    if (!mem && spare->mem && spare->size >= size) {
        mem = spare->mem;
        spare->mem = RX_NEXT(mem);
    }
    return mem;
}

/** Free the blocks of the list `list` (`struct rx_blocks`). */
static __inline__ void rx_list_free(uint8_t *list)
{
    while (list) {
        uint8_t *next = RX_NEXT(list);

        kfree(list);
        list = next;
    }
}

/** A list of `n` blocks of `size` bytes, or NULL when the heap has not so
 * many. */
static __inline__ uint8_t *rx_list_alloc(uint32_t size, uint32_t n)
{
    uint8_t *list = 0, *mem;

    while (n-- > 0) {
        mem = (uint8_t *)kmalloc(size);
        if (!mem) {
            rx_list_free(list);
            return 0;
        }
        RX_NEXT(mem) = list;
        list = mem;
    }
    return list;
}

/** Room for a datagram of `len` bytes that is to wait for a neighbour's
 * address, RX_HELD_HEAD bytes into a block of `rx_block_alloc`; NULL when none
 * can be had. */
static __inline__ uint8_t *rx_held_alloc(uint32_t len)
{
    uint8_t *mem = (uint8_t *)rx_block_alloc(RX_HELD_HEAD + len);

    return mem ? mem + RX_HELD_HEAD : 0;
}

/** Free the block of the datagram `held` of `rx_held_alloc`, unless NULL. */
static __inline__ void rx_held_free(uint8_t *held)
{
    if (held) {
        kfree(held - RX_HELD_HEAD);
    }
}

/** Begin to send the datagram `held` of `len` bytes, whose neighbour has
 * answered: in one frame for a NULL `list`, when its own block is the spare
 * one, else in fragments, for which the blocks of `list`, of `size` bytes each,
 * are. The blocks of a delivery under way are kept in `*was`. */
static __inline__ void rx_held_begin(struct rx_blocks *was, uint8_t *held, uint32_t len,
                                     uint8_t *list, uint32_t size)
{
    struct rx_blocks *now = &ip_tx_here()->rx;

    *was = *now;
    now->in.mem = 0;
    if (!list) {
        list = held - RX_HELD_HEAD;
        RX_NEXT(list) = 0;
        size = RX_HELD_HEAD + len;
    }
    now->spare.mem = list;
    now->spare.size = size;
}

/** End the send and free what is left of the spare blocks. */
static __inline__ void rx_held_end(const struct rx_blocks *was)
{
    struct rx_blocks *now = &ip_tx_here()->rx;

    rx_list_free(now->spare.mem);
    *now = *was;
}

/** Hide the block being received from what follows, which is to copy the
 * packet since the caller reads it again, until `rx_block_show`. Returns the
 * block for that call. */
static __inline__ struct rx_block rx_block_hide(void)
{
    struct rx_block was = ip_tx_here()->rx.in;

    ip_tx_here()->rx.in.mem = 0;
    return was;
}

/** Offer the block that `rx_block_hide` returned again. */
static __inline__ void rx_block_show(struct rx_block was)
{
    ip_tx_here()->rx.in = was;
}

/** Begin a delivery of the packet in the block of `size` bytes at `mem`, or in
 * none that can be taken for a NULL `mem`, inside another's, whose blocks are
 * kept in `*was`. */
static __inline__ void rx_block_begin(struct rx_blocks *was, void *mem, uint32_t size)
{
    struct rx_blocks *now = &ip_tx_here()->rx;

    *was = *now;
    now->in.mem = (uint8_t *)mem;
    now->in.size = size;
    now->spare.mem = 0;
}

/** End the delivery and put the blocks in `*was` back: the block that
 * `rx_block_begin` was given, for the caller to free or to use again, or NULL
 * when it was taken. */
static __inline__ void *rx_block_end(const struct rx_blocks *was)
{
    struct rx_blocks *now = &ip_tx_here()->rx;
    void *left = now->in.mem ? now->in.mem : now->spare.mem;

    *now = *was;
    return left;
}

#endif
