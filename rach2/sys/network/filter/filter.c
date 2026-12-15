/*
 * filter.c: packet filtering's start at boot (component.h), where its netlink
 * protocol, its packet hooks and its sysctls, with those of connection
 * tracking and address translation are registered.
 */

#include "../../component.h"

/** Register the part's pieces; it has none yet. */
void filter_start(void)
{}
