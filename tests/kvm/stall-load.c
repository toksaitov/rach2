/* Hold free memory between the reclaim marks under the kinds of load the
 * Lenovo carried when it stalled, and print the kernel's counts. */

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
#define ANON     6u /* the anonymous working sets */
#define FILES    8u /* the mapped files, four libraries and four archives */
#define READERS  8u
#define LOAD_UID 1000

/* The resident sizes in hundredths of GiB of the six largest programs on the
 * Lenovo at 13:17 on 2026-12-19: CLion, Unity, dotnet, Steam, Unity's
 * AssetImportWorker and steamwebhelper. */
static const unsigned weights[ANON] = {510, 250, 110, 85, 75, 65};
#define WEIGHT_SUM 1095u

/* The counters of /proc/vmstat that the run's record compares between the
 * start of the load and the end of the hold. */
static const char *const counted[] = {"pgpgin",
                                      "pgpgout",
                                      "pgscan_file",
                                      "pgscan_anon",
                                      "pgsteal_file",
                                      "pgsteal_anon",
                                      "pgsteal_direct",
                                      "pgactivate",
                                      "pgdeactivate",
                                      "pgrefill",
                                      "workingset_refault_file",
                                      "workingset_activate_file",
                                      "workingset_restore_file",
                                      "oom_kill",
                                      NULL};

/* The lines of /proc/stat that time the big lock, compared the same way. */
static const char *const locked[] = {"bkl_wait_us", "bkl_wait_max_us", "bkl_hold_max_us", NULL};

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
#define GPU_SIDE                 256u /* pixels on a side of each object */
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

/* What the workers and the controller share, in a shared anonymous page. */
struct shared {
    volatile unsigned target[ANON]; /* pages each working set is to hold */
    volatile unsigned held[ANON];   /* pages it holds */
    volatile unsigned long touches[READERS];
    volatile unsigned long transfers; /* graphics transfers waited for */
    volatile unsigned long dirtied;   /* pages the writer has dirtied */
    volatile unsigned long reused;    /* i915 objects taken from the cache */
    volatile unsigned long purged;    /* of those, the ones reclaim purged */
    volatile unsigned long refused;   /* i915 writes refused for want of memory */
    volatile unsigned ready[2];       /* virtio-gpu's and i915's objects are made */
};

struct worker {
    pid_t pid;
    char name[16];
};

static struct shared *shared;
static struct worker workers[ANON + READERS + 3];
static unsigned nworkers;
static unsigned long total_pages; /* MemTotal in pages */
static unsigned file_pages[FILES], dirty_pages;
static unsigned long anon_total; /* pages the working sets hold together */
static int baseline_s = 30, hold_s = 120, floor64 = 3;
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

/** The value of the line `name` of a proc file of named counts, the name
 * followed by a space or a colon; 0 when the file or the line is missing. */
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

/** The KiB that are free or held by file pages, which reclaim can give back
 * without swap: what is left between the anonymous memory and the floor. */
static unsigned long long reclaimable_kib(void)
{
    static const char *const names[] = {"MemFree",      "Buffers",        "Cached",
                                        "Active(file)", "Inactive(file)", NULL};
    FILE *fp = fopen("/proc/meminfo", "r");
    char line[256];
    unsigned long long sum = 0;
    unsigned i;

    check(fp != NULL, "/proc/meminfo");
    while (fgets(line, sizeof(line), fp) != NULL) {
        for (i = 0; names[i] != NULL; i++) {
            size_t n = strlen(names[i]);

            if (strncmp(line, names[i], n) == 0 && line[n] == ':') {
                sum += strtoull(line + n + 1, NULL, 10);
            }
        }
    }
    fclose(fp);
    return sum;
}

/** Copy the lines of `path` that begin with `prefix`, all for NULL, between
 * marks the host's script reads; nothing for a file the kernel lacks. */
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
            fputs(line, stdout);
        }
    }
    fclose(fp);
    record("end %s %s", when, path);
}

/** Give a worker the ordinary OOM score and an ordinary user's rights, as the
 * Lenovo's programs run, so that the reserve is closed to it. */
static void ordinary(void)
{
    FILE *fp = fopen("/proc/self/oom_score_adj", "w");

    check(fp != NULL && fputs("0", fp) >= 0 && fclose(fp) == 0, "oom adjustment");
    check(setgid(LOAD_UID) == 0 && setuid(LOAD_UID) == 0, "drop credentials");
}

/** A step of a 32-bit xorshift, the workers' cheap source of places. */
static uint32_t next(uint32_t *x)
{
    *x ^= *x << 13;
    *x ^= *x >> 17;
    *x ^= *x << 5;
    return *x;
}

/** Hold working set `index` at the pages the controller asks for: grow it
 * page by page, or give back the pages above the target, then sit on it, as
 * a large program's heap stays resident. A smaller target stops a growth
 * under way within 256 pages. */
static void anon_worker(unsigned index)
{
    unsigned capacity = (unsigned)(total_pages * weights[index] / WEIGHT_SUM);
    volatile unsigned char *memory;
    unsigned pages = 0;

    ordinary();
    memory = mmap(NULL, (size_t)capacity * PAGE, PROT_READ | PROT_WRITE,
                  MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(memory != MAP_FAILED, "map working set");
    for (;;) {
        unsigned target = shared->target[index];

        if (target > capacity) {
            target = capacity;
        }
        if (target < pages) {
            check(madvise((void *)(memory + (size_t)target * PAGE), (size_t)(pages - target) * PAGE,
                          MADV_DONTNEED) == 0,
                  "give back working set");
            pages = target;
        }
        while (pages < target) {
            memory[(size_t)pages * PAGE] = (unsigned char)(pages | 1u);
            pages++;
            if ((pages & 255u) == 0) {
                shared->held[index] = pages;
                if (shared->target[index] < pages) {
                    break;
                }
            }
        }
        shared->held[index] = pages;
        pause_ms(50);
    }
}

/** The path of load file `i`: the libraries first, then the archives. */
static void file_path(char *path, size_t size, unsigned i)
{
    snprintf(path, size, "/data/load/%s%u", i < FILES / 2 ? "lib" : "jar", i % (FILES / 2));
}

/** Read the mapped files at random places, as a program and its JIT run
 * through their libraries and archives, 64 pages at a time with a pause of
 * 10 ms; every eighth read goes through read() instead, as an importer reads
 * its assets. */
static void reader(unsigned index)
{
    const volatile unsigned char *maps[FILES];
    char path[64];
    unsigned char page[PAGE];
    unsigned i, n;
    unsigned long sum = 0;
    uint32_t x = 2463534242u ^ (index * 2654435761u);
    int fd = -1;

    for (i = 0; i < FILES; i++) {
        int f;
        int lib = i < FILES / 2;

        file_path(path, sizeof(path), i);
        f = open(path, O_RDONLY);
        check(f >= 0, path);
        maps[i] = mmap(NULL, (size_t)file_pages[i] * PAGE, PROT_READ | (lib ? PROT_EXEC : 0),
                       lib ? MAP_PRIVATE : MAP_SHARED, f, 0);
        check(maps[i] != MAP_FAILED, "map load file");
        if (i == FILES / 2 + index % (FILES / 2)) {
            fd = f;
        } else {
            close(f);
        }
    }
    ordinary();
    for (;;) {
        for (n = 0; n < 64; n++) {
            unsigned f = next(&x) % FILES;
            unsigned at = next(&x) % file_pages[f];

            if ((n & 7u) == 7u) {
                unsigned jar = FILES / 2 + index % (FILES / 2);

                at = next(&x) % file_pages[jar];
                if (pread(fd, page, sizeof(page), (off_t)at * PAGE) == (ssize_t)sizeof(page)) {
                    sum += page[index];
                }
            } else {
                sum += maps[f][(size_t)at * PAGE + (index * 64u) % PAGE];
            }
        }
        shared->touches[index] += 64;
        pause_ms(10);
    }
    (void)sum;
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

/** Make a thirty-second of memory into virtio-gpu objects of 256 KiB and
 * keep them busy, as a game engine uploads its textures: four uploads a
 * frame of 16 ms, each written to first and waited for. Prints `gpu none`
 * and returns on a machine without virtio-gpu. */
static void gpu(unsigned index)
{
    unsigned count = (unsigned)(total_pages / 32u / (GPU_BYTES / PAGE)), i, made = 0;
    uint32_t *handles = calloc(count, sizeof(*handles));
    volatile uint32_t **maps = calloc(count, sizeof(*maps));
    struct virtgpu_create first;
    int fd;

    (void)index;
    check(handles != NULL && maps != NULL, "gpu tables");
    virtgpu_resource(&first);
    fd = render_node(VIRTGPU_RESOURCE_CREATE, &first);
    if (fd < 0) {
        record("gpu none");
        shared->ready[0] = 1;
        _exit(0);
    }
    ordinary();
    for (i = 0; i < count; i++) {
        struct virtgpu_create c;
        struct virtgpu_map m;
        void *p;

        if (i == 0) {
            c = first;
        } else {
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
        made++;
    }
    record("gpu %u objects of %u KiB", made, GPU_BYTES / 1024u);
    check(made > 0, "gpu objects");
    shared->ready[0] = 1;
    for (i = 0;; i = (i + 1u) % made) {
        struct virtgpu_transfer t;
        struct virtgpu_wait w;
        unsigned row;

        for (row = 0; row < GPU_SIDE; row++) {
            maps[i][row * GPU_SIDE + (unsigned)shared->transfers % GPU_SIDE] =
                (uint32_t)shared->transfers;
        }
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
        if ((i & 3u) == 3u) {
            pause_ms(16);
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

/** Hold a thirty-second of memory in i915 objects of a page each, as Mesa's
 * buffers on the Lenovo's HD 4400, and run a buffer cache over a quarter of
 * them as Mesa's does: 64 objects a frame of 16 ms taken back with
 * WILLNEED, made again when reclaim purged them, written, and given back
 * with DONTNEED. Reclaim walks every object (i915_gem_shrinker.c). Prints
 * `i915 none` and returns without the fake chip. */
static void i915(unsigned index)
{
    unsigned count = (unsigned)(total_pages / 32u), i, made = 0, at = 0, n;
    uint32_t *handles = calloc(count, sizeof(*handles));
    struct i915_create first;
    int fd;

    (void)index;
    check(handles != NULL, "i915 tables");
    memset(&first, 0, sizeof(first));
    first.size = PAGE;
    fd = render_node(I915_GEM_CREATE, &first);
    if (fd < 0) {
        record("i915 none");
        shared->ready[1] = 1;
        _exit(0);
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
    shared->ready[1] = 1;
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

/** Start a worker that runs `body(index)`, named for the record, without
 * the controller's lock on its pages. The writer and the graphics workers,
 * of which there is one each, take no index. */
static void start(const char *name, unsigned index, void (*body)(unsigned))
{
    pid_t pid = fork();

    check(pid >= 0, "fork worker");
    if (pid == 0) {
        munlockall();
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

/** Write load file `path` of `pages` pages, every byte its own, so that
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
        } else if (strncmp(word, "stall.floor=", 12) == 0) {
            floor64 = atoi(word + 12);
        }
    }
    fclose(fp);
}

/* The counts taken at the start of the load, for the deltas at its end. */
static unsigned long long counts_at[32], locks_at[8];

/** Take the counts of `counted` and `locked`, and with `delta` record each
 * against those taken before. */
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
    for (i = 0; locked[i] != NULL; i++) {
        unsigned long long v = field("/proc/stat", locked[i]);

        if (delta) {
            record("count %s %llu %llu delta %llu", locked[i], locks_at[i], v, v - locks_at[i]);
        }
        locks_at[i] = v;
    }
}

/* What one look of the regulator did. */
enum { SETTLING, IN_BAND, GREW, SHRANK };

/* What the sampler does beside sampling. */
enum { WATCH, GROW, HOLD };

/** Give each live working set its share of `anon_total`, and a dead one
 * none. */
static void share_out(void)
{
    unsigned i;

    for (i = 0; i < ANON; i++) {
        shared->target[i] =
            workers[i].pid == 0 ? 0u : (unsigned)(anon_total * weights[i] / WEIGHT_SUM);
    }
}

/** Move the working sets' total so that the reclaimable memory stays at
 * `floor_kib`: down at once by a shortfall of more than a step of `step`
 * pages, up by half the excess while it is more than eight steps and by one
 * step nearer, and not at all within two steps above the floor. A cut waits
 * until the last one is given back, a growth until every working set holds
 * its target, so that no look counts what an earlier one has yet to move.
 * Returns what it did, with the reclaimable KiB it read in `reclaim`. */
static int regulate(unsigned long long floor_kib, unsigned long step, unsigned long long *reclaim)
{
    unsigned long long step_kib = (unsigned long long)step * 4u;
    unsigned i, above = 0, below = 0;

    for (i = 0; i < ANON; i++) {
        if (workers[i].pid != 0) {
            above += shared->held[i] > shared->target[i];
            below += shared->held[i] < shared->target[i];
        }
    }
    if (above != 0) {
        return SETTLING;
    }
    *reclaim = reclaimable_kib();
    if (*reclaim + step_kib < floor_kib) {
        unsigned long cut = (unsigned long)((floor_kib - *reclaim) / 4u);

        anon_total = cut < anon_total ? anon_total - cut : 0;
        share_out();
        return SHRANK;
    }
    if (below != 0) {
        return SETTLING;
    }
    if (*reclaim <= floor_kib + 2u * step_kib || anon_total >= total_pages) {
        return IN_BAND;
    }
    if (*reclaim - floor_kib > 8u * step_kib) {
        anon_total += (unsigned long)((*reclaim - floor_kib) / 8u);
    } else {
        anon_total += step;
    }
    if (anon_total > total_pages) {
        anon_total = total_pages;
    }
    share_out();
    return GREW;
}

/* The sampler's record of the five seconds behind it. */
struct window {
    double longest; /* the longest sleep of 250 ms, as it ran */
    double begun;   /* when the window began */
    unsigned long long free_min, free_max;
    unsigned long touches, transfers, dirtied, reused, purged;
    unsigned grew, shrank; /* the regulator's moves */
};

/** Start window `w` at time `t` from the workers' counts. */
static void window_start(struct window *w, double t)
{
    unsigned i;

    memset(w, 0, sizeof(*w));
    w->begun = t;
    w->free_min = ~0ull;
    for (i = 0; i < READERS; i++) {
        w->touches += shared->touches[i];
    }
    w->transfers = shared->transfers;
    w->dirtied = shared->dirtied;
    w->reused = shared->reused;
    w->purged = shared->purged;
}

/** Print the record of window `w`, which ends at `t`. */
static void window_print(const char *phase, const struct window *w, double t)
{
    unsigned long touches = 0;
    unsigned held = 0, i;

    for (i = 0; i < READERS; i++) {
        touches += shared->touches[i];
    }
    for (i = 0; i < ANON; i++) {
        held += shared->held[i];
    }
    record("%s %.1f s free %llu-%llu KiB reclaimable %llu KiB anon %u MiB grew %u shrank %u "
           "reads %lu uploads %lu dirtied %lu reused %lu purged %lu longest sleep %.3f s",
           phase, t, w->free_min, w->free_max, reclaimable_kib(), held / 256u, w->grew, w->shrank,
           touches - w->touches, shared->transfers - w->transfers, shared->dirtied - w->dirtied,
           shared->reused - w->reused, shared->purged - w->purged, w->longest);
}

/** Sample free memory every 250 ms for `seconds`; in `mode` GROW or HOLD,
 * regulate the working sets at the floor too, GROW ending when the
 * reclaimable memory first comes down to it. Print a line every five
 * seconds: free memory's least and most, the reclaimable memory, the
 * regulator's moves, the work done and the longest of the sampler's own
 * sleeps, which a stall stretches. Returns the longest sleep. */
static double sample(const char *phase, int seconds, int mode)
{
    unsigned long long floor_kib = total_pages * 4u * (unsigned)floor64 / 64u;
    unsigned long step = total_pages / 256u;
    struct window w;
    double end = now() + seconds, last = now(), longest = 0;

    window_start(&w, last);
    record("phase %s at %.1f s", phase, last);
    for (;;) {
        unsigned long long free_kib, reclaim = 0;
        double t, slept;
        int did;

        pause_ms(250);
        t = now();
        slept = t - last;
        last = t;
        w.longest = slept > w.longest ? slept : w.longest;
        longest = slept > longest ? slept : longest;
        free_kib = field("/proc/meminfo", "MemFree");
        w.free_min = free_kib < w.free_min ? free_kib : w.free_min;
        w.free_max = free_kib > w.free_max ? free_kib : w.free_max;
        if (reap() != 0 && mode != WATCH) {
            share_out();
        }
        did = mode == WATCH ? SETTLING : regulate(floor_kib, step, &reclaim);
        w.grew += did == GREW;
        w.shrank += did == SHRANK;
        if (mode == GROW && (did == GREW || did == SHRANK)) {
            record("%s to %lu MiB at %.1f s, reclaimable %llu KiB", did == GREW ? "grow" : "shrink",
                   anon_total / 256u, t, reclaim);
        }
        if (t - w.begun >= 5.0) {
            window_print(phase, &w, t);
            window_start(&w, t);
        }
        if (mode == GROW && did == IN_BAND) {
            record("grown to %lu MiB of working sets, reclaimable %llu KiB, floor %llu KiB",
                   anon_total / 256u, reclaim, floor_kib);
            return longest;
        }
        if (mode != GROW && t >= end) {
            return longest;
        }
    }
}

/** Run the load: a quiet baseline, the files, the readers, the writer and the
 * graphics worker, the working sets grown to the floor, a hold, and the
 * readings. */
static int run(void)
{
    char path[64];
    unsigned i;
    double longest;

    clock_gettime(CLOCK_MONOTONIC, &started);
    settings();
    total_pages = (unsigned long)(field("/proc/meminfo", "MemTotal") / 4u);
    check(total_pages > 0, "MemTotal");
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(shared != MAP_FAILED, "shared page");
    memset((void *)shared, 0, sizeof(*shared));
    check(atexit(cleanup) == 0, "register cleanup");
    signal(SIGPIPE, SIG_IGN);
    /* The controller's pages stay put, so that what it records is the
     * kernel's waits and not its own refaults; each worker lets go of the
     * lock as it starts. */
    check(mlockall(MCL_CURRENT | MCL_FUTURE) == 0, "lock the controller's pages");
    record("memory %lu MiB, baseline %d s, hold %d s, floor %d/64", total_pages / 256u, baseline_s,
           hold_s, floor64);
    sample("baseline", baseline_s, WATCH);
    show("/proc/stat", "bkl_", "baseline");

    record("phase files at %.1f s", now());
    check(mkdir("/data/load", 0755) == 0 || errno == EEXIST, "/data/load");
    for (i = 0; i < FILES; i++) {
        file_pages[i] = (unsigned)(total_pages * 3u / 4u / FILES);
        file_path(path, sizeof(path), i);
        make_file(path, file_pages[i]);
    }
    dirty_pages = (unsigned)(total_pages / 64u);
    make_file("/data/load/dirty", dirty_pages);
    make_file("/data/load/log", dirty_pages);
    record("files %lu MiB to map, %u MiB to dirty", total_pages * 3u / 4u / 256u,
           dirty_pages / 128u);

    snapshot(0);
    show("/proc/pressure/memory", NULL, "start");
    show("/proc/pressure/io", NULL, "start");
    /* The working sets wait at no pages for their targets. The graphics
     * objects are made first, as the Lenovo's programs had theirs before
     * memory ran short. */
    for (i = 0; i < ANON; i++) {
        start("anon", i, anon_worker);
    }
    start("gpu", 0, gpu);
    start("i915", 0, i915);
    for (;;) {
        reap();
        if ((shared->ready[0] || workers[ANON].pid == 0) &&
            (shared->ready[1] || workers[ANON + 1].pid == 0)) {
            break;
        }
        pause_ms(100);
    }
    for (i = 0; i < READERS; i++) {
        start("reader", i, reader);
    }
    start("writer", 0, writer);
    longest = sample("grow", 0, GROW);
    record("grow longest sleep %.3f s", longest);
    longest = sample("hold", hold_s, HOLD);
    record("hold longest sleep %.3f s", longest);

    record("phase readings at %.1f s", now());
    snapshot(1);
    show("/proc/pressure/memory", NULL, "end");
    show("/proc/pressure/io", NULL, "end");
    show("/proc/pressure/cpu", NULL, "end");
    show("/proc/stat", "bkl_", "end");
    show("/proc/fs/lockwait", NULL, "end");
    show("/proc/meminfo", NULL, "end");
    show("/proc/vmstat", NULL, "end");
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
