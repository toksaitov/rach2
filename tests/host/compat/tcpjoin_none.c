/*
 * tcpjoin_none.c: a pass over a card's ring that joins nothing, for a host test
 * of the link layer with no TCP behind it.
 */
#include "network/tcp/tcpjoin.h"

/** Nothing: the model holds no segment. */
void tcp_join_begin(void)
{}

/** As `tcp_join_begin`. */
void tcp_join_end(void)
{}
