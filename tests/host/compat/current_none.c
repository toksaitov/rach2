/*
 * The processors' records on the host, with no thread current on any: a call
 * refused memory is nobody's, so nothing is marked and each error is given as
 * it is (refusal.h).
 */

#include "proc/percpu.h"

struct percpu cpu_table[NR_CPUS];
