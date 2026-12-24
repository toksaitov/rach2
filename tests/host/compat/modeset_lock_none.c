/* The device's commit lock (drm/drm.h) for a host test of one thread that
 * links the i915 files that take it without drm_atomic.c: nothing to keep
 * out. */
#include "../../../rach2/sys/drm/drm.h"

/** Take `dev`'s commit lock: nothing to wait for. */
void drm_modeset_lock_nointr(struct drm_device *dev)
{
    (void)dev;
}

/** Give `dev`'s commit lock back. */
void drm_modeset_unlock(struct drm_device *dev)
{
    (void)dev;
}
