/* The stall suite's load (tests/cases/machine.stall.json): six programs that
 * map their libraries and archives and hold heaps, a writer, virtio-gpu and
 * i915 objects and a holder of memory, under memory.low and memory.high,
 * with the kernel's counts of what reclaim did; with `stall.usb=MS`, the
 * delays of the scenario's key presses on a USB keyboard and the reads of a
 * USB stick beside it. */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PAGE     4096u
#define MIB      1048576u
#define PROGRAMS 6u /* the programs that map files and hold heaps */
#define LOAD_UID 1000
#define CG       "/sys/fs/cgroup"

/* The groups: the first program's, protected by memory.low; the second's,
 * held by memory.high; and the rest of the load's. */
#define LOW_GROUP  CG "/stall-low"
#define HIGH_GROUP CG "/stall-high"
#define LOAD_GROUP CG "/stall-load"

/* The counters of /proc/vmstat that the record compares between the start
 * of the load and its end. */
static const char *const counted[] = {"pgpgin",
                                      "pgpgout",
                                      "pgscan_kswapd",
                                      "pgscan_direct",
                                      "pgscan_direct_throttle",
                                      "pgsteal_kswapd",
                                      "pgsteal_direct",
                                      "pageoutrun",
                                      "pgscan_file",
                                      "pgsteal_file",
                                      "workingset_refault_file",
                                      "workingset_activate_file",
                                      "unevictable_pgs_culled",
                                      "oom_kill",
                                      NULL};

/* Linux's virtgpu_drm.h, the four calls the graphics worker makes. */
struct virtgpu_map {
    uint64_t offset;
    uint32_t handle, pad;
};
struct virtgpu_create {
    uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags,
        bo_handle, res_handle, size, stride;
};
struct virtgpu_transfer {
    uint32_t bo_handle, x, y, z, w, h, d, level, offset, stride, layer_stride;
};
struct virtgpu_wait {
    uint32_t handle, flags;
};
#define VIRTGPU_MAP              _IOWR('d', 0x41, struct virtgpu_map)
#define VIRTGPU_RESOURCE_CREATE  _IOWR('d', 0x44, struct virtgpu_create)
#define VIRTGPU_TRANSFER_TO_HOST _IOWR('d', 0x47, struct virtgpu_transfer)
#define VIRTGPU_WAIT             _IOWR('d', 0x48, struct virtgpu_wait)
#define GPU_SIDE                 128u /* pixels on a side of each object */
#define GPU_BYTES                (GPU_SIDE * GPU_SIDE * 4u)

/* Linux's i915_drm.h and drm.h, the calls the i915 worker makes on the fake
 * HD 4400 that `rach2.i915fake` binds to QEMU's edu device. */
struct i915_create {
    uint64_t size;
    uint32_t handle, pad;
};
struct i915_pwrite {
    uint32_t handle, pad;
    uint64_t offset, size, data_ptr;
};
struct i915_madvise {
    uint32_t handle, madv, retained;
};
struct gem_close {
    uint32_t handle, pad;
};
#define I915_GEM_CREATE    _IOWR('d', 0x5b, struct i915_create)
#define I915_GEM_PWRITE    _IOW('d', 0x5d, struct i915_pwrite)
#define I915_GEM_MADVISE   _IOWR('d', 0x66, struct i915_madvise)
#define GEM_CLOSE          _IOW('d', 0x09, struct gem_close)
#define I915_MADV_WILLNEED 0
#define I915_MADV_DONTNEED 1

/* The phases the USB readers count apart: the baseline, the start of the
 * workers between it and the hold, and the hold. */
#define USB_BASELINE 0u
#define USB_START    1u
#define USB_HOLD     2u
#define USB_PHASES   3u
#define PUMP         "/sys/kernel/debug/usb/pump"

/* The USB keyboard's presses and the USB stick's reads in one phase. A
 * press's lateness is the time the kernel stamped it, or the reader read
 * it, less its place in the scenario's order times the period; its delay
 * is that lateness less the least of the run's. */
struct usb_phase {
    unsigned keys;          /* presses read */
    unsigned lost;          /* places in the order that no press filled */
    double late, read_late; /* the greatest lateness at the stamp and at the read, s */
    unsigned long long kib; /* read from the stick */
    double longest;         /* the longest read, s */
    unsigned errors;        /* reads that failed */
};

/* What the workers and the controller share, in a shared anonymous page. */
struct shared {
    volatile unsigned long touches[PROGRAMS];
    volatile unsigned long transfers; /* graphics transfers waited for */
    volatile unsigned long dirtied;   /* pages the writer has dirtied */
    volatile unsigned long reused;    /* i915 objects taken from the cache */
    volatile unsigned long purged;    /* of those, the ones reclaim purged */
    volatile unsigned long refused;   /* i915 writes refused for want of memory */
    volatile unsigned long bursts;    /* the holder's bursts held */
    volatile unsigned holder;         /* pages the holder holds */
    volatile unsigned ready;          /* workers that have made what they hold */
    volatile unsigned go;             /* the holder may begin */
    volatile unsigned phase;          /* USB_BASELINE, USB_START or USB_HOLD */
    volatile unsigned usb_ready;      /* USB readers that have found their device */
    double key_first, read_first;     /* the least of every press's lateness */
    struct usb_phase usb[USB_PHASES];
};

struct worker {
    pid_t pid;
    char name[16];
};

static struct shared *shared;
static struct worker workers[PROGRAMS + 4];
static unsigned nworkers, first_program; /* the programs follow the holder */
static unsigned long total_pages;        /* MemTotal in pages */
static unsigned file_pages, heap_pages, dirty_pages;
static int baseline_s = 10, hold_s = 60, capacity;
static unsigned usb_period; /* ms between the scenario's key presses, 0 for none */
static pid_t usb_pids[2];   /* the key reader and the stick reader */
static struct timespec started;

/** Stop at the first failed step, with what failed. */
static void check(int held, const char *what)
{
    if (!held) {
        fprintf(stderr, "stall-load: failed: %s: %s\n", what, strerror(errno));
        exit(1);
    }
}

/** Seconds since the controller started, on the monotonic clock. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)(t.tv_sec - started.tv_sec) + (double)(t.tv_nsec - started.tv_nsec) / 1e9;
}

/** Print one record line on the console at once. */
static void __attribute__((format(printf, 1, 2))) record(const char *format, ...)
{
    va_list ap;

    printf("stall-load: ");
    va_start(ap, format);
    vprintf(format, ap);
    va_end(ap);
    putchar('\n');
    fflush(stdout);
}

/** Sleep `ms` milliseconds, whatever signals arrive. */
static void pause_ms(unsigned ms)
{
    struct timespec t = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};

    while (nanosleep(&t, &t) != 0 && errno == EINTR) {
    }
}

/** The value of the line `name` of a file of named counts, the name followed
 * by a space or a colon; 0 when the file or the line is missing. */
static unsigned long long field(const char *path, const char *name)
{
    FILE *fp = fopen(path, "r");
    char line[256];
    size_t n = strlen(name);
    unsigned long long value = 0;

    if (fp == NULL) {
        return 0;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, name, n) == 0 && (line[n] == ' ' || line[n] == ':')) {
            value = strtoull(line + n + 1, NULL, 10);
            break;
        }
    }
    fclose(fp);
    return value;
}

/** The number a file of one value such as memory.current holds; 0 when it
 * cannot be read. */
static unsigned long long value(const char *path)
{
    FILE *fp = fopen(path, "r");
    unsigned long long v = 0;

    if (fp != NULL) {
        if (fscanf(fp, "%llu", &v) != 1) {
            v = 0;
        }
        fclose(fp);
    }
    return v;
}

/** Write `text` to the file `path`, as a shell's echo does; 0, or -1. */
static int put(const char *path, const char *text)
{
    FILE *fp = fopen(path, "w");

    if (fp == NULL) {
        return -1;
    }
    if (fputs(text, fp) < 0) {
        fclose(fp);
        return -1;
    }
    return fclose(fp) == 0 ? 0 : -1;
}

/** Record the lines of `path` that begin with `prefix`, all for NULL,
 * between marks; nothing for a file the kernel lacks. */
static void show(const char *path, const char *prefix, const char *when)
{
    FILE *fp = fopen(path, "r");
    char line[512];

    if (fp == NULL) {
        return;
    }
    record("begin %s %s", when, path);
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (prefix == NULL || strncmp(line, prefix, strlen(prefix)) == 0) {
            line[strcspn(line, "\n")] = '\0';
            record("%s", line);
        }
    }
    fclose(fp);
    record("end %s %s", when, path);
}

/** Move the calling process into the group at `path`, while it is root. */
static void join(const char *path)
{
    char file[128], text[32];

    snprintf(file, sizeof(file), "%s/cgroup.procs", path);
    snprintf(text, sizeof(text), "%d\n", (int)getpid());
    check(put(file, text) == 0, file);
}

/** Give a worker the OOM score adjustment `adj` and an ordinary user's
 * rights, as the Lenovo's programs run, so that the reserve is closed to
 * it. */
static void ordinary_as(const char *adj)
{
    check(put("/proc/self/oom_score_adj", adj) == 0, "oom adjustment");
    check(setgid(LOAD_UID) == 0 && setuid(LOAD_UID) == 0, "drop credentials");
}

/** Make a worker ordinary, with the adjustment 0 the Lenovo's programs had. */
static void ordinary(void)
{
    ordinary_as("0");
}

/** A step of a 32-bit xorshift, the workers' cheap source of places. */
static uint32_t next(uint32_t *x)
{
    *x ^= *x << 13;
    *x ^= *x >> 17;
    *x ^= *x << 5;
    return *x;
}

/** The path of program `index`'s library, or with `jar` its archive. */
static void file_path(char *path, size_t size, unsigned index, int jar)
{
    snprintf(path, size, "/data/load/%s%u", jar ? "jar" : "lib", index);
}

/** Map file `path` whole: a library privately and executable, as the
 * dynamic linker maps code, or with `jar` an archive shared, as a JVM maps
 * its jars. The descriptor is kept in `*keep` when it is not NULL. */
static const volatile unsigned char *map_file(const char *path, int jar, int *keep)
{
    int fd = open(path, O_RDONLY);
    void *p;

    check(fd >= 0, path);
    p = mmap(NULL, (size_t)file_pages * PAGE, PROT_READ | (jar ? 0 : PROT_EXEC),
             jar ? MAP_SHARED : MAP_PRIVATE, fd, 0);
    check(p != MAP_FAILED, path);
    if (keep != NULL) {
        *keep = fd;
    } else {
        close(fd);
    }
    return p;
}

/** Program `index`, as CLion or Unity runs: in its group, map its library
 * and archive and read each of their pages once, as a program that starts
 * loads its code and indexes its project, fill its heap, then read its files
 * at random, 64 pages every 10 ms, every eighth through read() as an
 * importer reads its assets, and write a page of its heap each time. The
 * first reads put the files in memory before the hold, so that its major
 * faults count the pages reclaim took, not pages never read. */
static void program(unsigned index)
{
    const volatile unsigned char *lib, *jar;
    volatile unsigned char *heap;
    unsigned char page[PAGE];
    char path[64];
    unsigned i, n;
    unsigned long sum = 0;
    uint32_t x = 2463534242u ^ (index * 2654435761u);
    int fd;

    join(index == 0 ? LOW_GROUP : index == 1 ? HIGH_GROUP : LOAD_GROUP);
    file_path(path, sizeof(path), index, 0);
    lib = map_file(path, 0, NULL);
    file_path(path, sizeof(path), index, 1);
    jar = map_file(path, 1, &fd);
    ordinary();
    for (i = 0; i < file_pages; i++) {
        sum += lib[(size_t)i * PAGE] + jar[(size_t)i * PAGE];
    }
    heap = mmap(NULL, (size_t)heap_pages * PAGE, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(heap != MAP_FAILED, "map heap");
    for (i = 0; i < heap_pages; i++) {
        heap[(size_t)i * PAGE] = (unsigned char)(i | 1u);
    }
    __sync_fetch_and_add(&shared->ready, 1u);
    for (;;) {
        for (n = 0; n < 64; n++) {
            unsigned at = next(&x) % file_pages;

            if ((n & 7u) == 7u) {
                if (pread(fd, page, sizeof(page), (off_t)at * PAGE) == (ssize_t)sizeof(page)) {
                    sum += page[index];
                }
            } else if (n & 1u) {
                sum += jar[(size_t)at * PAGE + (index * 64u) % PAGE];
            } else {
                sum += lib[(size_t)at * PAGE + (index * 64u) % PAGE];
            }
        }
        heap[(size_t)(next(&x) % heap_pages) * PAGE] = (unsigned char)sum;
        shared->touches[index] += 64;
        pause_ms(10);
    }
}

/** Dirty a shared mapping of a file and write another through write(), a
 * MiB of each every tenth of a second, over the same regions, so that the
 * flusher always has pages to write and the host's disk takes no more than
 * the regions' size. */
static void writer(unsigned index)
{
    volatile unsigned char *map;
    unsigned char *chunk = malloc(MIB);
    unsigned at = 0, log_at = 0, i;
    int fd, log;

    (void)index;
    join(LOAD_GROUP);
    check(chunk != NULL, "writer buffer");
    fd = open("/data/load/dirty", O_RDWR);
    log = open("/data/load/log", O_WRONLY);
    check(fd >= 0 && log >= 0, "open dirty files");
    map = mmap(NULL, (size_t)dirty_pages * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    check(map != MAP_FAILED, "map dirty file");
    ordinary();
    for (;;) {
        for (i = 0; i < MIB / PAGE; i++) {
            map[(size_t)at * PAGE] = (unsigned char)(map[(size_t)at * PAGE] + 1u);
            at = (at + 1u) % dirty_pages;
        }
        memset(chunk, (int)(log_at & 0xFFu), MIB);
        if (pwrite(log, chunk, MIB, (off_t)log_at * PAGE) == (ssize_t)MIB) {
            log_at += MIB / PAGE;
        }
        if (log_at + MIB / PAGE > dirty_pages) {
            log_at = 0;
        }
        shared->dirtied += 2u * MIB / PAGE;
        pause_ms(100);
    }
}

/** Open the first render node whose driver takes the call `op` with
 * `arg`; -1 when none does. */
static int render_node(unsigned long op, void *arg)
{
    char path[32];
    unsigned n;
    int fd;

    for (n = 128; n < 136; n++) {
        snprintf(path, sizeof(path), "/dev/dri/renderD%u", n);
        fd = open(path, O_RDWR);
        if (fd >= 0 && ioctl(fd, op, arg) == 0) {
            return fd;
        }
        if (fd >= 0) {
            close(fd);
        }
    }
    return -1;
}

/** A 2D resource of virtio-gpu, GPU_SIDE pixels square, in `c`. */
static void virtgpu_resource(struct virtgpu_create *c)
{
    memset(c, 0, sizeof(*c));
    c->target = 2; /* PIPE_TEXTURE_2D */
    c->format = 2; /* VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM */
    c->bind = 2;   /* VIRGL_BIND_RENDER_TARGET */
    c->width = GPU_SIDE;
    c->height = GPU_SIDE;
    c->depth = 1;
    c->array_size = 1;
    c->size = GPU_BYTES;
}

/** Make a sixteenth of memory into virtio-gpu objects of 64 KiB, mapped and
 * written, and keep them busy as a compositor's buffers: sixteen of them
 * written and uploaded every 10 ms, each upload waited for. Records
 * `gpu none` and idles on a machine without virtio-gpu, such as the Lenovo,
 * since the load ends when a worker dies before the others are ready. */
static void gpu(unsigned index)
{
    unsigned count = (unsigned)(total_pages / 16u / (GPU_BYTES / PAGE)), i, made;
    uint32_t *handles = calloc(count, sizeof(*handles));
    volatile uint32_t **maps = calloc(count, sizeof(*maps));
    struct virtgpu_create c;
    int fd;

    (void)index;
    join(LOAD_GROUP);
    check(handles != NULL && maps != NULL, "gpu tables");
    virtgpu_resource(&c);
    fd = render_node(VIRTGPU_RESOURCE_CREATE, &c);
    if (fd < 0) {
        record("gpu none");
        __sync_fetch_and_add(&shared->ready, 1u);
        for (;;) {
            pause();
        }
    }
    ordinary();
    for (made = 0; made < count; made++) {
        struct virtgpu_map m;
        void *p;

        if (made > 0) {
            virtgpu_resource(&c);
            if (ioctl(fd, VIRTGPU_RESOURCE_CREATE, &c) != 0) {
                break;
            }
        }
        memset(&m, 0, sizeof(m));
        m.handle = c.bo_handle;
        check(ioctl(fd, VIRTGPU_MAP, &m) == 0, "map graphics object");
        p = mmap(NULL, GPU_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
        check(p != MAP_FAILED, "mmap graphics object");
        memset(p, 0, GPU_BYTES);
        handles[made] = c.bo_handle;
        maps[made] = p;
    }
    record("gpu %u objects of %u KiB", made, GPU_BYTES / 1024u);
    check(made > 0, "gpu objects");
    __sync_fetch_and_add(&shared->ready, 1u);
    for (i = 0;; i = (i + 1u) % made) {
        struct virtgpu_transfer t;
        struct virtgpu_wait w;

        maps[i][(unsigned)shared->transfers % (GPU_SIDE * GPU_SIDE)] = (uint32_t)shared->transfers;
        memset(&t, 0, sizeof(t));
        t.bo_handle = handles[i];
        t.w = GPU_SIDE;
        t.h = GPU_SIDE;
        t.d = 1;
        if (ioctl(fd, VIRTGPU_TRANSFER_TO_HOST, &t) == 0) {
            w.handle = handles[i];
            w.flags = 0;
            (void)ioctl(fd, VIRTGPU_WAIT, &w);
            shared->transfers++;
        }
        if ((i & 15u) == 15u) {
            pause_ms(10);
        }
    }
}

/** Write 64 bytes into i915 object `handle` through PWRITE, which gives an
 * object that has none its page; a write refused for want of memory is
 * counted, as Mesa would see it fail. */
static void i915_write(int fd, uint32_t handle)
{
    static unsigned char bytes[64];
    struct i915_pwrite w;

    memset(&w, 0, sizeof(w));
    w.handle = handle;
    w.size = sizeof(bytes);
    w.data_ptr = (uint64_t)(uintptr_t)bytes;
    bytes[0]++;
    if (ioctl(fd, I915_GEM_PWRITE, &w) != 0) {
        shared->refused++;
    }
}

/** Make a page-sized i915 object; its handle, 0 on failure. */
static uint32_t i915_object(int fd)
{
    struct i915_create c;

    memset(&c, 0, sizeof(c));
    c.size = PAGE;
    return ioctl(fd, I915_GEM_CREATE, &c) == 0 ? c.handle : 0;
}

/** Hold a 128th of memory in i915 objects of a page each, as Mesa's
 * buffers on the Lenovo's HD 4400, and run a buffer cache over a quarter of
 * them as Mesa's does: 64 objects a frame of 16 ms taken back with
 * WILLNEED, made again when reclaim purged them, written, and given back
 * with DONTNEED. Reclaim's i915 source walks every object. Records
 * `i915 none` and idles without an i915 chip, as gpu does. */
static void i915(unsigned index)
{
    unsigned count = (unsigned)(total_pages / 128u), i, made, at = 0, n;
    uint32_t *handles = calloc(count, sizeof(*handles));
    struct i915_create first;
    int fd;

    (void)index;
    join(LOAD_GROUP);
    check(handles != NULL, "i915 tables");
    memset(&first, 0, sizeof(first));
    first.size = PAGE;
    fd = render_node(I915_GEM_CREATE, &first);
    if (fd < 0) {
        record("i915 none");
        __sync_fetch_and_add(&shared->ready, 1u);
        for (;;) {
            pause();
        }
    }
    ordinary();
    handles[0] = first.handle;
    for (made = 1; made < count && (handles[made] = i915_object(fd)) != 0; made++) {
    }
    for (i = 0; i < made; i++) {
        i915_write(fd, handles[i]);
    }
    record("i915 %u objects of %u KiB, %lu writes refused", made, PAGE / 1024u, shared->refused);
    check(made >= 4, "i915 objects");
    for (i = 0; i < made; i += 4) {
        struct i915_madvise a = {handles[i], I915_MADV_DONTNEED, 0};

        check(ioctl(fd, I915_GEM_MADVISE, &a) == 0, "i915 madvise");
    }
    __sync_fetch_and_add(&shared->ready, 1u);
    for (;;) {
        for (n = 0; n < 64; n++) {
            struct i915_madvise a = {handles[at], I915_MADV_WILLNEED, 0};
            struct gem_close g = {handles[at], 0};

            check(ioctl(fd, I915_GEM_MADVISE, &a) == 0, "i915 madvise");
            shared->reused++;
            if (!a.retained) {
                shared->purged++;
                (void)ioctl(fd, GEM_CLOSE, &g);
                handles[at] = i915_object(fd);
                check(handles[at] != 0, "i915 object again");
            }
            i915_write(fd, handles[at]);
            a.handle = handles[at];
            a.madv = I915_MADV_DONTNEED;
            check(ioctl(fd, I915_GEM_MADVISE, &a) == 0, "i915 madvise");
            at = (at + 4u) % (made - made % 4u);
        }
        pause_ms(16);
    }
}

/** Fill page `i` of `memory` with bytes that do not compress, by a xorshift
 * from its number, so that in swap it takes its whole place on the disk. */
static void fill_noise(volatile unsigned char *memory, unsigned i)
{
    volatile uint32_t *word = (volatile uint32_t *)(memory + (size_t)i * PAGE);
    uint32_t x = i * 2654435761u | 1u;
    unsigned at;

    for (at = 0; at < PAGE / sizeof(*word); at++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        word[at] = x;
    }
}

/** Touch pages `from` up to `to` of `memory`, or fill them with noise when the
 * load is to pass the machine's capacity, keeping the count shared. */
static void fill(volatile unsigned char *memory, unsigned from, unsigned to)
{
    unsigned i;

    for (i = from; i < to; i++) {
        if (capacity) {
            fill_noise(memory, i);
        } else {
            memory[(size_t)i * PAGE] = (unsigned char)(i | 1u);
        }
        if ((i & 255u) == 255u) {
            shared->holder = i + 1u;
        }
    }
    shared->holder = to;
}

/** The holder of memory, which waits for the go, with the OOM score
 * adjustment of 500 that a desktop gives the work it would end first, so
 * that the kernel's victim, when it ends one, is certain. With
 * `stall.mode=capacity`, grow a MiB every 10 ms to the size of memory and swap
 * together, which hold the other workers too, as a build that runs away does,
 * so that a kill is owed; otherwise burst: take a quarter of what
 * MemAvailable offers, hold it three seconds and give it back, every nine
 * seconds. */
static void holder(unsigned index)
{
    volatile unsigned char *memory;
    unsigned pages = 0, most = (unsigned)(total_pages + field("/proc/meminfo", "SwapTotal") / 4u);

    (void)index;
    join(LOAD_GROUP);
    ordinary_as("500");
    memory = mmap(NULL, (size_t)most * PAGE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    check(memory != MAP_FAILED, "map holder");
    __sync_fetch_and_add(&shared->ready, 1u);
    while (!shared->go) {
        pause_ms(50);
    }
    while (capacity) {
        unsigned to = pages + MIB / PAGE < most ? pages + MIB / PAGE : most;

        fill(memory, pages, to);
        pages = to;
        pause_ms(10);
    }
    for (;;) {
        unsigned to = (unsigned)(field("/proc/meminfo", "MemAvailable") / 16u);

        fill(memory, 0, to);
        shared->bursts++;
        pause_ms(3000);
        check(madvise((void *)memory, (size_t)most * PAGE, MADV_DONTNEED) == 0,
              "give back the burst");
        shared->holder = 0;
        pause_ms(6000);
    }
}

/** Start a worker that runs `body(index)`, named for the record. */
static void start(const char *name, unsigned index, void (*body)(unsigned))
{
    pid_t pid = fork();

    check(pid >= 0, "fork worker");
    if (pid == 0) {
        body(index);
        _exit(0);
    }
    workers[nworkers].pid = pid;
    snprintf(workers[nworkers].name, sizeof(workers[nworkers].name), "%s%u", name, index);
    nworkers++;
}

/** Kill and reap every worker still running. */
static void cleanup(void)
{
    unsigned i;

    for (i = 0; i < nworkers; i++) {
        if (workers[i].pid > 0) {
            kill(workers[i].pid, SIGKILL);
            while (waitpid(workers[i].pid, NULL, 0) < 0 && errno == EINTR) {
            }
            workers[i].pid = 0;
        }
    }
    for (i = 0; i < 2; i++) {
        if (usb_pids[i] > 0) {
            kill(usb_pids[i], SIGKILL);
            while (waitpid(usb_pids[i], NULL, 0) < 0 && errno == EINTR) {
            }
            usb_pids[i] = 0;
        }
    }
}

/** Reap the workers that have died and record each with its signal: a kill
 * by the OOM killer shows as SIGKILL. Returns how many died. */
static unsigned reap(void)
{
    unsigned i, died = 0;
    int status;

    for (i = 0; i < nworkers; i++) {
        if (workers[i].pid > 0 && waitpid(workers[i].pid, &status, WNOHANG) == workers[i].pid) {
            record("died %s pid %ld %s %d at %.1f s", workers[i].name, (long)workers[i].pid,
                   WIFSIGNALED(status) ? "signal" : "status",
                   WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status), now());
            workers[i].pid = 0;
            died++;
        }
    }
    return died;
}

/** Write load file `path` of `pages` pages, every word its own, so that
 * each page read back comes from the disk. */
static void make_file(const char *path, unsigned pages)
{
    unsigned char *chunk = malloc(MIB);
    unsigned done = 0, i;
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);

    check(chunk != NULL && fd >= 0, path);
    while (done < pages) {
        unsigned n = pages - done < MIB / PAGE ? pages - done : MIB / PAGE;

        for (i = 0; i < n * PAGE; i += 4) {
            uint32_t word = (done * PAGE + i) ^ 0x9E3779B9u;

            memcpy(chunk + i, &word, 4);
        }
        check(write(fd, chunk, (size_t)n * PAGE) == (ssize_t)(n * PAGE), path);
        done += n;
    }
    check(fsync(fd) == 0 && fchown(fd, LOAD_UID, LOAD_UID) == 0 && close(fd) == 0, path);
    free(chunk);
}

/** Read the `stall.` settings of the boot line. */
static void settings(void)
{
    FILE *fp = fopen("/proc/cmdline", "r");
    char word[256];

    check(fp != NULL, "/proc/cmdline");
    while (fscanf(fp, "%255s", word) == 1) {
        if (strncmp(word, "stall.baseline=", 15) == 0) {
            baseline_s = atoi(word + 15);
        } else if (strncmp(word, "stall.hold=", 11) == 0) {
            hold_s = atoi(word + 11);
        } else if (strcmp(word, "stall.mode=capacity") == 0) {
            capacity = 1;
        } else if (strncmp(word, "stall.usb=", 10) == 0) {
            usb_period = (unsigned)atoi(word + 10);
        }
    }
    fclose(fp);
}

/* The counts taken at the start of the load, for the deltas at its end. */
static unsigned long long counts_at[32], faults_at[PROGRAMS], kills_at;

/** The major faults of process `pid` so far, from its stat line; 0 when it
 * has gone. */
static unsigned long long majflt(pid_t pid)
{
    char path[64], line[1024], *at;
    unsigned long long v = 0;
    FILE *fp;
    int i;

    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    fp = fopen(path, "r");
    if (fp == NULL) {
        return 0;
    }
    at = fgets(line, sizeof(line), fp) != NULL ? strrchr(line, ')') : NULL;
    fclose(fp);
    /* majflt is the tenth field after the name: state, ppid, pgrp, session,
     * tty_nr, tpgid, flags, minflt, cminflt, majflt. */
    for (i = 0; at != NULL && i < 10; i++) {
        at = strchr(at + 1, ' ');
    }
    if (at != NULL) {
        v = strtoull(at + 1, NULL, 10);
    }
    return v;
}

/** Take the counts of `counted` and the programs' major faults,
 * and with `delta` record each against those taken before. */
static void snapshot(int delta)
{
    unsigned i;

    for (i = 0; counted[i] != NULL; i++) {
        unsigned long long v = field("/proc/vmstat", counted[i]);

        if (delta) {
            record("count %s %llu %llu delta %llu", counted[i], counts_at[i], v, v - counts_at[i]);
        }
        counts_at[i] = v;
    }
    for (i = 0; i < PROGRAMS; i++) {
        pid_t pid = workers[first_program + i].pid;

        if (!delta) {
            faults_at[i] = majflt(pid);
        } else if (pid == 0) {
            record("count majflt%u %llu gone", i, faults_at[i]);
        } else {
            record("count majflt%u %llu %llu delta %llu", i, faults_at[i], majflt(pid),
                   majflt(pid) - faults_at[i]);
        }
    }
    if (!delta) {
        kills_at = field("/proc/vmstat", "oom_kill");
    }
}

/* The sampler's record of the five seconds behind it. */
struct window {
    double longest; /* the longest sleep of 250 ms, as it ran */
    double begun;   /* when the window began */
    unsigned long long free_min, free_max;
    unsigned long touches, transfers, dirtied, purged;
};

/** Start window `w` at time `t` from the workers' counts. */
static void window_start(struct window *w, double t)
{
    unsigned i;

    memset(w, 0, sizeof(*w));
    w->begun = t;
    w->free_min = ~0ull;
    for (i = 0; i < PROGRAMS; i++) {
        w->touches += shared->touches[i];
    }
    w->transfers = shared->transfers;
    w->dirtied = shared->dirtied;
    w->purged = shared->purged;
}

/** Print the record of window `w`, which ends at `t`, with memory.low's
 * events and the protected program's major faults so far. */
static void window_print(const char *phase, const struct window *w, double t)
{
    unsigned long touches = 0;
    unsigned i;

    for (i = 0; i < PROGRAMS; i++) {
        touches += shared->touches[i];
    }
    record("%s %.1f s free %llu-%llu KiB available %llu KiB holder %u MiB reads %lu uploads %lu "
           "dirtied %lu purged %lu longest sleep %.3f s low %llu majflt %llu",
           phase, t, w->free_min, w->free_max, field("/proc/meminfo", "MemAvailable"),
           shared->holder / 256u, touches - w->touches, shared->transfers - w->transfers,
           shared->dirtied - w->dirtied, shared->purged - w->purged, w->longest,
           field(LOW_GROUP "/memory.events", "low"),
           workers[first_program].pid ? majflt(workers[first_program].pid) : 0);
}

/** Sample free memory every 250 ms for `seconds`, and in the capacity mode
 * for as long after that as the holder lives, which the kernel owes a kill
 * however late a busy host brings it there. Reap the workers that die, and
 * print a line every five seconds: free memory's least and most, what
 * MemAvailable offers, the holder, the work done and the longest of the
 * sampler's own sleeps, which a stall stretches. */
static void sample(const char *phase, int seconds)
{
    struct window w;
    double end = now() + seconds, last = now(), longest = 0;

    window_start(&w, last);
    record("phase %s at %.1f s", phase, last);
    while (last < end || (capacity && workers[0].pid > 0)) {
        unsigned long long free_kib;
        double t, slept;

        pause_ms(250);
        t = now();
        slept = t - last;
        last = t;
        w.longest = slept > w.longest ? slept : w.longest;
        longest = slept > longest ? slept : longest;
        free_kib = field("/proc/meminfo", "MemFree");
        w.free_min = free_kib < w.free_min ? free_kib : w.free_min;
        w.free_max = free_kib > w.free_max ? free_kib : w.free_max;
        (void)reap();
        if (t - w.begun >= 5.0) {
            window_print(phase, &w, t);
            window_start(&w, t);
        }
    }
    record("%s longest sleep %.3f s", phase, longest);
}

/** Make the three groups with the memory controller on: memory.low over all
 * the first program's memory, its read cache among it, and memory.high over
 * the second's heap and a quarter of its files. */
static void groups(void)
{
    unsigned long long high = (unsigned long long)(heap_pages + file_pages / 2u) * PAGE;
    char text[32];

    check(put(CG "/cgroup.subtree_control", "+memory\n") == 0, "enable the memory controller");
    check(mkdir(LOW_GROUP, 0755) == 0 && mkdir(HIGH_GROUP, 0755) == 0 &&
              mkdir(LOAD_GROUP, 0755) == 0,
          "make the groups");
    check(put(LOW_GROUP "/memory.low", "max\n") == 0, "memory.low");
    snprintf(text, sizeof(text), "%llu\n", high);
    check(put(HIGH_GROUP "/memory.high", text) == 0, "memory.high");
    record("groups low max high %llu KiB", high / 1024u);
}

/** Wait until `n` workers say they are ready; end the load when one dies
 * first. */
static void wait_ready(unsigned n)
{
    while (shared->ready < n) {
        if (reap() != 0) {
            record("a worker died before it was ready");
            exit(1);
        }
        pause_ms(100);
    }
}

/** Record the groups' counts and the lines the scenario judges: the OOM
 * kills, memory.high's events and the group's memory against it, and
 * memory.low's events with the protected program's major faults against the
 * mean of the four in the load's group. */
static void results(void)
{
    static const char *const names[] = {LOW_GROUP, HIGH_GROUP, LOAD_GROUP, NULL};
    static const char *const files[] = {"memory.events", "memory.pressure", "memory.current",
                                        "memory.peak", NULL};
    char path[128];
    unsigned long long others = 0;
    unsigned i, j;

    for (i = 0; names[i] != NULL; i++) {
        for (j = 0; files[j] != NULL; j++) {
            snprintf(path, sizeof(path), "%s/%s", names[i], files[j]);
            show(path, NULL, "end");
        }
    }
    for (i = 2; i < PROGRAMS; i++) {
        others += workers[first_program + i].pid
                      ? majflt(workers[first_program + i].pid) - faults_at[i]
                      : 0;
    }
    record("result: kills %llu", field("/proc/vmstat", "oom_kill") - kills_at);
    record("result: high events %llu current %llu high %llu",
           field(HIGH_GROUP "/memory.events", "high"), value(HIGH_GROUP "/memory.current"),
           value(HIGH_GROUP "/memory.high"));
    if (workers[first_program].pid != 0) {
        record("result: low events %llu majflt %llu others %llu",
               field(LOW_GROUP "/memory.events", "low"),
               majflt(workers[first_program].pid) - faults_at[0], others / (PROGRAMS - 2u));
    } else {
        record("result: low events %llu majflt gone", field(LOW_GROUP "/memory.events", "low"));
    }
    record("result: bursts %lu", shared->bursts);
}

/* The keys stall_scenario.c presses in turn, by Linux's codes: 1 to 0, q to
 * p, a to l and z to m, the order of its qcodes. */
static const unsigned char key_codes[] = {2,  3,  4,  5,  6,  7,  8,  9,  10, 11, 16, 17,
                                          18, 19, 20, 21, 22, 23, 24, 25, 30, 31, 32, 33,
                                          34, 35, 36, 37, 38, 44, 45, 46, 47, 48, 49, 50};
#define KEYS ((unsigned)sizeof(key_codes))

/* Linux's struct input_event as this program's ABI reads it, and the event
 * device's calls the key reader makes. */
struct key_event {
    unsigned long sec, usec;
    unsigned short type, code;
    int value;
};
#define EVIOCGID_      _IOR('E', 0x02, unsigned short[4])
#define EVIOCGBIT_KEY  _IOC(_IOC_READ, 'E', 0x21, 96)
#define EVIOCSCLOCKID_ _IOW('E', 0xa0, int)
#define BUS_USB_       0x03
#define EV_KEY_        1

/** Open the event device of the USB keyboard, its records stamped by the
 * monotonic clock: the first /dev/input/eventN on the USB bus that has the
 * key 1. Wait up to 30 s for the keyboard to come. */
static int keyboard(void)
{
    unsigned char bits[96];
    unsigned short id[4];
    char path[32];
    int fd, n, tries, clock = CLOCK_MONOTONIC;

    for (tries = 0; tries < 300; tries++) {
        for (n = 0; n < 32; n++) {
            snprintf(path, sizeof(path), "/dev/input/event%d", n);
            fd = open(path, O_RDONLY);
            if (fd < 0) {
                continue;
            }
            memset(bits, 0, sizeof(bits));
            if (ioctl(fd, EVIOCGID_, id) == 0 && id[0] == BUS_USB_ &&
                ioctl(fd, EVIOCGBIT_KEY, bits) >= 0 &&
                (bits[key_codes[0] / 8] >> key_codes[0] % 8 & 1)) {
                check(ioctl(fd, EVIOCSCLOCKID_, &clock) == 0, "EVIOCSCLOCKID");
                return fd;
            }
            close(fd);
        }
        pause_ms(100);
    }
    errno = ENODEV;
    check(0, "a USB keyboard");
    return -1;
}

/** The place of key `code` in key_codes, or -1 for another key. */
static int key_place(unsigned code)
{
    unsigned i;

    for (i = 0; i < KEYS; i++) {
        if (key_codes[i] == code) {
            return (int)i;
        }
    }
    return -1;
}

/** The phase whose figures a USB reader adds to now. */
static struct usb_phase *phase_figures(void)
{
    unsigned phase = shared->phase;

    return &shared->usb[phase < USB_PHASES ? phase : USB_HOLD];
}

/** The key reader: take each press of the scenario's keys, which come one
 * every `period` ms in key_codes's order, and count its lateness against its
 * place in the order. A press that skips places counts them as lost and
 * takes the place it names, so that a run of lost presses shorter than the
 * order leaves the count in step. */
static void keys(unsigned period)
{
    struct key_event ev;
    struct usb_phase *ph;
    unsigned long place = 0; /* the press's place in the scenario's order */
    unsigned skip;
    int fd = keyboard(), first = 1, at;
    double late, read_late;

    (void)__sync_fetch_and_add(&shared->usb_ready, 1u);
    for (;;) {
        check(read(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev), "read a key");
        if (ev.type != EV_KEY_ || ev.value != 1 || (at = key_place(ev.code)) < 0) {
            continue;
        }
        skip = first ? 0u : ((unsigned)at + KEYS - (unsigned)((place + 1u) % KEYS)) % KEYS;
        place = first ? (unsigned long)at : place + 1u + skip;
        late = (double)ev.sec + (double)ev.usec / 1e6 - (double)place * period / 1e3;
        read_late = now() - (double)place * period / 1e3;
        if (first || late < shared->key_first) {
            shared->key_first = late;
        }
        if (first || read_late < shared->read_first) {
            shared->read_first = read_late;
        }
        ph = phase_figures();
        if (ph->keys == 0 || late > ph->late) {
            ph->late = late;
        }
        if (ph->keys == 0 || read_late > ph->read_late) {
            ph->read_late = read_late;
        }
        ph->keys++;
        ph->lost += skip;
        first = 0;
    }
}

/** The stick reader: read the USB stick, /dev/disk1 beside the data disk,
 * around the cache with O_DIRECT, 64 KiB a read from its start to its end
 * and again, timing each read. Wait up to 30 s for the stick to come. */
static void stick(unsigned index)
{
    unsigned char *buf =
        mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    struct usb_phase *ph;
    off_t at = 0;
    ssize_t n;
    double t;
    int fd = -1, tries;

    (void)index;
    check(buf != MAP_FAILED, "the stick's buffer");
    for (tries = 0; fd < 0 && tries < 300; tries++) {
        fd = open("/dev/disk1", O_RDONLY | O_DIRECT);
        if (fd < 0) {
            pause_ms(100);
        }
    }
    check(fd >= 0, "/dev/disk1");
    (void)__sync_fetch_and_add(&shared->usb_ready, 1u);
    for (;;) {
        t = now();
        n = pread(fd, buf, 65536, at);
        t = now() - t;
        ph = phase_figures();
        if (n < 0) {
            ph->errors++;
            pause_ms(100);
            continue;
        }
        at = n == 0 ? 0 : at + n;
        ph->kib += (unsigned long long)n / 1024u;
        ph->longest = t > ph->longest ? t : ph->longest;
    }
}

/** Start the USB readers, each locked in memory so that reclaim does not
 * slow its own reads, wait until both have their device, and tell the
 * scenario to press a key every `usb_period` ms. */
static void usb_start(void)
{
    void (*const body[2])(unsigned) = {keys, stick};
    unsigned i, waited;

    for (i = 0; i < 2; i++) {
        usb_pids[i] = fork();
        check(usb_pids[i] >= 0, "fork a USB reader");
        if (usb_pids[i] == 0) {
            (void)mlockall(MCL_CURRENT | MCL_FUTURE);
            body[i](usb_period);
            _exit(0);
        }
    }
    for (waited = 0; shared->usb_ready < 2u; waited++) {
        for (i = 0; i < 2; i++) {
            if (waitpid(usb_pids[i], NULL, WNOHANG) == usb_pids[i]) {
                usb_pids[i] = 0;
                record("a USB reader died before it was ready");
                exit(1);
            }
        }
        errno = ETIMEDOUT;
        check(waited < 400u, "the USB readers' devices");
        pause_ms(100);
    }
    record("usb ready keys every %u ms", usb_period);
}

/** Stop the USB readers and record each phase's presses and reads: the
 * longest delay of a press at its stamp and at its read, and the longest
 * read of the stick. */
static void usb_results(void)
{
    static const char *const names[USB_PHASES] = {"baseline", "start", "hold"};
    const struct usb_phase *ph;
    unsigned i;

    for (i = 0; i < 2; i++) {
        kill(usb_pids[i], SIGKILL);
        while (waitpid(usb_pids[i], NULL, 0) < 0 && errno == EINTR) {
        }
        usb_pids[i] = 0;
    }
    for (i = 0; i < USB_PHASES; i++) {
        ph = &shared->usb[i];
        record("usb %s keys %u lost %u longest %.1f ms read %.1f ms; stick %llu KiB longest %.1f "
               "ms errors %u",
               names[i], ph->keys, ph->lost, ph->keys ? (ph->late - shared->key_first) * 1e3 : 0.0,
               ph->keys ? (ph->read_late - shared->read_first) * 1e3 : 0.0, ph->kib,
               ph->longest * 1e3, ph->errors);
    }
}

/** Make the files and groups and start the workers: the holder, which
 * waits for the go, the programs, the graphics workers and the writer. */
static void begin(void)
{
    char path[64];
    unsigned i;

    check(mkdir("/data/load", 0755) == 0 || errno == EEXIST, "/data/load");
    for (i = 0; i < PROGRAMS; i++) {
        file_path(path, sizeof(path), i, 0);
        make_file(path, file_pages);
        file_path(path, sizeof(path), i, 1);
        make_file(path, file_pages);
    }
    make_file("/data/load/dirty", dirty_pages);
    make_file("/data/load/log", dirty_pages);
    record("files %u MiB to map, %u MiB to dirty, heaps %u MiB", PROGRAMS * file_pages / 128u,
           dirty_pages / 128u, PROGRAMS * heap_pages / 256u);
    groups();
    start("holder", 0, holder);
    wait_ready(1u);
    first_program = nworkers;
    for (i = 0; i < PROGRAMS; i++) {
        start("program", i, program);
    }
    wait_ready(1u + PROGRAMS);
    start("gpu", 0, gpu);
    start("i915", 0, i915);
    wait_ready(3u + PROGRAMS);
    start("writer", 0, writer);
}

/** Run the load: a quiet baseline, the workers, the holder, the hold and
 * the readings. */
static int run(void)
{
    clock_gettime(CLOCK_MONOTONIC, &started);
    settings();
    total_pages = (unsigned long)(field("/proc/meminfo", "MemTotal") / 4u);
    check(total_pages > 0, "MemTotal");
    /* At 1 GiB: 458 MiB of files in twelve and 334 MiB of heaps in six. */
    file_pages = (unsigned)(total_pages * 458u / 1024u / (2u * PROGRAMS));
    heap_pages = (unsigned)(total_pages * 334u / 1024u / PROGRAMS);
    dirty_pages = (unsigned)(total_pages / 64u);
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(shared != MAP_FAILED, "shared page");
    memset((void *)shared, 0, sizeof(*shared));
    check(atexit(cleanup) == 0, "register cleanup");
    signal(SIGPIPE, SIG_IGN);
    record("memory %lu MiB, mode %s, baseline %d s, hold %d s", total_pages / 256u,
           capacity ? "capacity" : "bursts", baseline_s, hold_s);
    if (usb_period != 0) {
        usb_start();
        (void)put(PUMP, "0\n");
    }
    sample("baseline", baseline_s);
    if (usb_period != 0) {
        show(PUMP, NULL, "baseline");
    }
    shared->phase = USB_START;
    begin();
    snapshot(0);
    show("/proc/pressure/memory", NULL, "start");
    if (usb_period != 0) {
        (void)put(PUMP, "0\n");
    }
    shared->phase = USB_HOLD;
    shared->go = 1;
    sample("hold", hold_s);
    record("phase readings at %.1f s", now());
    if (usb_period != 0) {
        show(PUMP, NULL, "hold");
        usb_results();
    }
    snapshot(1);
    show("/proc/pressure/memory", NULL, "end");
    show("/proc/pressure/io", NULL, "end");
    show("/proc/pressure/cpu", NULL, "end");
    show("/sys/kernel/debug/reclaim", NULL, "end");
    show("/proc/meminfo", NULL, "end");
    show("/proc/swaps", NULL, "end");
    show("/proc/vmstat", "pswp", "end");
    results();
    cleanup();
    reap();
    record("load stopped at %.1f s", now());
    return 0;
}

/** As process 1, hand the machine to the init script; given `run`, run the
 * load. */
int main(int argc, char **argv)
{
    if (getpid() == 1) {
        execl("/bin/sh", "sh", "/bin/stall-load-init", NULL);
        puts("stall-load: status 1");
        fflush(stdout);
        for (;;) {
            pause();
        }
    }
    check(argc == 2 && strcmp(argv[1], "run") == 0, "usage: stall-load run");
    return run();
}
