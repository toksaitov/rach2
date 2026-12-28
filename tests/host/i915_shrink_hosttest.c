/*
 * i915_shrink_hosttest.c: the Intel driver's shrinker as kswapd calls it,
 * on the chip of i915_gem_model.c, over 40 objects of a page each, every
 * one DONTNEED. A scan that purges them all gives way between two objects
 * after each batch of I915_SHRINK_BATCH purges, with the GEM lock let go
 * and `gem.no_yield` as it was, and revokes each object's maps in one walk
 * of its list of address spaces; a scan that has held the GEM lock
 * I915_SHRINK_SLICE_US gives way after its first object. A give-way that
 * finds the GEM lock taken by another thread ends the scan without it,
 * parked at the object it would have looked at next, and the next scan goes
 * on from there. A give-way parked at the last object, which goes
 * meanwhile, ends the scan at the list's end without starting again from
 * the first. The objects marked last, up to a part of memory, are left for
 * I915_MARKED_TICKS, after which `changes` has moved, and to the last pass,
 * which on a sleeping device takes those without a binding.
 * host-deps: rach2/sys/lib/rbtree.c
 * host-deps: rach2/sys/tick.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/mmap_lock_host.c tests/host/compat/fd_flat.c
 * host-deps: tests/host/compat/mutex_none.c
 * host-deps: tests/host/compat/i915_rpm_host.c
 * host-deps: tests/host/compat/relax_none.c tests/host/compat/kirq_on.c
 * host-deps: tests/host/compat/mm_hold_none.c
 * host-deps: rach2/sys/mm/kmap.c tests/host/compat/kmap_host.c
 */

#define MODEL_TEST "i915-shrink-test"
#include "i915_gem_model.c"

/** No interrupts on the host: the fences' masking is a no-op. */
uint32_t kirq_save(void)
{
    return 0;
}

/** The pair of kirq_save. */
void kirq_restore(uint32_t flags)
{
    (void)flags;
}

#define SET 40u

static uint32_t handles[SET];

/** MADVISE's answer for `handle` and `madv`. */
static int32_t madvise(uint32_t handle, uint32_t madv)
{
    struct drm_i915_gem_madvise m = {0};

    m.handle = handle;
    m.madv = madv;
    return i915_gem_madvise_ioctl(&dev_a->drm, &m, &file_a);
}

/** Make `n` objects of a page, each with its page and DONTNEED, and start
 * the shrinker's walk at the device's first object, the last made. */
static void make_set(uint32_t n)
{
    uint32_t i;
    int ok = 1;

    for (i = 0; i < n; i++) {
        handles[i] = create(&file_a, 4096);
        ok = ok && domain(&file_a, handles[i], I915_GEM_DOMAIN_CPU, 0) == 0 &&
             madvise(handles[i], I915_MADV_DONTNEED) == 0;
    }
    CHECK(ok, "set: objects with their pages, DONTNEED");
    drm_gem_object_park(&dev_a->drm, 0);
}

/** Close the handles of the last set. */
static void close_set(uint32_t n)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        close_handle(&file_a, handles[i]);
    }
}

/** How many of the set's `n` objects are purged. */
static uint32_t purged(uint32_t n)
{
    uint32_t i, got = 0;

    for (i = 0; i < n; i++) {
        got += object(&file_a, handles[i])->madv == __I915_MADV_PURGED;
    }
    return got;
}

/* The scan's give-ways, and what each found: the device's purges so far,
 * and whether the GEM lock was free and `gem.no_yield` clear in every one.
 * At the give-way `take_at` another thread takes the GEM lock; at the
 * give-way `close_at` the handle `close_handle_at` closes. */
#define BREAKS 16
static int breaks;
static uint32_t break_purges[BREAKS];
static int lock_free, yield_clear, take_at, close_at;
static uint32_t close_handle_at;

/** The other thread, while the shrinker gives way; its own give-ways do not
 * count. */
static void on_break(void)
{
    give_way_hook = 0;
    breaks++;
    if (breaks <= BREAKS) {
        break_purges[breaks - 1] = dev_a->gem.purged;
    }
    lock_free = lock_free && !mutex_held(&dev_a->gem.lock);
    yield_clear = yield_clear && dev_a->gem.no_yield == 0;
    if (breaks == take_at) {
        CHECK(mutex_trylock(&dev_a->gem.lock), "lost: another thread takes the GEM lock");
    }
    if (breaks == close_at) {
        close_handle(&file_a, close_handle_at);
    }
    give_way_hook = on_break;
}

/** Ask the shrinker for `want` frames as kswapd does: the frames it gave,
 * and the objects it looked at in `*scanned`. */
static uint32_t scan(uint32_t want, uint32_t *scanned)
{
    struct mem_shrink_control sc;
    uint32_t got;

    k_memset(&sc, 0, sizeof(sc));
    sc.want = want;
    sc.scan = ~0u;
    sc.may_sleep = 1;
    breaks = 0;
    lock_free = yield_clear = 1;
    got = dev_a->gem.shrinker.base.scan(&dev_a->gem.shrinker.base, &sc);
    *scanned = sc.scanned;
    return got;
}

/** A scan of the whole set gives way after each batch of purges, with the
 * GEM lock free and `no_yield` clear, and revokes each object's maps in
 * one walk; then one that takes a slice for each reading of the clock gives
 * way after its first object. */
static void batch_rows(void)
{
    uint32_t before, seen, i;
    int spaced = 1;

    make_set(SET);
    before = dev_a->gem.purged;
    zaps = 0;
    CHECK(scan(SET, &seen) == SET && purged(SET) == SET && seen == SET,
          "batch: a scan purges every object, each looked at once");
    CHECK(breaks == (int)(SET / I915_SHRINK_BATCH) - 1,
          "batch: it gives way between each batch of purges and the next");
    for (i = 0; i < (uint32_t)breaks && i < BREAKS; i++) {
        spaced = spaced && break_purges[i] - before == (i + 1u) * I915_SHRINK_BATCH;
    }
    CHECK(spaced, "batch: each give-way comes after a batch of purges");
    CHECK(lock_free && yield_clear, "batch: each lets the GEM lock go, no_yield as it was");
    CHECK(!mutex_held(&dev_a->gem.lock) && dev_a->gem.no_yield == 0,
          "batch: the scan ends with the lock free and no_yield clear");
    CHECK(zaps == (int)SET && zapped == 0 && zap_list == &object(&file_a, handles[0])->spaces,
          "batch: each object's maps of every kind revoked in one walk of its list");
    close_set(SET);

    make_set(SET);
    before = dev_a->gem.purged;
    clock_step = (int64_t)I915_SHRINK_SLICE_US * 1000;
    CHECK(scan(SET, &seen) == SET && purged(SET) == SET, "slice: a scan purges every object");
    clock_step = 0;
    CHECK(breaks >= 1 && break_purges[0] - before == 1u,
          "slice: a hold of the GEM lock a slice long gives way after the first object");
    close_set(SET);
}

/** A give-way that finds the GEM lock taken ends the scan, parked at the
 * next object, and the next scan goes on from there; a give-way parked at
 * the last object, which goes meanwhile, ends the scan at the list's end. */
static void lost_rows(void)
{
    struct drm_gem_object *next;
    uint32_t seen;

    make_set(SET);
    take_at = 1;
    next = &object(&file_a, handles[SET - 1u - I915_SHRINK_BATCH])->base;
    CHECK(scan(SET, &seen) == I915_SHRINK_BATCH && seen == I915_SHRINK_BATCH &&
              purged(SET) == I915_SHRINK_BATCH,
          "lost: the scan ends at the give-way that finds the lock taken, after one batch");
    CHECK(mutex_held(&dev_a->gem.lock) && dev_a->gem.no_yield == 0 &&
              dev_a->drm.shrink_cursor == next,
          "lost: the other thread keeps the lock, no_yield clear, the walk parked at the next");
    take_at = 0;
    mutex_unlock(&dev_a->gem.lock);
    CHECK(scan(SET, &seen) == SET - I915_SHRINK_BATCH && seen == SET - I915_SHRINK_BATCH &&
              purged(SET) == SET,
          "lost: the next scan goes on there and purges the rest");
    close_set(SET);

    make_set(I915_SHRINK_BATCH + 1u);
    close_at = 1;
    close_handle_at = handles[0];
    CHECK(scan(SET, &seen) == I915_SHRINK_BATCH && seen == I915_SHRINK_BATCH && breaks == 1,
          "gone: the object parked at, the last, goes during the give-way; the scan ends");
    CHECK(dev_a->drm.shrink_cursor == 0 && !mutex_held(&dev_a->gem.lock),
          "gone: the walk is at the list's end, the lock free");
    close_at = 0;
    for (seen = 1; seen <= I915_SHRINK_BATCH; seen++) {
        close_handle(&file_a, handles[seen]);
    }
}

/** With room for 4 pages, a scan leaves the 4 objects marked last and purges
 * the others; time alone then moves `changes` and has the rest purged. The
 * last pass takes them at once: on a sleeping device all but one with a
 * binding, whose unbind would wake it. */
static void marked_rows(void)
{
    struct mem_shrinker *s = &dev_a->gem.shrinker.base;
    struct i915_vma *v = 0;
    uint64_t changes;
    uint32_t seen;

    model_total = 4u * I915_MARKED_PART;
    make_set(6);
    CHECK(scan(SET, &seen) == 2 && object(&file_a, handles[0])->madv == __I915_MADV_PURGED &&
              object(&file_a, handles[1])->madv == __I915_MADV_PURGED && purged(6) == 2,
          "marked: a scan leaves the objects marked last, up to their part of memory");
    CHECK(scan(SET, &seen) == 0 && madvise(handles[5], I915_MADV_WILLNEED) == 0 &&
              object(&file_a, handles[5])->madv == I915_MADV_WILLNEED &&
              object(&file_a, handles[5])->frames,
          "marked: one of them is taken again with its pages");
    changes = s->changes(s);
    model_ticks += I915_MARKED_TICKS;
    CHECK(s->changes(s) != changes, "marked: with their time over the shrinker is asked again");
    CHECK(scan(SET, &seen) == 3 && purged(6) == 5, "marked: and purges them");
    close_set(6);

    make_set(4);
    CHECK(scan(SET, &seen) == 0 && s->last(s) == 4 && purged(4) == 4,
          "marked: the last pass takes them before their time");
    close_set(4);

    make_set(3);
    CHECK(madvise(handles[1], I915_MADV_WILLNEED) == 0 &&
              i915_vma_pin(object(&file_a, handles[1]), 0, 0, 0, 0, &v) == 0,
          "marked: one of three bound");
    i915_vma_unpin(v);
    CHECK(madvise(handles[1], I915_MADV_DONTNEED) == 0, "marked: and marked again");
    dev_a->hw.asleep = 1;
    CHECK(s->last(s) == 2 && dev_a->hw.asleep && object(&file_a, handles[1])->vmas &&
              object(&file_a, handles[1])->madv == I915_MADV_DONTNEED,
          "marked: on a sleeping device the last pass takes those without a binding");
    dev_a->hw.asleep = 0;
    CHECK(s->last(s) == 1 && purged(3) == 3, "marked: and the bound one once it is awake");
    close_set(3);
    model_total = 0;
}

/* ---- the calls of requests and RPS, which no row makes ---- */

/** Whether the chip has begun `rq`: only once it has signalled. */
int i915_request_started(const struct i915_request *rq)
{
    return rq->fence.base.signaled;
}

/** The waitboost, which no row measures. */
void i915_rps_boost(struct i915_request *rq)
{
    (void)rq;
}

/** A wait for a request, its fence's default wait. */
int32_t i915_request_wait(struct i915_request *rq, uint32_t flags, int64_t timeout_ns)
{
    return dma_fence_default_wait(&rq->fence.base, (flags & I915_WAIT_INTERRUPTIBLE) != 0,
                                  timeout_ns < 0 ? -1 : dma_fence_now() + timeout_ns);
}

/* The driver's fences; none here is a request's. */
const struct dma_fence_ops i915_fence_ops = {0, 0, 0, 0, 0, 0, 0};

int main(void)
{
    int before;

    model_start();
    dev_a = bind(&chip_a, 1);
    file_a.dev = &dev_a->drm;
    i915_gem_shrinker_register(dev_a);
    before = allocations;
    give_way_hook = on_break;
    batch_rows();
    lost_rows();
    give_way_hook = 0;
    marked_rows();
    i915_gem_shrinker_unregister(dev_a);
    CHECK(!dev_a->drm.objects && !frames_live && !pins_live, "the end: no object or page left");
    drm_gem_release(&file_a);
    CHECK(allocations == before, "the end: every record freed");
    free(chip_a.regs);
    free(chip_a.ap);
    free(dev_a);
    printf("%s: %s\n", MODEL_TEST, failures ? "failed" : "ok");
    return failures != 0;
}
