/*
 * i915_gem_shrinker.c: the purging of buffer objects whose pages programs
 * said they can lose, when reclaim asks for memory, after Linux 6.12's
 * gem/i915_gem_shrinker.c.
 */

#include "i915.h"
#include "../../dmabuf/dmabuf.h"
#include "../../proc/smp.h"
#include "i915_drm.h"

#include "../../mm/kheap.h"
#include "../../mm/paging.h"
#include "../../mm/pin.h"

uint32_t i915_gem_object_truncate(struct drm_i915_gem_object *obj)
{
    uint32_t freed = obj->pages.held;

    /* As Linux's __i915_gem_object_put_pages: the programs' maps of every
     * kind go first, so that the next touch faults to an object that has
     * no pages, in one walk of the spaces that map the object, as Linux's
     * unmap_mapping_range finds them through the object's address space. */
    paging_zap_spaces(&obj->spaces, 0, 0, 0);
    unpin(obj->pin);
    obj->pin = 0;
    kfree(obj->frames);
    obj->frames = 0;
    obj->pages_pin_count = 0;
    obj->pages_given = 0;
    shmem_free(&obj->pages);
    obj->madv = __I915_MADV_PURGED;
    return freed;
}

/**
 * Whether reclaim may purge `obj` now, as Linux's can_release_pages for a
 * purgeable object: its own pages, DONTNEED, idle, not exported, and no pin
 * of its pages but its bindings', none of which is pinned. An exported
 * object is kept because another device's import maps its frames, which
 * `page` lends without a pin; Linux's attachment pins the pages instead
 * (i915_gem_dmabuf_attach), and `dma_buf` stays set while any import holds
 * the dma-buf.
 */
static int purgeable(const struct drm_i915_gem_object *obj)
{
    const struct i915_vma *v;
    uint32_t bound = 0;

    if (obj->madv != I915_MADV_DONTNEED || obj->base.import || obj->base.dma_buf ||
        i915_gem_object_is_userptr(obj) || !i915_gem_object_has_pages(obj) ||
        i915_gem_object_is_active_locked(obj)) {
        return 0;
    }
    for (v = obj->vmas; v; v = v->obj_next) {
        if (v->pin_count) {
            return 0;
        }
        bound++;
    }
    return obj->pages_pin_count == bound;
}

/* How long the shrinker leaves an object marked DONTNEED, a little longer than
 * the 1 to 2 s for which Mesa keeps a released buffer for its next use, and the
 * part of memory that the pages of all it leaves come to at most. */
#define I915_MARKED_TICKS (3u * TICK_HZ)
#define I915_MARKED_PART  512u

/**
 * Whether a walk with `flags` leaves `obj`, as one of the objects marked
 * DONTNEED last: every walk without I915_SHRINK_LAST does, where Linux's
 * purges all. A program that draws releases a buffer and takes it again for
 * its next picture. With the buffer purged at each shortage every picture
 * waited in reclaim for a new one's pages: the compositor's copy of the
 * whole screen for the remote desktop, 1280 pages, some 40 batches of
 * reclaim. The pages marked since bound what is left, so that no walk has
 * to count them.
 */
static int walk_leaves(const struct drm_i915_private *i915, const struct drm_i915_gem_object *obj,
                       uint32_t flags)
{
    return !(flags & I915_SHRINK_LAST) && tick_count() - obj->marked_at < I915_MARKED_TICKS &&
           i915->gem.shrinker.marked_pages - obj->marked_pages <=
               frame_total_count() / I915_MARKED_PART;
}

/**
 * Give way in the shrinker's walk between two objects, `*at` the next it
 * would look at, held: the walk is parked there and `*at` put, the GEM lock
 * let go, with `gem.no_yield` as it was before the walk, the big lock given
 * to the threads that wait for it (`bkl_mem_break`), and the GEM lock tried
 * again, as Linux's shrinker holds no lock across its batches and calls
 * cond_resched between them (mm/shrinker.c). The put comes under the GEM
 * lock, so that an object whose last reference it was is freed at once,
 * and the walk's cursor moves past it (`drm_gem_object_park`). 1 with the
 * lock back and `*at` the object the walk goes on at, held, or NULL past
 * the last; 0, with `lap->lost` set and the walk parked where it stopped,
 * when another thread took the lock meanwhile.
 */
static int shrink_give_way(struct drm_i915_private *i915, struct i915_shrink_lap *lap,
                           struct drm_gem_object **at)
{
    int first;

    drm_gem_object_park(&i915->drm, *at);
    drm_gem_object_put(*at);
    *at = 0;
    i915->gem.no_yield = lap->no_yield;
    i915_gem_unlock_atomic(i915, 1);
    bkl_mem_break();
    if (!mutex_trylock(&i915->gem.lock)) {
        lap->lost = 1;
        return 0;
    }
    i915->gem.no_yield = 1;
    lap->looked = 0;
    lap->purged = 0;
    *at = drm_gem_object_resume(&i915->drm, &first);
    if (first) {
        /* The object it was parked at went meanwhile, and was the last. */
        drm_gem_object_put(*at);
        *at = 0;
    }
    return 1;
}

/* With the GEM lock held. The walk holds the object it is at, since a
 * last put on another processor takes one off the device's list; a put of
 * the walk's that is an object's last frees it here, under the lock the
 * free takes again, and waits on nothing, since a request that has not
 * retired holds every object it uses. A walk that gives way
 * (`shrink_give_way`) does so before it looks at an object. */
uint32_t i915_gem_shrink_walk(struct drm_i915_private *i915, uint32_t want, uint32_t flags,
                              uint32_t scan, uint32_t *seen, struct i915_shrink_lap *lap)
{
    struct drm_gem_object *base;
    uint32_t got = 0;

    lockdep_assert_held(&i915->gem.lock);
    base =
        lap ? drm_gem_object_resume(&i915->drm, &lap->first) : drm_gem_object_next(&i915->drm, 0);
    while (base) {
        struct drm_i915_gem_object *obj = (struct drm_i915_gem_object *)base;

        if (got >= want || *seen >= scan) {
            if (lap) {
                drm_gem_object_park(&i915->drm, base);
            }
            drm_gem_object_put(base);
            break;
        }
        if (lap && lap->yield && lap->looked &&
            (lap->purged >= I915_SHRINK_BATCH || bkl_hold_us() >= I915_SHRINK_SLICE_US)) {
            if (!shrink_give_way(i915, lap, &base)) {
                break;
            }
            continue;
        }
        ++*seen;
        if (lap) {
            lap->looked++;
        }
        /* The object's lock, which MADVISE takes, only tried, as Linux's
         * shrinker tries it (gem/i915_gem_shrinker.c:216-220). */
        if (base->funcs == &i915_gem_object_funcs && dma_resv_trylock(base->resv)) {
            if (purgeable(obj) && (flags & (obj->vmas ? I915_SHRINK_BOUND : I915_SHRINK_UNBOUND)) &&
                !walk_leaves(i915, obj, flags) && i915_gem_object_unbind_locked(obj, 0) == 0 &&
                !obj->pages_pin_count) {
                got += i915_gem_object_truncate(obj);
                i915->gem.purged++;
                if (lap) {
                    lap->purged++;
                }
            }
            dma_resv_unlock(base->resv);
        }
        base = drm_gem_object_next(&i915->drm, base);
    }
    if (lap && !lap->lost) {
        lap->end = base == 0;
        if (lap->end) {
            drm_gem_object_park(&i915->drm, 0);
        }
    }
    return got;
}

uint32_t i915_gem_shrink_flags(struct drm_i915_private *i915, uint32_t want, uint32_t flags)
{
    uint32_t seen = 0;

    return i915_gem_shrink_walk(i915, want, flags, ~0u, &seen, 0);
}

uint32_t i915_gem_shrink(struct drm_i915_private *i915, uint32_t want)
{
    return i915_gem_shrink_flags(i915, want, I915_SHRINK_BOUND | I915_SHRINK_UNBOUND);
}

/** The shrinker's `scan`, which takes the big kernel lock for the device's
 * records: the objects on `gem.freed` undone first, in place of Linux's free
 * worker, which runs beside the holder (gem/i915_gem_object.c:471-472),
 * since Linux's shrinker skips every object whose last reference has gone
 * (gem/i915_gem_shrinker.c:212-213), then the pool's idle shadows dropped,
 * as Linux's pool_retire makes an idle shadow purgeable for its shrinker
 * (gt/intel_gt_buffer_pool.c:107-112), then the purgeable objects purged.
 * Only background reclaim frees whole objects. Their unbinds give no way
 * (`i915_gem_object_unbind`); the walk gives way between two objects once
 * it has held the big lock a slice or purged a batch, letting the GEM lock
 * go too (`shrink_give_way`), and ends when it cannot take that back.
 * It only tries the GEM lock, as Linux's shrinker only tries each object's
 * lock (gem/i915_gem_shrinker.c:216-220), and frees nothing while another
 * holds it; a caller that holds it already, whose allocation reclaims,
 * frees under it, its own deferred frees among them, which Linux's worker
 * would run beside it, and gives no way. An object whose last put comes
 * here is freed at once, with no give-way (`gem.no_yield`), so that its
 * frames count now, and the lock goes back with the list empty. A device
 * asleep keeps its bound objects and its shadows. The walk looks at no more
 * than `sc->scan` objects and goes on where the last stopped, so that a long
 * list is looked at a part at a time; `sc->same` says a whole walk from the
 * first object freed nothing, which a pass at once would repeat. */
static uint32_t i915_gem_shrinker_scan(struct mem_shrinker *s, struct mem_shrink_control *sc)
{
    struct i915_shrinker *sh = (struct i915_shrinker *)s;
    struct drm_i915_private *i915 = sh->i915;
    uint32_t got, want = sc->want;
    int taken = 0, awake, lost = 0;
    uint8_t no_yield;

    if (!sc->may_sleep) {
        return 0;
    }
    bkl_enter();
    if (!mutex_held(&i915->gem.lock)) {
        if (!mutex_trylock(&i915->gem.lock)) {
            bkl_exit();
            return 0;
        }
        taken = 1;
    }
    no_yield = i915->gem.no_yield;
    i915->gem.no_yield = 1;
    /* Bound objects, the pool's shadows among them, only while the device is
     * awake, as Linux's shrinker unbinds only under
     * intel_runtime_pm_get_if_in_use. */
    awake = i915_rpm_get_if_awake(i915);
    got = i915_gem_free_deferred_atomic(i915);
    if (awake) {
        got += i915_gem_pool_trim(i915, I915_POOL_SHRINK);
    }
    if (got < want) {
        struct i915_shrink_lap lap = {0, 0, 0, 0, 0, 0, 0};
        uint32_t freed;

        lap.yield = taken;
        lap.no_yield = no_yield;
        freed = i915_gem_shrink_walk(
            i915, want - got, awake ? I915_SHRINK_BOUND | I915_SHRINK_UNBOUND : I915_SHRINK_UNBOUND,
            sc->scan, &sc->scanned, &lap);
        if (lap.first) {
            sh->lap_dry = 1;
        }
        if (freed) {
            sh->lap_dry = 0;
        }
        sc->same = lap.end && sh->lap_dry;
        got += freed;
        lost = lap.lost;
    }
    if (awake) {
        i915_rpm_put(i915);
    }
    if (!lost) {
        i915->gem.no_yield = no_yield;
        i915_gem_unlock_atomic(i915, taken);
    }
    bkl_exit();
    return got;
}

/** The shrinker's `changes`: the objects marked DONTNEED and the requests
 * retired, either of which may leave an object purgeable, and the time in
 * spans of I915_MARKED_TICKS, since an object the walk left becomes
 * purgeable with nothing but time (`walk_leaves`): a pass that gave nothing
 * is so made again within two spans of the last mark. */
static uint64_t i915_gem_shrinker_changes(struct mem_shrinker *s)
{
    struct drm_i915_private *i915 = ((struct i915_shrinker *)s)->i915;
    uint64_t n = ((struct i915_shrinker *)s)->madvised;
    int i;

    for (i = 0; i < I915_NUM_ENGINES; i++) {
        n += i915->gt.engine[i].retired;
    }
    return n + (uint32_t)tick_count() / I915_MARKED_TICKS;
}

uint32_t i915_gem_shrink_last(struct drm_i915_private *i915)
{
    uint32_t got = 0, flags = I915_SHRINK_UNBOUND | I915_SHRINK_LAST;
    uint8_t no_yield;
    int taken, awake;

    if (!i915_gem_trylock(i915, &taken)) {
        return 0;
    }
    no_yield = i915->gem.no_yield;
    i915->gem.no_yield = 1; /* freed at once, as in the scan */
    awake = i915_rpm_get_if_awake(i915);
    if (awake) {
        got = i915_gem_pool_trim(i915, I915_POOL_IDLE);
        flags |= I915_SHRINK_BOUND;
    }
    got += i915_gem_shrink_flags(i915, ~0u, flags);
    if (awake) {
        i915_rpm_put(i915);
    }
    i915->gem.no_yield = no_yield;
    i915_gem_unlock_atomic(i915, taken);
    return got;
}

/** The shrinker's `last`, under the big kernel lock as its `scan`. */
static uint32_t i915_gem_shrinker_last(struct mem_shrinker *s)
{
    uint32_t got;

    bkl_enter();
    got = i915_gem_shrink_last(((struct i915_shrinker *)s)->i915);
    bkl_exit();
    return got;
}

void i915_gem_shrinker_register(struct drm_i915_private *i915)
{
    i915->gem.shrinker.base.name = "i915";
    i915->gem.shrinker.base.scan = i915_gem_shrinker_scan;
    i915->gem.shrinker.base.changes = i915_gem_shrinker_changes;
    i915->gem.shrinker.base.last = i915_gem_shrinker_last;
    i915->gem.shrinker.i915 = i915;
    mem_shrinker_register(&i915->gem.shrinker.base);
}

void i915_gem_shrinker_unregister(struct drm_i915_private *i915)
{
    if (i915->gem.shrinker.base.scan) {
        mem_shrinker_unregister(&i915->gem.shrinker.base);
        i915->gem.shrinker.base.scan = 0;
    }
}
