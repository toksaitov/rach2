/*
 * virtio_gpu_blob.c: virtio-gpu's blob resources, Linux 6.12's: blobs of
 * guest memory, host memory or both, the host-visible region that MAP_BLOB
 * places host memory in for programs to map, or the device's own pages
 * that MAP_BLOB names where the transport has no such region, and
 * CONTEXT_INIT, which gives a file's context its capability set, its rings
 * and its name.
 */
#include "virtio_gpu.h"
#include "../dmabuf/dmabuf.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/usercopy.h"
#include "../virtio/vgpushm.h"

/* The runs MAP_BLOB's answer of a page list holds after its heads, in
 * VGPU_MAP_ANSWER's response pages: 3836, so that a blob of 64 MiB whose
 * 16,384 pages the VM's allocator scattered is listed in 5 answers, where
 * the 124 runs of the 2 KiB after the command took 133 round trips through
 * the VM. The device writes as many runs as it has and the chain holds. */
#define VGPU_MAP_RUNS   ((VGPU_MAP_ANSWER - VGS_PAGES_OFF) / sizeof(struct vgs_run))
/* The bytes of the answer the command's own page holds after the request,
 * room for 124 runs. */
#define VGPU_MAP_INLINE (PAGE_SIZE - VIRTIO_GPU_RESP_OFF)

/* The highest capability set id CONTEXT_INIT takes, and the most of its
 * parameters one call gives, Linux's. */
#define VGPU_MAX_CAPSET_ID  63
#define VGPU_CONTEXT_PARAMS 4

/* ------------------------------------------------------------------------
 * The host-visible region
 */

/**
 * Find shared memory region 1, the host-visible memory MAP_BLOB places
 * blobs in, as Linux's virtio_gpu_init does. Its pieces are mapped as they
 * are needed, never the whole, which is 4 GiB at 14 TiB under QEMU. A
 * region whose end lies past what a page table entry holds, past 4 GiB on
 * i686, is refused with a record.
 */
void vgpu_hostmem_init(struct virtio_gpu_device *vg)
{
    uint64_t addr, len;

    if (vg->vdev->pages && vg->has_blob) {
        vg->has_host_visible = 1;
        vg->host_pages = 1;
        klog(KLOG_INFO, "virtio_gpu", "host memory: the device's own pages, by MAP_BLOB");
        return;
    }
    if (virtio_shm_region(vg->vdev, VIRTIO_GPU_SHM_ID_HOST_VISIBLE, &addr, &len) != 0) {
        return;
    }
    if ((uint64_t)(uintptr_t)(addr + len - 1) != addr + len - 1) {
        klog(KLOG_WARN, "virtio_gpu",
             "host memory: refused: 0x%x%08x +0x%x%08x lies past what a page table entry holds",
             (unsigned)(addr >> 32), (unsigned)addr, (unsigned)(len >> 32), (unsigned)len);
        return;
    }
    vg->hostmem_addr = addr;
    vg->hostmem_len = len;
    vg->has_host_visible = 1;
    klog(KLOG_INFO, "virtio_gpu", "host memory window: 0x%x%08x +0x%x%08x", (unsigned)(addr >> 32),
         (unsigned)addr, (unsigned)(len >> 32), (unsigned)len);
}

/**
 * Give `bo` the first piece of the host-visible region its size fits in,
 * in `hv_offset`, as Linux's drm_mm gives one: 0, or -ENOSPC.
 */
static int32_t hostmem_place(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    uint64_t size = bo->shmem.base.size, at = 0;
    struct virtio_gpu_object **p;

    mutex_lock(&vg->host_visible_lock);
    for (p = &vg->hostmem_bo; *p; p = &(*p)->hv_next) {
        if ((*p)->hv_offset - at >= size) {
            break;
        }
        at = (*p)->hv_offset + (*p)->shmem.base.size;
    }
    if (at > vg->hostmem_len || vg->hostmem_len - at < size) {
        mutex_unlock(&vg->host_visible_lock);
        return -ENOSPC;
    }
    bo->hv_offset = at;
    bo->hv_next = *p;
    *p = bo;
    bo->host_visible = 1;
    mutex_unlock(&vg->host_visible_lock);
    return 0;
}

/** Take away the kernel's window onto `bo`'s piece, if any, and give the
 * piece back to the region, or let go of the device's pages it maps. */
void vgpu_blob_release(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_object **p;

    vgpu_blob_pages_drop(vg, bo, 0);
    if (bo->vmap) {
        mmio_unmap(bo->vmap, (size_t)bo->shmem.base.size);
        bo->vmap = 0;
    }
    if (!bo->host_visible) {
        return;
    }
    mutex_lock(&vg->host_visible_lock);
    for (p = &vg->hostmem_bo; *p && *p != bo; p = &(*p)->hv_next) {
    }
    if (*p) {
        *p = bo->hv_next;
    }
    bo->host_visible = 0;
    mutex_unlock(&vg->host_visible_lock);
}

/**
 * The zap a revoke queued: take every program's mapping of the blob of
 * `work` away. A driver's work, for which the blob's free waits
 * (`vgpu_blob_pages_drop`), so the blob is here when it starts. The zap may
 * sleep for a space's regions' lock, and the blob's last reference go
 * meanwhile; the walk matches mappings by the object's address, which a new
 * object could take once the blob was freed, so the zap holds a reference to
 * the blob, as Linux's drm_gem_lru_scan holds one across its unlocked body
 * (drivers/gpu/drm/drm_gem.c:1514-1527), and its put may free the blob. A
 * blob at count 0 has no mapping left, since each held a reference, and
 * its free is under way: it is passed over.
 */
static void revoked_zap(struct drm_work *work)
{
    struct virtio_gpu_object *bo =
        (struct virtio_gpu_object *)(void *)((char *)work -
                                             offsetof(struct virtio_gpu_object, revoke_zap));

    if (!drm_gem_object_get_unless_zero(&bo->shmem.base)) {
        return;
    }
    paging_zap_spaces(&bo->shmem.base.spaces, &bo->shmem.base, 0,
                      (uint32_t)(bo->shmem.base.size >> PAGE_SHIFT));
    drm_gem_object_put(&bo->shmem.base);
}

/**
 * The transport took the frames of `bo`'s page list back, the device's
 * memory having changed or its VM gone: no fault maps a page of the blob
 * again (`host_phys`), and a driver's work takes every program's mapping
 * of it away, after which the next touch of one raises SIGBUS, as a
 * revoked mapping does on Linux. The zap is queued, not run, since this
 * runs inside a change notice (`map_invalidate`), which must not sleep
 * (mm/notify.h), as Linux's interval notifier may not when its range is
 * not blockable (include/linux/mmu_notifier.h:236-241), and a zap waits for
 * every space's regions' lock. The transport keeps its references to the
 * frames until `vgpu_blob_pages_drop` frees the map, so a page mapped before
 * the zap, by a fault that read its frame before the revoke too, is never
 * a frame reused since. A revoke may come before the map it takes back is
 * the blob's (`pages_publish`), which `revoked` tells. Under the
 * transport's lock; does not sleep.
 */
static void pages_revoked(void *owner)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)owner;
    struct virtio_gpu_device *vg = vgpu_device(bo->shmem.base.dev);
    uint32_t flags = spin_lock_irqsave(&vg->lock);

    bo->map_ok = 0;
    bo->revoked = 1;
    spin_unlock_irqrestore(&vg->lock, flags);
    bo->revoke_zap.fn = revoked_zap;
    drm_dev_work_later(bo->shmem.base.dev, &bo->revoke_zap);
}

/** Free `map`, the frames of `bo`'s page list, which nothing reaches any
 * more. The free ends the transport's revokes, so none queues the work after
 * the cancel, which waits for one that runs. May sleep. */
static void pages_free(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                       struct virtio_map *map)
{
    virtio_map_free(vg->vdev, map);
    (void)drm_dev_work_cancel_sync(&bo->revoke_zap);
}

/** Make `map` the page list of `bo`, and with `mapped` the one its mappings
 * show, unless the transport has taken it back already. 0; or -ENODEV, with
 * the map freed, on a dead device, whose unplug drops each object's map
 * once. May sleep. */
static int32_t pages_publish(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                             struct virtio_map *map, int mapped)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    int dead = vg->dead;

    if (!dead) {
        bo->pages_map = map;
        bo->map_ok = mapped && !bo->revoked;
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    if (dead) {
        pages_free(vg, bo, map);
    }
    return dead ? -ENODEV : 0;
}

void vgpu_blob_pages_drop(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo, int zap)
{
    struct virtio_map *map;
    uint32_t flags = spin_lock_irqsave(&vg->lock);

    map = bo->pages_map;
    bo->pages_map = NULL;
    if (map) {
        bo->map_ok = 0;
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    if (!map) {
        return;
    }
    if (zap) {
        paging_zap_spaces(&bo->shmem.base.spaces, &bo->shmem.base, 0,
                          (uint32_t)(bo->shmem.base.size >> PAGE_SHIFT));
    }
    pages_free(vg, bo, map);
}

/* A page list as its answers come: the runs so far, which cover the blob's
 * pages below `first` of its `total`, and the first answer's cache type. */
struct pages_gather {
    uint64_t total, first;
    uint32_t info, n;
    uint32_t room;           /* the runs `runs` has room for */
    struct virtio_run *runs; /* `n` of them */
};

/**
 * Add the runs of one answer of a page list, `got` bytes at `answer`, to
 * those `g` gathered: the heads checked against the blob and the request,
 * each run checked alone, and the cache type the same as the first
 * answer's. 0, or -EIO for an answer that breaks a rule, -ENOMEM.
 */
static int32_t pages_take(const uint8_t *answer, uint32_t got, struct pages_gather *g)
{
    struct vgs_pages head;
    struct vgs_run run;
    struct virtio_run *more;
    uint64_t left;
    uint32_t i;

    if (got < VGS_PAGES_OFF) {
        return -EIO;
    }
    k_memcpy(&head, answer + 24, sizeof(head));
    if (vgs_check_pages(&head, got, g->total, g->first, &left) != VGS_OK ||
        head.count > VGPU_MAP_RUNS || (g->first != 0 && head.map_info != g->info)) {
        return -EIO;
    }
    g->info = head.map_info;
    if (head.count > g->room - g->n) {
        uint32_t room = g->room ? g->room : head.count;

        while (room - g->n < head.count) {
            room *= 2; /* doubled, so the copies cost the list's length in all */
        }
        more = (struct virtio_run *)kmalloc((size_t)room * sizeof(*more));
        if (!more) {
            return -ENOMEM;
        }
        if (g->n) {
            k_memcpy(more, g->runs, (size_t)g->n * sizeof(*more));
        }
        kfree(g->runs);
        g->runs = more;
        g->room = room;
    }
    more = g->runs;
    for (i = 0; i < head.count; i++) {
        k_memcpy(&run, answer + VGS_PAGES_OFF + i * sizeof(run), sizeof(run));
        if (vgs_check_run(&run, left) != VGS_OK) {
            return -EIO;
        }
        more[g->n].addr = run.addr;
        more[g->n].pages = run.pages;
        g->n++;
        left -= run.pages;
        g->first += run.pages;
    }
    return 0;
}

/**
 * The bytes of the answer that lists `left` pages, of which each run has
 * one at least: VGPU_MAP_INLINE when that many runs fit the command's own
 * page, else as many response bytes as they need, up to VGPU_MAP_ANSWER.
 * A blob of up to 124 pages so takes neither response pages nor a buffer of
 * more than a page for its answer, whose allocation and free would cost a
 * search of the kernel heap and a flush of every processor's TLB (kheap.c,
 * `unmap_run`) at each map. Linux's virtio_gpu_cmd_map, whose answer is the
 * map's cache type alone, takes a buffer of that size, 32 bytes
 * (drivers/gpu/drm/virtio/virtgpu_vq.c:1198-1220).
 */
static uint32_t map_answer_bytes(uint64_t left)
{
    uint64_t runs = left < VGPU_MAP_RUNS ? left : VGPU_MAP_RUNS;
    uint32_t bytes = VGS_PAGES_OFF + (uint32_t)runs * (uint32_t)sizeof(struct vgs_run);

    return bytes > VGPU_MAP_INLINE ? bytes : VGPU_MAP_INLINE;
}

/**
 * A new command that asks for the page list of `bo` from its page `first`:
 * RESOURCE_MAP_BLOB, or with `backing` the transport's VGS_CMD_BACKING of
 * the object's size. Without a fence, as Linux's virtio_gpu_cmd_map sends
 * MAP_BLOB: the device answers either at once, and a fenced answer would
 * signal every earlier fence of the device's timeline before the renderer
 * has retired them (`vgpu_cmd_unfence`). NULL with no memory. May sleep.
 */
static struct virtio_gpu_cmd *map_cmd(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                                      uint64_t first, int backing)
{
    struct virtio_gpu_resource_map_blob *req;
    struct vgs_backing *back;
    struct virtio_gpu_cmd *cmd;

    if (backing) {
        cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VGS_CMD_BACKING,
                                sizeof(struct virtio_gpu_ctrl_hdr) + sizeof(*back));
    } else {
        cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB, sizeof(*req));
    }
    if (!cmd) {
        return NULL;
    }
    vgpu_cmd_unfence(cmd);
    if (backing) {
        back = (struct vgs_backing *)(void *)(cmd->page + sizeof(struct virtio_gpu_ctrl_hdr));
        back->resource_id = bo->res_id;
        back->size = bo->shmem.base.size;
        back->first = first;
    } else {
        req = (struct virtio_gpu_resource_map_blob *)(void *)cmd->page;
        req->resource_id = bo->res_id;
        req->offset = first;
    }
    return cmd;
}

/** The wait's error `rc` of a page list's ask, with the device's error
 * answer, which the wait gives as -ENOMEM or -EIO (`answer_error`), as
 * -EREMOTEIO, so that a refusal is told from the transport's own errors. */
static int32_t ask_error(int32_t rc)
{
    return rc == -ENOMEM || rc == -EIO ? -EREMOTEIO : rc;
}

/**
 * A command of `map_cmd` that asks for the page list of `bo` from its page
 * `first`, not yet started, in `*out`: with response pages of
 * `map_answer_bytes` of the pages left when that is more than the
 * command's own page holds and the transport's memory has them and its
 * chain can carry them, else answered in the rest of the command's page.
 * 0, or -ENOMEM. May sleep.
 */
static int32_t map_ask_cmd(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                           uint64_t first, int backing, struct virtio_gpu_cmd **out)
{
    uint32_t bytes = map_answer_bytes((bo->shmem.base.size >> PAGE_SHIFT) - first);
    struct virtio_gpu_cmd *cmd = NULL;
    int big, i;

    for (i = 0; i < 2; i++) {
        cmd = map_cmd(vg, bo, first, backing);
        if (!cmd) {
            return -ENOMEM;
        }
        big = i == 0 && bytes > VGPU_MAP_INLINE && vgpu_cmd_payload(cmd, 0, bytes, 1) == 0 &&
              vgpu_chain_fits(cmd) > 0;
        if (big || bytes <= VGPU_MAP_INLINE || i == 1) {
            break;
        }
        vgpu_cmd_free(cmd); /* the payload's pages, part of them had */
    }
    *out = cmd;
    return 0;
}

/**
 * Take the answer to `cmd`, an ask of `map_ask_cmd` for `bo`'s page list
 * from its page `first` started with vgpu_cmd_send_waited, and copy it to
 * `answer`, which holds `map_answer_bytes` of the pages left, with its
 * length in `*got`. 0; -EREMOTEIO for an error answer; or the wait's
 * error, after which nothing is in `answer`: -EINTR at SIGKILL, with the
 * command still the caller's, as vgpu_cmd_take_map leaves it. May sleep.
 */
static int32_t map_ask_take(struct virtio_gpu_object *bo, struct virtio_gpu_cmd *cmd,
                            uint64_t first, uint8_t *answer, uint32_t *got)
{
    uint32_t bytes = map_answer_bytes((bo->shmem.base.size >> PAGE_SHIFT) - first);
    uint32_t page, here, left;
    int32_t rc;

    if (!cmd->response_size) {
        return ask_error(vgpu_cmd_take_map(cmd, answer, VGPU_MAP_INLINE, got));
    }
    rc = ask_error(vgpu_cmd_take_map(cmd, NULL, 0, NULL));
    if (rc == -EINTR || rc == -ETIMEDOUT) {
        return rc; /* the caller's still, or the reaper's (`cmd_take`) */
    }
    *got = rc != 0 ? 0 : cmd->response_len < bytes ? cmd->response_len : bytes;
    left = *got;
    for (page = 0; left > 0; page++, answer += here, left -= here) {
        here = left < PAGE_SIZE ? left : PAGE_SIZE;
        k_memcpy(answer, cmd->payload[page].page, here);
    }
    vgpu_cmd_free(cmd);
    return rc;
}

/** Copy `n` bytes of `cmd`'s answer from its byte `off` to `out`: from the
 * command's own page, or across the response pages. */
static void answer_get(const struct virtio_gpu_cmd *cmd, uint32_t off, void *out, uint32_t n)
{
    uint8_t *o = (uint8_t *)out;
    uint32_t here;

    if (!cmd->response_size) {
        k_memcpy(out, cmd->page + VIRTIO_GPU_RESP_OFF + off, n);
        return;
    }
    for (; n > 0; o += here, off += here, n -= here) {
        here = PAGE_SIZE - off % PAGE_SIZE;
        here = here < n ? here : n;
        k_memcpy(o, (const uint8_t *)cmd->payload[off / PAGE_SIZE].page + off % PAGE_SIZE, here);
    }
}

int vgpu_backing_whole(const struct virtio_gpu_object *bo, const struct virtio_gpu_cmd *ask)
{
    uint64_t total = bo->shmem.base.size >> PAGE_SHIFT, left;
    uint32_t len = ask->response_len,
             room = ask->response_size ? map_answer_bytes(total) : VGPU_MAP_INLINE;
    struct vgs_pages head;
    struct vgs_run run;
    uint32_t i;

    len = len < room ? len : room;
    if (len < VGS_PAGES_OFF) {
        return 1;
    }
    answer_get(ask, 24, &head, sizeof(head));
    if (vgs_check_pages(&head, len, total, 0, &left) != VGS_OK || head.count > VGPU_MAP_RUNS) {
        return 1;
    }
    for (i = 0; i < head.count && left > 0; i++) {
        answer_get(ask, VGS_PAGES_OFF + i * (uint32_t)sizeof(run), &run, sizeof(run));
        if (vgs_check_run(&run, left) != VGS_OK) {
            return 1;
        }
        left -= run.pages;
    }
    return left == 0 || i < head.count;
}

/**
 * Ask for the page list of `bo` from its page `first` with one command of
 * `map_cmd` (`map_ask_cmd`), waited for, and copy the answer to `answer`,
 * as `map_ask_take` does. 0; -ENOMEM; -EREMOTEIO for an error answer; or
 * -EINTR at SIGKILL, after which the reaper frees the command once the
 * device answers. May sleep.
 */
static int32_t map_ask(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo, uint64_t first,
                       int backing, uint8_t *answer, uint32_t *got)
{
    struct virtio_gpu_cmd *cmd;
    int32_t rc = map_ask_cmd(vg, bo, first, backing, &cmd);

    if (rc != 0) {
        return rc;
    }
    vgpu_cmd_send_waited(cmd);
    rc = map_ask_take(bo, cmd, first, answer, got);
    if (rc == -EINTR) {
        vgpu_cmd_give_up(cmd);
    }
    return rc;
}

/**
 * Gather the page list of `bo` into `g`: asked for from the first page on, and
 * from the page after its last run again until it covers the object, by
 * MAP_BLOB or with `backing` by VGS_CMD_BACKING (`map_cmd`). With `ask`, `*ask`
 * is the first ask, already started (`vgpu_backing_ask`), whose answer is taken
 * first, and which is set to NULL once taken; a SIGKILL before its answer
 * leaves it there, still the caller's, with -EINTR. With `held`, set once the
 * device may hold the pages, an answer having come or a wait having ended
 * without one. 0; -EREMOTEIO when the device answered with an error; -EIO for a
 * list that breaks the transport's rules; -ENOMEM, -ETIMEDOUT, -ENODEV, or
 * -EINTR at SIGKILL. The caller frees `g->runs`. May sleep.
 */
static int32_t pages_gather(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo, int backing,
                            struct pages_gather *g, int *held, struct virtio_gpu_cmd **ask)
{
    uint64_t total = bo->shmem.base.size >> PAGE_SHIFT;
    uint32_t got, type;
    uint8_t *answer = (uint8_t *)kmalloc(map_answer_bytes(total));
    int32_t rc = answer ? 0 : -ENOMEM;

    k_memset(g, 0, sizeof(*g));
    g->total = total;
    while (rc == 0 && g->first < g->total) {
        if (ask && *ask) {
            rc = map_ask_take(bo, *ask, 0, answer, &got);
            if (rc != -EINTR) {
                *ask = NULL;
            }
        } else {
            rc = map_ask(vg, bo, g->first, backing, answer, &got);
        }
        if (rc == 0 || rc == -ETIMEDOUT || rc == -EINTR) {
            *held = 1;
        }
        type = rc == 0 ? ((const struct virtio_gpu_ctrl_hdr *)(const void *)answer)->type : 0;
        if (rc == 0 && type != VIRTIO_GPU_RESP_OK_MAP_INFO) {
            rc = type >= VIRTIO_GPU_RESP_ERR_UNSPEC ? -EREMOTEIO : -EIO;
        }
        if (rc == 0) {
            rc = pages_take(answer, got, g);
        }
    }
    kfree(answer);
    return rc;
}

/**
 * RESOURCE_MAP_BLOB on a device that maps blobs from its own pages: the
 * page list gathered (`pages_gather`), then its frames held through the
 * transport. The device pins the blob's pages at its first answer and lets
 * them go at UNMAP_BLOB, which the free sends once any answer came. 0; the
 * gather's error, -EIO for an error answer too, -EFAULT for pages the
 * transport cannot share, or -ENOMEM. A refusal fails the blob's make,
 * which then sends its UNREF, and nothing waits on it after. May sleep.
 */
static int32_t blob_map_pages(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct pages_gather g;
    struct virtio_map *map = NULL;
    int32_t rc = pages_gather(vg, bo, 0, &g, &bo->host_visible, NULL);

    if (rc == -EREMOTEIO) {
        rc = -EIO;
    }
    if (rc == 0) {
        rc = virtio_map_pages(vg->vdev, g.runs, g.n, pages_revoked, bo, &map);
    }
    if (rc == 0) {
        bo->map_info = g.info & VIRTIO_GPU_MAP_CACHE_MASK;
        bo->shmem.base.map_wc = bo->map_info == VIRTIO_GPU_MAP_CACHE_WC;
        rc = pages_publish(vg, bo, map, 1);
    }
    if (rc != 0 && rc != -EINTR) {
        klog(KLOG_WARN, "virtio_gpu", "resource %u: refused: its page list: error %d",
             (unsigned)bo->res_id, (int)rc);
    }
    kfree(g.runs);
    return rc;
}

/* ------------------------------------------------------------------------
 * Backing from the device's own pages
 */

/**
 * The driver's work after the transport took back the frames behind
 * an object's backing while the device lived, as when the VM's memory under
 * them changed: the device no longer reads what the object holds, so it is
 * stopped, every pending fence failing (`vgpu_stop`), and unplugged, as the
 * transport's word that the device has gone does it (`vgpu_removed`). The
 * VM's end takes the maps back before that word comes, and an unplug before
 * the fences fail would wait under the mode lock for a commit's fence that
 * a dead VM never answers, and every close of the card for that lock. A
 * device already dead or unplugged is left alone. The work holds a
 * reference to the object while it runs, as `revoked_zap` does.
 */
static void backing_lost(struct drm_work *work)
{
    struct virtio_gpu_object *bo =
        (struct virtio_gpu_object *)(void *)((char *)work -
                                             offsetof(struct virtio_gpu_object, revoke_zap));
    struct drm_device *dev = bo->shmem.base.dev;

    if (!drm_gem_object_get_unless_zero(&bo->shmem.base)) {
        return;
    }
    if (!dev->unplugged && !vgpu_device(dev)->dead) {
        klog(KLOG_WARN, "virtio_gpu",
             "resource %u: the VM's pages behind its backing changed; reset", (unsigned)bo->res_id);
        vgpu_stop(vgpu_device(dev));
        vgpu_lost_unplug(vgpu_device(dev));
    }
    drm_gem_object_put(&bo->shmem.base);
}

/** The transport took back the frames of `owner`'s backing: queue
 * `backing_lost`, since the change notice that takes them must not sleep.
 * The object keeps its own references to the frames meanwhile. Under the
 * transport's lock; does not sleep. */
static void backing_revoked(void *owner)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)owner;

    bo->revoke_zap.fn = backing_lost;
    drm_dev_work_later(bo->shmem.base.dev, &bo->revoke_zap);
}

/** Make the frames of `map` the object's pages, each with a
 * reference of the object's own, so that its mappings, its PRIME importers
 * and the kernel reach the device's pages as they reach any object's. 0; or
 * -ENOMEM, or on a dead device -ENODEV, with no page adopted. Under
 * `pages_lock`. */
static int32_t backing_adopt(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                             struct virtio_map *map)
{
    uint32_t i, n = (uint32_t)(bo->shmem.base.size >> PAGE_SHIFT);
    uintptr_t frame, got;

    if (vg->dead) {
        return -ENODEV;
    }
    for (i = 0; i < n; i++) {
        frame = virtio_map_frame(vg->vdev, map, i);
        if (!frame) {
            break;
        }
        frame_ref(frame);
        got = shmem_adopt(&bo->shmem.pages, i, frame);
        if (got) {
            frame_unref(got); /* the mapping's reference shmem_adopt adds */
        }
        if (got != frame) {
            break;
        }
    }
    if (i == n) {
        return 0;
    }
    shmem_free(&bo->shmem.pages);
    bo->shmem.pages.size = bo->shmem.base.size;
    return -ENOMEM;
}

/**
 * Back `bo`'s resource, made and not yet backed, with the device's own
 * pages (VGS_TF_BACKING), in place of an ATTACH_BACKING of pages the
 * transport gives: the page list of VGS_CMD_BACKING gathered, its frames
 * held through the transport, which tells `backing_revoked` when it takes
 * them back, and made the object's pages. The device makes and pins the
 * backing at the first ask and lets it go at the UNREF. With `ask`, `*ask`
 * is the first ask, started at the create (`vgpu_backing_ask`), taken as
 * `pages_gather` says, its wait recorded as `event` (`vgpu_cmd_event`).
 * 0; -EREMOTEIO when the device refused, which leaves the resource without
 * backing, so that the caller may attach pages of its own; -EINTR at
 * SIGKILL with `*ask` still unanswered and the caller's, the object
 * unchanged; or the gather's or the map's error, after which the object
 * must be freed or kept from use, since the device may hold a backing for
 * it. May sleep.
 */
int32_t vgpu_backing_pages(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                           struct virtio_gpu_cmd **ask, uint32_t event)
{
    struct pages_gather g;
    struct virtio_map *map = NULL;
    int held = 0;
    int32_t rc;

    if (ask) {
        vgpu_cmd_event(*ask, event);
    }
    rc = pages_gather(vg, bo, 1, &g, &held, ask);
    if (ask && *ask) {
        kfree(g.runs);
        return rc;
    }
    if (rc == 0) {
        rc = virtio_map_pages(vg->vdev, g.runs, g.n, backing_revoked, bo, &map);
    }
    if (rc == 0) {
        mutex_lock(&bo->pages_lock);
        rc = backing_adopt(vg, bo, map);
        mutex_unlock(&bo->pages_lock);
        if (rc == 0) {
            rc = pages_publish(vg, bo, map, 0);
        } else {
            pages_free(vg, bo, map);
        }
    }
    bo->vm_pages = rc == 0;
    if (rc != 0 && rc != -EINTR) {
        klog(KLOG_WARN, "virtio_gpu", "resource %u: refused: the VM's backing: error %d",
             (unsigned)bo->res_id, (int)rc);
    }
    kfree(g.runs);
    return rc;
}

int32_t vgpu_backing_ask(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                         struct virtio_gpu_cmd **ask)
{
    int32_t rc = map_ask_cmd(vg, bo, 0, 1, ask);

    if (rc == 0) {
        vgpu_cmd_send_waited(*ask);
    }
    return rc;
}

/**
 * RESOURCE_MAP_BLOB, Linux's virtio_gpu_vram_map: place `bo` in the
 * host-visible region and have the host map its memory there, waited for,
 * with the cache type the answer gives in `map_info`. 0; -EINVAL without
 * the region, -ENOSPC when no piece fits, -ENOMEM, or the answer's error,
 * after which the piece goes back. On -ETIMEDOUT, or -EINTR at SIGKILL, the
 * piece stays placed for the UNMAP_BLOB the free sends, since the host may
 * yet map it. The command goes without a fence, as map_ask's. May sleep.
 */
static int32_t blob_map(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_resource_map_blob *req;
    struct virtio_gpu_resp_map_info info;
    struct virtio_gpu_cmd *cmd;
    uint32_t flags;
    int32_t rc;

    if (!vg->has_host_visible) {
        return -EINVAL;
    }
    if (vg->host_pages) {
        return blob_map_pages(vg, bo);
    }
    cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB, sizeof(*req));
    if (!cmd) {
        return -ENOMEM;
    }
    rc = hostmem_place(vg, bo);
    if (rc != 0) {
        vgpu_cmd_free(cmd);
        return rc;
    }
    vgpu_cmd_unfence(cmd);
    req = (struct virtio_gpu_resource_map_blob *)(void *)cmd->page;
    req->resource_id = bo->res_id;
    req->offset = bo->hv_offset;
    rc = vgpu_cmd_send_wait_map(cmd, &info, sizeof(info), NULL);
    if (rc == 0 && info.hdr.type != VIRTIO_GPU_RESP_OK_MAP_INFO) {
        rc = -EIO;
    }
    if (rc == 0) {
        bo->map_info = info.map_info & VIRTIO_GPU_MAP_CACHE_MASK;
        bo->shmem.base.map_wc = bo->map_info == VIRTIO_GPU_MAP_CACHE_WC;
        flags = spin_lock_irqsave(&vg->lock);
        bo->map_ok = 1;
        spin_unlock_irqrestore(&vg->lock, flags);
    } else if (rc != -ETIMEDOUT && rc != -EINTR) {
        vgpu_blob_release(vg, bo);
    }
    return rc;
}

/**
 * Queue RESOURCE_UNMAP_BLOB of `bo`, whose piece goes back to the region
 * once the host has also answered the UNREF after it. 0, or -ENOMEM.
 *
 * The command carries no fence, as Linux's virtio_gpu_cmd_unmap: QEMU
 * suspends an UNMAP_BLOB until the mapping is gone, and keeps an unfenced
 * one at the head of the queue meanwhile, but moves a fenced one aside and
 * runs the UNREF behind it on a resource still mapped, which then fails.
 */
int32_t vgpu_blob_unmap(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_cmd *cmd =
        vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB,
                          sizeof(struct virtio_gpu_resource_unref));

    if (!cmd) {
        return -ENOMEM;
    }
    vgpu_cmd_unfence(cmd);
    ((struct virtio_gpu_resource_unref *)(void *)cmd->page)->resource_id = bo->res_id;
    vgpu_cmd_send(cmd, NULL, NULL);
    return 0;
}

/* ------------------------------------------------------------------------
 * Blobs of host memory alone
 */

/** The physical address of page `pgoff` of a mapped blob of host memory,
 * or 0 when it has none there: past its end, not mapped, its pages taken
 * back or its device gone. */
static uintptr_t host_phys(struct virtio_gpu_object *bo, uint32_t pgoff)
{
    struct virtio_gpu_device *vg = vgpu_device(bo->shmem.base.dev);
    uintptr_t phys = 0;
    uint32_t flags;

    if ((uint64_t)pgoff >= bo->shmem.base.size >> PAGE_SHIFT) {
        return 0;
    }
    flags = spin_lock_irqsave(&vg->lock);
    if (bo->shmem.base.dev->unplugged || !bo->map_ok) {
        phys = 0;
    } else if (bo->pages_map) {
        phys = virtio_map_frame(vg->vdev, bo->pages_map, pgoff);
    } else {
        phys = (uintptr_t)(vg->hostmem_addr + bo->hv_offset + ((uint64_t)pgoff << PAGE_SHIFT));
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    return phys;
}

/** A mapping's page of a blob of host memory: its page of the host-visible
 * region. */
static int host_vm_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    uintptr_t p = host_phys((struct virtio_gpu_object *)obj, pgoff);

    if (!p) {
        return -1;
    }
    *phys = p;
    return 0;
}

/** A mapping's release of its reference to the object. */
static void host_vm_put(void *obj)
{
    drm_gem_object_put((struct drm_gem_object *)obj);
}

static const struct vm_device_ops host_vm_ops = {host_vm_page, host_vm_put, NULL, 1,
                                                 drm_gem_object_spaces};

/**
 * The `mmap` of a blob of host memory, Linux's virtio_gpu_vram_mmap: the
 * whole of a mappable blob that MAP_BLOB placed, with the cache type the
 * host answered, write-combining or uncached, else cached, and every page
 * mapped at the first fault (`whole`), as Linux's io_remap_pfn_range maps
 * them at the mmap. EINVAL for a blob not mappable or not mapped, or a
 * mapping of part of it.
 */
static int32_t host_mmap(struct drm_gem_object *obj, vma_t *vma)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)obj;
    uint32_t cache = 0;

    if (!(bo->blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE) || !bo->map_ok || vma->pgoff != 0 ||
        (uint64_t)(vma->end - vma->start) != obj->size) {
        return -EINVAL;
    }
    if (bo->map_info == VIRTIO_GPU_MAP_CACHE_WC) {
        cache = VM_PROT_WC;
    } else if (bo->map_info == VIRTIO_GPU_MAP_CACHE_UNCACHED) {
        cache = VM_PROT_UC;
    }
    return vm_device_map(vma, &host_vm_ops, obj, cache);
}

/** A blob's page for a PRIME importer, or 0: none of a blob mapped from
 * the device's pages, whose taking back would not reach an importer. */
static uintptr_t host_page(struct drm_gem_object *obj, uint32_t pgoff)
{
    if (vgpu_device(obj->dev)->host_pages) {
        return 0;
    }
    return host_phys((struct virtio_gpu_object *)obj, pgoff);
}

/**
 * The kernel's address of a mapped blob: a window of the MMIO region onto
 * its piece of the host-visible region alone, made at the first call with
 * the host's cache type and kept until the blob is freed. NULL when it is
 * not mapped, the region has no room for it, or it is mapped from the
 * device's pages, which have no window, as Linux's blobs of host memory
 * have no vmap.
 */
static volatile uint8_t *host_vmap(struct drm_gem_object *obj)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)obj;
    struct virtio_gpu_device *vg = vgpu_device(obj->dev);
    pte_t cache = 0;

    if (!bo->map_ok || obj->dev->unplugged || vg->host_pages) {
        return NULL;
    }
    mutex_lock(&vg->host_visible_lock);
    if (!bo->vmap) {
        if (bo->map_info == VIRTIO_GPU_MAP_CACHE_WC) {
#ifdef PTE_WC
            cache = PTE_WC;
#else
            cache = PTE_NOCACHE; /* no write-combining here: uncached */
#endif
        } else if (bo->map_info == VIRTIO_GPU_MAP_CACHE_UNCACHED) {
            cache = PTE_NOCACHE;
        }
        bo->vmap = mmio_map(vg->hostmem_addr + bo->hv_offset, (size_t)obj->size, cache);
    }
    mutex_unlock(&vg->host_visible_lock);
    return (volatile uint8_t *)bo->vmap;
}

const struct drm_gem_object_funcs vgpu_host_funcs = {vgpu_obj_free,  host_mmap, NULL, NULL,
                                                     host_page,      host_vmap, NULL, vgpu_obj_open,
                                                     vgpu_obj_close, NULL};

/* ------------------------------------------------------------------------
 * RESOURCE_CREATE_BLOB
 */

/**
 * Check a RESOURCE_CREATE_BLOB as Linux's verify_blob does: the device has
 * blobs, the flags are known, the memory is guest, host3d or both, host
 * memory comes with virgl, and a blob of guest memory alone has no blob id
 * and no commands. Sets *guest and *host by the memory. 0, or -EINVAL.
 */
static int32_t blob_verify(struct virtio_gpu_device *vg,
                           const struct drm_virtgpu_resource_create_blob *a, int *guest, int *host)
{
    if (!vg->has_blob || (a->blob_flags & ~VIRTGPU_BLOB_FLAG_USE_MASK) || a->cmd_size % 4) {
        return -EINVAL;
    }
    *guest = a->blob_mem == VIRTGPU_BLOB_MEM_GUEST || a->blob_mem == VIRTGPU_BLOB_MEM_HOST3D_GUEST;
    *host = a->blob_mem == VIRTGPU_BLOB_MEM_HOST3D || a->blob_mem == VIRTGPU_BLOB_MEM_HOST3D_GUEST;
    if (!*guest && !*host) {
        return -EINVAL;
    }
    if (*host ? !vg->has_virgl : (a->blob_id != 0 || a->cmd_size != 0)) {
        return -EINVAL;
    }
    if (a->size == 0 || a->size > SHMEM_MAX_SIZE) {
        return -EINVAL;
    }
    return 0;
}

/**
 * Queue the commands a blob of host memory is made from, `size` bytes at
 * the user's `user`, as a SUBMIT_3D in the file's context, ahead of the
 * CREATE_BLOB that names them by blob id. 0, -ENOMEM, -EFAULT, -ENODEV,
 * or -EINTR at SIGKILL between the parts of a long stream.
 */
static int32_t blob_commands(struct virtio_gpu_device *vg, uint32_t ctx_id, uint64_t user,
                             uint32_t size)
{
    struct virtio_gpu_cmd *cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_SUBMIT_3D,
                                                   sizeof(struct virtio_gpu_submit_3d));
    struct virtio_gpu_submit_3d *req;
    int32_t rc;

    if (!cmd) {
        return -ENOMEM;
    }
    req = (struct virtio_gpu_submit_3d *)(void *)cmd->page;
    req->hdr.ctx_id = ctx_id;
    req->size = size;
    rc = vgpu_cmd_payload(cmd, user, size, 0);
    if (rc == 0) {
        rc = vgpu_cmd_parts(cmd);
    }
    if (rc != 0) {
        vgpu_cmd_free(cmd);
        return rc;
    }
    vgpu_cmd_send(cmd, NULL, NULL);
    return 0;
}

/**
 * Queue the commands of `a` that make a blob of host memory, then `bo`'s
 * RESOURCE_CREATE_BLOB under resource id `id`, with its pages' entries for
 * a blob with guest memory, without a wait, as Linux's
 * virtio_gpu_cmd_resource_create_blob, and put its fence in the object's
 * reservation, whose first writer needs no memory. The commands go once all
 * that the request needs is there, so that a call refused memory, which
 * runs again, has not sent them, or has made and undone the blob that took
 * what they left on the host. Once queued, `bo` has the id, which its UNREF
 * undoes, and an error answer is logged. 0, or the entries' or the
 * commands' -ENOMEM, -EINVAL, -E2BIG or -EFAULT with no blob queued and no
 * id given. May sleep.
 */
static int32_t blob_create_cmd(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo,
                               const struct drm_virtgpu_resource_create_blob *a, uint32_t ctx_id,
                               uint32_t id)
{
    struct virtio_gpu_resource_create_blob *req;
    struct virtio_gpu_cmd *cmd =
        vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB, sizeof(*req));
    uint32_t n = 0;
    int32_t rc;

    if (!cmd) {
        return -ENOMEM;
    }
    if (a->blob_mem != VIRTGPU_BLOB_MEM_HOST3D) {
        rc = vgpu_backing_entries(cmd, bo, &n);
        if (rc != 0) {
            vgpu_cmd_free(cmd);
            return rc;
        }
    }
    req = (struct virtio_gpu_resource_create_blob *)(void *)cmd->page;
    req->hdr.ctx_id = a->blob_mem == VIRTGPU_BLOB_MEM_GUEST ? 0 : ctx_id;
    req->resource_id = id;
    req->blob_mem = a->blob_mem;
    req->blob_flags = a->blob_flags;
    req->nr_entries = n;
    req->blob_id = a->blob_mem == VIRTGPU_BLOB_MEM_GUEST ? 0 : a->blob_id;
    req->size = bo->shmem.base.size;
    rc = a->cmd_size ? blob_commands(vg, ctx_id, a->cmd, a->cmd_size) : 0;
    if (rc != 0) {
        vgpu_cmd_free(cmd);
        return rc;
    }
    vgpu_cmd_prepare(cmd);
    rc = dma_resv_add_fence(bo->shmem.base.resv, cmd->fence, 1);
    vgpu_cmd_send(cmd, NULL, NULL);
    bo->res_id = id;
    return rc;
}

/** The answer to ASSIGN_UUID: the blob's UUID, kept, and the hold on the
 * blob that the command kept dropped. */
static void uuid_done(struct virtio_gpu_cmd *cmd)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)cmd->arg;
    const struct virtio_gpu_resp_resource_uuid *resp =
        (const struct virtio_gpu_resp_resource_uuid *)(const void *)(cmd->page +
                                                                     VIRTIO_GPU_RESP_OFF);

    if (cmd->resp_type == VIRTIO_GPU_RESP_OK_RESOURCE_UUID && cmd->response_len >= sizeof(*resp)) {
        k_memcpy(bo->uuid, resp->uuid, sizeof(bo->uuid));
        bo->uuid_ok = 1;
    }
    vgpu_obj_put_answered(&bo->shmem.base);
}

/**
 * Queue RESOURCE_ASSIGN_UUID for a shareable blob, as Linux's
 * virtio_gpu_resource_assign_uuid, where the device gives UUIDs; the blob
 * is held until the answer. 0, or -ENOMEM.
 */
static int32_t blob_uuid(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    struct virtio_gpu_cmd *cmd;

    if (!vg->has_uuid) {
        return 0;
    }
    cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_RESOURCE_ASSIGN_UUID,
                            sizeof(struct virtio_gpu_resource_unref));
    if (!cmd) {
        return -ENOMEM;
    }
    ((struct virtio_gpu_resource_unref *)(void *)cmd->page)->resource_id = bo->res_id;
    drm_gem_object_get(&bo->shmem.base);
    vgpu_cmd_send(cmd, uuid_done, bo);
    return 0;
}

/**
 * Make the blob `a` asks for in the context `ctx_id`: an object of its
 * size in whole pages, of shmem pages when it has guest memory, its
 * CREATE_BLOB, and for a mappable blob of host memory alone its MAP_BLOB.
 * One reference, the caller's; NULL with *err set. May sleep.
 */
static struct virtio_gpu_object *blob_create(struct virtio_gpu_device *vg,
                                             const struct drm_virtgpu_resource_create_blob *a,
                                             uint32_t ctx_id, int32_t *err)
{
    struct virtio_gpu_object *bo = (struct virtio_gpu_object *)kzalloc(sizeof(*bo));
    uint64_t size = (a->size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
    uint32_t id;

    if (!bo) {
        *err = -ENOMEM;
        return NULL;
    }
    vgpu_obj_init(vg, bo, size, a->blob_mem == VIRTGPU_BLOB_MEM_HOST3D);
    bo->blob_mem = a->blob_mem;
    bo->blob_flags = a->blob_flags;
    id = vgpu_res_id_get(vg);
    *err = id ? blob_create_cmd(vg, bo, a, ctx_id, id) : -ENOSPC;
    if (id && !bo->res_id) {
        vgpu_res_id_put(vg, id);
    }
    if (*err == 0 && a->blob_mem == VIRTGPU_BLOB_MEM_HOST3D &&
        (a->blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE)) {
        *err = blob_map(vg, bo);
    }
    if (*err == 0 && (a->blob_flags & VIRTGPU_BLOB_FLAG_USE_SHAREABLE)) {
        *err = blob_uuid(vg, bo);
    }
    if (*err == 0 && a->blob_mem == VIRTGPU_BLOB_MEM_HOST3D) {
        *err = drm_gem_create_mmap_offset(&bo->shmem.base);
    }
    if (*err != 0) {
        drm_gem_object_put(&bo->shmem.base);
        return NULL;
    }
    return bo;
}

/**
 * RESOURCE_CREATE_BLOB, Linux's virtio_gpu_resource_create_blob_ioctl: the
 * blob is checked (`blob_verify`), the file's context made under virgl, the
 * blob made in it (`blob_create`), after the commands that make a blob of
 * host memory, attached to the context, and given a handle. EINVAL for
 * a blob the device cannot make, ENODEV for a dead device, or the error of
 * a step. May sleep.
 */
int32_t vgpu_blob_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct virtio_gpu_device *vg = vgpu_device(dev);
    struct drm_virtgpu_resource_create_blob *a = data;
    struct virtio_gpu_object *bo;
    struct vgpu_context *ctx;
    uint32_t handle = 0, ctx_id = 0;
    int guest, host;
    int32_t rc;

    if (vg->dead) {
        return -ENODEV;
    }
    if (blob_verify(vg, a, &guest, &host) != 0) {
        return -EINVAL;
    }
    rc = vgpu_room(vg, 1);
    if (rc != 0) {
        return rc;
    }
    if (vg->has_virgl) {
        rc = vgpu_context_ensure(vg, file);
        if (rc != 0) {
            return rc;
        }
        ctx = file->driver_priv;
        ctx_id = ctx ? ctx->id : 0;
    }
    bo = blob_create(vg, a, ctx_id, &rc);
    if (!bo) {
        return rc;
    }
    rc = vg->has_virgl ? vgpu_context_attach(vg, file, bo) : 0;
    if (rc == 0) {
        rc = drm_gem_handle_create(file, &bo->shmem.base, &handle);
    }
    if (rc == 0) {
        a->res_handle = bo->res_id;
        a->bo_handle = handle;
    }
    drm_gem_object_put(&bo->shmem.base);
    return rc;
}

/* ------------------------------------------------------------------------
 * CONTEXT_INIT
 */

/* The parameters of one CONTEXT_INIT, gathered before any takes effect. */
struct ctx_params {
    uint32_t capset;
    uint32_t rings;
    int rings_set;
    uint64_t mask;
    char name[VGPU_DEBUG_NAME_MAX];
    int name_set;
};

/**
 * Take one parameter of CONTEXT_INIT into `c`, refusing as Linux's
 * virtio_gpu_context_init_ioctl does a capability set the device lacks or
 * past 63, more than 64 rings, and a parameter given twice. 0, -EINVAL, or
 * -EFAULT for a name that cannot be read.
 */
static int32_t ctx_param(struct virtio_gpu_device *vg,
                         const struct drm_virtgpu_context_set_param *p, struct ctx_params *c)
{
    int rc;

    switch (p->param) {
    case VIRTGPU_CONTEXT_PARAM_CAPSET_ID:
        if (p->value > VGPU_MAX_CAPSET_ID || p->value >= 32 ||
            !(vg->capset_mask & (1u << p->value)) || c->capset) {
            return -EINVAL;
        }
        c->capset = (uint32_t)p->value;
        return 0;
    case VIRTGPU_CONTEXT_PARAM_NUM_RINGS:
        if (c->rings_set || p->value > VGPU_MAX_RINGS) {
            return -EINVAL;
        }
        c->rings = (uint32_t)p->value;
        c->rings_set = 1;
        return 0;
    case VIRTGPU_CONTEXT_PARAM_POLL_RINGS_MASK:
        if (c->mask) {
            return -EINVAL;
        }
        c->mask = p->value;
        return 0;
    case VIRTGPU_CONTEXT_PARAM_DEBUG_NAME:
        if (c->name_set) {
            return -EINVAL;
        }
        rc = strncpy_from_user(c->name, (const char __user *)(uintptr_t)p->value,
                               sizeof(c->name) - 1);
        if (rc < 0 && rc != -ENAMETOOLONG) {
            return rc;
        }
        c->name[sizeof(c->name) - 1] = 0;
        c->name_set = 1;
        return 0;
    default:
        return -EINVAL;
    }
}

/**
 * CONTEXT_INIT, Linux's virtio_gpu_context_init_ioctl: up to four
 * parameters, the capability set, the number of rings, the mask of rings
 * whose fences send an event, and the context's name, then the context
 * created with them. EINVAL without context initialization or virgl, for
 * more than four parameters, one refused (`ctx_param`) or a poll mask past
 * the rings; EEXIST once the context exists; EFAULT; ENOMEM; ENODEV. The
 * parameters are read from the caller first, and installed and the context
 * created under the context's lock, so that of two threads that pass the
 * first look the second, which waits there, finds the context created and
 * fails with EEXIST, as Linux's context_lock makes it.
 */
int32_t vgpu_context_init_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct virtio_gpu_device *vg = vgpu_device(dev);
    struct drm_virtgpu_context_init *a = data;
    struct drm_virtgpu_context_set_param p[VGPU_CONTEXT_PARAMS];
    struct vgpu_context *ctx = file->driver_priv;
    struct ctx_params c;
    uint32_t i;
    int32_t rc;

    if (!vg->has_context_init || !vg->has_virgl || a->num_params > VGPU_CONTEXT_PARAMS) {
        return -EINVAL;
    }
    if (vg->dead) {
        return -ENODEV;
    }
    if (a->num_params && copy_from_user(p, (const void __user *)(uintptr_t)a->ctx_set_params,
                                        a->num_params * sizeof(p[0])) != 0) {
        return -EFAULT;
    }
    if (!ctx) {
        return -EINVAL;
    }
    if (ctx->created) {
        return -EEXIST;
    }
    k_memset(&c, 0, sizeof(c));
    for (i = 0; i < a->num_params; i++) {
        rc = ctx_param(vg, &p[i], &c);
        if (rc != 0) {
            return rc;
        }
    }
    if (c.rings < 64 && (c.mask >> c.rings) != 0) {
        return -EINVAL;
    }
    mutex_lock(&ctx->lock);
    if (ctx->created) {
        mutex_unlock(&ctx->lock);
        return -EEXIST;
    }
    ctx->context_init = c.capset;
    if (c.rings_set) {
        ctx->base_fence_ctx = dma_fence_context_alloc(c.rings);
        ctx->num_rings = c.rings;
    }
    ctx->ring_mask = c.mask;
    if (c.name_set) {
        k_memcpy(ctx->debug_name, c.name, sizeof(ctx->debug_name));
        ctx->explicit_debug_name = 1;
    }
    rc = vgpu_context_create(vg, ctx);
    mutex_unlock(&ctx->lock);
    return rc;
}
