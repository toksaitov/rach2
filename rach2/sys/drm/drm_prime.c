/* PRIME exports GEM objects as dma-bufs and imports their shared pages. */
#include "drm.h"
#include "../dmabuf/dmabuf.h"
#include "../lib/kerrno.h"
#include "../proc/smp.h"

#ifndef RACH2_HOSTTEST
/** Whether a mapping or a put of `dev`'s object must take the big lock: the
 * device keeps its objects under it and the caller does not hold it. */
static int prime_big_needed(struct drm_device *dev)
{
    return !drm_core_check_feature(dev, DRIVER_KMS_UNLOCKED) && !bkl_held();
}
#else
/** The host tests have no big lock. */
static int prime_big_needed(struct drm_device *dev)
{
    (void)dev;
    return 0;
}
#endif

/** Map the exporter's pages; its mmap takes the new object reference. Runs
 * without the big lock, but for an exporter whose device needs it
 * (`prime_big_needed`). */
static int32_t prime_mmap(struct dma_buf *buf, vma_t *vma)
{
    struct drm_gem_object *obj = buf->priv;
    int32_t rc;
    int big;

    if (obj->dev->unplugged) {
        return -ENODEV;
    }
    if (!obj->funcs || !obj->funcs->mmap) {
        return -ENODEV;
    }
    big = prime_big_needed(obj->dev);
    if (big) {
        bkl_enter();
    }
    drm_gem_object_get(obj);
    rc = obj->funcs->mmap(obj, vma);
    if (rc) {
        drm_gem_object_put(obj);
    }
    if (big) {
        bkl_exit();
    }
    return rc;
}

/** Clear the weak export pointer, if it still names `buf`, before
 * releasing the exporter's object. The last put of an import may come
 * without the big lock, from an importer's call or retirement that runs
 * without it (i915's), and an exporter whose device lacks
 * DRIVER_KMS_UNLOCKED, virtio-gpu's, keeps its objects' state and its
 * transport under the big lock, so the put takes it for such a device. */
static void prime_release(struct dma_buf *buf)
{
    struct drm_gem_object *obj = buf->priv;
    uint32_t flags = spin_lock_irqsave(&obj->dev->object_lock);
    int big;

    if (obj->dma_buf == buf) {
        obj->dma_buf = NULL;
    }
    spin_unlock_irqrestore(&obj->dev->object_lock, flags);
    big = prime_big_needed(obj->dev);
    if (big) {
        bkl_enter();
    }
    drm_gem_object_put(obj);
    if (big) {
        bkl_exit();
    }
}

/** Give an importer a borrowed frame, or 0 on failure. The exporter's
 * `page` decides whether its frames outlive its device's loss. */
static uintptr_t prime_page(struct dma_buf *buf, uint32_t pgoff)
{
    struct drm_gem_object *obj = buf->priv;

    if ((uint64_t)pgoff >= obj->size >> PAGE_SHIFT || !obj->funcs || !obj->funcs->page) {
        return 0;
    }
    return obj->funcs->page(obj, pgoff);
}

/** The exporter's part of a CPU access sync, where its driver has one. */
static int32_t prime_cpu_access(struct dma_buf *buf, uint64_t flags)
{
    struct drm_gem_object *obj = buf->priv;

    return obj->funcs && obj->funcs->cpu_access ? obj->funcs->cpu_access(obj, flags) : 0;
}

static const struct dma_buf_ops prime_ops = {prime_mmap, prime_release, prime_cpu_access,
                                             prime_page};

/** The handle of `file` whose PRIME cache holds `buf`, or 0 for none. */
static uint32_t prime_cached(struct drm_file *file, const struct dma_buf *buf)
{
    return drm_handle_prime_find(&file->objects, buf);
}

/**
 * The dma-buf of `obj` with a reference for the caller: the one it was
 * imported from, the one exported of it already, or a new export with
 * `flags`' access, once the driver's `export` has let it; or NULL with
 * *err set to that refusal or -ENOMEM. The weak `dma_buf` is read and
 * set under the device's `object_lock`, as Linux's export under
 * `object_name_lock` (drm_prime.c:455-470), so that two exports at once
 * keep one buffer; the loser's put finds the pointer not its own.
 */
static struct dma_buf *prime_export(struct drm_gem_object *obj, uint32_t flags, int32_t *err)
{
    struct drm_device *dev = obj->dev;
    struct dma_buf *buf, *won;
    uint32_t irq = spin_lock_irqsave(&dev->object_lock);

    buf = dma_buf_ref(obj->import ? obj->import : obj->dma_buf);
    spin_unlock_irqrestore(&dev->object_lock, irq);
    if (buf) {
        return buf;
    }
    if (obj->funcs && obj->funcs->export && (*err = obj->funcs->export(obj)) != 0) {
        return NULL;
    }
    buf = dma_buf_export(obj->size, &prime_ops, obj, obj->resv);
    if (!buf) {
        *err = -ENOMEM;
        return NULL;
    }
    drm_gem_object_get(obj);
    buf->read_only = !(flags & DRM_RDWR);
    buf->map_flags = obj->map_wc ? VM_PROT_WC : 0;
    irq = spin_lock_irqsave(&dev->object_lock);
    won = dma_buf_ref(obj->dma_buf);
    if (!won) {
        obj->dma_buf = buf;
    }
    spin_unlock_irqrestore(&dev->object_lock, irq);
    if (won) {
        dma_buf_put(buf);
        return won;
    }
    return buf;
}

/** The dma-buf of the handle `args->handle` of `file`, exported with
 * `args->flags` and cached on the handle until it closes, with a reference
 * for the caller; or NULL with `*err` set. Under the file's `prime_lock`. */
static struct dma_buf *prime_handle_buf(struct drm_file *file, const struct drm_prime_handle *args,
                                        int32_t *err)
{
    struct drm_gem_object *obj = drm_gem_object_lookup(file, args->handle);
    struct dma_buf *buf;

    if (!obj) {
        *err = -ENOENT;
        return NULL;
    }
    /* A second turn takes the cache that another export set meanwhile. */
    while ((buf = drm_handle_prime_get(&file->objects, args->handle)) == NULL) {
        *err = -EINVAL;
        buf = obj->no_export ? NULL : prime_export(obj, args->flags, err);
        if (!buf) {
            break;
        }
        *err = drm_handle_set_prime(&file->objects, args->handle, obj, dma_buf_ref(buf));
        if (*err == 0) {
            break;
        }
        /* The set's reference, then the caller's; for a new export the
         * last, whose put releases it. */
        dma_buf_put(buf);
        dma_buf_put(buf);
        buf = NULL;
        if (*err != -EEXIST) {
            break;
        }
    }
    drm_gem_object_put(obj);
    return buf;
}

/** Export a handle as a dma-buf descriptor, caching its identity until close.
 * Flags accept only DRM_CLOEXEC and DRM_RDWR. Return 0 or -errno: ENOENT
 * also for a handle closed while the export was made. */
int32_t drm_prime_handle_to_fd_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_prime_handle *args = data;
    struct dma_buf *buf;
    int32_t fd, rc = 0;

    if (args->flags & ~(DRM_CLOEXEC | DRM_RDWR)) {
        return -EINVAL;
    }
    if (!drm_core_check_feature(dev, DRIVER_GEM)) {
        return -EOPNOTSUPP;
    }
    mutex_lock(&file->prime_lock);
    buf = prime_handle_buf(file, args, &rc);
    mutex_unlock(&file->prime_lock);
    if (!buf) {
        return rc;
    }
    fd = dma_buf_fd(buf, args->flags & DRM_CLOEXEC);
    dma_buf_put(buf);
    if (fd < 0) {
        return fd;
    }
    args->fd = fd;
    return 0;
}

/** Import shared pages, keeping one buffer reference and its reservation.
 * A self-import returns the original object. Return one object reference,
 * or NULL with *err set. */
static struct drm_gem_object *prime_import(struct drm_device *dev, struct dma_buf *buf,
                                           int32_t *err)
{
    struct drm_gem_object *obj;
    struct drm_gem_shmem_object *s;

    if (buf->ops == &prime_ops) {
        obj = buf->priv;
        if (obj->dev->unplugged) {
            *err = -ENODEV;
            return NULL;
        }
        if (obj->dev == dev) {
            drm_gem_object_get(obj);
            return obj;
        }
    }
    if (dev->driver->gem_prime_import) {
        obj = dev->driver->gem_prime_import(dev, buf, err);
        if (!obj) {
            return NULL;
        }
    } else {
        if (buf->ops == &prime_ops) {
            obj = buf->priv;
            if (!obj->funcs || !obj->funcs->page) {
                *err = -EINVAL;
                return NULL;
            }
        }
        if (!buf->ops->page || (buf->size & (PAGE_SIZE - 1)) || buf->size > SHMEM_MAX_SIZE) {
            *err = -EINVAL;
            return NULL;
        }
        s = drm_gem_shmem_create(dev, buf->size, (buf->map_flags & VM_PROT_WC) != 0);
        if (!s) {
            *err = -ENOMEM;
            return NULL;
        }
        obj = &s->base;
    }
    obj->import = dma_buf_ref(buf);
    obj->resv = buf->resv;
    return obj;
}

/** The handle of `file` to `buf`, in `*handle`: the one that has it, else a
 * new one to an import of it. 0 or -errno. Under the file's `prime_lock`,
 * so that two imports of one buffer give one handle. */
static int32_t prime_buf_handle(struct drm_device *dev, struct drm_file *file, struct dma_buf *buf,
                                uint32_t *handle)
{
    struct drm_gem_object *obj;
    int32_t rc = -EINVAL;

    *handle = prime_cached(file, buf);
    if (*handle) {
        return 0;
    }
    obj = prime_import(dev, buf, &rc);
    if (!obj) {
        return rc;
    }
    rc = dev->unplugged ? -ENODEV : drm_gem_handle_create(file, obj, handle);
    if (rc == 0) {
        rc = drm_handle_set_prime(&file->objects, *handle, obj, dma_buf_ref(buf));
        if (rc != 0) {
            dma_buf_put(buf);
            drm_gem_handle_delete(file, *handle);
        }
    }
    drm_gem_object_put(obj);
    return rc;
}

/** Import a dma-buf into this file, reusing an existing cached handle.
 * Linux ignores flags on import. Return 0, -EBADF for no descriptor,
 * -EINVAL for another descriptor type, or an allocation/import error. */
int32_t drm_prime_fd_to_handle_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct drm_prime_handle *args = data;
    struct dma_buf *buf;
    uint32_t handle;
    int32_t rc;

    if (!drm_core_check_feature(dev, DRIVER_GEM)) {
        return -EOPNOTSUPP;
    }
    buf = dma_buf_get(args->fd);
    if (!buf) {
        return current_proc && fd_get(current_proc->fds, args->fd) ? -EINVAL : -EBADF;
    }
    mutex_lock(&file->prime_lock);
    rc = prime_buf_handle(dev, file, buf, &handle);
    mutex_unlock(&file->prime_lock);
    if (rc == 0) {
        args->handle = handle;
    }
    dma_buf_put(buf);
    return rc;
}
