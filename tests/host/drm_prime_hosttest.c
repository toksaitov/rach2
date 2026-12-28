/* PRIME sharing, cache identity and lifetimes over the real GEM and dma-buf
 * code, the cache's set by handle id and its hash's growth, an import and an
 * export whose handle another thread closes meanwhile, an export during the
 * last put of an earlier dma-buf, and vgem's fences on a buffer another
 * device imports, with their calls' locks; frames, descriptor tables, device
 * regions and the commit worker are host models.
 * host-deps: rach2/sys/lib/rbtree.c
 * host-deps: rach2/sys/tick.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/fd_flat.c
 * host-deps: tests/host/compat/mutex_none.c
 */
#include "drm/drm_gem.c"
#include "drm/drm_prime.c"
#include "dmabuf/fence.c"
#include "dmabuf/dmabuf.c"
#include "dmabuf/sync_file.c"
#include "dmabuf/udmabuf.c"
#include "drm/vgem.c"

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

extern int printf(const char *format, ...);
extern void *calloc(unsigned long n, unsigned long size);
extern void free(void *p);

struct percpu cpu_table[NR_CPUS];
static process_t self;
static fd_table_t table;
static fd_entry_t slots[64];
static struct open_file descriptions[64];
static int failures, wakes, wait_mode;
static int64_t now_ns;
static struct dma_fence *signal_on_wait;

#define CHECK(c, s)                                  \
    do {                                             \
        if (!(c)) {                                  \
            printf("drm-prime-test: fail: %s\n", s); \
            failures++;                              \
        }                                            \
    } while (0)

/** Fixed monotonic clock. */
void rtc_monotonic(int64_t *sec, int64_t *ns)
{
    *sec = now_ns / 1000000000ll;
    *ns = now_ns % 1000000000ll;
}
/** Fixed tick count. */
uint64_t rtc_ticks_now(void)
{
    return (uint64_t)(now_ns / TICK_NS);
}
/** Initialize a model queue. */
void wait_queue_init(wait_queue_t *wq)
{
    k_memset(wq, 0, sizeof(*wq));
}
/** Record a wake without scheduling. */
void wq_wake(wait_queue_t *wq, uint32_t kinds)
{
    (void)wq;
    (void)kinds;
    wakes++;
}
/** Wake every modeled kind. */
void wq_wake_all(wait_queue_t *wq)
{
    wq_wake(wq, WQ_ALL);
}
/** Advance to an armed timeout or complete a producer during the sleep. */
int wq_wait_event(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    if (wait_mode == 1)
        return -EINTR;
    if (signal_on_wait)
        dma_fence_signal(signal_on_wait);
    else
        now_ns = (int64_t)current_proc->wakeup_tick * TICK_NS;
    CHECK(cond(arg), "wait condition after scheduled event");
    return 0;
}
/** Uninterruptible waits ignore the model's interrupt. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    int saved = wait_mode, rc;
    wait_mode = 0;
    rc = wq_wait_event(wq, cond, arg);
    wait_mode = saved;
    return rc;
}
/** Copy from a real test address, refusing the model's invalid page. */
int copy_from_user(void *dst, const void __user *src, size_t n)
{
    if ((uintptr_t)src < 4096)
        return -EFAULT;
    k_memcpy(dst, src, n);
    return 0;
}
/** Copy to a real test address. */
int copy_to_user(void __user *dst, const void *src, size_t n)
{
    if ((uintptr_t)dst < 4096)
        return -EFAULT;
    k_memcpy(dst, src, n);
    return 0;
}
/** Allocate a descriptor in the model's bounded table. */
int fd_alloc(fd_table_t *t)
{
    int i;
    for (i = 0; i < 64; i++)
        if (t->chunks[0][i].type == FD_TYPE_NONE) {
            k_memset(&descriptions[i], 0, sizeof(descriptions[i]));
            t->chunks[0][i].ofd = &descriptions[i];
            return i;
        }
    return -EMFILE;
}
/** Find a live model descriptor. */
fd_entry_t *fd_get(fd_table_t *t, int fd)
{
    return fd >= 0 && fd < 64 && t->chunks[0][fd].type != FD_TYPE_NONE ? &t->chunks[0][fd] : NULL;
}
/** Release the object attached to a model descriptor. */
int fd_free(fd_table_t *t, int fd)
{
    fd_entry_t *e = fd_get(t, fd);
    if (!e)
        return -EBADF;
    if (e->ops && e->ops->close)
        e->ops->close(e);
    k_memset(e, 0, sizeof(*e));
    return 0;
}

static int allocations, fail_after = -1;

/** Allocate zeroed model storage, optionally failing a chosen allocation. */
void *kmalloc(size_t size)
{
    void *p;
    if (fail_after == 0)
        return NULL;
    if (fail_after > 0)
        fail_after--;
    p = calloc(1, size);
    if (p)
        allocations++;
    return p;
}

/** Kernel zeroed allocation over the same fault counter. */
void *kzalloc(size_t size)
{
    return kmalloc(size);
}

/** Drop one tracked allocation. */
void kfree(void *p)
{
    if (p)
        allocations--;
    free(p);
}

/** Hold a modeled device. */
void drm_dev_get(struct drm_device *dev)
{
    dev->refs++;
}

/** Drop a modeled device; its record belongs to the test. */
void drm_dev_put(struct drm_device *dev)
{
    dev->refs--;
}

struct model_frame {
    uintptr_t phys;
    unsigned refs;
};
static struct model_frame frames[64];
static int frames_live, pins, writers;

/** Release one page hold, freeing its bytes when the final holder goes. */
uint32_t frame_unref(uintptr_t phys)
{
    unsigned i;
    for (i = 0; i < 64; i++) {
        if (frames[i].phys == phys) {
            unsigned left = --frames[i].refs;
            if (!left) {
                free((void *)phys);
                frames[i].phys = 0;
                frames_live--;
            }
            return left;
        }
    }
    CHECK(0, "release known frame");
    return 0;
}

/** Take one more hold of the page `phys` for a pin: 0, or -ENOMEM. */
int frame_pin(uintptr_t phys)
{
    unsigned i;
    for (i = 0; i < 64; i++) {
        if (frames[i].phys == phys) {
            frames[i].refs++;
            pins++;
            return 0;
        }
    }
    CHECK(0, "pin known frame");
    return -ENOMEM;
}

/** Let go of a pin and of its hold. */
void frame_unpin(uintptr_t phys)
{
    pins--;
    frame_unref(phys);
}

/** The size the row gave the file. */
uint64_t shmem_size(const struct shmem *sh)
{
    return sh->size;
}

/** Count a writable mapping, which nothing refuses here. */
int shmem_map_writable(struct shmem *sh)
{
    (void)sh;
    writers++;
    return 0;
}

/** Take the count of a writable mapping back. */
void shmem_unmap_writable(struct shmem *sh)
{
    (void)sh;
    writers--;
}

/** Nothing: the model's record needs no lock and no list of spaces. */
void shmem_init(struct shmem *sh)
{
    (void)sh;
}

/** Find a resident page in the model's single leaf. */
uintptr_t shmem_resident(struct shmem *sh, uint32_t page)
{
    return sh->root && page < 64 ? sh->root[page] : 0;
}

/** Allocate and zero the requested pages, retaining their shmem holds. */
int shmem_allocate(struct shmem *sh, uint64_t off, uint64_t len)
{
    unsigned i;
    uint32_t page;
    if (!sh->root) {
        sh->root = kzalloc(64 * sizeof(uintptr_t));
        if (!sh->root)
            return -ENOMEM;
    }
    for (page = (uint32_t)(off >> 12); page < (off + len) >> 12; page++) {
        if (page >= 64)
            return -ENOMEM;
        if (shmem_resident(sh, page))
            continue;
        for (i = 0; i < 64 && frames[i].refs; i++)
            ;
        if (i == 64)
            return -ENOMEM;
        frames[i].phys = (uintptr_t)calloc(1, PAGE_SIZE);
        frames[i].refs = 1;
        frames_live++;
        sh->root[page] = frames[i].phys;
    }
    return 0;
}

/** Take a hold of a resident or newly allocated page. */
uintptr_t shmem_map_page(struct shmem *sh, uint32_t page)
{
    uintptr_t phys;
    unsigned i;
    if (shmem_allocate(sh, (uint64_t)page << 12, PAGE_SIZE))
        return 0;
    phys = shmem_resident(sh, page);
    for (i = 0; i < 64; i++) {
        if (frames[i].phys == phys) {
            frames[i].refs++;
            return phys;
        }
    }
    return 0;
}

/** Release shmem's pages; an udmabuf pin can keep their bytes alive. */
void shmem_free(struct shmem *sh)
{
    unsigned i;
    if (!sh->root)
        return;
    for (i = 0; i < 64; i++) {
        if (sh->root[i])
            frame_unref(sh->root[i]);
    }
    kfree(sh->root);
    sh->root = NULL;
}

struct model_region {
    struct vm_file vf;
    const struct vm_device_ops *ops;
    void *obj;
    uint32_t cache;
};

/** Record a shared device mapping and its ownership, or refuse it. */
int vm_device_map(vma_t *vma, const struct vm_device_ops *ops, void *obj, uint32_t cache)
{
    struct model_region *r;
    if (vma->type != VM_SHARED)
        return -EINVAL;
    r = kzalloc(sizeof(*r));
    if (!r)
        return -ENOMEM;
    r->ops = ops;
    r->obj = obj;
    r->cache = cache;
    vma->file = &r->vf;
    return 0;
}

/** Nothing to free: the model lists no space that maps an object. */
void paging_spaces_free(struct vm_spaces *s)
{
    (void)s;
}

/** Release a mapped region's object once at final unmap. */
static void unmap(vma_t *vma)
{
    struct model_region *r = (struct model_region *)vma->file;
    r->ops->put(r->obj);
    kfree(r);
    vma->file = NULL;
}

/** Fault a page through the recorded production mapping operations. */
static uintptr_t mapped_page(vma_t *vma, uint32_t page)
{
    struct model_region *r = (struct model_region *)vma->file;
    uintptr_t phys = 0;
    if (r->ops->page(r->obj, page, &phys))
        return 0;
    return phys;
}

static struct shmem memfd_pages;
const struct vfs_type vfs_tmpfs_type = {0};
static struct vfs_mount memfd_mount;

/** A model memfd's shmem backing. */
struct shmem *tmpfs_shmem(void *node)
{
    (void)node;
    return &memfd_pages;
}

/** The model memfd is sealed against shrink, as udmabuf requires. */
uint32_t tmpfs_seals(void *node)
{
    (void)node;
    return TMPFS_SEAL_SHRINK;
}

/** No loop device stands on the model memfd. */
int loop_backs(struct vfs_mount *mnt, void *node)
{
    (void)mnt;
    (void)node;
    return 0;
}

/** Node publication is outside these rows. */
int32_t devfs_node_register(struct devfs_node *node)
{
    (void)node;
    return 0;
}

/** Node withdrawal is outside these rows. */
void devfs_node_unregister(struct devfs_node *node)
{
    (void)node;
}

/** No sysfs directories in this model; device startup is outside its rows. */
int sysfs_anchor(int node, int key)
{
    (void)node;
    (void)key;
    return -ENODEV;
}

/** No child of an absent model directory. */
int sysfs_node_child(int dir, const char *name, int len)
{
    (void)dir;
    (void)name;
    (void)len;
    return 0;
}

/** Refuse a directory below an absent sysfs parent. */
int sysfs_add_dir(int parent, const char *name)
{
    (void)parent;
    (void)name;
    return -ENOENT;
}

/** Refuse an attribute below an absent sysfs parent. */
int sysfs_add_attr(int parent, const struct sysfs_attr *attr, void *obj, int arg)
{
    (void)parent;
    (void)attr;
    (void)obj;
    (void)arg;
    return -ENOENT;
}

/** Refuse a uevent file below an absent sysfs parent. */
int sysfs_add_uevent(int dir, sysfs_show_t show, void *obj, int arg)
{
    (void)dir;
    (void)show;
    (void)obj;
    (void)arg;
    return -ENOENT;
}

/** Refuse a link below an absent sysfs parent. */
int sysfs_add_link(int parent, const char *name, int target)
{
    (void)parent;
    (void)name;
    (void)target;
    return -ENOENT;
}

/** No sysfs entry to remove. */
void sysfs_remove(int handle)
{
    (void)handle;
}

/** Refuse an event from an absent sysfs device. */
int32_t sysfs_uevent(int dir, const char *action, const char *env)
{
    (void)dir;
    (void)action;
    (void)env;
    return -ENOENT;
}

/** No log on the host. */
void klog(int level, const char *subsystem, const char *fmt, ...)
{
    (void)level;
    (void)subsystem;
    (void)fmt;
}
/** Unused: these rows do not probe vgem. */
void drm_dev_init(struct drm_device *dev, const struct drm_driver *drv)
{
    dev->driver = drv;
}
/** Unused: these rows do not probe vgem. */
int32_t drm_dev_register(struct drm_device *dev)
{
    (void)dev;
    return -ENODEV;
}

/* The commit worker's queue of delayed works, which `expire` runs. */
static struct drm_work *works[8];
static uint32_t last_due_ms;

/** Queue `work` as the commit worker does, holding its device. */
void drm_dev_work_later_ms(struct drm_device *dev, struct drm_work *work, uint32_t ms)
{
    int i;

    last_due_ms = ms;
    if (work->queued)
        return;
    for (i = 0; i < 8 && works[i]; i++) {
    }
    CHECK(i < 8, "work queue has room");
    if (i == 8)
        return;
    drm_dev_get(dev);
    work->dev = dev;
    work->queued = 1;
    works[i] = work;
}

/** Take `work` off the queue, dropping its device: 1, or 0 when it was not
 * queued. */
int drm_dev_work_cancel(struct drm_work *work)
{
    int i;

    if (!work->queued)
        return 0;
    for (i = 0; i < 8; i++) {
        if (works[i] == work)
            works[i] = NULL;
    }
    work->queued = 0;
    drm_dev_put(work->dev);
    return 1;
}

/** Run every queued work, as the worker does once their time has come. */
static void expire(void)
{
    struct drm_work *w;
    int i;

    for (i = 0; i < 8; i++) {
        if ((w = works[i]) != NULL) {
            works[i] = NULL;
            w->queued = 0;
            w->fn(w);
            drm_dev_put(w->dev);
        }
    }
}

static const struct drm_driver driver = {.ident = DRM_IDENT_VKMS,
                                         .dumb_create = drm_gem_shmem_dumb_create};
static struct drm_device exporter, importer;
static struct drm_file a, b, c;

/** Create a two-page shmem object, returning its handle and borrowed object. */
static struct drm_gem_object *new_object(uint32_t *handle)
{
    struct drm_gem_shmem_object *s = drm_gem_shmem_create(&exporter, 8192, 1);
    CHECK(s != NULL, "create source");
    CHECK(!drm_gem_handle_create(&a, &s->base, handle), "create source handle");
    drm_gem_object_put(&s->base);
    return &s->base;
}

/** Export one handle with a chosen descriptor mode. */
static int export_fd(struct drm_file *file, uint32_t handle, uint32_t flags)
{
    struct drm_prime_handle args = {0, 0, -1};
    args.handle = handle;
    args.flags = flags;
    CHECK(!drm_prime_handle_to_fd_ioctl(file->dev, &args, file), "export handle");
    return args.fd;
}

/** Import one descriptor, checking Linux's ignored import flags. */
static uint32_t import_fd(struct drm_file *file, int fd)
{
    struct drm_prime_handle args = {0, 0xffffffffu, -1};
    args.fd = fd;
    CHECK(!drm_prime_fd_to_handle_ioctl(file->dev, &args, file), "import fd");
    return args.handle;
}

/** Initialize one page of shared mapping at a chosen offset. */
static void mapping(vma_t *vma, uint32_t offset)
{
    k_memset(vma, 0, sizeof(*vma));
    vma->type = VM_SHARED;
    vma->start = PAGE_SIZE;
    vma->end = 2 * PAGE_SIZE;
    vma->pgoff = offset;
}

/** Check handle reuse, self-import and a second device's shared pages. */
static void sharing(void)
{
    uint32_t handle, other, cross;
    int fd, again, reexport;
    struct drm_gem_object *obj = new_object(&handle), *imported;
    struct dma_buf *buf;
    struct dma_fence *f = kzalloc(sizeof(*f));
    vma_t vma, direct;
    uintptr_t phys;

    fd = export_fd(&a, handle, DRM_CLOEXEC | DRM_RDWR);
    again = export_fd(&a, handle, 0);
    buf = dma_buf_get(fd);
    CHECK(buf == obj->dma_buf && slots[again].priv == buf, "exports share identity");
    CHECK((slots[fd].flags & FD_FLAG_CLOEXEC) && !(slots[again].flags & FD_FLAG_CLOEXEC),
          "close-on-exec belongs to the descriptor");
    CHECK(slots[again].flags & FD_FLAG_WRITE, "reexport preserves first export access");
    CHECK(import_fd(&a, fd) == handle, "self-import returns original handle");
    other = import_fd(&b, fd);
    CHECK(drm_handle_find(&b.objects, other) == obj, "same device returns original object");
    CHECK(import_fd(&b, again) == other, "repeated import returns same handle");
    cross = import_fd(&c, fd);
    imported = drm_handle_find(&c.objects, cross);
    CHECK(imported != obj && imported->import == buf, "other device imports buffer");
    CHECK(imported->resv == obj->resv, "both objects share implicit fences");
    dma_fence_init(f, NULL, dma_fence_context_alloc(1), 1);
    CHECK(!dma_resv_add_fence(imported->resv, f, 1) && obj->resv->write == f,
          "imported producer reaches source reservation");
    dma_fence_signal(f);
    dma_fence_put(f);
    reexport = export_fd(&c, cross, DRM_RDWR);
    CHECK(slots[reexport].priv == buf, "import reexports original dma-buf");
    {
        struct drm_mode_map_dumb m;
        k_memset(&m, 0, sizeof(m));
        m.handle = cross;
        CHECK(drm_mode_mmap_dumb_ioctl(&importer, &m, &c) == -EINVAL,
              "MAP_DUMB refuses imported objects");
    }
    CHECK(!drm_gem_create_mmap_offset(imported), "driver can map imported object");
    mapping(&vma, (uint32_t)(imported->mmap_offset >> PAGE_SHIFT));
    CHECK(!drm_gem_mmap(&c, &vma), "map import through GEM");
    mapping(&direct, 0);
    CHECK(!slots[fd].ops->mmap(&slots[fd], &direct), "map dma-buf descriptor");
    phys = mapped_page(&vma, 0);
    CHECK(phys && phys == mapped_page(&direct, 0), "both mappings share physical page");
    CHECK(((struct model_region *)vma.file)->cache == VM_PROT_WC,
          "import retains export cache type");
    *(uint32_t *)phys = 0xaabbccddu;
    drm_gem_release(&a);
    CHECK(import_fd(&b, fd) == other, "export survives exporter file exit");
    fd_free(&table, fd);
    fd_free(&table, again);
    fd_free(&table, reexport);
    drm_gem_release(&b);
    drm_gem_release(&c);
    dma_buf_put(buf);
    CHECK(mapped_page(&vma, 0) == phys && *(uint32_t *)mapped_page(&direct, 0) == 0xaabbccddu,
          "mappings survive all descriptors and handles");
    unmap(&direct);
    CHECK(exporter.objects && importer.objects, "import mapping keeps both devices alive");
    exporter.unplugged = 1;
    CHECK(!mapped_page(&vma, 0), "source device loss refuses later import faults");
    exporter.unplugged = 0;
    unmap(&vma);
    CHECK(!exporter.objects && !importer.objects && !frames_live,
          "last mapping frees imported and exported storage");
}

/** Check cache removal, handle reuse and the mode of a read-only export. */
static void caches(void)
{
    uint32_t handle, imported, replacement;
    int fd, back;
    struct drm_gem_object *obj = new_object(&handle), *different;
    struct dma_buf *buf;
    fd = export_fd(&a, handle, 0);
    CHECK(!(slots[fd].flags & FD_FLAG_WRITE), "first export without RDWR is read-only");
    buf = dma_buf_get(fd);
    imported = import_fd(&c, fd);
    CHECK(!drm_gem_handle_delete(&c, imported), "close imported handle");
    different = new_object(&replacement);
    CHECK(different != obj, "second source object is distinct");
    CHECK(!drm_gem_handle_create(&c, different, &replacement) && replacement == imported,
          "closed handle number can be reused");
    imported = import_fd(&c, fd);
    CHECK(imported != replacement && drm_handle_find(&c.objects, imported) != different,
          "cache never returns reused unrelated handle");
    drm_gem_release(&a);
    back = export_fd(&c, imported, DRM_RDWR);
    CHECK(slots[back].priv == buf, "export after original handle closed keeps identity");
    fd_free(&table, back);
    fd_free(&table, fd);
    dma_buf_put(buf);
    drm_gem_release(&c);
    CHECK(!exporter.objects && !importer.objects, "cache references released at close");
}

/** Import a real udmabuf made from modeled sealed memfd pages. */
static void udmabuf_import(void)
{
    struct udmabuf_create_item item = {0, 0, 0, 8192};
    struct drm_gem_object *obj;
    uint32_t handle;
    int memfd = fd_alloc(&table), fd, back;
    vma_t vma;
    uintptr_t phys;
    slots[memfd].type = FD_TYPE_FILE;
    memfd_mount.type = &vfs_tmpfs_type;
    descriptions[memfd].vmnt = &memfd_mount;
    memfd_pages.size = 8192;
    item.memfd = (uint32_t)memfd;
    fd = udma_create(UDMABUF_FLAGS_CLOEXEC, 1, &item);
    CHECK(fd >= 0 && pins == 2, "udmabuf pins both memfd pages");
    CHECK(writers == 0, "the range counts as mapped to write only until its pages are pinned");
    handle = import_fd(&c, fd);
    CHECK(import_fd(&c, fd) == handle, "udmabuf import cache");
    obj = drm_handle_find(&c.objects, handle);
    CHECK(obj->resv == obj->import->resv, "udmabuf reservation shared");
    CHECK(!drm_gem_create_mmap_offset(obj), "udmabuf GEM offset");
    mapping(&vma, (uint32_t)(obj->mmap_offset >> PAGE_SHIFT));
    CHECK(!drm_gem_mmap(&c, &vma), "map udmabuf import");
    phys = mapped_page(&vma, 1);
    CHECK(phys == shmem_resident(&memfd_pages, 1), "import reads original memfd pages");
    back = export_fd(&c, handle, DRM_RDWR);
    CHECK(slots[back].priv == slots[fd].priv, "udmabuf reexport identity");
    fd_free(&table, memfd);
    shmem_free(&memfd_pages);
    fd_free(&table, fd);
    fd_free(&table, back);
    drm_gem_release(&c);
    CHECK(frames_live == 2 && mapped_page(&vma, 1) == phys,
          "pins outlive memfd, dma-buf fds and handles");
    unmap(&vma);
    CHECK(!frames_live && pins == 0, "last udmabuf import mapping frees pinned frames");
}

/** Fail each allocation in export and import, then retry on the same files. */
static void failures_and_flags(void)
{
    struct drm_prime_handle args = {123, 4, -1};
    struct drm_gem_object *obj;
    uint32_t handle;
    int fd, i, rc, filled[64], count;
    CHECK(drm_prime_handle_to_fd_ioctl(&exporter, &args, &a) == -EINVAL,
          "export refuses unknown flags");
    args.flags = 0;
    CHECK(drm_prime_handle_to_fd_ioctl(&exporter, &args, &a) == -ENOENT,
          "export refuses unknown handle");
    CHECK(drm_prime_fd_to_handle_ioctl(&exporter, &args, &a) == -EBADF,
          "import refuses absent descriptor");
    fd = fd_alloc(&table);
    slots[fd].type = FD_TYPE_FILE;
    args.fd = fd;
    CHECK(drm_prime_fd_to_handle_ioctl(&exporter, &args, &a) == -EINVAL,
          "import refuses ordinary file");
    fd_free(&table, fd);
    obj = new_object(&handle);
    args.handle = handle;
    fail_after = 0;
    CHECK(drm_prime_handle_to_fd_ioctl(&exporter, &args, &a) == -ENOMEM && !obj->dma_buf,
          "export allocation failure retains source");
    fail_after = -1;
    fd = export_fd(&a, handle, DRM_RDWR);
    args.fd = fd;
    slots[fd].flags |= FD_FLAG_PATH;
    CHECK(drm_prime_fd_to_handle_ioctl(&importer, &args, &c) == -EINVAL,
          "import refuses O_PATH descriptors");
    slots[fd].flags &= ~FD_FLAG_PATH;
    for (count = 0; count < 64; count++) {
        filled[count] = fd_alloc(&table);
        if (filled[count] < 0)
            break;
        slots[filled[count]].type = FD_TYPE_FILE;
    }
    CHECK(drm_prime_handle_to_fd_ioctl(&exporter, &args, &a) == -EMFILE,
          "descriptor exhaustion preserves cached buffer");
    for (i = 0; i < count; i++)
        fd_free(&table, filled[i]);
    for (i = 0; i < 2; i++) {
        fail_after = i;
        rc = drm_prime_fd_to_handle_ioctl(&importer, &args, &c);
        fail_after = -1;
        CHECK(rc == -ENOMEM && !drm_handle_next(&c.objects, 1) && !importer.objects,
              "import allocation failure unwinds all references");
    }
    CHECK(!drm_prime_fd_to_handle_ioctl(&importer, &args, &c), "retry failed import");
    drm_gem_release(&c);
    drm_gem_release(&a);
    fd_free(&table, fd);
    CHECK(!exporter.objects && !importer.objects, "failure paths leave no objects");
}

/* The runs of `locked_import`, and those that found the file's lock held. */
static int hook_runs, hook_locked;

/** A driver's import, which may sleep: note whether `c` holds its
 * `prime_lock`, which keeps every other import of the file out meanwhile. */
static struct drm_gem_object *locked_import(struct drm_device *dev, struct dma_buf *buf,
                                            int32_t *err)
{
    struct drm_gem_shmem_object *s;

    hook_runs++;
    hook_locked += mutex_held(&c.prime_lock);
    s = drm_gem_shmem_create(dev, buf->size, 0);
    if (!s) {
        *err = -ENOMEM;
        return NULL;
    }
    return &s->base;
}

static int unmappable_freed;

/** The free of an object without `mmap`. */
static void unmappable_free(struct drm_gem_object *obj)
{
    (void)obj;
    unmappable_freed++;
}

static const struct drm_gem_object_funcs unmappable_funcs = {
    unmappable_free, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};

/** MAP_DUMB of an object without `mmap`, as i915's adopted firmware
 * framebuffer is: ENODEV, as Linux's i915 refuses a stolen object. */
static void unmappable(void)
{
    static struct drm_gem_object obj;
    struct drm_mode_map_dumb m;
    uint32_t h = 0;

    drm_gem_object_init(&importer, &obj, PAGE_SIZE, &unmappable_funcs);
    CHECK(drm_gem_handle_create(&c, &obj, &h) == 0, "a handle on an object without mmap");
    drm_gem_object_put(&obj);
    k_memset(&m, 0, sizeof(m));
    m.handle = h;
    CHECK(drm_mode_mmap_dumb_ioctl(&importer, &m, &c) == -ENODEV && m.offset == 0 &&
              obj.mmap_offset == 0,
          "MAP_DUMB refuses an object without mmap with ENODEV");
    CHECK(drm_gem_handle_delete(&c, h) == 0 && unmappable_freed == 1,
          "the object freed with its handle");
}

/** Two imports of one buffer by one file: the driver's hook, which may
 * sleep, runs under the file's lock from the look for a handle to its
 * making, so the second import finds the first's handle, and one object is
 * made. */
static void one_import(void)
{
    struct drm_driver custom = driver;
    uint32_t source, handle;
    int fd;

    new_object(&source);
    custom.gem_prime_import = locked_import;
    importer.driver = &custom;
    fd = export_fd(&a, source, DRM_RDWR);
    handle = import_fd(&c, fd);
    CHECK(hook_runs == 1 && hook_locked == 1 && !mutex_held(&c.prime_lock),
          "the driver's import runs under the file's lock, which the call gives back");
    CHECK(import_fd(&c, fd) == handle && hook_runs == 1 &&
              drm_handle_next(&c.objects, 1) == handle && !drm_handle_next(&c.objects, handle + 1),
          "a second import returns the handle already made");
    CHECK(importer.objects && !importer.objects->dev_next, "one object is made for the buffer");
    drm_gem_release(&a);
    drm_gem_release(&c);
    fd_free(&table, fd);
    importer.driver = &driver;
}

/** Whether the devices' and the files' locks are all free, as between
 * calls; the host's spinlock traps on one taken twice. */
static int locks_free(void)
{
    return !exporter.object_lock.locked && !importer.object_lock.locked &&
           !exporter.event_lock.locked && !a.objects.lock.locked && !b.objects.lock.locked &&
           !c.objects.lock.locked;
}

/** The PRIME cache set by handle id: refused for no handle and for a
 * handle to another object, which an export that raced a close and a new
 * handle would meet; refused while a cache is set, which an export that
 * raced another export of the same handle meets, the first cache kept. */
static void cache_by_id(void)
{
    uint32_t h1, h2;
    struct drm_gem_object *o1 = new_object(&h1), *o2 = new_object(&h2);
    struct dma_buf *mine, *other;
    int fd;

    fd = export_fd(&a, h1, DRM_RDWR);
    mine = dma_buf_get(fd);
    CHECK(drm_handle_set_prime(&a.objects, 9, o1, mine) == -ENOENT &&
              drm_handle_set_prime(&a.objects, h2, o1, mine) == -ENOENT && locks_free(),
          "a cache is set only on a handle to its object");
    other = dma_buf_export(o2->size, &prime_ops, o2, o2->resv);
    drm_gem_object_get(o2);
    CHECK(drm_handle_set_prime(&a.objects, h1, o1, other) == -EEXIST &&
              drm_handle_prime_find(&a.objects, mine) == h1 &&
              !drm_handle_prime_find(&a.objects, other) && locks_free(),
          "a second cache is refused and the first kept");
    CHECK(drm_handle_prime_get(&a.objects, h1) == mine && mine->refs == 4 &&
              !drm_handle_prime_get(&a.objects, h2) && !drm_handle_prime_get(&a.objects, 9),
          "a cache read takes a reference");
    dma_buf_put(mine);
    o2->dma_buf = mine;
    dma_buf_put(other);
    CHECK(o2->dma_buf == mine, "a released export clears only a pointer that names it");
    o2->dma_buf = NULL;
    fd_free(&table, fd);
    dma_buf_put(mine);
    drm_gem_release(&a);
    CHECK(!exporter.objects && locks_free(), "every reference released");
}

/** Forty exports cached on one file: the PRIME hash grows from 16 buckets
 * to 32 with its buckets allocated outside the table's lock, and every
 * cache is found by its dma-buf after the growth. */
static void cache_growth(void)
{
    uint32_t h[40];
    int fd[40], i, found = 1;

    for (i = 0; i < 40; i++) {
        new_object(&h[i]);
        fd[i] = export_fd(&a, h[i], 0);
    }
    for (i = 0; i < 40; i++) {
        found &= drm_handle_prime_find(&a.objects, slots[fd[i]].priv) == h[i];
    }
    CHECK(found && a.objects.prime_buckets == 32 && a.objects.prime_count == 40 && locks_free(),
          "every cache found after the hash grows");
    for (i = 0; i < 40; i += 2) {
        drm_gem_handle_delete(&a, h[i]);
    }
    for (found = 1, i = 1; i < 40; i += 2) {
        found &= drm_handle_prime_find(&a.objects, slots[fd[i]].priv) == h[i];
    }
    CHECK(found && a.objects.prime_count == 20 &&
              !drm_handle_prime_find(&a.objects, slots[fd[0]].priv),
          "a closed handle leaves the hash, and the rest stay");
    for (i = 0; i < 40; i++) {
        fd_free(&table, fd[i]);
    }
    drm_gem_release(&a);
    CHECK(!exporter.objects && locks_free(), "the exports go with their handles");
}

extern void (*host_spin_hook)(struct spinlock *lock); /* called before each take of a lock */

/* The other thread of the two rows below: before the take number `close_at`
 * of the lock of `close_file`'s handles it closes the handle `close_id`, and
 * with `close_next` gives its number to that object. `close_done` says that
 * the handle was there. */
static struct drm_file *close_file;
static struct drm_gem_object *close_next;
static uint32_t close_id;
static int close_at, close_done;

/** Run the other thread at its turn. */
static void close_beside(struct spinlock *lock)
{
    uint32_t id = 0;

    if (lock != &close_file->objects.lock || --close_at != 0) {
        return;
    }
    host_spin_hook = NULL;
    close_done = drm_gem_handle_delete(close_file, close_id) == 0;
    if (close_done && close_next) {
        CHECK(!drm_gem_handle_create(close_file, close_next, &id) && id == close_id,
              "the number closed goes to the next handle");
    }
}

/** Have the other thread close `id` of `file` at the take `at`, and give its
 * number to `next` unless that is NULL. */
static void close_turn(struct drm_file *file, uint32_t id, struct drm_gem_object *next, int at)
{
    close_file = file;
    close_id = id;
    close_next = next;
    close_at = at;
    close_done = 0;
    host_spin_hook = close_beside;
}

/** An import beside a thread that closes its handle, whose number it knows
 * from an earlier import, before each take of the table's lock in turn, and
 * one that gives the number to another object too: every import succeeds, and
 * the other object keeps its handle. The first import on the file makes the
 * hash of dma-bufs too. */
static void import_beside_close(void)
{
    struct drm_prime_handle args = {0, 0, -1};
    uint32_t source, other;
    struct drm_gem_object *obj = new_object(&source), *next = new_object(&other);
    int at, take, rc, all = 1, kept = 1, fd = export_fd(&a, source, DRM_RDWR);

    args.fd = fd;
    for (take = 0; take < 2; take++) {
        for (at = 1; at <= 12; at++) {
            close_turn(&b, 1, take ? next : NULL, at);
            rc = drm_prime_fd_to_handle_ioctl(&exporter, &args, &b);
            host_spin_hook = NULL;
            all &= rc == 0 && locks_free();
            kept &= !close_done || !take || drm_handle_find(&b.objects, 1) == next;
            kept &= close_done || drm_handle_find(&b.objects, 1) == obj;
            drm_gem_release(&b);
        }
    }
    CHECK(all, "an import succeeds when another thread closes its new handle");
    CHECK(kept, "an import closes no handle that another thread was given");
    fd_free(&table, fd);
    drm_gem_release(&a);
    CHECK(!exporter.objects && locks_free(), "the imports closed beside leave nothing");
}

/** An export beside such a thread: once it has found the handle's object, the
 * export succeeds with that object's dma-buf, and the object that got the
 * number is not taken for it. */
static void export_beside_close(void)
{
    struct drm_prime_handle args = {0, DRM_RDWR, -1};
    uint32_t handle, other;
    struct drm_gem_object *obj, *next = new_object(&other);
    struct dma_buf *buf;
    int at, take, rc, all = 1, right = 1;

    for (take = 0; take < 2; take++) {
        for (at = 1; at <= 8; at++) {
            obj = new_object(&handle);
            drm_gem_object_get(obj);
            args.handle = handle;
            close_turn(&a, handle, take ? next : NULL, at);
            rc = drm_prime_handle_to_fd_ioctl(&exporter, &args, &a);
            host_spin_hook = NULL;
            /* A close before the first take comes before the lookup. */
            all &= rc == (at > 1 || take ? 0 : -ENOENT) && locks_free();
            if (rc == 0) {
                buf = slots[args.fd].priv;
                right &= buf->priv == (at > 1 ? obj : next);
                right &=
                    drm_handle_prime_find(&a.objects, buf) == (!close_done || at == 1 ? handle : 0);
                fd_free(&table, args.fd);
            }
            drm_gem_handle_delete(&a, handle);
            drm_gem_object_put(obj);
        }
    }
    CHECK(all, "an export succeeds when another thread closes its handle");
    CHECK(right, "such an export gives the object it found, and caches it on no other's handle");
    drm_gem_release(&a);
    CHECK(!exporter.objects && locks_free(), "the exports closed beside leave nothing");
}

/* The handle `b` has to the object of the two rows below, and the
 * descriptor of the export made through it. */
static uint32_t beside_handle;
static int beside_fd;

/** The release of a fence that a dma-buf's polls listened on, which the
 * buffer's last put drops before it releases the exporter: export the
 * object again from there. */
static void export_beside(struct dma_fence *f)
{
    (void)f;
    beside_fd = export_fd(&b, beside_handle, DRM_RDWR);
}

/** An export made while the last put of the object's earlier dma-buf runs
 * makes a buffer of its own, which that put's release leaves in place. */
static void export_beside_release(void)
{
    static const struct dma_fence_ops ops = {NULL, NULL, NULL, export_beside, NULL, NULL, 0};
    static struct dma_fence f;
    uint32_t handle;
    struct drm_gem_object *obj = new_object(&handle);
    struct dma_buf *first, *second;
    int fd;

    CHECK(!drm_gem_handle_create(&b, obj, &beside_handle), "a second file's handle");
    fd = export_fd(&a, handle, DRM_RDWR);
    first = slots[fd].priv;
    dma_fence_init(&f, &ops, dma_fence_context_alloc(1), 1);
    first->poll_fences[0] = &f;
    fd_free(&table, fd);
    beside_fd = -1;
    drm_gem_handle_delete(&a, handle);
    CHECK(beside_fd >= 0, "an export during the last put");
    second = slots[beside_fd].priv;
    CHECK(second != first, "an export takes no buffer whose last reference has gone");
    if (second != first) {
        CHECK(obj->dma_buf == second && second->refs == 2 && obj->refs == 2,
              "the earlier buffer's release leaves the new one and its references");
        fd = export_fd(&b, beside_handle, 0);
        CHECK(slots[fd].priv == second, "a later export finds the new buffer");
        fd_free(&table, fd);
    }
    fd_free(&table, beside_fd);
    drm_gem_release(&b);
    CHECK(!exporter.objects && locks_free(), "both buffers and the object go");
}

/** A driver's `export`, which may sleep, so that another file's export comes
 * between this one's two looks at the object: make it, and leave its buffer
 * as a last put does before its release. */
static int32_t export_between(struct drm_gem_object *obj)
{
    if (beside_fd < 0) {
        beside_fd = 0;
        beside_fd = export_fd(&b, beside_handle, DRM_RDWR);
        obj->dma_buf->refs = 0;
    }
    return 0;
}

/** The second look, after the buffer is made, takes none whose last
 * reference has gone either. */
static void export_after_release(void)
{
    static struct drm_gem_object_funcs funcs;
    uint32_t handle;
    struct drm_gem_object *obj = new_object(&handle);
    struct dma_buf *first, *second;
    int fd;

    funcs = *obj->funcs;
    funcs.export = export_between;
    obj->funcs = &funcs;
    CHECK(!drm_gem_handle_create(&b, obj, &beside_handle), "a second file's handle");
    beside_fd = -1;
    fd = export_fd(&a, handle, DRM_RDWR);
    first = slots[beside_fd].priv;
    second = slots[fd].priv;
    CHECK(second != first && obj->dma_buf == second && second->refs == 2,
          "the new buffer takes the place of one whose last reference has gone");
    first->refs = second == first ? first->refs + 2 : 2;
    fd_free(&table, beside_fd);
    drm_gem_release(&b);
    CHECK(obj->dma_buf == second, "the earlier buffer's release leaves the new one");
    fd_free(&table, fd);
    drm_gem_release(&a);
    CHECK(!exporter.objects && locks_free(), "both buffers and the object go");
}

/** Attach a vgem fence to `handle`, returning the ioctl's result. */
static int32_t vgem_attach(struct drm_file *file, uint32_t handle, uint32_t flags, uint32_t *id)
{
    struct drm_vgem_fence_attach arg;
    int32_t rc;

    k_memset(&arg, 0, sizeof(arg));
    arg.handle = handle;
    arg.flags = flags;
    rc = vgem_fence_attach_ioctl(file->dev, &arg, file);
    if (id)
        *id = arg.out_fence;
    return rc;
}

/** Signal vgem fence `id`, returning the ioctl's result. */
static int32_t vgem_signal(struct drm_file *file, uint32_t id, uint32_t flags)
{
    struct drm_vgem_fence_signal arg;

    arg.fence = id;
    arg.flags = flags;
    return vgem_fence_signal_ioctl(file->dev, &arg, file);
}

/** Whether the reservation of `obj` has work pending for a writer
 * (`write`) or a reader. */
static int resv_busy(struct drm_gem_object *obj, int write)
{
    struct dma_fence *f = dma_resv_snapshot(obj->resv, write);
    int busy = f && !dma_fence_is_signaled(f);

    dma_fence_put(f);
    return busy;
}

/**
 * vgem as IGT's cork uses it: a write-combined dumb buffer, exported and
 * imported by another device, held busy by a vgem fence until it is
 * signalled, and Linux's answers for every misuse, the timeout and the
 * close of a file with fences pending.
 */
static void vgem_fences(void)
{
    static const struct drm_driver vgem = {DRM_IDENT_VGEM,   vgem_open, vgem_postclose,
                                           vgem_dumb_create, NULL,      NULL,
                                           vgem_ioctls,      2,         NULL};
    struct drm_device vdev;
    struct drm_file v;
    struct drm_mode_create_dumb dumb;
    struct drm_gem_object *obj, *imported;
    uint32_t handle, cross, id, id2, id3;
    int fd;

    k_memset(&vdev, 0, sizeof(vdev));
    k_memset(&v, 0, sizeof(v));
    vdev.driver = &vgem;
    vdev.features = DRIVER_GEM | DRIVER_RENDER;
    vdev.refs = 1;
    v.dev = &vdev;
    CHECK(!vgem_open(&vdev, &v), "vgem open");
    CHECK(vgem_signal(&v, 0, 0) == -ENOENT, "fence 0 is ENOENT, IGT's vgem_has_fences");
    CHECK(vgem_signal(&v, 1, 0) == -ENOENT, "an id never given is ENOENT");
    k_memset(&dumb, 0, sizeof(dumb));
    dumb.width = dumb.height = 1;
    dumb.bpp = 32;
    CHECK(!vgem_dumb_create(&v, &vdev, &dumb) && dumb.size == PAGE_SIZE && dumb.pitch == 4,
          "dumb buffer of one pixel takes a page");
    handle = dumb.handle;
    obj = drm_handle_find(&v.objects, handle);
    CHECK(obj && obj->map_wc, "vgem maps its buffers write-combined");

    CHECK(vgem_attach(&v, handle, 2, NULL) == -EINVAL, "unknown flag is EINVAL");
    {
        struct drm_vgem_fence_attach arg;
        k_memset(&arg, 0, sizeof(arg));
        arg.handle = handle;
        arg.pad = 1;
        CHECK(vgem_fence_attach_ioctl(&vdev, &arg, &v) == -EINVAL, "pad is EINVAL");
    }
    CHECK(vgem_attach(&v, handle + 100, 0, NULL) == -ENOENT, "no such handle is ENOENT");
    CHECK(!works[0] && !works[1], "a refused attach leaves no timer");

    fd = export_fd(&v, handle, DRM_RDWR);
    cross = import_fd(&c, fd);
    imported = drm_handle_find(&c.objects, cross);
    CHECK(imported && imported->resv == obj->resv, "importer shares vgem's reservation");

    CHECK(!vgem_attach(&v, handle, VGEM_FENCE_WRITE, &id) && id == 1, "write fence is id 1");
    CHECK(last_due_ms == VGEM_FENCE_TIMEOUT_MS && works[0] && works[0]->queued,
          "fence expires in ten seconds");
    CHECK(resv_busy(imported, 0) && resv_busy(imported, 1),
          "importer's readers and writers wait for the vgem writer");
    CHECK(vgem_attach(&v, handle, 0, NULL) == -EBUSY, "reader behind a writer is EBUSY");
    CHECK(vgem_attach(&v, handle, VGEM_FENCE_WRITE, NULL) == -EBUSY,
          "writer behind a writer is EBUSY");
    CHECK(vgem_signal(&v, 1, 1) == -EINVAL, "signal flags are EINVAL");
    CHECK(!vgem_signal(&v, 1, 0), "signal the writer");
    CHECK(!works[0] && !works[1], "signal stops the timer");
    CHECK(!resv_busy(imported, 1), "importer is idle once the writer signals");
    CHECK(vgem_signal(&v, 1, 0) == -ENOENT, "a consumed id is ENOENT");

    CHECK(!vgem_attach(&v, handle, 0, &id2) && id2 == 2, "reader is id 2, ids not reused");
    CHECK(!vgem_attach(&v, handle, 0, &id3) && id3 == 3, "readers share a buffer");
    CHECK(!resv_busy(imported, 0) && resv_busy(imported, 1), "readers hold back writers alone");
    CHECK(vgem_attach(&v, handle, VGEM_FENCE_WRITE, NULL) == -EBUSY,
          "writer behind readers is EBUSY");
    CHECK(!vgem_signal(&v, id2, 0), "signal one reader");
    expire();
    CHECK(!resv_busy(imported, 1), "the other reader signals by itself at its timeout");
    CHECK(vgem_signal(&v, id3, 0) == -ETIMEDOUT, "signal after the timeout is ETIMEDOUT");

    CHECK(!vgem_attach(&v, handle, VGEM_FENCE_WRITE, &id) && id == 4, "write fence is id 4");
    CHECK(resv_busy(imported, 0), "importer waits for the new writer");
    CHECK(!mutex_held(&((struct vgem_file *)v.driver_priv)->lock),
          "each call gives the file's fence lock back");
    fd_free(&table, fd);
    drm_gem_release(&c);
    drm_gem_release(&v);
    vgem_postclose(&vdev, &v);
    CHECK(!works[0] && !works[1], "close stops the pending fence's timer");
    CHECK(!v.driver_priv && vdev.refs == 1, "close frees the table and the device's holds");
    CHECK(!vdev.objects, "the buffer goes with its last handle and import");
}

/** Run only the PRIME rows with each kernel ABI's structures. */
int main(void)
{
    table.chunks[0] = slots;
    table.cap = 64;
    self.fds = &table;
    cpu_table[0].current = &self;
    exporter.driver = &driver;
    exporter.features = DRIVER_GEM;
    exporter.refs = 1;
    importer.driver = &driver;
    importer.features = DRIVER_GEM;
    importer.refs = 1;
    a.dev = &exporter;
    b.dev = &exporter;
    c.dev = &importer;
    sharing();
    caches();
    udmabuf_import();
    failures_and_flags();
    one_import();
    cache_by_id();
    cache_growth();
    import_beside_close();
    export_beside_close();
    export_beside_release();
    export_after_release();
    unmappable();
    vgem_fences();
    CHECK(exporter.refs == 1 && importer.refs == 1, "device references return to baseline");
    CHECK(!allocations && !frames_live, "all allocations and frames released");
    printf("drm-prime-test: %s\n", failures ? "failed" : "ok");
    return failures != 0;
}
