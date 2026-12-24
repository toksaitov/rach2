/* The NETLINK_NETFILTER message framing and protocol registration. */
#ifndef _NFNETLINK_H_
#define _NFNETLINK_H_

#include "../../lib/kint.h"

#define NFNL_HEADER_SIZE 20u
#define NFNL_F_REQUEST   1u
#define NFNL_F_MULTI     2u
#define NFNL_F_ACK       4u
#define NFNL_F_ECHO      8u
#define NFNL_F_DUMP      0x300u
#define NFNL_F_REPLACE   0x100u
#define NFNL_F_EXCL      0x200u
#define NFNL_F_CREATE    0x400u
#define NFNL_F_APPEND    0x800u

/** Decode an unaligned native-endian word from a netlink header. */
unsigned nfnl_word(const uint8_t *data);

/** Decode an unaligned native-endian dword from a netlink header. */
uint32_t nfnl_dword(const uint8_t *data);

/** Take, and give back, the lock of the requests, Linux's `nfnl_lock` and
 * nftables's `commit_mutex` in one: whoever reads a ruleset across a sleep or
 * replaces one has it. It is a mutex, taken in process context outside every
 * bracket and before `net_lock`. */
void nfnl_lock(void);
void nfnl_unlock(void);

/** Register the transport and its netlink callback at boot. */
void nfnetlink_start(void);

#endif
