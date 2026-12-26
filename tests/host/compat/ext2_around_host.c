/* What the ext2 driver and the buffer cache call of the rest of the kernel, for
 * a host test of one thread whose rows look at none of it. */
#include "fs/ext2_internal.h"
#include "proc/wait_queue.h"

extern void *memset(void *p, int c, unsigned long n);

/** Nobody waits in a new queue. */
void wait_queue_init(wait_queue_t *wq)
{
    memset(wq, 0, sizeof(*wq));
}

/** Nobody is there to wake. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}

/** Nobody waits: 0. */
int wq_active(const wait_queue_t *wq)
{
    (void)wq;
    return 0;
}

/** Nobody is there to wake. */
void wq_wake_all_deferred(wait_queue_t *wq, uint64_t *cpus)
{
    (void)wq;
    (void)cpus;
}

/** No other processor. */
void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}

/** Wait for `cond(arg)`, which must hold already, since nobody else runs. */
int wq_wait_event(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    if (!cond(arg)) {
        k_panic("a wait that nothing ends");
    }
    return 0;
}

/** `wq_wait_event`. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    return wq_wait_event(wq, cond, arg);
}

/** `wq_wait_event`. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event(wq, cond, arg);
}

/** No change of names is under way: 0. */
int vfs_ns_held_by_caller(void)
{
    return 0;
}

/** Nothing: the one thread changes names. */
void vfs_ns_lock(struct vfs_mount *m)
{
    (void)m;
}

/** Nothing, as `vfs_ns_lock`. */
void vfs_ns_unlock(struct vfs_mount *m)
{
    (void)m;
}

/** Nothing: a row reads the error where it arises. */
void vfs_device_failed(block_device_t *d, uint64_t lba, int rc)
{
    (void)d;
    (void)lba;
    (void)rc;
}

/** Change the flags `mask` of the mount to those of `flags`. */
void vfs_mount_flags_set(struct vfs_mount *m, uint32_t mask, uint32_t flags)
{
    m->flags = (m->flags & ~mask) | (flags & mask);
}

/** Make the mount read-only for a fault and keep its first error. Whether it
 * was writable. */
int vfs_mount_stop(struct vfs_mount *m, int error)
{
    int wrote = !(m->flags & VFS_MS_RDONLY);

    m->flags |= VFS_MS_RDONLY;
    m->write_error = m->write_error ? m->write_error : error;
    return wrote;
}

/** Nothing: no row syncs through the VFS. */
void vfs_wb_err_set(struct vfs_mount *m, int rc)
{
    (void)m;
    (void)rc;
}

/* The last failure that a file's own error sequence took, and the file. */
int around_ino_err;
uint64_t around_ino_err_of;

/** Keep the failure for the row to read. */
void vfs_ino_err_set(struct vfs_mount *m, uint64_t ino, int rc)
{
    (void)m;
    around_ino_err = rc;
    around_ino_err_of = ino;
}

/** Nothing: a test has one volume. */
void vfs_given(struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    (void)ino;
}

/** The device stays: 0. */
int vfs_mount_gone(const struct vfs_mount *m)
{
    (void)m;
    return 0;
}

/** Nothing: no file has an error of its own kept. */
void vfs_ino_forget(struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    (void)ino;
}

/** Nothing: no file is watched. */
void inotify_gone(struct vfs_mount *m, uint64_t ino)
{
    (void)m;
    (void)ino;
}

/** Nothing: no mapping holds a file without a name. */
void filemap_evict_unlinked(struct vfs_mount *m, uint64_t ino, void *node)
{
    (void)m;
    (void)ino;
    (void)node;
}

/* Called by the next `rtc_realtime`: the driver asks for the time of a change
 * in the middle of its handle, with no buffer held. */
void (*rtc_hook)(void);

/** A clock that stands still. */
void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    void (*hook)(void) = rtc_hook;

    rtc_hook = 0;
    if (hook) {
        hook();
    }
    *seconds = 1000000000;
    *nanoseconds = 0;
}

/** Ticks that count the calls. */
uint64_t tick_count(void)
{
    static uint64_t ticks = 0;

    return ++ticks;
}

/** No hold of a lock is timed: 0. */
uint32_t timer_now_us(void)
{
    return 0;
}

/** The cycle counter does not run: 0. */
uint64_t arch_cycles(void)
{
    return 0;
}

/** A cycle is a microsecond. */
uint64_t timer_cycles_us(uint64_t cycles)
{
    return cycles;
}

/** One processor, whose cycles agree with themselves: 1. */
int timer_cycles_agree(void)
{
    return 1;
}

/** Nothing else runs. */
void sched_service_point(void)
{}

/** Nothing else runs. */
void sched_give_way(void)
{}

/** Memory never runs short. */
void mem_balance(void)
{}

/** Nothing to give back: 0. */
uint32_t mem_reclaim_room(size_t frames)
{
    (void)frames;
    return 0;
}

/** Nothing is drawn. */
void klog_boot_progress_tick(void)
{}
