#ifndef _ETHERNET_H_
#define _ETHERNET_H_

#include "../../lib/kint.h"

/*
 * ethernet: the link layer between the drivers and ARP, IPv4 and IPv6. A
 * received frame is offered to the packet sockets and given to ARP, IPv4 or
 * IPv6 by its EtherType; a frame sent gets its 14-byte header, but for one a
 * packet socket made whole, and goes to its interface's driver.
 *
 * Every frame that arrives or leaves passes `ethernet_rx`, `ethernet_tx` or
 * `ethernet_tx_frame`, so this layer keeps each interface's counters (`struct
 * netdev`), which /proc/net/dev reads. They are 32 bits and wrap, as
 * Linux's do on a 32-bit machine. A frame a driver refused to send is
 * counted by `ethernet_tx`, and a driver reports a frame it could not take
 * in, or that the card reports an error on, through `ethernet_note_rx_drop`
 * and `ethernet_note_rx_error`, so that no driver keeps a count of the
 * interface's.
 */

/* Ethernet header: destination MAC, source MAC, EtherType. */
#define ETH_HDR_SIZE 14

/* The largest payload a frame carries, the largest MTU a card may have. */
#define ETH_MTU 1500

/* EtherType values. */
#define ETH_TYPE_IP   0x0800
#define ETH_TYPE_ARP  0x0806
#define ETH_TYPE_PAE  0x888e
#define ETH_TYPE_IPV6 0x86DD

/* The smallest EtherType: a smaller value in the header's field is the length
 * of an IEEE 802.3 frame, whose type is then Linux's ETH_P_802_2. */
#define ETH_TYPE_MIN   0x0600
#define ETH_TYPE_802_2 0x0004

/* The interface a frame arrived on, or whose counters are asked about. */
struct netdev;

/**
 * Take the frame of `len` bytes at `data`, header included, received on
 * `nd`.
 *
 * A frame shorter than the header is dropped, and so is every frame while an
 * administrator has `nd` down; each counts as a receive drop. The rest count as
 * received, and each is offered whole to the packet sockets (`packet_rx`),
 * whatever its EtherType. An ARP, IPv4 or IPv6 frame's payload is then given to
 * `arp_rx`, `ip_rx` or `ip6_rx`; on a bridge's port the whole frame is given to
 * the bridge (`port_rx`, netdev.h) instead. Called with interrupts off,
 * from a driver's interrupt handler or, for a card the tick pumps, from the
 * tick.
 */
void ethernet_rx(struct netdev *nd, const uint8_t *data, uint16_t len);

/**
 * Bracket the frames a driver found on its card together, one pass over its
 * receive ring: of those it gives `ethernet_rx` between the two calls, TCP may
 * take the segments of a stream as one (`tcp_join_rx`), which it has done when
 * `ethernet_rx_end` returns. Every layer below TCP takes each frame as it
 * comes, and a frame's bytes are the driver's again when `ethernet_rx` returns.
 * Both are called inside one `net_lock` bracket, on one processor. A frame
 * given outside a pass is taken at once.
 */
void ethernet_rx_begin(void);
void ethernet_rx_end(void);

/* ethernet_tx's answer for a payload past the 1500 bytes of a frame or
 * past the interface's MTU, kept
 * apart from the driver's two: `ip_tx_from` turns it into EMSGSIZE, which no
 * later attempt passes, where a driver's refusal is ENOBUFS, for which TCP
 * keeps its segment to send again. */
#define ETHERNET_TX_TOOLONG (-2)

/**
 * Build a frame to `dst_mac` from `out`'s station address around the
 * `plen` bytes at `payload` and hand it to `out`'s driver. `ethertype` is
 * in host byte order (e.g. ETH_TYPE_IP) and is written big-endian.
 *
 * Returns `NETDEV_TX_OK` once the driver took the frame, which counts as sent;
 * `ETHERNET_TX_TOOLONG` for a payload past 1500 bytes, or an IPv4, IPv6 or ARP
 * payload past `out->mtu`, which is refused and not cut short; or
 * `NETDEV_TX_DROPPED` when the frame was not sent, which a sender may keep and
 * send again later. That is the answer for an IPv4, IPv6 or ARP frame on an
 * interface an administrator took down, any frame while the card reports its
 * link down (`netdev_running`), and a frame the driver refused. Each refusal
 * counts as a transmit drop on `out`; a NULL `out` is `NETDEV_TX_DROPPED` and
 * counts nowhere.
 *
 * The frame is built in a buffer of this file's, so the caller has
 * interrupts off and what lies behind the cards (`net_link_lock`).
 */
int ethernet_tx(struct netdev *out, const uint8_t *dst_mac, uint16_t ethertype,
                const uint8_t *payload, uint16_t plen);

/**
 * Hand the whole frame of `len` bytes at `frame`, header included, to
 * `out`'s driver as it stands, as a bridge forwards a frame it received or
 * sends its own on a port, and as a packet socket made with SOCK_RAW sends the
 * frame its program built: `ethernet_tx`'s checks and counts on the frame's
 * own EtherType, and its answers, `NETDEV_TX_DROPPED` also for a frame
 * shorter than the header. The frame is not copied, so it may be the
 * buffer `ethernet_tx` builds in. Interrupts off.
 */
int ethernet_tx_frame(struct netdev *out, const uint8_t *frame, uint16_t len);

/** Count a frame on `nd` that reached the card and that the card reports
 * an error on. */
void ethernet_note_rx_error(struct netdev *nd);

/** Count a frame on `nd` that the driver could not take: one it cannot
 * present whole, or one that arrived with nowhere to put it. */
void ethernet_note_rx_drop(struct netdev *nd);

#endif /* _ETHERNET_H_ */
