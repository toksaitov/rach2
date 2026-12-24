/* virtio_gpu_3d.c: virgl capability sets, per-file contexts and transfers. */
#include "virtio_gpu.h"
#include "../dmabuf/dmabuf.h"
#include "../klog.h"
#include "../lib/kerrno.h"
#include "../lib/kstring.h"
#include "../mm/kheap.h"
#include "../mm/paging.h"
#include "../mm/usercopy.h"
#include "../proc/process.h"
#include "../virtio/vgpushm.h"
#ifdef RACH2_VGPU_PROFILE
#include "../rtc.h"
#endif

/** Copy one page of a submission into DMA memory. May fault and sleep. */
static int32_t payload_copy(struct virtio_gpu_cmd *cmd, void *page, uint64_t user, uint32_t bytes)
{
#ifdef RACH2_VGPU_PROFILE
    int64_t start = rtc_monotonic_ns();
#endif
    int32_t rc = copy_from_user(page, (const void __user *)(uintptr_t)user, bytes);

#ifdef RACH2_VGPU_PROFILE
    cmd->copy_ns += rtc_monotonic_ns() - start;
    if (!rc) {
        cmd->payload_bytes += bytes;
    }
#else
    (void)cmd;
#endif
    return rc;
}

/** The pages of a payload of `bytes` that may go a page each in one chain
 * of `cmd`'s queue, at *room: its `max_chain` less the header and, unless
 * the device writes the payload (`response`), which takes the place of
 * the answer in the command's page, the inline answer. -ENOMEM where the
 * bytes each way, the header's and the inline answer's among them, pass
 * the queue's `max_bytes`, the most the device reads or writes in one
 * command, which the shared region's device sets at its offer; -ENODEV for
 * a dead device; else 0. */
static int32_t payload_room(struct virtio_gpu_cmd *cmd, uint32_t bytes, int response,
                            uint32_t *room)
{
    uint64_t out = cmd->sg[0].len + (response ? 0 : (uint64_t)bytes);
    uint64_t in = response ? (uint64_t)bytes : PAGE_SIZE - VIRTIO_GPU_RESP_OFF;
    uint32_t fixed = response ? 1 : 2, chain, most;
    int32_t rc = vgpu_queue_bounds(cmd, &chain, &most);

    if (rc) {
        return rc;
    }
    if (most != 0 && (out > most || in > most)) {
        return -ENOMEM;
    }
    *room = chain > fixed ? chain - fixed : 0;
    return 0;
}

/** A run of `want` pages for `cmd`'s payload, at once or after a wait
 * (`wait`) for the pages started commands hold: frames of any memory
 * while *frames is set and the transport gives them (`virtio_dma_frames`),
 * *page NULL, which the kernel reaches through `kmap_cpu`; else from the
 * DMA pool, mapped at *page, *frames cleared. The device's address in
 * *addr. 0, -ENOMEM, or -ENODEV for a device that died. May sleep. */
static int32_t payload_take(struct virtio_gpu_cmd *cmd, uint32_t want, int wait, int *frames,
                            uint8_t **page, uint64_t *addr)
{
    int32_t rc;

    if (*frames) {
        *page = NULL;
        rc = wait ? vgpu_dma_frames_wait(cmd->vg, want, addr)
                  : virtio_dma_frames(cmd->vg->vdev, want, addr);
        if (rc != -ENODEV || cmd->vg->dead) {
            return rc != 0 && cmd->vg->dead ? -ENODEV : rc;
        }
        *frames = 0;
    }
    *page = wait ? (uint8_t *)vgpu_dma_alloc_wait(cmd->vg, want * PAGE_SIZE, addr)
                 : (uint8_t *)virtio_dma_alloc(cmd->vg->vdev, want * PAGE_SIZE, addr);
    return *page ? 0 : cmd->vg->dead ? -ENODEV : -ENOMEM;
}

/** A run of `*pages` pages for `cmd`'s payload (`payload_take`): at once
 * where the transport has one free; else, unless *waited says this
 * payload has waited in vain already, after a wait for the pages started
 * commands hold; else the longest shorter run the transport has free,
 * halving, its pages in *pages. 0, or -ENOMEM when not even a page is
 * free, or -ENODEV. May sleep. */
static int32_t payload_run(struct virtio_gpu_cmd *cmd, uint32_t *pages, int *waited, int *frames,
                           uint8_t **page, uint64_t *addr)
{
    uint32_t want = *pages;
    int32_t rc = payload_take(cmd, want, 0, frames, page, addr);

    if (rc == -ENOMEM && !*waited) {
        rc = payload_take(cmd, want, 1, frames, page, addr);
        *waited = rc != 0;
    }
    while (rc == -ENOMEM && want > 1) {
        want /= 2;
        rc = payload_take(cmd, want, 0, frames, page, addr);
    }
    *pages = want;
    return rc;
}

/** Take the `n` pages of a payload into `cmd->payload`, in runs that
 * follow each other in the device's addresses, one descriptor each,
 * within the `room` descriptors one chain leaves them: a page each while
 * the pages left fit the descriptors left, else runs of the fewest pages
 * that keep them within. Where the transport has no free run that long,
 * even after a wait, a shorter one is taken (`payload_run`) and the rest
 * sized again on the descriptors left, so that scattered free frames
 * carry a payload as far as the chain's descriptors reach, as Linux's
 * vmalloc'd copy of a submission takes scattered pages. A payload the
 * device reads (`frames`) takes frames of any memory where the transport
 * gives them (`virtio_dma_frames`), each page's `page` NULL; else, and
 * for one the device writes, the DMA pool's mapped memory. 0; -ENOMEM
 * where the pages left outrun what the descriptors left carry in runs of
 * the largest the transport gives (`dma_max`: a page alone, or the shared
 * region's 64 MiB; virtio-pci's runs have no bound but the memory's) or
 * the memory has not a page free; -ENODEV for a device that died. The
 * runs taken stay `cmd`'s to free. May sleep. */
static int32_t payload_runs(struct virtio_gpu_cmd *cmd, uint32_t n, uint32_t room, int frames)
{
    uint32_t most = cmd->vg->vdev->dma_max / PAGE_SIZE, i, k, here, left;
    int waited = 0;
    int32_t rc;
    uint8_t *run;
    uint64_t addr;

    if (most == 0) {
        most = 1;
    }
    for (i = 0; i < n; i += here) {
        left = n - i;
        if (room == 0 || left / room + (left % room != 0) > most) {
            return -ENOMEM;
        }
        if (cmd->vg->dead) {
            return -ENODEV;
        }
        here = left / room + (left % room != 0);
        rc = payload_run(cmd, &here, &waited, &frames, &run, &addr);
        if (rc) {
            return rc;
        }
        for (k = 0; k < here; k++) {
            cmd->payload[i + k].page = run ? run + k * PAGE_SIZE : NULL;
            cmd->payload[i + k].addr = addr + (uint64_t)k * PAGE_SIZE;
        }
        cmd->payload[i].pages = here;
        cmd->npayload = i + here;
        room--;
    }
    return 0;
}

/** Copy `bytes` of the user's `user` into the payload page `p`: straight
 * into its mapping, or for a frame the kernel does not map (`page` NULL)
 * through `*bounce`, a page allocated at the first such copy, and the
 * processor's own mapping of the frame (`kmap_cpu`), since the user's
 * copy may fault and sleep where that mapping may not. 0, -EFAULT or
 * -ENOMEM. May fault and sleep. */
static int32_t payload_page_fill(struct virtio_gpu_cmd *cmd, const struct vgpu_dma_page *p,
                                 uint8_t **bounce, uint64_t user, uint32_t bytes)
{
    uint32_t flags;
    void *to;

    if (p->page) {
        return payload_copy(cmd, p->page, user, bytes) ? -EFAULT : 0;
    }
    if (!*bounce) {
        *bounce = kmalloc(PAGE_SIZE);
        if (!*bounce) {
            return -ENOMEM;
        }
    }
    if (payload_copy(cmd, *bounce, user, bytes)) {
        return -EFAULT;
    }
    to = kmap_cpu((uintptr_t)p->addr, &flags);
    k_memcpy(to, *bounce, bytes);
    kunmap_cpu(to, flags);
    return 0;
}

/** Fill the `n` segments of a payload of `bytes` after `sg`'s header, a
 * page each, from the user's `user` unless the device writes it
 * (`response`); adjacent pages of a run become one descriptor at the send.
 * 0, -EFAULT, or -ENOMEM for a bounce page (`payload_page_fill`). May
 * fault and sleep. */
static int32_t payload_fill(struct virtio_gpu_cmd *cmd, struct virtio_sg *sg, uint32_t n,
                            uint64_t user, uint32_t bytes, int response)
{
    uint32_t i, left = bytes, off = 0, here;
    uint8_t *bounce = NULL;
    int32_t rc = 0;

    for (i = 0; i < n && !rc; i++) {
        here = left < PAGE_SIZE ? left : PAGE_SIZE;
        if (!response) {
            rc = payload_page_fill(cmd, &cmd->payload[i], &bounce, user + off, here);
        }
        sg[i + 1].addr = cmd->payload[i].addr;
        sg[i + 1].len = here;
        left -= here;
        off += here;
    }
    kfree(bounce);
    return rc;
}

/** Give `cmd` its payload of `n` pages, `bytes`, whole in its one chain:
 * a page each while they fit, else in runs (`payload_runs`), the chain
 * judged whole as `cmd_submit` judges it. 0 or -errno, as
 * `vgpu_cmd_payload` gives them. May sleep. */
static int32_t payload_chain(struct virtio_gpu_cmd *cmd, uint64_t user, uint32_t bytes, uint32_t n,
                             int response)
{
    uint32_t room;
    struct virtio_sg *sg;
    int32_t rc;
    int fits;

    rc = payload_room(cmd, bytes, response, &room);
    if (rc) {
        return rc;
    }
    if ((uint64_t)n * sizeof(*cmd->payload) > (uint64_t)(size_t)-1 / 2) {
        return -ENOMEM;
    }
    cmd->payload = kzalloc(n * sizeof(*cmd->payload));
    sg = kzalloc((n + 2) * sizeof(*sg));
    if (!cmd->payload || !sg) {
        kfree(sg);
        return -ENOMEM;
    }
    sg[0] = cmd->sg[0];
    cmd->segments = sg;
    rc = payload_runs(cmd, n, room, !response);
    if (!rc) {
        rc = payload_fill(cmd, sg, n, user, bytes, response);
    }
    if (rc) {
        return rc;
    }
    if (response) {
        cmd->response_size = bytes;
        cmd->nin = n;
    } else {
        cmd->nout = n + 1;
        /* The answer's segment, as cmd_submit sets it. */
        sg[n + 1].addr = cmd->addr + VIRTIO_GPU_RESP_OFF;
        sg[n + 1].len = PAGE_SIZE - VIRTIO_GPU_RESP_OFF;
    }
    /* The runs keep the chain within both bounds; this is the send's check. */
    fits = vgpu_chain_fits(cmd);
    return fits < 0 ? fits : fits ? 0 : -ENOMEM;
}

/* The pages of one run of a part of a stream sent in parts. */
#define VGPU_PART_RUN 16u

/** The bytes of a command stream one VGS_CMD_PART of `cmd`'s queue carries,
 * in *each, whole
 * pages: a run of VGPU_PART_RUN pages for each descriptor its chain leaves
 * after the part's request and the answer, within the queue's `max_bytes`
 * less the request. Runs so short come from a heap whose free pages are
 * scattered, and the parts' pages go back to the heap as the device
 * answers each, so that a stream of any length passes through a heap of a
 * few MiB. 0 bytes for a queue that leaves no room. 0, or -ENODEV for a dead
 * device. */
static int32_t part_bytes(struct virtio_gpu_cmd *cmd, uint32_t *each)
{
    uint32_t req = (uint32_t)(sizeof(struct virtio_gpu_ctrl_hdr) + sizeof(struct vgs_part));
    uint32_t chain, bound;
    uint64_t n, most;
    int32_t rc = vgpu_queue_bounds(cmd, &chain, &bound);

    if (rc) {
        return rc;
    }
    n = chain > 2 ? (uint64_t)(chain - 2) * VGPU_PART_RUN * PAGE_SIZE : 0;
    if (bound != 0) {
        most = bound > req ? (bound - req) & ~(uint64_t)(PAGE_SIZE - 1) : 0;
        if (most < n) {
            n = most;
        }
    }
    *each = (uint32_t)n;
    return 0;
}

/** Send the stream of `bytes` at the user's `user` that SUBMIT_3D `cmd`
 * carries ahead of it in VGS_CMD_PART commands of `each` bytes, unfenced,
 * each started as it is filled and freed at its answer, and mark `cmd` to
 * take its stream from them (VGS_FLAG_JOINED). `cmd` holds the device's
 * `join_lock` from the first part until it is started or freed, so that no
 * other stream's parts come between, and each part waits for room as any
 * sender does (`vgpu_room`). 0; -EINTR at SIGKILL; or the error of a
 * part's payload, after which the parts sent are dropped by the device at
 * the next stream. May sleep. */
static int32_t payload_joined(struct virtio_gpu_cmd *cmd, uint64_t user, uint32_t bytes,
                              uint32_t each)
{
    struct virtio_gpu_device *vg = cmd->vg;
    struct virtio_gpu_ctrl_hdr *hdr = (struct virtio_gpu_ctrl_hdr *)(void *)cmd->page;
    struct virtio_gpu_cmd *part;
    struct vgs_part *p;
    uint32_t off, here;
    int32_t rc;

    if (mutex_lock_killable(&vg->join_lock)) {
        return -EINTR;
    }
    cmd->joined = 1;
    for (off = 0; off < bytes; off += here) {
        here = bytes - off < each ? bytes - off : each;
        rc = vgpu_room(vg, 1);
        if (rc) {
            return rc;
        }
        part = vgpu_cmd_new_wait(vg, vg->ctrlq, VGS_CMD_PART,
                                 (uint32_t)(sizeof(*hdr) + sizeof(struct vgs_part)));
        if (!part) {
            return vg->dead ? -ENODEV : -ENOMEM;
        }
        vgpu_cmd_unfence(part);
        ((struct virtio_gpu_ctrl_hdr *)(void *)part->page)->ctx_id = hdr->ctx_id;
        p = (struct vgs_part *)(void *)(part->page + sizeof(*hdr));
        p->offset = off;
        p->total = bytes;
        rc = payload_chain(part, user + off, here, here / PAGE_SIZE + (here % PAGE_SIZE != 0), 0);
        if (rc) {
            vgpu_cmd_free(part);
            return rc;
        }
        vgpu_cmd_send(part, NULL, NULL);
    }
    hdr->flags |= VGS_FLAG_JOINED;
    return 0;
}

/** Allocate payload pages and their scatter list before submitting a command.
 * A payload of any size goes to the device, as Linux's
 * `virtio_gpu_queue_fenced_ctrl_buffer` sends a submission of any size as
 * one scatter list. Whole in the one command where one chain carries it:
 * its pages go a page each while they fit one chain of the queue, and in
 * runs of pages that follow each other otherwise, as many as the chain's
 * descriptors hold (`payload_runs`), which a transport that gives such
 * runs (`dma_max`) can carry: virtio-pci's of any length, consecutive
 * frames, the shared region's up to 64 MiB of its heap. The chain is
 * judged whole before it is sent, as `cmd_submit` judges it. On a shared
 * region whose device joins parts (VGS_TF_PARTS), a SUBMIT_3D's stream
 * longer than one part goes ahead of it in parts, since the heap, a few
 * MiB, holds no longer stream at once: here it is only noted, and
 * `vgpu_cmd_parts` sends it once the sender has waited for every fence
 * its submission depends on. ENOMEM where the bytes pass what the device
 * takes in one command (`payload_room`), the runs would pass what the
 * chain's descriptors carry, or the memory has not a page, as Linux
 * answers ENOMEM when it cannot allocate the copy; EFAULT for a bad
 * pointer; ENODEV for every command of a dead device, whose queues are
 * freed, a device that dies while an allocation sleeps among them.
 * Process context. */
int32_t vgpu_cmd_payload(struct virtio_gpu_cmd *cmd, uint64_t user, uint32_t bytes, int response)
{
    uint32_t n, each;
    int32_t rc;

    n = bytes / PAGE_SIZE + (bytes % PAGE_SIZE != 0);
    if (!n) {
        return 0;
    }
    rc = part_bytes(cmd, &each);
    if (rc) {
        return rc;
    }
    if (!response && cmd->vg->vdev->parts && each != 0 && bytes > each &&
        ((struct virtio_gpu_ctrl_hdr *)(void *)cmd->page)->type == VIRTIO_GPU_CMD_SUBMIT_3D) {
        cmd->stream_user = user;
        cmd->stream_bytes = bytes;
        return 0;
    }
    return payload_chain(cmd, user, bytes, n, response);
}

/** Send the parts of the stream noted for `cmd` (`payload_joined`), as
 * virtio_gpu.h says. Process context. */
int32_t vgpu_cmd_parts(struct virtio_gpu_cmd *cmd)
{
    uint32_t each;
    int32_t rc;

    if (!cmd->stream_bytes) {
        return 0;
    }
    rc = part_bytes(cmd, &each);
    if (rc) {
        return rc;
    }
    if (each == 0) {
        return -ENOMEM;
    }
    return payload_joined(cmd, cmd->stream_user, cmd->stream_bytes, each);
}

/** Copy a completed capset payload into `to`; return 0 or EIO. */
int32_t vgpu_caps_copy(struct virtio_gpu_cmd *cmd, unsigned char *to, uint32_t bytes)
{
    uint32_t off = sizeof(struct virtio_gpu_ctrl_hdr), here, page;

    if (cmd->response_len < off || bytes > cmd->response_len - off) {
        return -EIO;
    }
    while (bytes) {
        page = off / PAGE_SIZE;
        here = PAGE_SIZE - off % PAGE_SIZE;
        if (here > bytes) {
            here = bytes;
        }
        k_memcpy(to, (char *)cmd->payload[page].page + off % PAGE_SIZE, here);
        to += here;
        off += here;
        bytes -= here;
    }
    return 0;
}

void vgpu_caps_cache_free(struct virtio_gpu_device *vg)
{
    struct vgpu_caps_cache *c;

    while ((c = vg->caps_cache) != NULL) {
        vg->caps_cache = c->next;
        kfree(c);
    }
}

/** The cached set `id` of `version`, or with none `add`, put in the cache,
 * or NULL. An entry stays until the device's release. */
static struct vgpu_caps_cache *vgpu_caps_cached(struct virtio_gpu_device *vg, uint32_t id,
                                                uint32_t version, struct vgpu_caps_cache *add)
{
    uint32_t flags = spin_lock_irqsave(&vg->lock);
    struct vgpu_caps_cache *c;

    for (c = vg->caps_cache; c && (c->id != id || c->version != version); c = c->next) {
    }
    if (!c && add) {
        add->next = vg->caps_cache;
        vg->caps_cache = add;
        c = add;
    }
    spin_unlock_irqrestore(&vg->lock, flags);
    return c;
}

/**
 * Read set `id` of `version`, `size` bytes, from the host into a new cache
 * entry, or find the entry another process added while this one waited.
 * Returns 0 with *out set, or -errno.
 */
static int32_t vgpu_caps_fetch(struct virtio_gpu_device *vg, uint32_t id, uint32_t version,
                               uint32_t size, struct vgpu_caps_cache **out)
{
    struct virtio_gpu_get_capset *req;
    struct virtio_gpu_cmd *cmd;
    struct vgpu_caps_cache *c, *other;
    int32_t rc;

    c = kzalloc(sizeof(*c) + size);
    if (!c) {
        return -ENOMEM;
    }
    c->id = id;
    c->version = version;
    c->size = size;
    c->data = (unsigned char *)(c + 1);
    cmd = vgpu_cmd_new(vg, vg->ctrlq, VIRTIO_GPU_CMD_GET_CAPSET, sizeof(*req));
    if (!cmd) {
        kfree(c);
        return -ENOMEM;
    }
    req = (struct virtio_gpu_get_capset *)(void *)cmd->page;
    req->id = id;
    req->version = version;
    rc = vgpu_cmd_payload(cmd, 0, size + sizeof(req->hdr), 1);
    if (rc) {
        vgpu_cmd_free(cmd);
        kfree(c);
        return rc;
    }
    rc = vgpu_cmd_send_wait(cmd, NULL, 0);
    if (rc == -ETIMEDOUT) {
        kfree(c);
        return -EBUSY;
    }
    if (!rc) {
        rc =
            cmd->resp_type == VIRTIO_GPU_RESP_OK_CAPSET ? vgpu_caps_copy(cmd, c->data, size) : -EIO;
    }
    vgpu_cmd_free(cmd);
    if (rc) {
        kfree(c);
        return rc;
    }
    other = vgpu_caps_cached(vg, id, version, c);
    if (other != c) {
        kfree(c);
    }
    *out = other;
    return 0;
}

/**
 * Read every advertised capset description after DRIVER_OK; return 0 or
 * -errno.
 */
int32_t vgpu_capsets_read(struct virtio_gpu_device *vg)
{
    struct virtio_gpu_cmd *cmd;
    struct virtio_gpu_capset_info info;
    uint32_t i;
    int32_t rc;

    if (!vg->has_virgl || !vg->num_capsets) {
        vg->num_capsets = 0;
        return 0;
    }
    if ((uint64_t)vg->num_capsets * sizeof(*vg->capsets) > (uint64_t)(size_t)-1) {
        return -ENOMEM;
    }
    vg->capsets = kzalloc((size_t)vg->num_capsets * sizeof(*vg->capsets));
    if (!vg->capsets) {
        return -ENOMEM;
    }
    for (i = 0; i < vg->num_capsets; i++) {
        cmd = vgpu_cmd_new(vg, vg->ctrlq, VIRTIO_GPU_CMD_GET_CAPSET_INFO,
                           sizeof(struct virtio_gpu_get_capset_info));
        if (!cmd) {
            return -ENOMEM;
        }
        ((struct virtio_gpu_get_capset_info *)(void *)cmd->page)->index = i;
        rc = vgpu_cmd_send_wait(cmd, &info, sizeof(info));
        if (rc) {
            return rc;
        }
        if (info.hdr.type != VIRTIO_GPU_RESP_OK_CAPSET_INFO || !info.id || !info.size ||
            info.size > 0xffffffffu - sizeof(info.hdr) ||
            (info.id < 32 && (vg->capset_mask & (1u << info.id)))) {
            return -EIO;
        }
        vg->capsets[i].id = info.id;
        vg->capsets[i].version = info.version;
        vg->capsets[i].size = info.size;
        if (info.id < 32) {
            vg->capset_mask |= 1u << info.id;
        }
    }
    return 0;
}

/**
 * Read a supported capset version, copying the smaller of user and host
 * sizes. The host is asked once for each set and version; later calls get
 * the same bytes, as under Linux.
 */
int32_t vgpu_get_caps_ioctl(struct drm_device *dev, void *data, struct drm_file *file)
{
    struct virtio_gpu_device *vg = vgpu_device(dev);
    struct drm_virtgpu_get_caps *args = data;
    struct vgpu_caps_cache *c;
    uint32_t i, size, copy;
    int32_t rc;

    (void)file;
    if (vg->dead) {
        return -ENODEV;
    }
    if (!vg->num_capsets) {
        return -ENOSYS;
    }
    if (!args->size) {
        return -EINVAL;
    }
    for (i = 0; i < vg->num_capsets; i++) {
        if (vg->capsets[i].id == args->cap_set_id && vg->capsets[i].version >= args->cap_set_ver) {
            break;
        }
    }
    if (i == vg->num_capsets) {
        return -EINVAL;
    }
    size = vg->capsets[i].size;
    copy = args->size < size ? args->size : size;
    c = vgpu_caps_cached(vg, args->cap_set_id, args->cap_set_ver, NULL);
    if (!c) {
        rc = vgpu_caps_fetch(vg, args->cap_set_id, args->cap_set_ver, size, &c);
        if (rc) {
            return rc;
        }
    }
    if (copy_to_user((void __user *)(uintptr_t)args->addr, c->data, copy)) {
        return -EFAULT;
    }
    return 0;
}

/** Whether a context of `vg` has the id `id`. Under `attach_lock`. */
static int context_id_taken(const struct virtio_gpu_device *vg, uint32_t id)
{
    const struct vgpu_context *ctx;

    for (ctx = vg->contexts; ctx && ctx->id != id; ctx = ctx->next) {
    }
    return ctx != NULL;
}

/** Allocate a lazy context record for an open file, with the lowest id no
 * context has; return 0 or -errno. */
int32_t vgpu_context_open(struct virtio_gpu_device *vg, struct drm_file *file)
{
    struct vgpu_context *ctx;
    uint32_t id = 1;

    if (vg->dead) {
        return -ENODEV;
    }
    if (!vg->has_virgl || file->driver_priv) {
        return 0;
    }
    ctx = kzalloc(sizeof(*ctx));
    if (!ctx) {
        return -ENOMEM;
    }
    mutex_init(&ctx->lock, "vgpu_context");
    mutex_lock(&vg->attach_lock);
    while (id != 0 && context_id_taken(vg, id)) {
        id++;
    }
    if (id != 0) {
        ctx->id = id;
        ctx->next = vg->contexts;
        vg->contexts = ctx;
        file->driver_priv = ctx;
    }
    mutex_unlock(&vg->attach_lock);
    if (id == 0) {
        kfree(ctx);
        return -ENOSPC;
    }
    return 0;
}

/**
 * Queue `ctx`'s CTX_CREATE unless it is created, with the capability set
 * CONTEXT_INIT gave, else the device's default set, and the name it gave,
 * an empty one included, else the calling thread's, as Linux's
 * virtio_gpu_create_context_locked keeps the name's presence apart from
 * its contents with explicit_debug_name (virtgpu_ioctl.c:42-60 and
 * 655-667 in 6.12.115). The caller holds `ctx->lock`, which keeps a second
 * thread of the file from sending its own while this one sleeps for the
 * command's pages. 0, -ENOMEM, or -ENODEV when the device has died; no
 * fence wait.
 */
int32_t vgpu_context_create(struct virtio_gpu_device *vg, struct vgpu_context *ctx)
{
    struct virtio_gpu_cmd *cmd;
    struct virtio_gpu_ctx_create *req;
    const char *name;

    if (ctx->created) {
        return 0;
    }
    if (vg->dead) {
        return -ENODEV;
    }
    cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_CTX_CREATE, sizeof(*req));
    if (!cmd) {
        return vg->dead ? -ENODEV : -ENOMEM;
    }
    req = (struct virtio_gpu_ctx_create *)(void *)cmd->page;
    req->hdr.ctx_id = ctx->id;
    req->context_init = ctx->context_init;
    name = ctx->explicit_debug_name ? ctx->debug_name : current_proc ? current_proc->comm : "";
    req->nlen = (uint32_t)k_strlen(name);
    k_memcpy(req->debug_name, name, req->nlen);
    vgpu_cmd_send(cmd, NULL, NULL);
    ctx->created = 1;
    return 0;
}

/**
 * Create the file's context on its first use (`vgpu_context_create`),
 * under its lock, as Linux's virtio_gpu_create_context; 0 or -errno
 * without a fence wait. May sleep.
 */
int32_t vgpu_context_ensure(struct virtio_gpu_device *vg, struct drm_file *file)
{
    struct vgpu_context *ctx;
    int32_t rc = vgpu_context_open(vg, file);

    if (rc) {
        return rc;
    }
    ctx = file->driver_priv;
    if (!ctx || ctx->created) {
        return 0;
    }
    mutex_lock(&ctx->lock);
    rc = vgpu_context_create(vg, ctx);
    mutex_unlock(&ctx->lock);
    return rc;
}

/** Take attachment `a` off its context's list and its object's, and free
 * it. Under `attach_lock`. */
static void attachment_free(struct vgpu_attachment *a)
{
    struct vgpu_attachment **p;

    *a->ctx_pprev = a->ctx_next;
    if (a->ctx_next) {
        a->ctx_next->ctx_pprev = a->ctx_pprev;
    }
    for (p = &a->bo->attached; *p && *p != a; p = &(*p)->bo_next) {
    }
    if (*p) {
        *p = a->bo_next;
    }
    kfree(a);
}

/**
 * Destroy a closing file's context in queue order and free its attachment
 * records, once the commands in flight leave room (`vgpu_room`). The
 * CTX_DESTROY is queued in the hold of `attach_lock` that gives the id back,
 * so that the CTX_CREATE of the next context with it comes after. A close
 * asleep with the record held (`holds`) frees it when it wakes. May sleep.
 */
void vgpu_context_close(struct drm_device *dev, struct drm_file *file)
{
    struct virtio_gpu_device *vg = vgpu_device(dev);
    struct vgpu_context *ctx = file->driver_priv, **p;
    struct virtio_gpu_cmd *cmd = NULL;
    struct vgpu_attachment *a;
    int last;

    if (!ctx) {
        return;
    }
    (void)vgpu_room(vg, 0);
    if (ctx->created && !vg->dead) {
        cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_CTX_DESTROY,
                                sizeof(struct virtio_gpu_ctrl_hdr));
        if (cmd) {
            ((struct virtio_gpu_ctrl_hdr *)(void *)cmd->page)->ctx_id = ctx->id;
        } else if (!vg->dead) {
            klog(KLOG_WARN, "virtio_gpu", "context %u: no memory for CTX_DESTROY; reset",
                 (unsigned)ctx->id);
            vgpu_lose(vg);
        }
    }
    mutex_lock(&vg->attach_lock);
    for (p = &vg->contexts; *p && *p != ctx; p = &(*p)->next) {
    }
    if (*p) {
        *p = ctx->next;
    }
    while ((a = ctx->attached) != NULL) {
        attachment_free(a);
    }
    file->driver_priv = NULL;
    if (cmd) {
        vgpu_cmd_send_quiet(cmd, NULL, NULL);
    }
    ctx->closed = 1;
    last = ctx->holds == 0;
    mutex_unlock(&vg->attach_lock);
    if (last) {
        kfree(ctx);
    }
    vgpu_kick(vg);
    vgpu_reap(vg);
}

/** `bo`'s attachment to `ctx`, or NULL. Under `attach_lock`. */
static struct vgpu_attachment *vgpu_context_attached(const struct vgpu_context *ctx,
                                                     const struct virtio_gpu_object *bo)
{
    struct vgpu_attachment *a;

    for (a = bo->attached; a; a = a->bo_next) {
        if (a->ctx == ctx) {
            return a;
        }
    }
    return NULL;
}

/** Whether `bo` is attached to `ctx`. */
static int context_has(struct virtio_gpu_device *vg, const struct vgpu_context *ctx,
                       const struct virtio_gpu_object *bo)
{
    int has;

    mutex_lock(&vg->attach_lock);
    has = vgpu_context_attached(ctx, bo) != NULL;
    mutex_unlock(&vg->attach_lock);
    return has;
}

/**
 * Attach a buffer to the file's context once; borrow the buffer until its
 * detach. The command's allocation may sleep, and another thread of the
 * file may attach the buffer meanwhile, so the list is read again after
 * it, in the hold of `attach_lock` that queues the CTX_ATTACH_RESOURCE:
 * whoever finds the buffer attached sends its own command after that one.
 * 0, -ENOMEM, or -ENODEV without a created context or a live device.
 */
int32_t vgpu_context_attach(struct virtio_gpu_device *vg, struct drm_file *file,
                            struct virtio_gpu_object *bo)
{
    struct virtio_gpu_cmd *cmd;
    struct virtio_gpu_resource_unref *req;
    struct vgpu_context *ctx = file->driver_priv;
    struct vgpu_attachment *a;
    int has, dead;

    if (vg->dead || !bo->res_id || !ctx || !ctx->created) {
        return -ENODEV;
    }
    if (context_has(vg, ctx, bo)) {
        return 0;
    }
    a = kzalloc(sizeof(*a));
    if (!a) {
        return -ENOMEM;
    }
    cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, sizeof(*req));
    if (!cmd) {
        kfree(a);
        return vg->dead ? -ENODEV : -ENOMEM;
    }
    a->ctx = ctx;
    a->bo = bo;
    req = (struct virtio_gpu_resource_unref *)(void *)cmd->page;
    req->hdr.ctx_id = ctx->id;
    req->resource_id = bo->res_id;
    mutex_lock(&vg->attach_lock);
    has = vgpu_context_attached(ctx, bo) != NULL;
    dead = vg->dead;
    if (!has && !dead) {
        a->ctx_next = ctx->attached;
        if (a->ctx_next) {
            a->ctx_next->ctx_pprev = &a->ctx_next;
        }
        a->ctx_pprev = &ctx->attached;
        ctx->attached = a;
        a->bo_next = bo->attached;
        bo->attached = a;
        vgpu_cmd_send_quiet(cmd, NULL, NULL);
    }
    mutex_unlock(&vg->attach_lock);
    if (has || dead) {
        kfree(a);
        vgpu_cmd_free(cmd);
        return has ? 0 : -ENODEV;
    }
    vgpu_kick(vg);
    return 0;
}

/** The host has detached the resource, or a reset has answered the DETACH
 * with none: drop the reference it held on the object, whose last goes to
 * the worker, which sends its UNREF (`vgpu_obj_put_answered`). The count of
 * DETACHes in flight drops after, so that a sender that waits for memory
 * finds the DETACH or the object. */
static void detach_done(struct virtio_gpu_cmd *cmd)
{
    struct virtio_gpu_device *vg = cmd->vg;
    uint32_t flags;

    vgpu_obj_put_answered((struct drm_gem_object *)cmd->arg);
    flags = spin_lock_irqsave(&vg->lock);
    vg->detaches--;
    spin_unlock_irqrestore(&vg->lock, flags);
}

/** Whether `file` holds a handle to `obj` other than the one it is letting
 * go of, which is still on the object's list while its `close` hook runs. */
static int file_keeps_handle(struct drm_gem_object *obj, struct drm_file *file)
{
    struct drm_handle *h;
    uint32_t flags = spin_lock_irqsave(&obj->dev->object_lock);
    int n = 0;

    for (h = obj->handles; h && n < 2; h = h->obj_next) {
        n += h->file == file;
    }
    spin_unlock_irqrestore(&obj->dev->object_lock, flags);
    return n > 1;
}

/**
 * Detach the object's resource from the context of `file`, which lets go of
 * its last handle to it, as Linux's virtio_gpu_gem_object_close: so that
 * the host's work after a submission waits on this DETACH, as on Linux,
 * and the resource leaves the context as soon as the file is done with it.
 * The queued DETACH holds a reference on the object until its answer
 * (`detach_done`), so that the UNREF follows it. A program's exit closes
 * every handle at once, so the close first waits for room (`vgpu_room`),
 * as the free does. The wait and the command's allocation may sleep, so
 * the context is held across them (`holds`) and the file's handles and the
 * attachment looked up again after: a context closed meanwhile has sent its
 * CTX_DESTROY, a reset has forgotten every attachment, and a handle the
 * file got meanwhile, by another thread's GEM_OPEN or PRIME import, found
 * the attachment in its `open` hook and uses it, so none sends the DETACH.
 * Without memory for the command, the attachment stays until the UNREF or
 * the CTX_DESTROY drops it on the host. A close that sends nothing drops
 * the DETACH's reference at once, never the last, since the handle still
 * holds one. The DETACH goes without a fence, as Linux's: QEMU makes a GL
 * fence for each fenced command, some 70 us under WSL's d3d12, and answers
 * it only at its next poll of virgl's fences. May sleep.
 */
void vgpu_obj_close(struct drm_gem_object *obj, struct drm_file *file)
{
    struct virtio_gpu_device *vg = vgpu_device(obj->dev);
    struct virtio_gpu_object *bo = vgpu_bo(obj);
    struct vgpu_context *ctx = file->driver_priv;
    struct virtio_gpu_resource_unref *req;
    struct vgpu_attachment *a;
    struct virtio_gpu_cmd *cmd;
    uint32_t flags;
    int last;

    if (!vg->has_virgl || !ctx || vg->dead) {
        return;
    }
    mutex_lock(&vg->attach_lock);
    a = file_keeps_handle(obj, file) ? NULL : vgpu_context_attached(ctx, bo);
    ctx->holds += a != NULL;
    mutex_unlock(&vg->attach_lock);
    if (!a) {
        return;
    }
    drm_gem_object_get(obj);
    (void)vgpu_room(vg, 0);
    cmd = vgpu_cmd_new_wait(vg, vg->ctrlq, VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, sizeof(*req));
    if (cmd) {
        vgpu_cmd_unfence(cmd);
        req = (struct virtio_gpu_resource_unref *)(void *)cmd->page;
        req->hdr.ctx_id = ctx->id;
        req->resource_id = bo->res_id;
    }
    mutex_lock(&vg->attach_lock);
    ctx->holds--;
    last = ctx->closed && ctx->holds == 0;
    a = ctx->closed || vg->dead || file_keeps_handle(obj, file) ? NULL
                                                                : vgpu_context_attached(ctx, bo);
    if (cmd && a) {
        attachment_free(a);
        flags = spin_lock_irqsave(&vg->lock);
        vg->detaches++;
        spin_unlock_irqrestore(&vg->lock, flags);
        vgpu_cmd_send_quiet(cmd, detach_done, obj);
    }
    mutex_unlock(&vg->attach_lock);
    if (last) {
        kfree(ctx);
    }
    if (cmd && a) {
        vgpu_kick(vg);
        return;
    }
    if (cmd) {
        vgpu_cmd_free(cmd);
    } else if (a) {
        klog(KLOG_WARN, "virtio_gpu", "resource %u: no memory for CTX_DETACH_RESOURCE",
             (unsigned)bo->res_id);
    }
    drm_gem_object_put(obj);
}

void vgpu_resource_forget(struct virtio_gpu_device *vg, struct virtio_gpu_object *bo)
{
    if (!vg->has_virgl) {
        return;
    }
    mutex_lock(&vg->attach_lock);
    while (bo->attached) {
        attachment_free(bo->attached);
    }
    mutex_unlock(&vg->attach_lock);
}

void vgpu_attachments_forget(struct virtio_gpu_device *vg)
{
    struct vgpu_context *ctx;

    mutex_lock(&vg->attach_lock);
    for (ctx = vg->contexts; ctx; ctx = ctx->next) {
        while (ctx->attached) {
            attachment_free(ctx->attached);
        }
    }
    mutex_unlock(&vg->attach_lock);
}

/**
 * Release the transfer's buffer only after the device has finished using
 * it.
 */
static void transfer_done(struct virtio_gpu_cmd *cmd)
{
    vgpu_obj_put_answered(cmd->arg);
}

/* Bytes the devices' answered transfers have copied since boot, both
 * ways, which /proc/stat reports as virtio_gpu_copied_bytes; under
 * vgpu_copied_lock, since commands are freed on any CPU. */
static uint64_t vgpu_copied;
static struct spinlock vgpu_copied_lock = SPINLOCK_INIT;

/* A virgl format's block: its width and height in texels and its bytes. */
struct vgpu_block {
    uint8_t w, h, bytes;
};

/* Each virgl format's block, by its number in Mesa 25.0.7's virgl_hw.h,
 * from the block and channels of the pipe format of the same name in
 * u_format.yaml: NONE, 0, which a blob has, a byte a texel as a buffer;
 * {0, 0, 0} for a number without a format and for the planar and 3D ASTC
 * formats, whose blocks a box of texels does not measure. */
static const struct vgpu_block vgpu_blocks[] = {
    {1, 1, 1},    /* 0 NONE */
    {1, 1, 4},    /* 1 B8G8R8A8_UNORM */
    {1, 1, 4},    /* 2 B8G8R8X8_UNORM */
    {1, 1, 4},    /* 3 A8R8G8B8_UNORM */
    {1, 1, 4},    /* 4 X8R8G8B8_UNORM */
    {1, 1, 2},    /* 5 B5G5R5A1_UNORM */
    {1, 1, 2},    /* 6 B4G4R4A4_UNORM */
    {1, 1, 2},    /* 7 B5G6R5_UNORM */
    {1, 1, 4},    /* 8 R10G10B10A2_UNORM */
    {1, 1, 1},    /* 9 L8_UNORM */
    {1, 1, 1},    /* 10 A8_UNORM */
    {1, 1, 1},    /* 11 I8_UNORM */
    {1, 1, 2},    /* 12 L8A8_UNORM */
    {1, 1, 2},    /* 13 L16_UNORM */
    {2, 1, 4},    /* 14 UYVY */
    {2, 1, 4},    /* 15 YUYV */
    {1, 1, 2},    /* 16 Z16_UNORM */
    {1, 1, 4},    /* 17 Z32_UNORM */
    {1, 1, 4},    /* 18 Z32_FLOAT */
    {1, 1, 4},    /* 19 Z24_UNORM_S8_UINT */
    {1, 1, 4},    /* 20 S8_UINT_Z24_UNORM */
    {1, 1, 4},    /* 21 Z24X8_UNORM */
    {1, 1, 4},    /* 22 X8Z24_UNORM */
    {1, 1, 1},    /* 23 S8_UINT */
    {1, 1, 8},    /* 24 R64_FLOAT */
    {1, 1, 16},   /* 25 R64G64_FLOAT */
    {1, 1, 24},   /* 26 R64G64B64_FLOAT */
    {1, 1, 32},   /* 27 R64G64B64A64_FLOAT */
    {1, 1, 4},    /* 28 R32_FLOAT */
    {1, 1, 8},    /* 29 R32G32_FLOAT */
    {1, 1, 12},   /* 30 R32G32B32_FLOAT */
    {1, 1, 16},   /* 31 R32G32B32A32_FLOAT */
    {1, 1, 4},    /* 32 R32_UNORM */
    {1, 1, 8},    /* 33 R32G32_UNORM */
    {1, 1, 12},   /* 34 R32G32B32_UNORM */
    {1, 1, 16},   /* 35 R32G32B32A32_UNORM */
    {1, 1, 4},    /* 36 R32_USCALED */
    {1, 1, 8},    /* 37 R32G32_USCALED */
    {1, 1, 12},   /* 38 R32G32B32_USCALED */
    {1, 1, 16},   /* 39 R32G32B32A32_USCALED */
    {1, 1, 4},    /* 40 R32_SNORM */
    {1, 1, 8},    /* 41 R32G32_SNORM */
    {1, 1, 12},   /* 42 R32G32B32_SNORM */
    {1, 1, 16},   /* 43 R32G32B32A32_SNORM */
    {1, 1, 4},    /* 44 R32_SSCALED */
    {1, 1, 8},    /* 45 R32G32_SSCALED */
    {1, 1, 12},   /* 46 R32G32B32_SSCALED */
    {1, 1, 16},   /* 47 R32G32B32A32_SSCALED */
    {1, 1, 2},    /* 48 R16_UNORM */
    {1, 1, 4},    /* 49 R16G16_UNORM */
    {1, 1, 6},    /* 50 R16G16B16_UNORM */
    {1, 1, 8},    /* 51 R16G16B16A16_UNORM */
    {1, 1, 2},    /* 52 R16_USCALED */
    {1, 1, 4},    /* 53 R16G16_USCALED */
    {1, 1, 6},    /* 54 R16G16B16_USCALED */
    {1, 1, 8},    /* 55 R16G16B16A16_USCALED */
    {1, 1, 2},    /* 56 R16_SNORM */
    {1, 1, 4},    /* 57 R16G16_SNORM */
    {1, 1, 6},    /* 58 R16G16B16_SNORM */
    {1, 1, 8},    /* 59 R16G16B16A16_SNORM */
    {1, 1, 2},    /* 60 R16_SSCALED */
    {1, 1, 4},    /* 61 R16G16_SSCALED */
    {1, 1, 6},    /* 62 R16G16B16_SSCALED */
    {1, 1, 8},    /* 63 R16G16B16A16_SSCALED */
    {1, 1, 1},    /* 64 R8_UNORM */
    {1, 1, 2},    /* 65 R8G8_UNORM */
    {1, 1, 3},    /* 66 R8G8B8_UNORM */
    {1, 1, 4},    /* 67 R8G8B8A8_UNORM */
    {1, 1, 4},    /* 68 X8B8G8R8_UNORM */
    {1, 1, 1},    /* 69 R8_USCALED */
    {1, 1, 2},    /* 70 R8G8_USCALED */
    {1, 1, 3},    /* 71 R8G8B8_USCALED */
    {1, 1, 4},    /* 72 R8G8B8A8_USCALED */
    {0, 0, 0},    /* 73 none */
    {1, 1, 1},    /* 74 R8_SNORM */
    {1, 1, 2},    /* 75 R8G8_SNORM */
    {1, 1, 3},    /* 76 R8G8B8_SNORM */
    {1, 1, 4},    /* 77 R8G8B8A8_SNORM */
    {0, 0, 0},    /* 78 none */
    {0, 0, 0},    /* 79 none */
    {0, 0, 0},    /* 80 none */
    {0, 0, 0},    /* 81 none */
    {1, 1, 1},    /* 82 R8_SSCALED */
    {1, 1, 2},    /* 83 R8G8_SSCALED */
    {1, 1, 3},    /* 84 R8G8B8_SSCALED */
    {1, 1, 4},    /* 85 R8G8B8A8_SSCALED */
    {0, 0, 0},    /* 86 none */
    {1, 1, 4},    /* 87 R32_FIXED */
    {1, 1, 8},    /* 88 R32G32_FIXED */
    {1, 1, 12},   /* 89 R32G32B32_FIXED */
    {1, 1, 16},   /* 90 R32G32B32A32_FIXED */
    {1, 1, 2},    /* 91 R16_FLOAT */
    {1, 1, 4},    /* 92 R16G16_FLOAT */
    {1, 1, 6},    /* 93 R16G16B16_FLOAT */
    {1, 1, 8},    /* 94 R16G16B16A16_FLOAT */
    {1, 1, 1},    /* 95 L8_SRGB */
    {1, 1, 2},    /* 96 L8A8_SRGB */
    {1, 1, 3},    /* 97 R8G8B8_SRGB */
    {1, 1, 4},    /* 98 A8B8G8R8_SRGB */
    {1, 1, 4},    /* 99 X8B8G8R8_SRGB */
    {1, 1, 4},    /* 100 B8G8R8A8_SRGB */
    {1, 1, 4},    /* 101 B8G8R8X8_SRGB */
    {1, 1, 4},    /* 102 A8R8G8B8_SRGB */
    {1, 1, 4},    /* 103 X8R8G8B8_SRGB */
    {1, 1, 4},    /* 104 R8G8B8A8_SRGB */
    {4, 4, 8},    /* 105 DXT1_RGB */
    {4, 4, 8},    /* 106 DXT1_RGBA */
    {4, 4, 16},   /* 107 DXT3_RGBA */
    {4, 4, 16},   /* 108 DXT5_RGBA */
    {4, 4, 8},    /* 109 DXT1_SRGB */
    {4, 4, 8},    /* 110 DXT1_SRGBA */
    {4, 4, 16},   /* 111 DXT3_SRGBA */
    {4, 4, 16},   /* 112 DXT5_SRGBA */
    {4, 4, 8},    /* 113 RGTC1_UNORM */
    {4, 4, 8},    /* 114 RGTC1_SNORM */
    {4, 4, 16},   /* 115 RGTC2_UNORM */
    {4, 4, 16},   /* 116 RGTC2_SNORM */
    {2, 1, 4},    /* 117 R8G8_B8G8_UNORM */
    {2, 1, 4},    /* 118 G8R8_G8B8_UNORM */
    {1, 1, 4},    /* 119 R8SG8SB8UX8U_NORM */
    {1, 1, 2},    /* 120 R5SG5SB6U_NORM */
    {1, 1, 4},    /* 121 A8B8G8R8_UNORM */
    {1, 1, 2},    /* 122 B5G5R5X1_UNORM */
    {1, 1, 4},    /* 123 R10G10B10A2_USCALED */
    {1, 1, 4},    /* 124 R11G11B10_FLOAT */
    {1, 1, 4},    /* 125 R9G9B9E5_FLOAT */
    {1, 1, 8},    /* 126 Z32_FLOAT_S8X24_UINT */
    {8, 1, 1},    /* 127 R1_UNORM */
    {1, 1, 4},    /* 128 R10G10B10X2_USCALED */
    {1, 1, 4},    /* 129 R10G10B10X2_SNORM */
    {1, 1, 1},    /* 130 L4A4_UNORM */
    {1, 1, 4},    /* 131 B10G10R10A2_UNORM */
    {1, 1, 4},    /* 132 R10SG10SB10SA2U_NORM */
    {1, 1, 2},    /* 133 R8G8Bx_SNORM */
    {1, 1, 4},    /* 134 R8G8B8X8_UNORM */
    {1, 1, 2},    /* 135 B4G4R4X4_UNORM */
    {1, 1, 4},    /* 136 X24S8_UINT */
    {1, 1, 4},    /* 137 S8X24_UINT */
    {1, 1, 8},    /* 138 X32_S8X24_UINT */
    {1, 1, 1},    /* 139 B2G3R3_UNORM */
    {1, 1, 4},    /* 140 L16A16_UNORM */
    {1, 1, 2},    /* 141 A16_UNORM */
    {1, 1, 2},    /* 142 I16_UNORM */
    {4, 4, 8},    /* 143 LATC1_UNORM */
    {4, 4, 8},    /* 144 LATC1_SNORM */
    {4, 4, 16},   /* 145 LATC2_UNORM */
    {4, 4, 16},   /* 146 LATC2_SNORM */
    {1, 1, 1},    /* 147 A8_SNORM */
    {1, 1, 1},    /* 148 L8_SNORM */
    {1, 1, 2},    /* 149 L8A8_SNORM */
    {1, 1, 1},    /* 150 I8_SNORM */
    {1, 1, 2},    /* 151 A16_SNORM */
    {1, 1, 2},    /* 152 L16_SNORM */
    {1, 1, 4},    /* 153 L16A16_SNORM */
    {1, 1, 2},    /* 154 I16_SNORM */
    {1, 1, 2},    /* 155 A16_FLOAT */
    {1, 1, 2},    /* 156 L16_FLOAT */
    {1, 1, 4},    /* 157 L16A16_FLOAT */
    {1, 1, 2},    /* 158 I16_FLOAT */
    {1, 1, 4},    /* 159 A32_FLOAT */
    {1, 1, 4},    /* 160 L32_FLOAT */
    {1, 1, 8},    /* 161 L32A32_FLOAT */
    {1, 1, 4},    /* 162 I32_FLOAT */
    {0, 0, 0},    /* 163 YV12 */
    {0, 0, 0},    /* 164 YV16 */
    {0, 0, 0},    /* 165 IYUV */
    {0, 0, 0},    /* 166 NV12 */
    {0, 0, 0},    /* 167 NV21 */
    {1, 1, 1},    /* 168 A4R4_UNORM */
    {1, 1, 1},    /* 169 R4A4_UNORM */
    {1, 1, 2},    /* 170 R8A8_UNORM */
    {1, 1, 2},    /* 171 A8R8_UNORM */
    {1, 1, 4},    /* 172 R10G10B10A2_SSCALED */
    {1, 1, 4},    /* 173 R10G10B10A2_SNORM */
    {1, 1, 4},    /* 174 B10G10R10A2_USCALED */
    {1, 1, 4},    /* 175 B10G10R10A2_SSCALED */
    {1, 1, 4},    /* 176 B10G10R10A2_SNORM */
    {1, 1, 1},    /* 177 R8_UINT */
    {1, 1, 2},    /* 178 R8G8_UINT */
    {1, 1, 3},    /* 179 R8G8B8_UINT */
    {1, 1, 4},    /* 180 R8G8B8A8_UINT */
    {1, 1, 1},    /* 181 R8_SINT */
    {1, 1, 2},    /* 182 R8G8_SINT */
    {1, 1, 3},    /* 183 R8G8B8_SINT */
    {1, 1, 4},    /* 184 R8G8B8A8_SINT */
    {1, 1, 2},    /* 185 R16_UINT */
    {1, 1, 4},    /* 186 R16G16_UINT */
    {1, 1, 6},    /* 187 R16G16B16_UINT */
    {1, 1, 8},    /* 188 R16G16B16A16_UINT */
    {1, 1, 2},    /* 189 R16_SINT */
    {1, 1, 4},    /* 190 R16G16_SINT */
    {1, 1, 6},    /* 191 R16G16B16_SINT */
    {1, 1, 8},    /* 192 R16G16B16A16_SINT */
    {1, 1, 4},    /* 193 R32_UINT */
    {1, 1, 8},    /* 194 R32G32_UINT */
    {1, 1, 12},   /* 195 R32G32B32_UINT */
    {1, 1, 16},   /* 196 R32G32B32A32_UINT */
    {1, 1, 4},    /* 197 R32_SINT */
    {1, 1, 8},    /* 198 R32G32_SINT */
    {1, 1, 12},   /* 199 R32G32B32_SINT */
    {1, 1, 16},   /* 200 R32G32B32A32_SINT */
    {1, 1, 1},    /* 201 A8_UINT */
    {1, 1, 1},    /* 202 I8_UINT */
    {1, 1, 1},    /* 203 L8_UINT */
    {1, 1, 2},    /* 204 L8A8_UINT */
    {1, 1, 1},    /* 205 A8_SINT */
    {1, 1, 1},    /* 206 I8_SINT */
    {1, 1, 1},    /* 207 L8_SINT */
    {1, 1, 2},    /* 208 L8A8_SINT */
    {1, 1, 2},    /* 209 A16_UINT */
    {1, 1, 2},    /* 210 I16_UINT */
    {1, 1, 2},    /* 211 L16_UINT */
    {1, 1, 4},    /* 212 L16A16_UINT */
    {1, 1, 2},    /* 213 A16_SINT */
    {1, 1, 2},    /* 214 I16_SINT */
    {1, 1, 2},    /* 215 L16_SINT */
    {1, 1, 4},    /* 216 L16A16_SINT */
    {1, 1, 4},    /* 217 A32_UINT */
    {1, 1, 4},    /* 218 I32_UINT */
    {1, 1, 4},    /* 219 L32_UINT */
    {1, 1, 8},    /* 220 L32A32_UINT */
    {1, 1, 4},    /* 221 A32_SINT */
    {1, 1, 4},    /* 222 I32_SINT */
    {1, 1, 4},    /* 223 L32_SINT */
    {1, 1, 8},    /* 224 L32A32_SINT */
    {1, 1, 4},    /* 225 B10G10R10A2_UINT */
    {4, 4, 8},    /* 226 ETC1_RGB8 */
    {2, 1, 4},    /* 227 R8G8_R8B8_UNORM */
    {2, 1, 4},    /* 228 G8R8_B8R8_UNORM */
    {1, 1, 4},    /* 229 R8G8B8X8_SNORM */
    {1, 1, 4},    /* 230 R8G8B8X8_SRGB */
    {1, 1, 4},    /* 231 R8G8B8X8_UINT */
    {1, 1, 4},    /* 232 R8G8B8X8_SINT */
    {1, 1, 4},    /* 233 B10G10R10X2_UNORM */
    {1, 1, 8},    /* 234 R16G16B16X16_UNORM */
    {1, 1, 8},    /* 235 R16G16B16X16_SNORM */
    {1, 1, 8},    /* 236 R16G16B16X16_FLOAT */
    {1, 1, 8},    /* 237 R16G16B16X16_UINT */
    {1, 1, 8},    /* 238 R16G16B16X16_SINT */
    {1, 1, 16},   /* 239 R32G32B32X32_FLOAT */
    {1, 1, 16},   /* 240 R32G32B32X32_UINT */
    {1, 1, 16},   /* 241 R32G32B32X32_SINT */
    {1, 1, 2},    /* 242 R8A8_SNORM */
    {1, 1, 4},    /* 243 R16A16_UNORM */
    {1, 1, 4},    /* 244 R16A16_SNORM */
    {1, 1, 4},    /* 245 R16A16_FLOAT */
    {1, 1, 8},    /* 246 R32A32_FLOAT */
    {1, 1, 2},    /* 247 R8A8_UINT */
    {1, 1, 2},    /* 248 R8A8_SINT */
    {1, 1, 4},    /* 249 R16A16_UINT */
    {1, 1, 4},    /* 250 R16A16_SINT */
    {1, 1, 8},    /* 251 R32A32_UINT */
    {1, 1, 8},    /* 252 R32A32_SINT */
    {1, 1, 4},    /* 253 R10G10B10A2_UINT */
    {1, 1, 2},    /* 254 B5G6R5_SRGB */
    {4, 4, 16},   /* 255 BPTC_RGBA_UNORM */
    {4, 4, 16},   /* 256 BPTC_SRGBA */
    {4, 4, 16},   /* 257 BPTC_RGB_FLOAT */
    {4, 4, 16},   /* 258 BPTC_RGB_UFLOAT */
    {1, 1, 2},    /* 259 A8L8_UNORM */
    {1, 1, 2},    /* 260 A8L8_SNORM */
    {1, 1, 2},    /* 261 A8L8_SRGB */
    {1, 1, 4},    /* 262 A16L16_UNORM */
    {1, 1, 2},    /* 263 G8R8_UNORM */
    {1, 1, 2},    /* 264 G8R8_SNORM */
    {1, 1, 4},    /* 265 G16R16_UNORM */
    {1, 1, 4},    /* 266 G16R16_SNORM */
    {1, 1, 4},    /* 267 A8B8G8R8_SNORM */
    {1, 1, 4},    /* 268 X8B8G8R8_SNORM */
    {4, 4, 8},    /* 269 ETC2_RGB8 */
    {4, 4, 8},    /* 270 ETC2_SRGB8 */
    {4, 4, 8},    /* 271 ETC2_RGB8A1 */
    {4, 4, 8},    /* 272 ETC2_SRGB8A1 */
    {4, 4, 16},   /* 273 ETC2_RGBA8 */
    {4, 4, 16},   /* 274 ETC2_SRGBA8 */
    {4, 4, 8},    /* 275 ETC2_R11_UNORM */
    {4, 4, 8},    /* 276 ETC2_R11_SNORM */
    {4, 4, 16},   /* 277 ETC2_RG11_UNORM */
    {4, 4, 16},   /* 278 ETC2_RG11_SNORM */
    {4, 4, 16},   /* 279 ASTC_4x4 */
    {5, 4, 16},   /* 280 ASTC_5x4 */
    {5, 5, 16},   /* 281 ASTC_5x5 */
    {6, 5, 16},   /* 282 ASTC_6x5 */
    {6, 6, 16},   /* 283 ASTC_6x6 */
    {8, 5, 16},   /* 284 ASTC_8x5 */
    {8, 6, 16},   /* 285 ASTC_8x6 */
    {8, 8, 16},   /* 286 ASTC_8x8 */
    {10, 5, 16},  /* 287 ASTC_10x5 */
    {10, 6, 16},  /* 288 ASTC_10x6 */
    {10, 8, 16},  /* 289 ASTC_10x8 */
    {10, 10, 16}, /* 290 ASTC_10x10 */
    {12, 10, 16}, /* 291 ASTC_12x10 */
    {12, 12, 16}, /* 292 ASTC_12x12 */
    {4, 4, 16},   /* 293 ASTC_4x4_SRGB */
    {5, 4, 16},   /* 294 ASTC_5x4_SRGB */
    {5, 5, 16},   /* 295 ASTC_5x5_SRGB */
    {6, 5, 16},   /* 296 ASTC_6x5_SRGB */
    {6, 6, 16},   /* 297 ASTC_6x6_SRGB */
    {8, 5, 16},   /* 298 ASTC_8x5_SRGB */
    {8, 6, 16},   /* 299 ASTC_8x6_SRGB */
    {8, 8, 16},   /* 300 ASTC_8x8_SRGB */
    {10, 5, 16},  /* 301 ASTC_10x5_SRGB */
    {10, 6, 16},  /* 302 ASTC_10x6_SRGB */
    {10, 8, 16},  /* 303 ASTC_10x8_SRGB */
    {10, 10, 16}, /* 304 ASTC_10x10_SRGB */
    {12, 10, 16}, /* 305 ASTC_12x10_SRGB */
    {12, 12, 16}, /* 306 ASTC_12x12_SRGB */
    {0, 0, 0},    /* 307 none */
    {1, 1, 4},    /* 308 R10G10B10X2_UNORM */
    {0, 0, 0},    /* 309 none */
    {0, 0, 0},    /* 310 none */
    {1, 1, 2},    /* 311 A4B4G4R4_UNORM */
    {1, 1, 1},    /* 312 R8_SRGB */
    {1, 1, 2},    /* 313 R8G8_SRGB */
    {0, 0, 0},    /* 314 P010 */
    {0, 0, 0},    /* 315 P012 */
    {0, 0, 0},    /* 316 P016 */
    {1, 1, 3},    /* 317 B8G8R8_UNORM */
    {1, 1, 1},    /* 318 R3G3B2_UNORM */
    {1, 1, 2},    /* 319 R4G4B4A4_UNORM */
    {1, 1, 2},    /* 320 R5G5B5A1_UNORM */
    {1, 1, 2},    /* 321 R5G6B5_UNORM */
    {1, 1, 1},    /* 322 Y8_400_UNORM */
    {0, 0, 0},    /* 323 Y8_U8_V8_444_UNORM */
    {0, 0, 0},    /* 324 Y8_U8_V8_422_UNORM */
    {0, 0, 0},    /* 325 NV16 */
    {1, 1, 1},    /* 326 Y8_UNORM */
    {2, 1, 4},    /* 327 YVYU */
    {1, 1, 3},    /* 328 Z16_UNORM_S8_UINT */
    {1, 1, 4},    /* 329 Z24_UNORM_S8_UINT_AS_R8G8B8A8 */
    {1, 1, 2},    /* 330 A1B5G5R5_UINT */
    {1, 1, 2},    /* 331 A1B5G5R5_UNORM */
    {1, 1, 2},    /* 332 A1R5G5B5_UINT */
    {1, 1, 2},    /* 333 A1R5G5B5_UNORM */
    {1, 1, 4},    /* 334 A2B10G10R10_UINT */
    {1, 1, 4},    /* 335 A2B10G10R10_UNORM */
    {1, 1, 4},    /* 336 A2R10G10B10_UINT */
    {1, 1, 4},    /* 337 A2R10G10B10_UNORM */
    {1, 1, 2},    /* 338 A4B4G4R4_UINT */
    {1, 1, 2},    /* 339 A4R4G4B4_UINT */
    {1, 1, 2},    /* 340 A4R4G4B4_UNORM */
    {1, 1, 4},    /* 341 A8B8G8R8_SINT */
    {1, 1, 4},    /* 342 A8B8G8R8_SSCALED */
    {1, 1, 4},    /* 343 A8B8G8R8_UINT */
    {1, 1, 4},    /* 344 A8B8G8R8_USCALED */
    {1, 1, 4},    /* 345 A8R8G8B8_SINT */
    {1, 1, 4},    /* 346 A8R8G8B8_SNORM */
    {1, 1, 4},    /* 347 A8R8G8B8_UINT */
    {0, 0, 0},    /* 348 ASTC_3x3x3 */
    {0, 0, 0},    /* 349 ASTC_3x3x3_SRGB */
    {0, 0, 0},    /* 350 ASTC_4x3x3 */
    {0, 0, 0},    /* 351 ASTC_4x3x3_SRGB */
    {0, 0, 0},    /* 352 ASTC_4x4x3 */
    {0, 0, 0},    /* 353 ASTC_4x4x3_SRGB */
    {0, 0, 0},    /* 354 ASTC_4x4x4 */
    {0, 0, 0},    /* 355 ASTC_4x4x4_SRGB */
    {0, 0, 0},    /* 356 ASTC_5x4x4 */
    {0, 0, 0},    /* 357 ASTC_5x4x4_SRGB */
    {0, 0, 0},    /* 358 ASTC_5x5x4 */
    {0, 0, 0},    /* 359 ASTC_5x5x4_SRGB */
    {0, 0, 0},    /* 360 ASTC_5x5x5 */
    {0, 0, 0},    /* 361 ASTC_5x5x5_SRGB */
    {0, 0, 0},    /* 362 ASTC_6x5x5 */
    {0, 0, 0},    /* 363 ASTC_6x5x5_SRGB */
    {0, 0, 0},    /* 364 ASTC_6x6x5 */
    {0, 0, 0},    /* 365 ASTC_6x6x5_SRGB */
    {0, 0, 0},    /* 366 ASTC_6x6x6 */
    {0, 0, 0},    /* 367 ASTC_6x6x6_SRGB */
    {4, 4, 8},    /* 368 ATC_RGB */
    {4, 4, 16},   /* 369 ATC_RGBA_EXPLICIT */
    {4, 4, 16},   /* 370 ATC_RGBA_INTERPOLATED */
    {1, 1, 4},    /* 371 AYUV */
    {1, 1, 4},    /* 372 B10G10R10A2_SINT */
    {1, 1, 4},    /* 373 B10G10R10X2_SINT */
    {1, 1, 4},    /* 374 B10G10R10X2_SNORM */
    {1, 1, 1},    /* 375 B2G3R3_UINT */
    {1, 1, 2},    /* 376 B4G4R4A4_UINT */
    {1, 1, 2},    /* 377 B5G5R5A1_UINT */
    {1, 1, 2},    /* 378 B5G6R5_UINT */
    {1, 1, 4},    /* 379 B8G8R8A8_SINT */
    {1, 1, 4},    /* 380 B8G8R8A8_SNORM */
    {1, 1, 4},    /* 381 B8G8R8A8_SSCALED */
    {1, 1, 4},    /* 382 B8G8R8A8_UINT */
    {1, 1, 4},    /* 383 B8G8R8A8_USCALED */
    {2, 1, 4},    /* 384 B8G8_R8G8_UNORM */
    {1, 1, 3},    /* 385 B8G8R8_SINT */
    {1, 1, 3},    /* 386 B8G8R8_SNORM */
    {1, 1, 3},    /* 387 B8G8R8_SRGB */
    {1, 1, 3},    /* 388 B8G8R8_SSCALED */
    {1, 1, 3},    /* 389 B8G8R8_UINT */
    {1, 1, 3},    /* 390 B8G8R8_USCALED */
    {1, 1, 4},    /* 391 B8G8R8X8_SINT */
    {1, 1, 4},    /* 392 B8G8R8X8_SNORM */
    {1, 1, 4},    /* 393 B8G8R8X8_UINT */
    {2, 1, 4},    /* 394 B8R8_G8R8_UNORM */
    {8, 4, 16},   /* 395 FXT1_RGB */
    {8, 4, 16},   /* 396 FXT1_RGBA */
    {1, 1, 4},    /* 397 G16R16_SINT */
    {2, 1, 4},    /* 398 G8B8_G8R8_UNORM */
    {0, 0, 0},    /* 399 G8_B8_R8_420_UNORM */
    {0, 0, 0},    /* 400 G8_B8R8_420_UNORM */
    {1, 1, 2},    /* 401 G8R8_SINT */
    {0, 0, 0},    /* 402 P030 */
    {1, 1, 4},    /* 403 R10G10B10A2_SINT */
    {1, 1, 4},    /* 404 R10G10B10X2_SINT */
    {1, 1, 1},    /* 405 R3G3B2_UINT */
    {1, 1, 2},    /* 406 R4G4B4A4_UINT */
    {1, 1, 2},    /* 407 R4G4B4X4_UNORM */
    {1, 1, 2},    /* 408 R5G5B5A1_UINT */
    {1, 1, 2},    /* 409 R5G5B5X1_UNORM */
    {1, 1, 2},    /* 410 R5G6B5_SRGB */
    {1, 1, 2},    /* 411 R5G6B5_UINT */
    {1, 1, 32},   /* 412 R64G64B64A64_SINT */
    {1, 1, 32},   /* 413 R64G64B64A64_UINT */
    {1, 1, 24},   /* 414 R64G64B64_SINT */
    {1, 1, 24},   /* 415 R64G64B64_UINT */
    {1, 1, 16},   /* 416 R64G64_SINT */
    {1, 1, 16},   /* 417 R64G64_UINT */
    {1, 1, 8},    /* 418 R64_SINT */
    {1, 1, 8},    /* 419 R64_UINT */
    {0, 0, 0},    /* 420 R8_B8_G8_420_UNORM */
    {0, 0, 0},    /* 421 R8_B8G8_420_UNORM */
    {2, 1, 4},    /* 422 R8B8_R8G8_UNORM */
    {0, 0, 0},    /* 423 R8_G8_B8_420_UNORM */
    {0, 0, 0},    /* 424 R8_G8B8_420_UNORM */
    {0, 0, 0},    /* 425 R8_G8_B8_UNORM */
    {2, 1, 4},    /* 426 VYUY */
    {1, 1, 2},    /* 427 X1B5G5R5_UNORM */
    {1, 1, 2},    /* 428 X1R5G5B5_UNORM */
    {1, 1, 4},    /* 429 XYUV */
    {1, 1, 4},    /* 430 X8B8G8R8_SINT */
    {1, 1, 4},    /* 431 X8R8G8B8_SINT */
    {1, 1, 4},    /* 432 X8R8G8B8_SNORM */
    {0, 0, 0},    /* 433 Y16_U16_V16_420_UNORM */
    {0, 0, 0},    /* 434 Y16_U16_V16_422_UNORM */
    {0, 0, 0},    /* 435 Y16_U16V16_422_UNORM */
    {0, 0, 0},    /* 436 Y16_U16_V16_444_UNORM */
    {2, 1, 8},    /* 437 Y210 */
    {2, 1, 8},    /* 438 Y212 */
    {2, 1, 8},    /* 439 Y216 */
    {1, 1, 4},    /* 440 Y410 */
    {1, 1, 8},    /* 441 Y412 */
    {1, 1, 8},    /* 442 Y416 */
    {0, 0, 0},    /* 443 NV15 */
    {0, 0, 0},    /* 444 NV20 */
    {0, 0, 0},    /* 445 Y8_U8_V8_440_UNORM */
    {0, 0, 0},    /* 446 R10_G10B10_420_UNORM */
    {0, 0, 0},    /* 447 R10_G10B10_422_UNORM */
    {0, 0, 0},    /* 448 X6G10_X6B10X6R10_420_UNORM */
    {0, 0, 0},    /* 449 X4G12_X4B12X4R12_420_UNORM */
    {1, 1, 2},    /* 450 X6R10_UNORM */
    {1, 1, 4},    /* 451 X6R10X6G10_UNORM */
    {1, 1, 2},    /* 452 X4R12_UNORM */
    {1, 1, 4},    /* 453 X4R12X4G12_UNORM */
    {0, 0, 0},    /* 454 R8_G8B8_422_UNORM */
};

uint64_t vgpu_box_bytes(uint32_t format, uint32_t w, uint32_t h, uint32_t d)
{
    const struct vgpu_block *b;
    uint64_t across, n;

    if (format >= sizeof(vgpu_blocks) / sizeof(vgpu_blocks[0]) || !vgpu_blocks[format].bytes) {
        return 0;
    }
    b = &vgpu_blocks[format];
    across = (uint64_t)(w / b->w + (w % b->w != 0)) * b->bytes;
    n = (uint64_t)(h / b->h + (h % b->h != 0)) * (d ? d : 1);
    /* No device takes a box this large; it counts nothing. */
    if (across && n > drm_div64((uint64_t)-1, across)) {
        return 0;
    }
    return across * n;
}

void vgpu_count_copied(uint64_t bytes)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_copied_lock);

    vgpu_copied += bytes;
    spin_unlock_irqrestore(&vgpu_copied_lock, flags);
}

/* The devices' objects on their lists (`vgpu_obj_init` to `obj_release`),
 * which /proc/stat reports as virtio_gpu_objects; under vgpu_copied_lock. */
static uint64_t vgpu_objects;

void vgpu_count_objects(int delta)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_copied_lock);

    vgpu_objects += (uint64_t)(int64_t)delta;
    spin_unlock_irqrestore(&vgpu_copied_lock, flags);
}

uint64_t virtio_gpu_objects(void)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_copied_lock);
    uint64_t n = vgpu_objects;

    spin_unlock_irqrestore(&vgpu_copied_lock, flags);
    return n;
}

uint64_t virtio_gpu_copied_bytes(void)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_copied_lock);
    uint64_t bytes = vgpu_copied;

    spin_unlock_irqrestore(&vgpu_copied_lock, flags);
    return bytes;
}

/* The most DMA pages the started commands of one device have held at once
 * since boot (`held`), which /proc/stat reports as virtio_gpu_held_most;
 * under vgpu_copied_lock. */
static uint32_t vgpu_held_most;

void vgpu_count_held(uint32_t held)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_copied_lock);

    if (held > vgpu_held_most) {
        vgpu_held_most = held;
    }
    spin_unlock_irqrestore(&vgpu_copied_lock, flags);
}

uint32_t virtio_gpu_held_most(void)
{
    uint32_t flags = spin_lock_irqsave(&vgpu_copied_lock);
    uint32_t held = vgpu_held_most;

    spin_unlock_irqrestore(&vgpu_copied_lock, flags);
    return held;
}

/**
 * Queue an upload or readback, keeping its buffer until completion, as
 * Linux: a blob of guest memory alone has no host copy and is refused, and
 * only a blob with host memory takes a stride or a layer stride. The
 * buffer's deferred backing is taken first (`vgpu_backing_settle`), since
 * the device copies to or from it. Return 0 or -errno.
 */
int32_t vgpu_transfer_3d_ioctl(struct drm_device *dev, void *data, struct drm_file *file, int from)
{
    struct virtio_gpu_device *vg = vgpu_device(dev);
    struct drm_virtgpu_3d_transfer *a = data;
    struct drm_gem_object *obj;
    struct virtio_gpu_object *bo;
    struct virtio_gpu_cmd *cmd = NULL;
    struct virtio_gpu_transfer_3d *req;
    struct dma_fence *dependency;
    int32_t rc;

    rc = vgpu_room(vg, 1);
    if (rc) {
        return rc;
    }
    rc = vgpu_context_ensure(vg, file);
    if (rc) {
        return rc;
    }
    obj = drm_gem_object_lookup(file, a->bo_handle);
    if (!obj) {
        return -ENOENT;
    }
    bo = vgpu_bo(obj);
    if (!bo || !bo->res_id || bo->blob_mem == VIRTGPU_BLOB_MEM_GUEST ||
        (bo->blob_mem != VIRTGPU_BLOB_MEM_HOST3D && bo->blob_mem != VIRTGPU_BLOB_MEM_HOST3D_GUEST &&
         (a->stride || a->layer_stride))) {
        rc = -EINVAL;
        goto out;
    }
    dependency = dma_resv_snapshot(obj->resv, 1);
    rc = dependency ? vgpu_wait_dependency(vg, dependency, vg->fence_context) : -ENOMEM;
    dma_fence_put(dependency);
    rc = rc ? rc : vgpu_backing_settle(vg, bo, VGPU_SETTLE_TRANSFER);
    if (rc || vg->dead) {
        if (!rc) {
            rc = -ENODEV;
        }
        goto out;
    }
    rc = vgpu_context_attach(vg, file, bo);
    if (rc) {
        goto out;
    }
    cmd = vgpu_cmd_new_wait(vg, vg->ctrlq,
                            from ? VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D
                                 : VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D,
                            sizeof(*req));
    if (!cmd) {
        rc = -ENOMEM;
        goto out;
    }
    req = (struct virtio_gpu_transfer_3d *)(void *)cmd->page;
    req->hdr.ctx_id = ((struct vgpu_context *)file->driver_priv)->id;
    req->resource_id = bo->res_id;
    req->x = a->box.x;
    req->y = a->box.y;
    req->z = a->box.z;
    req->w = a->box.w;
    req->h = a->box.h;
    req->d = a->box.d;
    req->offset = a->offset;
    req->level = a->level;
    req->stride = a->stride;
    req->layer_stride = a->layer_stride;
    vgpu_cmd_prepare(cmd);
    rc = dma_resv_add_fence(obj->resv, cmd->fence, 1);
    if (!rc) {
        cmd->copied = vgpu_box_bytes(bo->format, a->box.w, a->box.h, a->box.d);
        vgpu_cmd_send(cmd, transfer_done, obj);
        return 0;
    }
    dma_fence_set_error(cmd->fence, rc);
    dma_fence_signal(cmd->fence);
    vgpu_cmd_free(cmd);
out:
    drm_gem_object_put(obj);
    return rc;
}
