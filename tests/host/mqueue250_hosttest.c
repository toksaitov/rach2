/* Run every row of mqueue_hosttest.c at the production tick of 250 Hz,
 * whose answers are in TICK_HZ and TICK_NS beside its 1000 Hz build.
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: rach2/sys/tick.c tests/host/compat/kheap_host.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/inotify_count.c tests/host/compat/rcu_none.c
 * host-cflags: -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast
 */
#include "mqueue_hosttest.c"

#if TICK_HZ != 250
#error "this test checks the production tick of 250 Hz"
#endif
