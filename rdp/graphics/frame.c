/*
 * frame.c: the frames a session lends a connection, mapped into the
 * connection's memory and given back.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/dma-buf.h>

#include "conn.h"

/* The largest frame side a session may send. */
#define FRAME_MAX_SIDE 8192

/**
 * Map a memory frame's buffer, reusing the mapping of a buffer seen before.
 * A session draws into the same few buffers, so each is mapped once.
 */
static void *map_memfd(struct conn *c, int fd, size_t need, int nv12)
{
    struct stat st;
    void *p;
    int i, slot, first = nv12 ? 2 : 0, end = nv12 ? 3 : 2;

    if (fstat(fd, &st) < 0 || st.st_size < 0 || (uint64_t)st.st_size > SIZE_MAX ||
        (size_t)st.st_size < need)
        return NULL;
    for (i = first; i < end; i++)
        if (c->maps[i] && c->map_ids[i] == (uint64_t)st.st_ino &&
            c->map_sizes[i] == (size_t)st.st_size)
            return c->maps[i];
    p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED)
        return NULL;
    /* The session draws into two buffers at most; the older mapping goes. */
    if (nv12) {
        slot = 2;
        if (c->maps[slot])
            munmap(c->maps[slot], c->map_sizes[slot]);
    } else if (!c->maps[0]) {
        slot = 0;
    } else if (!c->maps[1]) {
        slot = 1;
    } else {
        munmap(c->maps[0], c->map_sizes[0]);
        c->maps[0] = c->maps[1];
        c->map_sizes[0] = c->map_sizes[1];
        c->map_ids[0] = c->map_ids[1];
        slot = 1;
    }
    c->maps[slot] = p;
    c->map_sizes[slot] = (size_t)st.st_size;
    c->map_ids[slot] = (uint64_t)st.st_ino;
    return p;
}

/** Forget every mapping, as when the connection ends. */
void frame_unmap_all(struct conn *c)
{
    int i;

    for (i = 0; i < 3; i++) {
        if (c->maps[i])
            munmap(c->maps[i], c->map_sizes[i]);
        c->maps[i] = NULL;
    }
}

/** Wait up to 100 ms for the producer, returning 1 when the buffer can be read. */
static int fence_ready(int fd)
{
    struct pollfd p = {.fd = fd, .events = POLLIN};

    return fd < 0 || (poll(&p, 1, 100) == 1 && (p.revents & POLLIN) &&
                      !(p.revents & (POLLERR | POLLHUP | POLLNVAL)));
}

/** Map a linear GPU frame for software codecs after the producer is done. */
static void map_linear_frame(struct conn_frame *fr)
{
    struct rdp_frame *f = &fr->f;
    struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ};
    uint64_t size = (uint64_t)f->plane[0].offset + (uint64_t)f->plane[0].pitch * f->height;
    int fd = f->plane[0].fd;
    void *map;

    if (size > SIZE_MAX || !fence_ready(f->fence_fd))
        return;
    map = mmap(NULL, (size_t)size, PROT_READ, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED)
        return;
    if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) < 0) {
        munmap(map, (size_t)size);
        return;
    }
    fr->map = map;
    fr->map_size = (size_t)size;
    f->data = (uint8_t *)map + f->plane[0].offset;
    f->stride = f->plane[0].pitch;
}

/**
 * Take a FRAME message's frame: check it, map its pixels, and keep its
 * descriptors with it. Returns 0, or -errno with the descriptors closed and
 * the frame given back unsent.
 */
int frame_map(struct conn *c, struct rdp_msg *m, struct conn_frame *fr)
{
    const struct rdp_msg_frame *q = (const void *)m->body;
    struct rdp_frame *f = &fr->f;
    unsigned nfds = m->hdr.nfds, used = 0, i;
    int err = -EPROTO;

    memset(fr, 0, sizeof(*fr));
    f->memfd = -1;
    f->fence_fd = -1;
    if (!rdp_msg_fits(m, sizeof(*q)))
        goto fail;
    f->seq = q->seq;
    f->time_ns = q->time_ns;
    f->width = q->width;
    f->height = q->height;
    f->format = q->format;
    f->flags = q->flags;
    f->kind = (enum rdp_frame_kind)q->kind;
    f->stride = q->stride;
    fr->lent = 1;
    if (q->width == 0 || q->height == 0 || q->width > FRAME_MAX_SIDE ||
        q->height > FRAME_MAX_SIDE || q->ndamage > RDP_CAPTURE_MAX_RECTS)
        goto fail;
    if (q->format != RDP_FORMAT_XRGB8888 && q->format != RDP_FORMAT_ARGB8888 &&
        q->format != RDP_FORMAT_XBGR8888)
        goto fail;
    for (i = 0; i < q->ndamage; i++) {
        int32_t x = q->damage[i][0], y = q->damage[i][1], w = q->damage[i][2], h = q->damage[i][3];

        if (x < 0 || y < 0 || w <= 0 || h <= 0 || (uint32_t)x >= q->width ||
            (uint32_t)y >= q->height)
            continue;
        if ((uint32_t)w > q->width - (uint32_t)x)
            w = (int32_t)q->width - x;
        if ((uint32_t)h > q->height - (uint32_t)y)
            h = (int32_t)q->height - y;
        f->damage[f->ndamage].x = x;
        f->damage[f->ndamage].y = y;
        f->damage[f->ndamage].w = w;
        f->damage[f->ndamage].h = h;
        f->ndamage++;
    }
    if (f->kind == RDP_FRAME_MEMORY) {
        uint8_t *base;

        if (nfds < 1 || nfds > 2 || q->stride < q->width * 4 ||
            q->mem_size < (uint64_t)q->stride * q->height ||
            q->mem_size > SIZE_MAX || q->mem_offset > SIZE_MAX - q->mem_size)
            goto fail;
        errno = 0;
        base = map_memfd(c, m->fds[0], q->mem_offset + q->mem_size, 0);
        if (!base) {
            err = errno ? -errno : -EINVAL;
            goto fail;
        }
        f->data = base + q->mem_offset;
        close(m->fds[0]);
        m->fds[0] = -1;
        used = 1;
        if (nfds == 2) {
            size_t width = (q->width + 15) & ~15u, height = (q->height + 15) & ~15u;

            if ((q->width | q->height) & 1)
                goto fail;
            f->nv12 = map_memfd(c, m->fds[1], width * height * 3 / 2, 1);
            if (!f->nv12)
                goto fail;
            close(m->fds[1]);
            m->fds[1] = -1;
            used = 2;
        }
    } else if (f->kind == RDP_FRAME_DMABUF) {
        if (q->nplanes < 1 || q->nplanes > RDP_CAPTURE_MAX_PLANES ||
            nfds < q->nplanes + (q->has_fence ? 1 : 0))
            goto fail;
        f->nplanes = (int)q->nplanes;
        f->modifier = q->modifier;
        for (i = 0; i < q->nplanes; i++) {
            f->plane[i].fd = m->fds[i];
            f->plane[i].offset = q->offset[i];
            f->plane[i].pitch = q->pitch[i];
            m->fds[i] = -1;
        }
        used = q->nplanes;
        if (q->has_fence) {
            f->fence_fd = m->fds[used];
            m->fds[used++] = -1;
        }
        /* A linear buffer of one plane is read in place by the software
         * codecs; any other goes only to a GPU's encoder. */
        if (f->nplanes == 1 && f->modifier == RDP_MODIFIER_LINEAR &&
            f->plane[0].pitch >= f->width * 4)
            map_linear_frame(fr);
    } else {
        goto fail;
    }
    for (i = used; i < nfds && i < RDP_MSG_MAX_FDS; i++)
        if (m->fds[i] >= 0) {
            close(m->fds[i]);
            m->fds[i] = -1;
        }
    m->hdr.nfds = 0;
    return 0;
fail:
    rdp_msg_close_fds(m);
    m->hdr.nfds = 0;
    frame_release(c, fr, 0);
    return err;
}

/** Give a frame back, close its descriptors and return the send result. */
int frame_release(struct conn *c, struct conn_frame *fr, int sent)
{
    struct rdp_frame *f = &fr->f;
    struct rdp_msg_release r = {.seq = f->seq, .sent = (uint32_t)(sent != 0)};
    int i;

    if (!fr->lent)
        return 0;
    if (fr->map) {
        struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ};

        ioctl(f->plane[0].fd, DMA_BUF_IOCTL_SYNC, &sync);
        munmap(fr->map, fr->map_size);
        fr->map = NULL;
    }
    if (f->kind == RDP_FRAME_DMABUF)
        for (i = 0; i < f->nplanes; i++)
            if (f->plane[i].fd >= 0)
                close(f->plane[i].fd);
    if (f->fence_fd >= 0)
        close(f->fence_fd);
    f->nplanes = 0;
    f->fence_fd = -1;
    f->data = NULL;
    f->nv12 = NULL;
    fr->lent = 0;
    return conn_send_session(c, RDP_MSG_RELEASE, &r, sizeof(r));
}
