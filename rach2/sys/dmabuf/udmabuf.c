/* /dev/udmabuf exports pinned ranges of sealed tmpfs files as dma-bufs. */
#include "dmabuf.h"
#include "../fs/devfs.h"
#include "../fs/sysfs.h"
#include "../fs/synthfs.h"
#include "../fs/tmpfs.h"
#include "../block/loop.h"
#include "../mm/shmem.h"
#include "../mm/paging.h"
#include "../mm/kheap.h"
#include "../mm/usercopy.h"
#include "../lib/kerrno.h"

/* Linux's default limits, in entries and pages (64 MiB). */
#define UDMABUF_LIST_LIMIT 1024u
#define UDMABUF_PAGE_LIMIT 16384u

struct udmabuf {
    uintptr_t *pages;
    uint32_t count;
};

/** Return one pinned page, without transferring the pin. */
static int udma_page(void *obj, uint32_t pgoff, uintptr_t *phys)
{
    struct dma_buf *b = obj;
    struct udmabuf *u = b->priv;
    if (pgoff >= u->count)
        return -1;
    *phys = u->pages[pgoff];
    return 0;
}

/** Drop the reference held by a mapping after its final region goes. */
static void udma_map_put(void *obj)
{
    dma_buf_put(obj);
}

static const struct vm_device_ops udma_vm_ops = {udma_page, udma_map_put, NULL, 0, NULL, 1};

/** Map the pinned pages shared, retaining the buffer for the mapping. */
static int32_t udma_mmap(struct dma_buf *b, vma_t *vma)
{
    int rc;
    dma_buf_ref(b);
    rc = vm_device_map(vma, &udma_vm_ops, b, 0);
    if (rc)
        dma_buf_put(b);
    return rc;
}

/** Give back every pin taken, those of a partial creation too. */
static void udma_free(struct udmabuf *u)
{
    uint32_t i;
    for (i = 0; i < u->count; i++)
        frame_unpin(u->pages[i]);
    kfree(u->pages);
    kfree(u);
}

/** Free the exporter's page pins at the last buffer reference. */
static void udma_release(struct dma_buf *b)
{
    udma_free(b->priv);
}

/** Return a pinned physical page to a device importer, or 0 past the end. */
static uintptr_t udma_buf_page(struct dma_buf *b, uint32_t pgoff)
{
    struct udmabuf *u = b->priv;

    return pgoff < u->count ? u->pages[pgoff] : 0;
}

static const struct dma_buf_ops udma_ops = {udma_mmap, udma_release, NULL, udma_buf_page};

/**
 * Pin the pages of the range `item` of a file in memory at the end of `u`,
 * which has room for them. The file is sealed against shrinking and not against
 * writing, since a mapping of the buffer may write its pages, and a pinned page
 * refuses that seal while the buffer lives (`shmem_deny_writable`), as Linux's
 * memfd_wait_for_pins finds the folios of memfd_pin_folios. Until every page is
 * pinned the range counts as a writable mapping, so that no seal comes between
 * the look and the pins. 0 or a negative errno, with the pins taken left to
 * `udma_free`.
 */
static int32_t udma_range(struct udmabuf *u, const struct udmabuf_create_item *item)
{
    const fd_entry_t *e = fd_get(current_proc->fds, (int32_t)item->memfd);
    uint32_t first = (uint32_t)(item->offset >> 12), pages = (uint32_t)(item->size >> 12);
    uint32_t seals, i;
    struct shmem *sh;
    int32_t rc = 0;

    if (!e || (e->flags & FD_FLAG_PATH) || !e->ofd || !e->ofd->vmnt ||
        e->ofd->vmnt->type != &vfs_tmpfs_type || !(sh = tmpfs_shmem(e->ofd->vnode))) {
        return -EBADFD;
    }
    seals = tmpfs_seals(e->ofd->vnode);
    if (!(seals & TMPFS_SEAL_SHRINK) || (seals & TMPFS_SEAL_WRITE)) {
        return -EINVAL;
    }
    if (loop_backs(e->ofd->vmnt, e->ofd->vnode)) {
        return -EBUSY; /* its pages are reached through the device alone */
    }
    if (item->offset > shmem_size(sh) || item->size > shmem_size(sh) - item->offset ||
        shmem_map_writable(sh) != 0) {
        return -EINVAL;
    }
    for (i = 0; i < pages && rc == 0; i++) {
        uintptr_t phys = shmem_map_page(sh, first + i);

        rc = phys && frame_pin(phys) == 0 ? 0 : -ENOMEM;
        if (rc == 0) {
            u->pages[u->count++] = phys;
        }
        if (phys) {
            (void)frame_unref(phys); /* the file's own hold and the pin keep it */
        }
    }
    shmem_unmap_writable(sh);
    return rc;
}

/** Validate and pin each range, concatenating its pages into one buffer. */
static int32_t udma_create(uint32_t flags, uint32_t count, struct udmabuf_create_item *items)
{
    struct udmabuf *u;
    struct dma_buf *b;
    uint32_t i, total = 0;
    int32_t rc = 0;

    if (!count || count > UDMABUF_LIST_LIMIT) {
        return -EINVAL;
    }
    for (i = 0; i < count; i++) {
        if (((items[i].offset | items[i].size) & 4095) ||
            (items[i].size >> 12) > UDMABUF_PAGE_LIMIT - total) {
            return -EINVAL;
        }
        total += (uint32_t)(items[i].size >> 12);
    }
    if (!total) {
        return -EINVAL;
    }
    u = kzalloc(sizeof(*u));
    if (!u) {
        return -ENOMEM;
    }
    u->pages = kmalloc((size_t)total * sizeof(*u->pages));
    if (!u->pages) {
        kfree(u);
        return -ENOMEM;
    }
    for (i = 0; i < count && rc == 0; i++) {
        rc = udma_range(u, &items[i]);
    }
    b = rc == 0 ? dma_buf_export((uint64_t)total << 12, &udma_ops, u, NULL) : NULL;
    if (!b) {
        udma_free(u);
        return rc != 0 ? rc : -ENOMEM;
    }
    rc = dma_buf_fd(b, flags & UDMABUF_FLAGS_CLOEXEC ? 02000000u : 0);
    dma_buf_put(b);
    return rc;
}

/** Read one range or a bounded list into kernel memory before pinning. */
static int32_t udma_ioctl(fd_entry_t *e, uint32_t request, uintptr_t arg)
{
    struct udmabuf_create one;
    struct udmabuf_create_list head;
    struct udmabuf_create_item item, *items;
    size_t bytes;
    int32_t rc;
    (void)e;
    if (request == UDMABUF_CREATE) {
        if (copy_from_user(&one, (void __user *)arg, sizeof(one)))
            return -EFAULT;
        item.memfd = one.memfd;
        item.__pad = 0;
        item.offset = one.offset;
        item.size = one.size;
        return udma_create(one.flags, 1, &item);
    }
    if (request != UDMABUF_CREATE_LIST)
        return -ENOTTY;
    if (copy_from_user(&head, (void __user *)arg, sizeof(head)))
        return -EFAULT;
    if (!head.count || head.count > UDMABUF_LIST_LIMIT)
        return -EINVAL;
    bytes = (size_t)head.count * sizeof(*items);
    if (arg > (uintptr_t)-1 - sizeof(head) || arg + sizeof(head) > (uintptr_t)-1 - bytes)
        return -EFAULT;
    items = kmalloc(bytes);
    if (!items)
        return -ENOMEM;
    if (copy_from_user(items, (void __user *)(arg + sizeof(head)), bytes)) {
        kfree(items);
        return -EFAULT;
    }
    rc = udma_create(head.flags, head.count, items);
    kfree(items);
    return rc;
}

static const struct file_ops udma_file_ops = {NULL, NULL, NULL, udma_ioctl,
                                              NULL, NULL, NULL, FILE_OPS_UNLOCKED};
/* Linux 6.12.115: udmabuf.c:503-507, devtmpfs.c:122-130. */
static struct devfs_node udma_node = {"udmabuf", 10, 126, 0600, &udma_file_ops, NULL, NULL, 0};

/** Read the device number, or with arg 1 the variables of its uevent. */
static int32_t udma_show(void *obj, int arg, char *buf, uint32_t cap)
{
    const char *text = arg ? "MAJOR=10\nMINOR=126\nDEVNAME=udmabuf\n" : "10:126\n";
    uint32_t len = 0;

    (void)obj;
    while (text[len]) {
        if (len < cap)
            buf[len] = text[len];
        len++;
    }
    return (int32_t)len;
}

/** Find a shared directory: its handle or -errno.
 * Set made to its handle if made here, else 0. */
static int udma_dir(int parent, const char *name, int len, int *made)
{
    int h = sysfs_node_child(parent, name, len);

    *made = 0;
    if (h > 0)
        return h;
    h = sysfs_add_dir(parent, name);
    if (h > 0)
        *made = h;
    return h;
}

/** Publish the misc device under the big lock.
 * Return 0, or -errno with additions undone. */
static int udma_sysfs(void)
{
    static const struct sysfs_attr dev = {"dev", 0444u | SYSFS_SHOW_FREE, udma_show, NULL};
    int made[6] = {0, 0, 0, 0, 0, 0};
    int cls, virt, misc, dir, h, i;

    cls = udma_dir(sysfs_anchor(SYSFS_CLASS, 0), "misc", 4, &made[0]);
    if ((h = cls) < 0)
        goto fail;
    virt = udma_dir(sysfs_anchor(SYSFS_DEVICES, 0), "virtual", 7, &made[1]);
    if ((h = virt) < 0)
        goto fail;
    misc = udma_dir(virt, "misc", 4, &made[2]);
    if ((h = misc) < 0)
        goto fail;
    made[3] = dir = sysfs_add_dir(misc, "udmabuf");
    if ((h = dir) < 0)
        goto fail;
    if ((h = sysfs_add_attr(dir, &dev, NULL, 0)) < 0 ||
        (h = sysfs_add_uevent(dir, udma_show, NULL, 1)) < 0 ||
        (h = sysfs_add_link(dir, "subsystem", cls)) < 0)
        goto fail;
    made[4] = h = sysfs_add_link(cls, "udmabuf", dir);
    if (h < 0)
        goto fail;
    made[5] = h = sysfs_add_link(sysfs_anchor(SYSFS_DEV_CHAR, 0), "10:126", dir);
    if (h < 0)
        goto fail;
    sysfs_uevent(dir, "add", NULL);
    return 0;
fail:
    for (i = 5; i >= 0; i--)
        sysfs_remove(made[i]);
    return h;
}

/** Publish the udmabuf misc device during DRM startup. */
int32_t udmabuf_start(void)
{
    int32_t rc = devfs_node_register(&udma_node);

    if (rc)
        return rc;
    rc = udma_sysfs();
    if (rc)
        devfs_node_unregister(&udma_node);
    return rc;
}
