/**
 * drm_vblank64_hosttest.c: the rows of drm_vblank_hosttest.c with x86-64's
 * `cpu.h`, whose structures are 64 bits wide.
 *
 * host-deps: rach2/sys/tick.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/fd_flat.c
 * host-deps: tests/host/compat/spinlock_host.c
 * host-deps: tests/host/compat/atomic_host.c tests/host/compat/resv_host.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/walkseq_host.c
 * host-deps: tests/host/compat/hrtimer_host.c
 * host-deps: tests/host/compat/work_host.c
 * host-deps: tests/host/compat/tick_none.c
 * host-cflags: -DRACH2_HOST_X86_64
 *
 * Returns 0 when every row passes, 1 otherwise.
 */

#include "drm_vblank_hosttest.c"
