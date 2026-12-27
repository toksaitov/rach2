/*
 * exfat_hosttest.c: the exFAT driver, rach2/sys/fs/exfat.c, over the buffer
 * cache and the disk model of compat/devmodel.c, on the volumes
 * mkexfatfixture.c builds.
 *
 * host-tools: mkexfatfixture exfat_external
 * host-deps: tests/host/compat/command_host.c tools/etude/capture.c
 * host-deps: tools/etude/posix/exec.c tools/etude/posix/keeper.c
 * host-deps: tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/exfat.c rach2/sys/fs/bcache.c rach2/sys/block/chain.c
 * host-deps: rach2/sys/fs/fatcommon.c rach2/sys/fs/fatchange.c
 * host-deps: rach2/sys/fs/refused.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/devmodel.c
 * host-deps: tests/host/compat/pressure_host.c tests/host/compat/fixdir_host.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/kirq_on.c
 * host-deps: tests/host/compat/psi_none.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/sleeplock_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/writes_none.c
 * host-first: its interruption matrices run for minutes
 *
 * The builder is compiled and run on every run, in the test's own fixture
 * directory (compat/fixdir_host.c), so that runs at once do not share one. The
 * rows read the well-formed volume back through every shape of file and set,
 * mount each damaged volume, mount a volume another implementation wrote, run
 * the write sequences and stop each after every write, bound the cost of
 * creates in a large directory, check what a sync and an unlink leave on the
 * medium, and mount dirty volumes. Each function's comment says what its rows
 * require.
 */

#include "../../rach2/sys/fs/exfat.h"
#include "../../rach2/sys/fs/bcache.h"
#include "../../rach2/sys/fs/fatcommon.h"
#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/proc/process.h"
#include "devmodel.h"
#include "refuse_write.h"
#include "fixdir_host.h"
#include "command_host.h"

/* No hosted headers: the kernel headers define the fixed-width types. */
extern int printf(const char *fmt, ...);
extern int snprintf(char *s, unsigned long n, const char *fmt, ...);
extern void exit(int status);
extern void *fopen(const char *path, const char *mode);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern char *fgets(char *s, int n, void *f);
extern int fclose(void *f);
extern unsigned long strlen(const char *s);
extern char *strchr(const char *s, int c);
extern char *strstr(const char *hay, const char *needle);
extern char *strcat(char *dst, const char *src);
extern int memcmp(const void *a, const void *b, unsigned long n);
extern void *memcpy(void *dst, const void *src, unsigned long n);
extern void *memset(void *dst, int c, unsigned long n);
extern long atol(const char *s);
extern int strncmp(const char *a, const char *b, unsigned long n);
extern int strcmp(const char *a, const char *b);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);

/* The largest image, 32 MiB: the fixture is 16, the external volume 16. */
#define IMG_BYTES (65536u * 512u)

/* ---- what the driver needs of the kernel ---- */

/* The takes of sleeping locks not given back (compat/sleeplock_none.c). */
extern int sleep_locks_held;
/* The heap's call that fails, counted down (compat/kheap_host.c). */
extern long kheap_host_fail_in;

static process_t proc_a;
struct percpu cpu_table[NR_CPUS] = {{.current = &proc_a}};

extern int vsnprintf(char *s, unsigned long n, const char *fmt, __builtin_va_list ap);
/* The last kernel record, which a dirty row reads for the reason it names. */
static char last_klog[400];
/** Print a kernel record to the log the runner keeps, so that a mount that
 *  fails or a set skipped names its reason there, and keep it in
 *  `last_klog`. */
void klog(int level, const char *subsystem, const char *fmt, ...)
{
    __builtin_va_list ap;

    (void)level;
    __builtin_va_start(ap, fmt);
    vsnprintf(last_klog, sizeof(last_klog), fmt, ap);
    __builtin_va_end(ap);
    printf("klog: %s: %s\n", subsystem, last_klog);
}
/** End the test: no row expects a panic. */
void k_panic(const char *msg)
{
    printf("exfat_hosttest: panic: %s\n", msg);
    exit(1);
}
/** Make `wq` empty. */
void wait_queue_init(wait_queue_t *wq)
{
    __builtin_memset(wq, 0, sizeof(*wq));
}
/** A wake, which has nobody to wake: no row sleeps. */
void wq_wake_all(wait_queue_t *wq)
{
    (void)wq;
}
/** The wake of a waker that holds a spinlock, which, as `wq_wake_all`
 *  here, has nobody to wake. */
void wq_wake_all_deferred(wait_queue_t *wq, uint64_t *cpus)
{
    (void)wq;
    (void)cpus;
}
/** Interrupt no processor: the test runs on one. */
void sched_kick_cpus(uint64_t cpus)
{
    (void)cpus;
}
/** A sleep, which ends the test with a failure: no row may sleep. */
int wq_wait_event(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    printf("exfat_hosttest: FAIL: a row reached the sleeping wait\n");
    exit(1);
}
/** The killable wait, which no row kills: the uninterruptible one. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event_nointr(wq, cond, arg);
}
/** An uninterruptible sleep, which fails as `wq_wait_event` does. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    return wq_wait_event(wq, cond, arg);
}
/** The time of day, which stands still. */
void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    *seconds = 1788264000; /* 2026-09-01 12:00:00 UTC */
    *nanoseconds = 0;
}

/* The directories the driver told the walks of with its lock of names held. */
static unsigned int dir_moves;

/** Count a directory that has another parent now. */
void vfs_seq_dir_moved(void)
{
    dir_moves += sleep_locks_held > 0;
}

/** Whether the caller holds a mount's namespace lock: 0 here. */
int vfs_ns_held_by_caller(void)
{
    return 0;
}

/** A device's failure, which nothing here records. */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc)
{
    (void)dev;
    (void)lba;
    (void)rc;
}
/* What runs, once, at the next take of the namespace lock, or NULL. */
static void (*ns_hook)(void);

/** Take the mount's namespace lock for the current process, recursively. */
void vfs_ns_lock(struct vfs_mount *mnt)
{
    void (*hook)(void) = ns_hook;

    if (hook) {
        ns_hook = 0;
        hook();
    }
    mnt->ns.holder = (int)current_proc->pid;
    mnt->ns.depth++;
}
/** Let go of one level of the mount's namespace lock. */
void vfs_ns_unlock(struct vfs_mount *mnt)
{
    if (--mnt->ns.depth == 0) {
        mnt->ns.holder = -1;
    }
}

/* ---- the fake device ---- */

/* `image` is what the device answers, its medium with the writes pending
   since the last barrier over it; `medium` is what a crash keeps, through
   the model in tests/host/compat/devmodel.c. `snaps` has the states the
   medium can be in at one stop. */
static unsigned char image[IMG_BYTES];
static unsigned char medium[IMG_BYTES];
static unsigned char snap[IMG_BYTES];
static unsigned char image_before[IMG_BYTES];
static unsigned char snaps[DEVMODEL_KEEP_MOST + 2][IMG_BYTES];
static struct devmodel model;
static uint64_t image_sectors;

/* The cache block that every read of fails, or 0 for none. */
static uint64_t bad_block;

/** The device's read, through the model: what the device answers. Returns
 *  0, or -5 (EIO) past the image and in `bad_block`. */
static int img_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    if (bad_block != 0 && lba < (bad_block + 1) * BCACHE_BLOCK_SECTORS &&
        lba + count > bad_block * BCACHE_BLOCK_SECTORS) {
        return -5;
    }
    if (lba + count > image_sectors) {
        return -5;
    }
    return devmodel_read(&model, lba, count, buf);
}

static int writes_made;
static int stop_after = -1;

/* The join fault: while `join_fail_armed`, the first write that turns an
   entry of the active FAT, bytes `join_fat_at` to `join_fat_end` of the
   image, from the chain's end into a cluster number fails with -5 (EIO),
   once, and is counted in `join_failed`. */
static int join_fail_armed;
static int join_failed;
static uint64_t join_fat_at, join_fat_end;
static uint32_t join_clusters;

/** Read the little-endian 32-bit word at `p`. */
static uint32_t rd32(const unsigned char *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* The set fault: while `set_fail_armed`, the first write that puts a name
   entry, 0xC1, of `SET_FAIL_NAME` where the device holds no such entry
   fails with -5 (EIO) and is counted in `set_failed`: once, or at 2 with every
   later write of its first sector. */
#define SET_FAIL_NAME "mkdir fail"
static int set_fail_armed;
static int set_failed;

/** Whether the write of `count` sectors of `buf` at `lba` writes a new name
 *  entry of `SET_FAIL_NAME`: an entry that begins 0xC1 with that name in
 *  UTF-16, where the image's entry differs. */
static int writes_set_name(uint64_t lba, uint32_t count, const unsigned char *buf)
{
    static const char name[] = SET_FAIL_NAME;
    uint32_t o, k;

    for (o = 0; o + 32 <= count * 512; o += 32) {
        const unsigned char *e = buf + o;
        int same = e[0] == 0xC1;

        for (k = 0; same && k < sizeof(name) - 1; k++) {
            same = e[2 + 2 * k] == (unsigned char)name[k] && e[3 + 2 * k] == 0;
        }
        if (same && memcmp(image + lba * 512 + o, e, 32) != 0) {
            return 1;
        }
    }
    return 0;
}

/* The publication fault: while `publish_fail_armed`, the first write that
   turns a set's file entry from retired, 0x05, to in use, 0x85, fails with
   -5 (EIO), once, and is counted in `publish_failed`. */
static int publish_fail_armed;
static int publish_failed;

/** Whether the write of `count` sectors of `buf` at `lba` publishes a set
 *  that the image has with its file entry retired. */
static int publishes_set(uint64_t lba, uint32_t count, const unsigned char *buf)
{
    uint32_t o;

    for (o = 0; o + 32 <= count * 512; o += 32) {
        if (buf[o] == 0x85 && image[lba * 512 + o] == 0x05) {
            return 1;
        }
    }
    return 0;
}

/** Whether the write of `count` sectors of `buf` at `lba` joins a chain:
 *  an entry of the active FAT the device answers as the end becomes a
 *  cluster of the heap. */
static int joins_chain(uint64_t lba, uint32_t count, const unsigned char *buf)
{
    uint64_t from = lba * 512, to = from + (uint64_t)count * 512, o;

    if (to <= join_fat_at || from >= join_fat_end) {
        return 0;
    }
    o = from > join_fat_at ? from : join_fat_at;
    o += (join_fat_at - o) & 3;
    for (; o + 4 <= to && o + 4 <= join_fat_end; o += 4) {
        uint32_t was = rd32(image + o), now = rd32(buf + (o - from));

        if ((o - join_fat_at) / 4 >= 2 && was == 0xFFFFFFFFu && now >= 2 &&
            now < join_clusters + 2) {
            return 1;
        }
    }
    return 0;
}

/* The write fault of the undo rows: while `write_fail_in` is above 0 it counts
   down at each write, and the write that brings it to 0 fails with -5 (EIO). */
static int write_fail_in;
/* What a row does after each write that lands, or NULL. */
static void (*write_hook)(void);

/** The device's write: to the model, pending until the driver's next
 *  barrier. `stop_after` is the interruption matrix's crash: the writes
 *  after that many fail with -5 (EIO), and what the crash leaves is the
 *  model's snapshot. */
static int img_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    (void)d;
    if (lba + count > image_sectors) {
        return -5;
    }
    int rc;

    if (fails_again(lba, count) || refuse_write(lba, count, buf)) {
        return -5;
    }
    if (stop_after >= 0 && writes_made >= stop_after) {
        return -5;
    }
    if (join_fail_armed && joins_chain(lba, count, buf)) {
        join_fail_armed = 0;
        join_failed++;
        return -5;
    }
    if (set_fail_armed && writes_set_name(lba, count, buf)) {
        model.bad = set_fail_armed == 2;
        model.bad_lba = lba;
        set_fail_armed = 0;
        set_failed++;
        return -5;
    }
    if (publish_fail_armed && publishes_set(lba, count, buf)) {
        publish_fail_armed = 0;
        publish_failed++;
        return -5;
    }
    if (write_fail_in > 0 && --write_fail_in == 0) {
        fail_write(lba, count);
        return -5;
    }
    writes_made++;
    rc = devmodel_write(&model, lba, count, buf);
    if (write_hook) {
        write_hook();
    }
    if (stop_after >= 0 && writes_made >= stop_after) {
        model.stopped = 1; /* the Nth write is the last thing that lands */
    }
    return rc;
}

/** Make every pending write durable, so that the image is the medium with
 *  nothing pending: what the rows that judge the image directly see, since
 *  a barrier came before them. */
static void settle(void)
{
    if (model.npending) {
        devmodel_barrier(&model);
    }
}

static block_device_t dev = {.sector_size = 512,
                             .sector_count = 32768u,
                             .flags = BLOCK_FAULT_SAFE,
                             .read = img_read,
                             .write = img_write};

/** A transfer of the block layer, through the device's own read or
 *  write. */
int block_request(block_device_t *device, int write, uint64_t lba, uint32_t count, void *data)
{
    if (write) {
        return device->write(device, lba, count, data);
    }
    return device->read(device, lba, count, data);
}

/* ---- the rows ---- */

static int fails;

/** Count a failed check and print `what`. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fails++;
        printf("exfat_hosttest: FAIL: %s\n", what);
    }
}

/* The image the builder made last and the option it was made with: the
   matrix loads one fixture again at every stop, and the builder makes the
   same bytes each time. */
static unsigned char built[IMG_BYTES];
static unsigned long built_bytes;
static char built_opt[200];

/** Make the first `n` bytes of `image` the device and the model's medium,
 *  with nothing cached and nothing pending. */
static void take_image(unsigned long n)
{
    image_sectors = n / 512;
    dev.sector_count = image_sectors;
    if (bcache_invalidate(&dev) != 0) {
        printf("exfat_hosttest: the cache did not empty for a new image\n");
        exit(1);
    }
    model.bytes = n;
    devmodel_load(&model);
}

/** Load the image file `path` into the device, whose size becomes the
 *  file's. A stop in force ends first, and the cache drains into the old
 *  image before the new one replaces it. Returns 0, or -1 for a file that
 *  does not open or is not a whole number of sectors. */
static int load_file(const char *path)
{
    void *f = fopen(path, "rb");
    unsigned long n;

    if (!f) {
        return -1;
    }
    stop_after = -1;
    model.stopped = 0;
    bcache_sync(&dev);
    n = fread(image, 1, IMG_BYTES, f);
    fclose(f);
    if (n < 512 || n % 512 != 0) {
        return -1;
    }
    take_image(n);
    return 0;
}

/** Build the fixture with the builder's option `opt` and load it into the
 *  device, as `load_file` does; preparation compiles the builder.
 *  The option built last is loaded again from the copy kept of its image. */
static void load(const char *opt)
{
    const char *argv[] = {host_tool_path("mkexfatfixture"), fix_path("exfat_case.img"),
                          opt[0] ? opt : 0, 0};

    if (built_bytes != 0 && strcmp(opt, built_opt) == 0) {
        stop_after = -1;
        model.stopped = 0;
        bcache_sync(&dev);
        devmodel_copy(image, built, built_bytes);
        take_image(built_bytes);
        return;
    }
    if (host_command(argv, 0, 0, 0, 0) != 0) {
        printf("exfat_hosttest: fixture builder failed for %s\n", opt);
        exit(1);
    }
    if (load_file(fix_path("exfat_case.img")) != 0) {
        printf("exfat_hosttest: fixture did not load\n");
        exit(1);
    }
    built_bytes = snprintf(built_opt, sizeof(built_opt), "%s", opt) < (int)sizeof(built_opt)
                      ? (unsigned long)image_sectors * 512
                      : 0;
    devmodel_copy(built, image, built_bytes);
}

static struct vfs_mount mnt;

#define OPS (vfs_exfat_type.ops)

/** Mount the loaded image with `flags` and `options`. Returns what the
 *  driver's mount returns. */
static int mount_image(uint32_t flags, const char *options)
{
    __builtin_memset(&mnt, 0, sizeof(mnt));
    mnt.type = &vfs_exfat_type;
    mnt.dev = &dev;
    mnt.flags = flags;
    mnt.ns.holder = -1;
    return vfs_exfat_type.mount(&mnt, &dev, flags, options);
}

/** Let go of the root and unmount, when a mount has a root. */
static void unmount_image(void)
{
    if (mnt.root) {
        OPS->put(&mnt, mnt.root);
        OPS->unmount(&mnt);
    }
}

/** Resolve `path` from the root, one component at a time. Returns the node
 *  held, or NULL with the error in `*err`, -ENOENT when nothing is
 *  mounted. */
static void *walk(const char *path, int *err)
{
    void *cur = mnt.root;
    char comp[300];

    if (!cur) {
        *err = -ENOENT;
        return 0;
    }
    OPS->hold(&mnt, cur);
    while (*path) {
        const char *slash;
        unsigned long n;
        void *next;
        int rc;

        while (*path == '/') {
            path++;
        }
        if (!*path) {
            break;
        }
        slash = strchr(path, '/');
        n = slash ? (unsigned long)(slash - path) : strlen(path);
        memcpy(comp, path, n);
        comp[n] = '\0';
        rc = OPS->lookup(&mnt, cur, comp, &next);
        OPS->put(&mnt, cur);
        if (rc != 0) {
            *err = rc;
            return 0;
        }
        cur = next;
        path += n;
    }
    *err = 0;
    return cur;
}

static unsigned char back[262144];

/** Read the file `node` whole through the driver into `buf` of `cap`
 *  bytes. Returns the byte count, -1 when it does not open, or the read's
 *  negative error. */
static long read_all(void *node, unsigned char *buf, uint32_t cap)
{
    void *h;
    uint32_t done = 0;

    if (OPS->open(&mnt, node, 0, &h) != 0) {
        return -1;
    }
    for (;;) {
        int32_t got = OPS->read(&mnt, h, buf + done, cap - done, done);

        if (got < 0) {
            OPS->release(&mnt, h);
            return got;
        }
        if (got == 0) {
            break;
        }
        done += (uint32_t)got;
        if (done == cap) {
            break;
        }
    }
    OPS->release(&mnt, h);
    return (long)done;
}

/** Whether a read of the damaged file `node` gives `sound` bytes and the
 *  next, at `sound`, EIO. */
static int read_then_fail(void *node, long sound)
{
    void *h;
    int32_t got, then;

    if (OPS->open(&mnt, node, 0, &h) != 0) {
        return 0;
    }
    got = OPS->read(&mnt, h, back, sizeof(back), 0);
    then = OPS->read(&mnt, h, back, sizeof(back), (uint64_t)sound);
    OPS->release(&mnt, h);
    return got == sound && then == -EIO;
}

/** Check that the file `path` is `n` bytes long and its bytes are `want`;
 *  `what` names the check. */
static void check_bytes(const char *path, const unsigned char *want, long n, const char *what)
{
    int err;
    void *node = walk(path, &err);
    long got;

    if (!node) {
        check(0, what);
        return;
    }
    got = read_all(node, back, sizeof(back));
    OPS->put(&mnt, node);
    check(got == n && memcmp(back, want, (unsigned long)n) == 0, what);
}

/** Every name readdir lists in `dir`, each followed by '|', in `out`. */
static void listing(void *dir, char *out, unsigned long cap)
{
    uint32_t cursor = 0;
    struct vfs_dirent ent;

    out[0] = '\0';
    while (OPS->readdir(&mnt, dir, &cursor, &ent) == 1) {
        unsigned long n = strlen(out);

        if (n + strlen(ent.name) + 2 >= cap) {
            break;
        }
        strcat(out, ent.name);
        strcat(out, "|");
    }
}

/**
 * The well-formed volume, built with `opt` for one of the up-case table's
 * three forms, which `what_form` names, read-only. It must mount; list every
 * file of the root and no system entry; read hello.txt, chained.bin through
 * the FAT across its gaps, valid.bin with zeros past its valid length, the
 * empty file, the name of four entries, the set with vendor entries, the
 * set that straddles a sector, the set that crosses a cluster boundary, and
 * dir/sub/leaf.txt; find a name by another case through the up-case table,
 * outside ASCII and past the table's first run too; walk ".." up to the
 * root; decode the timestamps and the mode; give ENOENT for a missing name;
 * and report the geometry and the bitmap's free count in statfs.
 */
static void well_formed_rows(const char *opt, const char *what_form)
{
    int err;
    void *n;
    char names[4096], what[200];
    unsigned char want[8192];
    long i;
    struct vfs_stat st;
    struct vfs_statfs sf;

    load(opt);
    {
        int rc = mount_image(VFS_MS_RDONLY, "");

        snprintf(what, sizeof(what), "the well-formed volume mounts (%s): rc %d", what_form, rc);
        check(rc == 0, what);
        if (rc != 0) {
            return;
        }
    }
    listing(mnt.root, names, sizeof(names));
    check(strstr(names, "hello.txt|") && strstr(names, "chained.bin|") &&
              strstr(names, "valid.bin|") && strstr(names, "empty|") &&
              strstr(names, "vendor.txt|") && strstr(names, "straddle.txt|") &&
              strstr(names, "dir|") && strstr(names, "crossing.txt|") &&
              strstr(names, "A long name of some fifty characters for four entries.txt|") &&
              !strstr(names, "FIXTURE"),
          "readdir lists every file of the root and no system entry");
    check_bytes("/hello.txt", (const unsigned char *)"hello exfat\n", 12,
                "hello.txt reads its twelve bytes");
    for (i = 0; i < 4096; i++) {
        want[i] = (unsigned char)(0x10 + i);
        want[4096 + i] = (unsigned char)(0x20 + i);
    }
    n = walk("/chained.bin", &err);
    check(n && read_all(n, back, sizeof(back)) == 12288 && memcmp(back, want, 8192) == 0 &&
              back[8192] == 0x30 && back[12287] == (unsigned char)(0x30 + 4095),
          "chained.bin reads its three clusters through the FAT, across the gaps");
    if (n) {
        OPS->put(&mnt, n);
    }
    for (i = 0; i < 5000; i++) {
        want[i] = (unsigned char)(0x40 + i);
    }
    memset(want + 5000, 0, 8192 - 5000);
    check_bytes("/valid.bin", want, 8192,
                "valid.bin reads its 5000 valid bytes, across its two clusters, and zeros past "
                "them, not the junk");
    n = walk("/empty", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.size == 0 &&
              read_all(n, back, sizeof(back)) == 0,
          "the empty file has no bytes");
    if (n) {
        OPS->put(&mnt, n);
    }
    check_bytes("/A long name of some fifty characters for four entries.txt",
                (const unsigned char *)"x", 1, "the name of four entries is found and read");
    check_bytes("/a LONG NAME OF SOME FIFTY characters for four ENTRIES.txt",
                (const unsigned char *)"x", 1, "and by another case, through the up-case table");
    check_bytes("/caf\xc3\xa9.txt", (const unsigned char *)"cafe\n", 5,
                "a name outside ASCII reads");
    check_bytes("/CAF\xc3\x89.TXT", (const unsigned char *)"cafe\n", 5,
                "and by its upper case, which only the table knows, outside ASCII");
    check_bytes("/\xe1\xb8\x81.txt", (const unsigned char *)"ring\n", 5,
                "a name past the table's first run reads");
    check_bytes("/\xe1\xb8\x80.txt", (const unsigned char *)"ring\n", 5,
                "and by its upper case, whose mapping a run has moved from its own index");
    check_bytes("/vendor.txt", (const unsigned char *)"vendor\n", 7,
                "the set with vendor entries reads");
    check_bytes("/straddle.txt", (const unsigned char *)"straddle\n", 9,
                "the set whose file and stream entries straddle a sector reads");
    check_bytes("/crossing.txt", (const unsigned char *)"crossing\n", 9,
                "the set crossing a cluster boundary reads");
    check_bytes("/dir/sub/leaf.txt", (const unsigned char *)"leaf\n", 5,
                "dir/sub/leaf.txt through two levels");
    n = walk("/dir/sub/..", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && (st.mode & 0170000) == 0040000,
          "sub's .. is dir");
    if (n) {
        void *up = 0;

        check(OPS->lookup(&mnt, n, "..", &up) == 0 && up == mnt.root, "and dir's .. is the root");
        if (up) {
            OPS->put(&mnt, up);
        }
        OPS->put(&mnt, n);
    }
    n = walk("/hello.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.mtime_sec == 1788264000 &&
              st.mtime_nsec == 0 && st.ctime_sec == 1788264000 && st.size == 12 &&
              (st.mode & 0777) == 0755 && st.uid == 0,
          "the timestamps decode to 2026-09-01 12:00:00 UTC, the mode to 0755");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(walk("/nosuch.txt", &err) == 0 && err == -ENOENT, "a missing name is ENOENT");
    check(OPS->statfs(&mnt, &sf) == 0 && sf.bsize == 4096 && sf.blocks == 4064 && sf.bfree > 4000 &&
              sf.bfree < 4064 && sf.magic == 0x2011BAB0u,
          "statfs reports the cluster geometry and the bitmap's free count");
    unmount_image();
}

/** The volume built with `opt` fails to mount with EINVAL. */
static void refused_row(const char *opt, const char *what)
{
    load(opt);
    check(mount_image(VFS_MS_RDONLY, "") == -EINVAL, what);
    unmount_image();
}

/** The volume built with `opt`, mounted writable, mounts read-only and
 *  still reads hello.txt. */
static void readonly_row(const char *opt, const char *what)
{
    load(opt);
    check(mount_image(0, "") == 0 && (mnt.flags & VFS_MS_RDONLY), what);
    check_bytes("/hello.txt", (const unsigned char *)"hello exfat\n", 12, "and still reads");
    unmount_image();
}

/** The volume built with `opt` mounts, and the damaged set of `path` is
 *  skipped: not found and not listed, while the sets after it read. */
static void skipped_row(const char *opt, const char *path, const char *what)
{
    int err;
    char names[4096];

    load(opt);
    check(mount_image(VFS_MS_RDONLY, "") == 0, "the volume with a bad set mounts");
    listing(mnt.root, names, sizeof(names));
    check(walk(path, &err) == 0 && err == -ENOENT && !strstr(names, path + 1), what);
    check_bytes("/straddle.txt", (const unsigned char *)"straddle\n", 9,
                "and the sets after it read");
    unmount_image();
}

/** Load the fixture with the FileSystemName of the main and the backup boot
 *  sector replaced by `main` and `backup` where given, and both stored
 *  checksums broken, and mount it: the constructor's rc, with the record of
 *  the mount alone in `last_klog`. */
static int mount_failing_boot(const char *main, const char *backup)
{
    load("");
    if (main) {
        memcpy(image + 3, main, 8);
    }
    if (backup) {
        memcpy(image + 12 * 512 + 3, backup, 8);
    }
    image[11 * 512] ^= 1;
    image[23 * 512] ^= 1;
    devmodel_load(&model);
    last_klog[0] = 0;
    return mount_image(VFS_MS_RDONLY, "");
}

/** Two boot regions that both fail their checksums are refused as
 *  BootChecksum when either boot sector is exFAT's, and with no record when
 *  neither is. */
static void boot_rows(void)
{
    check(mount_failing_boot(0, 0) == -EINVAL && strstr(last_klog, "refused: BootChecksum"),
          "two boot regions failing their checksums are refused as BootChecksum");
    check(mount_failing_boot("MSDOS5.0", 0) == -EINVAL &&
              strstr(last_klog, "refused: BootChecksum"),
          "and so when only the backup boot sector is exFAT's");
    check(mount_failing_boot("MSDOS5.0", "MSDOS5.0") == -EINVAL && last_klog[0] == 0,
          "a volume of another type is refused with no record");
}

/**
 * The damaged volumes. A FAT too short or inside the boot regions, a short
 * bitmap, an up-case table that fails its checksum or ends in a run with no
 * count, and 4 KiB sectors fail the mount. A main boot region that fails its
 * checksum, alone or with a root of its own, a backup that fails, two
 * regions that disagree, MediaFailure and a second bitmap mount read-only.
 * Two regions that both fail are refused as `boot_rows` says.
 * A set that fails its checksum, its SecondaryCount, its NameLength or its
 * hash, a valid length past the length, and a stream without
 * AllocationPossible are skipped. A chain that leaves the heap reads its
 * first cluster then EIO; a looped chain reads what it has; a stream
 * shorter than its length reads its chain then EIO. An unknown critical
 * entry in the root mounts and the sets after it read. Timestamps without a
 * valid offset read as UTC, and with an offset are taken back to UTC; the
 * dirty bit over a clean tree mounts read-only. The mount options umask=,
 * uid= and gid= shape the mode and the ids, and an unknown option is
 * EINVAL.
 */
static void damaged_rows(void)
{
    int err;
    void *n;
    struct vfs_stat st;

    refused_row("--short-fat", "a FAT too short for the clusters is refused");
    refused_row("--fat-in-boot", "a FAT offset inside the boot regions is refused");
    refused_row("--short-bitmap", "a bitmap shorter than the clusters need is refused");
    refused_row("--bad-upcase-checksum", "an up-case table failing its checksum is refused");
    refused_row("--truncated-upcase-run", "a truncated up-case run is refused");
    load("--sector-4k");
    last_klog[0] = 0;
    check(mount_image(VFS_MS_RDONLY, "") == -EINVAL &&
              strstr(last_klog, "refused: BytesPerSectorShift"),
          "a 4 KiB logical sector is refused by name");
    unmount_image();
    readonly_row("--bad-main-checksum",
                 "a bad main boot checksum with a good backup mounts read-only");
    readonly_row(
        "--main-bad-root",
        "a main region that fails and whose root differs is read from the backup, read-only");
    readonly_row("--bad-backup-checksum", "a bad backup checksum mounts read-only");
    boot_rows();
    readonly_row("--regions-disagree", "two regions that disagree mount read-only");
    readonly_row("--media-failure", "MediaFailure mounts read-only");
    readonly_row("--second-bitmap", "a second bitmap entry mounts read-only");
    skipped_row("--bad-set-checksum", "/hello.txt", "a set failing its checksum is skipped");
    skipped_row("--wrong-secondary-count", "/hello.txt", "a wrong SecondaryCount is skipped");
    skipped_row("--wrong-name-length", "/hello.txt", "a wrong NameLength is skipped");
    skipped_row("--false-hash", "/hello.txt", "a false name hash is skipped");
    skipped_row("--vdl-past-dl", "/valid.bin", "ValidDataLength past DataLength is skipped");
    skipped_row("--alloc-impossible", "/hello.txt",
                "a stream without AllocationPossible is skipped");

    load("--chain-out");
    check(mount_image(VFS_MS_RDONLY, "") == 0, "a chain leaving the heap mounts");
    n = walk("/chained.bin", &err);
    check(n && read_then_fail(n, 4096), "and its file reads its first cluster, then EIO");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    load("--loop");
    check(mount_image(VFS_MS_RDONLY, "") == 0, "a looped chain mounts");
    n = walk("/chained.bin", &err);
    check(n && read_all(n, back, sizeof(back)) == 12288,
          "and its file reads what it has before the loop");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    load("--short-stream");
    check(mount_image(VFS_MS_RDONLY, "") == 0, "a stream shorter than its length mounts");
    n = walk("/chained.bin", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.size == 16384 && read_then_fail(n, 12288),
          "and its file reads its three clusters, then EIO where the chain ends");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    load("--unknown-critical");
    check(mount_image(VFS_MS_RDONLY, "") == 0, "an unknown critical entry in the root mounts");
    check_bytes("/hello.txt", (const unsigned char *)"hello exfat\n", 12,
                "and the sets after it read");
    unmount_image();
    load("--no-utc");
    check(mount_image(VFS_MS_RDONLY, "") == 0, "timestamps without a valid offset mount");
    n = walk("/hello.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.mtime_sec == 1788264000,
          "and read as if they were UTC");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    load("--dirty");
    check(mount_image(VFS_MS_RDONLY, "") == 0, "the dirty bit over a clean tree mounts read-only");
    unmount_image();
    load("--zoned");
    check(mount_image(VFS_MS_RDONLY, "") == 0, "timestamps with a zone mount");
    n = walk("/hello.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.mtime_sec == 1788264000 - 6 * 3600 &&
              st.mtime_nsec == 340000000 && st.ctime_nsec == 340000000,
          "and a field of 12:00 at +6 hours with 34 hundredths is 06:00:00.34 UTC");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    load("");
    check(mount_image(VFS_MS_RDONLY, "umask=077,uid=7,gid=9") == 0, "the mount options are taken");
    n = walk("/hello.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && (st.mode & 0777) == 0700 && st.uid == 7 &&
              st.gid == 9,
          "and shape the mode and the ids");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    check(mount_image(VFS_MS_RDONLY, "nosuch=1") == -EINVAL, "an unknown option is EINVAL");
}

/** The time a file was made is its entry's creation time, taken back to UTC;
 * the root, which has no entry, has none. */
static void birth_rows(void)
{
    struct vfs_stat st;
    void *n;
    int err;

    load("--zoned");
    check(mount_image(VFS_MS_RDONLY, "") == 0, "timestamps with a zone mount for the creation");
    n = walk("/hello.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.btime_known && st.btime_sec == st.ctime_sec &&
              st.btime_nsec == 340000000,
          "a file says when it was made");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->getattr(&mnt, mnt.root, &st) == 0 && !st.btime_known,
          "the root does not say when it was made");
    unmount_image();
}

/** An independent volume produced during preparation mounts and has every
 *  file of its manifest, with its size, its modification time within two
 *  seconds, and its bytes. The image and expected files are immutable. */
static void external_rows(void)
{
    char line[600];
    void *m;

    m = fopen(host_tool_path("exfat_external/exfat_external.manifest"), "r");
    check(m != 0, "the external volume is made by another implementation during preparation");
    if (m)
        fclose(m);
    check(load_file(host_tool_path("exfat_external/exfat_external.img")) == 0,
          "the independent prepared external volume loads");
    check(mount_image(VFS_MS_RDONLY, "") == 0,
          "the volume another implementation made and filled mounts");
    m = fopen(host_tool_path("exfat_external/exfat_external.manifest"), "r");
    check(m != 0, "the manifest exists");
    while (m && fgets(line, sizeof(line), m)) {
        char *bar1 = strchr(line, '|'), *bar2;
        char path[400], what[600], src[2048];
        long size, mtime;
        int err;
        void *n;
        struct vfs_stat st;
        void *f;
        static unsigned char want[IMG_BYTES / 64];
        unsigned long got;

        if (!bar1) {
            continue;
        }
        *bar1 = '\0';
        bar2 = strchr(bar1 + 1, '|');
        if (!bar2) {
            continue;
        }
        *bar2 = '\0';
        size = atol(bar1 + 1);
        mtime = atol(bar2 + 1);
        snprintf(path, sizeof(path), "/%s", line);
        snprintf(what, sizeof(what), "the host volume: %s is found", line);
        n = walk(path, &err);
        check(n != 0, what);
        if (!n) {
            continue;
        }
        snprintf(what, sizeof(what),
                 "the host volume: %s has %ld bytes and its modification time within two seconds",
                 line, size);
        check(OPS->getattr(&mnt, n, &st) == 0 && (long)st.size == size && st.mtime_sec <= mtime &&
                  st.mtime_sec + 2 > mtime,
              what);
        fix_format(src, sizeof(src), "%s/%s", host_tool_path("exfat_external/exfat_src"), line);
        f = fopen(src, "rb");
        got = f ? fread(want, 1, sizeof(want), f) : 0;
        if (f) {
            fclose(f);
        }
        snprintf(what, sizeof(what), "the host volume: %s reads the bytes the host wrote", line);
        check(f && (long)got == size && read_all(n, back, sizeof(back)) == size &&
                  memcmp(back, want, (unsigned long)size) == 0,
              what);
        OPS->put(&mnt, n);
    }
    if (m) {
        fclose(m);
    }
    unmount_image();
}

/* ---- the write rows ---- */

static unsigned char pattern[8192];
static char check_out[16384];
/** Fill `pattern`, the bytes the write sequences write. */
static void fill_pattern(void)
{
    unsigned i;

    for (i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (unsigned char)(i * 7 + 3);
    }
}

/** Mount the loaded image writable, and take its namespace lock as the
 *  system call layer would. Returns 0, or -1 when the mount fails. */
static int mount_rw(void)
{
    __builtin_memset(&mnt, 0, sizeof(mnt));
    mnt.type = &vfs_exfat_type;
    mnt.dev = &dev;
    mnt.flags = 0;
    mnt.ns.holder = -1;
    if (vfs_exfat_type.mount(&mnt, &dev, 0, "") != 0) {
        return -1;
    }
    vfs_ns_lock(&mnt);
    return 0;
}

/** Create the file `name` in `dir`. Returns its node, held, or NULL. */
static void *make_file(void *dir, const char *name)
{
    void *n = 0;

    if (OPS->create(&mnt, dir, name, 0644, &n) != 0) {
        return 0;
    }
    return n;
}

/** Write `count` bytes of `buf` at `off` of the file `node` through a
 *  description of its own. Returns 0, or the write's error, or -1 for a
 *  short write or an open that fails. */
static int write_at(void *node, const unsigned char *buf, uint32_t count, uint64_t off)
{
    void *h;
    int32_t got;

    if (OPS->open(&mnt, node, 0, &h) != 0) {
        return -1;
    }
    got = OPS->write(&mnt, h, buf, count, off);
    OPS->release(&mnt, h);
    return got == (int32_t)count ? 0 : (got < 0 ? got : -1);
}

/** Write the image `what` to exfat_write.img and walk it with the host
 *  checker. Returns the check's exit status, with its output in `out`. */
static int run_check_on(const unsigned char *what, char *out, unsigned long cap)
{
    void *f;

    f = fopen(fix_path("exfat_write.img"), "wb");
    if (!f || fwrite(what, 1, (unsigned long)image_sectors * 512, f) !=
                  (unsigned long)image_sectors * 512) {
        printf("exfat_hosttest: cannot dump the image\n");
        exit(1);
    }
    fclose(f);
    {
        const char *argv[] = {host_tool_path("mkexfatfixture"), "--check",
                              fix_path("exfat_write.img"), 0};
        return host_command(argv, 0, 0, out, cap);
    }
}

/** Check the image the device answers, settled: what a checker sees after
 *  a clean end, where every write reached the medium. */
static int run_check(char *out, unsigned long cap)
{
    settle();
    return run_check_on(image, out, cap);
}

/** Make `what` the device's whole state, medium and all, for a mount over
 *  a crash state. What the cache still holds of the stopped run drains into
 *  the image about to be replaced, so the cache is empty for the
 *  snapshot. */
static void load_snapshot(const unsigned char *what)
{
    stop_after = -1;
    model.stopped = 0;
    bcache_sync(&dev);
    if (bcache_invalidate(&dev) != 0) {
        printf("exfat_hosttest: the cache did not empty for a snapshot\n");
        exit(1);
    }
    devmodel_copy(image, what, (unsigned long)image_sectors * 512);
    devmodel_load(&model);
}

/** Keep the image as exfat_KIND_NAME.img, for the checker run by hand. */
static void dump_named(const char *kind, const char *name)
{
    char path[2048];
    void *f;

    fix_format(path, sizeof(path), "%s/exfat_%s_%s.img", fix_dir(), kind, name);
    f = fopen(path, "wb");
    if (f) {
        fwrite(image, 1, (unsigned long)image_sectors * 512, f);
        fclose(f);
    }
}

/** Read the crash state back from the dump: the cache's dirty buffers go
 *  into the image the dump replaces, so nothing of them survives. */
static void load_dump(void)
{
    stop_after = -1;
    model.stopped = 0;
    bcache_sync(&dev);
    if (load_file(fix_path("exfat_write.img")) != 0) {
        printf("exfat_hosttest: cannot read the dump back\n");
        exit(1);
    }
}

/** Whether the check's output `out` has only the findings the driver's own
 *  order may leave behind a stop: lost clusters, orphan secondaries, a
 *  checksum-only set and a surplus tail; the three the driver's check
 *  repairs, and the one it counts. */
static int findings_allowed(const char *out)
{
    static const char *const allowed[] = {"check: OK: ",
                                          "check: FAIL: ",
                                          "check: lost: ",
                                          "check: orphan secondaries: ",
                                          "check: checksum-only: ",
                                          "check: surplus: "};
    const char *p = out;

    while (*p) {
        const char *nl = strchr(p, '\n');
        int ok = strncmp(p, "check: ", 7) != 0, a;

        for (a = 0; a < 6 && !ok; a++) {
            if (strncmp(p, allowed[a], strlen(allowed[a])) == 0) {
                ok = 1;
            }
        }
        if (!ok) {
            return 0;
        }
        if (!nl) {
            break;
        }
        p = nl + 1;
    }
    return 1;
}

/* ---- the sequences ---- */

/** Create "w one.txt" and write "hello" to it. */
static int seq_create(void)
{
    void *n = make_file(mnt.root, "w one.txt");

    if (!n) {
        return -1;
    }
    if (write_at(n, (const unsigned char *)"hello", 5, 0) != 0) {
        OPS->put(&mnt, n);
        return -1;
    }
    OPS->put(&mnt, n);
    return 0;
}

/** Create "w two.bin" and write 2010 bytes, then 3000 more after them,
 *  across a cluster boundary. */
static int seq_extend(void)
{
    void *n = make_file(mnt.root, "w two.bin");
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 2010, 0);
    if (rc == 0) {
        rc = write_at(n, pattern + 2010, 3000, 2010);
    }
    OPS->put(&mnt, n);
    return rc;
}

/** Create "w three.bin", write 10 bytes, then 5 at 6000, so that zeros lie
 *  between them across a cluster boundary. */
static int seq_gap(void)
{
    void *n = make_file(mnt.root, "w three.bin");
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 10, 0);
    if (rc == 0) {
        rc = write_at(n, pattern + 10, 5, 6000);
    }
    OPS->put(&mnt, n);
    return rc;
}

/** Create "w four.txt", write 6010 bytes, and truncate it to 700, grow it
 *  to 1000 inside the last cluster and to 6600 across a cluster, then cut
 *  it to 0 and grow it to 5000. */
static int seq_truncate(void)
{
    void *n = make_file(mnt.root, "w four.txt");
    void *h;
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 6010, 0);
    if (rc == 0 && OPS->open(&mnt, n, 0, &h) == 0) {
        rc = OPS->truncate(&mnt, h, 700, 1);
        if (rc == 0) {
            rc = OPS->truncate(&mnt, h, 1000, 1);
        }
        if (rc == 0) {
            rc = OPS->truncate(&mnt, h, 6600, 1);
        }
        if (rc == 0) {
            rc = OPS->truncate(&mnt, h, 0, 1);
        }
        if (rc == 0) {
            rc = OPS->truncate(&mnt, h, 5000, 1);
        }
        OPS->release(&mnt, h);
    }
    OPS->put(&mnt, n);
    return rc;
}

/**
 * Create "w five.txt", write 100 bytes, unlink it while a description holds
 * it, and write 4200 bytes through that description. Another file written
 * meanwhile, "w six.txt", must not take the held file's clusters, so the
 * held file must still read its own bytes afterwards.
 */
static int seq_unlink(void)
{
    void *n = make_file(mnt.root, "w five.txt");
    void *h;
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 100, 0);
    if (rc == 0 && OPS->open(&mnt, n, 0, &h) == 0) {
        rc = OPS->unlink(&mnt, mnt.root, "w five.txt");
        if (rc == 0) {
            rc = write_at(n, pattern, 4200, 0);
        }
        if (rc == 0) {
            void *o = make_file(mnt.root, "w six.txt");

            rc = o ? write_at(o, pattern + 100, 4200, 0) : -1;
            if (o) {
                OPS->put(&mnt, o);
            }
            if (rc == 0 &&
                (read_all(n, back, sizeof(back)) != 4200 || memcmp(back, pattern, 4200) != 0)) {
                rc = -1;
            }
        }
        OPS->release(&mnt, h);
    }
    OPS->put(&mnt, n);
    return rc;
}

/** Make "Dir One" with a file in it, require ENOTEMPTY of its rmdir, then
 *  unlink the file and remove the directory. */
static int seq_mkdir(void)
{
    void *d = 0, *n;
    int rc = OPS->mkdir(&mnt, mnt.root, "Dir One", 0755);

    if (rc != 0 || OPS->lookup(&mnt, mnt.root, "Dir One", &d) != 0) {
        return -1;
    }
    n = make_file(d, "inner.txt");
    rc = n ? write_at(n, pattern, 30, 0) : -1;
    if (n) {
        OPS->put(&mnt, n);
    }
    if (rc == 0 && OPS->rmdir(&mnt, mnt.root, "Dir One") != -ENOTEMPTY) {
        rc = -1;
    }
    if (rc == 0) {
        rc = OPS->unlink(&mnt, d, "inner.txt");
    }
    OPS->put(&mnt, d);
    if (rc == 0) {
        rc = OPS->rmdir(&mnt, mnt.root, "Dir One");
    }
    return rc;
}

/** Remove a directory that a node holds: nothing is found, listed or made in it
 *  until the last put, which frees its cluster, and its `..` is where it
 *  was. */
static int seq_rmdir_held(void)
{
    struct vfs_dirent de;
    uint32_t cursor = 0;
    void *d = 0, *up = 0, *n = 0;
    int rc = OPS->mkdir(&mnt, mnt.root, "Held", 0755);

    if (rc != 0 || OPS->lookup(&mnt, mnt.root, "Held", &d) != 0) {
        return -1;
    }
    rc = OPS->rmdir(&mnt, mnt.root, "Held");
    if (rc == 0 && (OPS->lookup(&mnt, d, "x", &n) != -ENOENT ||
                    OPS->readdir(&mnt, d, &cursor, &de) != -ENOENT ||
                    OPS->create(&mnt, d, "x", 0644, &n) != -ENOENT ||
                    OPS->lookup(&mnt, mnt.root, "Held", &n) != -ENOENT)) {
        rc = -1;
    }
    if (rc == 0 && (OPS->lookup(&mnt, d, "..", &up) != 0 || up != mnt.root)) {
        rc = -1;
    }
    if (up) {
        OPS->put(&mnt, up);
    }
    OPS->put(&mnt, d);
    return rc;
}

/** Rename "r1.txt" in place to "R1x.txt", across to "dir/moved name.txt",
 *  and back over the file "over.txt". */
static int seq_rename(void)
{
    void *n = make_file(mnt.root, "r1.txt");
    void *d = 0, *o;
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 40, 0);
    OPS->put(&mnt, n);
    if (rc == 0) {
        rc = OPS->rename(&mnt, mnt.root, "r1.txt", mnt.root, "R1x.txt");
    }
    if (rc == 0 && OPS->lookup(&mnt, mnt.root, "dir", &d) != 0) {
        rc = -1;
    }
    if (rc == 0) {
        rc = OPS->rename(&mnt, mnt.root, "R1x.txt", d, "moved name.txt");
    }
    if (rc == 0) {
        o = make_file(mnt.root, "over.txt");
        rc = o ? write_at(o, pattern + 100, 20, 0) : -1;
        if (o) {
            OPS->put(&mnt, o);
        }
    }
    if (rc == 0) {
        rc = OPS->rename(&mnt, d, "moved name.txt", mnt.root, "over.txt");
    }
    if (d) {
        OPS->put(&mnt, d);
    }
    return rc;
}

/** A write past the valid length of the fixture's valid.bin, whose bytes
 *  past it are junk on the disk: the gap is zeroed before the length is
 *  published. */
static int seq_vdl(void)
{
    void *n;
    int rc;

    if (OPS->lookup(&mnt, mnt.root, "valid.bin", &n) != 0) {
        return -1;
    }
    rc = write_at(n, pattern, 10, 7000);
    OPS->put(&mnt, n);
    return rc;
}

/** The fixture's contiguous hello.txt grows: its run into the FAT, the
 *  flag cleared, then the chain joined to. */
static int seq_nofat(void)
{
    void *n;
    int rc;

    if (OPS->lookup(&mnt, mnt.root, "hello.txt", &n) != 0) {
        return -1;
    }
    rc = write_at(n, pattern, 5000, 12);
    OPS->put(&mnt, n);
    return rc;
}

/** A file already on the medium, unlinked. Its name and its chain were
 *  durable before the unlink, so the flush between the retirement and the
 *  frees is all that keeps a crash from leaving the name over free
 *  clusters. In the other unlinks here that flush has help: a file unlinked
 *  right after its creation still has its publication pending in the block
 *  the retirement rewrites, and a held file's clusters go at its last put,
 *  after later barriers. The write rows require the name gone afterwards,
 *  since neither the content oracle nor the walk sees an unlink that
 *  answered 0 and left the file in place. */
static int seq_unlink_synced(void)
{
    void *n = make_file(mnt.root, "w seven.txt");
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 5000, 0);
    if (rc == 0) {
        rc = OPS->fsync(&mnt, n);
    }
    OPS->put(&mnt, n);
    if (rc == 0) {
        rc = OPS->unlink(&mnt, mnt.root, "w seven.txt");
    }
    return rc;
}

/** The fixture's straddle.txt, whose file and stream entries lie in two
 *  sectors: a change is two writes, the file entry's last. Its mode is
 *  changed, then a write at 9 changes its lengths too. */
static int seq_straddle(void)
{
    void *n;
    struct vfs_stat st;
    int rc;

    if (OPS->lookup(&mnt, mnt.root, "straddle.txt", &n) != 0) {
        return -1;
    }
    st.mode = 0555;
    rc = OPS->setattr(&mnt, n, VFS_SET_MODE, &st);
    if (rc == 0) {
        rc = write_at(n, pattern, 100, 9);
    }
    OPS->put(&mnt, n);
    return rc;
}

/** The fixture's crossing.txt, whose set crosses the root's first cluster
 *  into its second: unlinked, then made again with the same name, so the
 *  new set takes the freed slots and crosses the same boundary. The retire
 *  and the store each write two cache blocks, and each needs a barrier
 *  between them: without it a crash can leave a set in use with a secondary
 *  never written or already retired. */
static int seq_crossing(void)
{
    void *n;
    int rc = OPS->unlink(&mnt, mnt.root, "crossing.txt");

    if (rc != 0) {
        return rc;
    }
    n = make_file(mnt.root, "crossing.txt");
    if (!n) {
        return -1;
    }
    rc = write_at(n, (const unsigned char *)"crossing\n", 9, 0);
    OPS->put(&mnt, n);
    return rc;
}

/** The fixture's crossing.txt renamed within the root to a name of as many
 *  entries, read, and renamed back. Its stream entry is in its file entry's
 *  sector and its name entry in the next, so a rewrite in place would leave
 *  a stop with the new name under the old hash, a fault the check does not
 *  repair. */
static int seq_crossing_rename(void)
{
    void *n;
    int err, rc = OPS->rename(&mnt, mnt.root, "crossing.txt", mnt.root, "crossed.txt");

    if (rc != 0) {
        return rc;
    }
    n = walk("/crossed.txt", &err);
    if (!n) {
        return -1;
    }
    if (read_all(n, back, sizeof(back)) != 9 || memcmp(back, "crossing\n", 9) != 0) {
        rc = -1;
    }
    OPS->put(&mnt, n);
    if (rc == 0) {
        rc = OPS->rename(&mnt, mnt.root, "crossed.txt", mnt.root, "crossing.txt");
    }
    return rc;
}

/** Rename the fixture's straddle.txt, read it and rename it back. Its file
 * entry is in a sector's last slot, with the stream and name in the next
 * sector. A rewrite in place would write the name before its new hash. */
static int seq_straddle_rename(void)
{
    void *n;
    int err, rc = OPS->rename(&mnt, mnt.root, "straddle.txt", mnt.root, "straddled.txt");

    if (rc != 0) {
        return rc;
    }
    n = walk("/straddled.txt", &err);
    if (!n) {
        return -1;
    }
    if (read_all(n, back, sizeof(back)) != 9 || memcmp(back, "straddle\n", 9) != 0) {
        rc = -1;
    }
    OPS->put(&mnt, n);
    if (rc == 0) {
        rc = OPS->rename(&mnt, mnt.root, "straddled.txt", mnt.root, "straddle.txt");
    }
    return rc;
}

/* The write sequences, by name. Each runs on a writable mount of the
   fixture built with --junk, and returns 0, or nonzero when a call fails. */
static const struct {
    const char *name;
    int (*run)(void);
} sequences[] = {
    {"create", seq_create},
    {"extend", seq_extend},
    {"gap", seq_gap},
    {"truncate", seq_truncate},
    {"unlink", seq_unlink},
    {"mkdir", seq_mkdir},
    {"rmdir of a held directory", seq_rmdir_held},
    {"rename", seq_rename},
    {"nofat", seq_nofat},
    {"straddle", seq_straddle},
    {"vdl", seq_vdl},
    {"unlink-synced", seq_unlink_synced},
    {"crossing", seq_crossing},
    {"crossing-rename", seq_crossing_rename},
    {"straddle-rename", seq_straddle_rename},
};

/** Files made and remade: what a program rewriting a set of files does,
 *  the set found, truncated and written again, many times over. Not in the
 *  matrix, which would stop after each of its hundreds of writes. Returns
 *  0, or -1 at the first call that fails. */
static int rewrite_rows_run(void)
{
    unsigned i, round;

    for (round = 0; round < 2; round++) {
        for (i = 0; i < 200; i++) {
            char name[16];
            void *n, *h;
            int rc;

            snprintf(name, sizeof(name), "f%03u", i);
            if (OPS->lookup(&mnt, mnt.root, name, &n) != 0) {
                int crc = OPS->create(&mnt, mnt.root, name, 0644, &n);

                if (crc != 0) {
                    printf("exfat_hosttest: rewrite: create %s failed in round %u (%d)\n", name,
                           round, crc);
                    return -1;
                }
            }
            if (OPS->open(&mnt, n, 0, &h) != 0) {
                OPS->put(&mnt, n);
                return -1;
            }
            rc = OPS->truncate(&mnt, h, 0, 1);
            if (rc == 0) {
                rc = OPS->write(&mnt, h, pattern, 1024, 0) == 1024 ? 0 : -1;
            }
            OPS->release(&mnt, h);
            OPS->put(&mnt, n);
            if (rc != 0) {
                printf("exfat_hosttest: rewrite: %s failed in round %u (%d)\n", name, round, rc);
                return -1;
            }
        }
    }
    return 0;
}

/* The sequence a stop is judged for; the two crossing sequences take the
   fixture's crossing.txt away for a time, one to make it again and one to
   rename it, so the oracle does not require that file of them. */
static int judging_crossing;

/**
 * The content oracle: after a stop, every file a sequence wrote reads,
 * within its published length, the bytes written to it or zeros, and the
 * fixture's own files are intact and reachable. A file a sequence has not
 * made yet is passed over. The bytes written are the pattern, except that
 * "w one.txt" holds "hello"; "w three.bin" its two writes with zeros
 * between; "w four.txt" zeros at 5000 bytes, regrown from nothing after the
 * cut to zero, and at 1000 or 6600 the first 700 bytes and zeros, grown
 * from 700 by truncate; "over.txt" of 20 bytes, before the rename over it,
 * and "w six.txt" the pattern from 100 on; valid.bin the fixture's bytes,
 * zeros past 5000 and at 7000 the ten bytes the vdl sequence writes;
 * hello.txt its twelve bytes and then what the nofat sequence writes; and
 * straddle.txt or straddled.txt its nine bytes and then the hundred the
 * straddle sequence writes at 9. For these fixture files, zeros stand where
 * the sequence has not yet written. Returns 1 when every file passes, and
 * 0 after a message naming the one that does not.
 */
static int oracle_ok(void)
{
    static const char *const names[] = {"w one.txt", "w two.bin", "w three.bin",  "w four.txt",
                                        "over.txt",  "R1x.txt",   "r1.txt",       "w six.txt",
                                        "valid.bin", "hello.txt", "straddle.txt", "straddled.txt"};
    static const char *const fixed[] = {"chained.bin", "dir/sub/leaf.txt", "crossing.txt"};
    int f, err;
    long i;

    for (f = 0; f < 12; f++) {
        void *n;
        long got;
        int zeros = 1, written = 1;
        char path[64];

        snprintf(path, sizeof(path), "/%s", names[f]);
        n = walk(path, &err);
        if (!n) {
            continue;
        }
        got = read_all(n, back, sizeof(back));
        OPS->put(&mnt, n);
        if (got < 0) {
            printf("exfat_hosttest: %s does not read (%ld)\n", names[f], got);
            return 0;
        }
        for (i = 0; i < got; i++) {
            unsigned char want;

            if (f == 0) {
                want = i < 5 ? (unsigned char)"hello"[i] : 0;
            } else if (f == 2) {
                want = i < 10 ? pattern[i] : (i >= 6000 ? pattern[10 + i - 6000] : 0);
            } else if (f == 3 && got == 5000) {
                want = 0;
            } else if (f == 3 && (got == 1000 || got == 6600)) {
                want = i < 700 ? pattern[i] : 0;
            } else if (f == 4 && got == 20) {
                want = pattern[100 + i];
            } else if (f == 7) {
                want = pattern[100 + i];
            } else if (f == 8) {
                want = i < 5000 ? (unsigned char)(0x40 + i) : 0;
                if (i >= 7000 && i < 7010 && back[i] == pattern[i - 7000]) {
                    want = back[i];
                }
            } else if (f == 9) {
                want = i < 12 ? (unsigned char)"hello exfat\n"[i] : pattern[i - 12];
                if (i >= 12 && back[i] == 0) {
                    want = 0;
                }
            } else if (f >= 10) {
                want = i < 9 ? (unsigned char)"straddle\n"[i] : pattern[i - 9];
                if (i >= 9 && back[i] == 0) {
                    want = 0;
                }
            } else {
                want = pattern[i];
            }
            if (back[i] != want) {
                written = 0;
            }
            if (back[i] != 0) {
                zeros = 0;
            }
        }
        if (!written && !zeros) {
            printf("exfat_hosttest: %s holds bytes nobody wrote (%ld bytes)\n", names[f], got);
            return 0;
        }
    }
    for (f = 0; f < 3; f++) {
        char path[64];
        void *n;

        if (judging_crossing && strncmp(fixed[f], "crossing.txt", 13) == 0) {
            continue;
        }
        snprintf(path, sizeof(path), "/%s", fixed[f]);
        n = walk(path, &err);
        if (!n || read_all(n, back, sizeof(back)) < 0) {
            printf("exfat_hosttest: the fixture's %s is gone or unreadable after the stop\n",
                   fixed[f]);
            if (n) {
                OPS->put(&mnt, n);
            }
            return 0;
        }
        OPS->put(&mnt, n);
    }
    return 1;
}

/** The name of a state that kept `keep` of `pending` writes: "none",
 *  "all" or "the newest N", the last in a buffer the next call reuses. */
static const char *keep_name(int keep, int pending)
{
    static char text[40];

    if (keep == 0) {
        return "none";
    }
    if (keep >= pending) {
        return "all";
    }
    snprintf(text, sizeof(text), "the newest %d", keep);
    return text;
}

/**
 * One stop of sequence `i`, which `stage` names, judged: the walk of each
 * state and the content oracle, with none, the newest one, two, and so on,
 * or all of the writes pending since the driver's last barrier kept, each a
 * state a drive that keeps writes pending can leave. Every state is taken
 * before any is loaded, since loading one settles the model's pending
 * writes.
 */
static void judge_stop(unsigned i, const char *stage)
{
    int keeps, keep;

    check(!model.overflow, "the model held every pending write");
    keeps = model.npending < DEVMODEL_KEEP_MOST ? model.npending : DEVMODEL_KEEP_MOST;
    for (keep = 0; keep <= keeps; keep++) {
        devmodel_snapshot(&model, keep, snaps[keep]);
    }
    if (keeps < model.npending) {
        devmodel_snapshot(&model, model.npending, snaps[keeps + 1]);
        keeps++;
    }
    for (keep = 0; keep <= keeps; keep++) {
        char what[240];
        const char *name = keep_name(keep, keeps);

        if (run_check_on(snaps[keep], check_out, sizeof(check_out)) < 0 || check_out[0] == '\0') {
            check(0, "the check ran over the state and said something");
        }
        load_snapshot(snaps[keep]);
        if (mount_image(VFS_MS_RDONLY, "") == 0) {
            snprintf(what, sizeof(what),
                     "'%s' %s, %s of the pending writes kept, reads only what was written",
                     sequences[i].name, stage, name);
            judging_crossing = strncmp(sequences[i].name, "crossing", 8) == 0;
            check(oracle_ok(), what);
            judging_crossing = 0;
            unmount_image();
        } else {
            snprintf(what, sizeof(what), "'%s' %s, %s of the pending writes kept, mounts",
                     sequences[i].name, stage, name);
            check(0, what);
        }
        snprintf(what, sizeof(what),
                 "'%s' %s, %s of the pending writes kept, leaves a consistent volume",
                 sequences[i].name, stage, name);
        check(findings_allowed(check_out), what);
        if (!findings_allowed(check_out)) {
            printf("exfat_hosttest: the check said:\n%s", check_out);
        }
    }
}

/** Check the settled image: with `allow_stop_states`, only the findings a
 *  stop may leave; otherwise a clean walk. */
static void check_consistent(const char *what, int allow_stop_states)
{
    int rc = run_check(check_out, sizeof(check_out));

    if (allow_stop_states ? !findings_allowed(check_out) : rc != 0) {
        check(0, what);
        printf("exfat_hosttest: the check said:\n%s", check_out);
    }
}

/** What a sync promises: a file written and then synced, through `fsync`
 *  (`how` 0), the mount's `sync` (1) or the unmount (2), is on the medium
 *  the moment the call returns, so a crash right after, one that keeps
 *  nothing of what was still pending, keeps the file. A sync that does not
 *  reach the medium passes every other row, since the cache answers the
 *  reads. */
static void durability_row(int how, const char *what)
{
    void *n;
    int err, rc = -1;

    load("--junk");
    if (mount_rw() != 0) {
        check(0, "the durability row's volume mounts");
        return;
    }
    n = make_file(mnt.root, "durable.bin");
    if (n && write_at(n, pattern, 3000, 0) == 0) {
        if (how == 0) {
            rc = OPS->fsync(&mnt, n);
        } else if (how == 1) {
            rc = OPS->sync(&mnt);
        }
        OPS->put(&mnt, n);
        if (how == 2) {
            rc = OPS->prepare_unmount(&mnt);
        }
    } else if (n) {
        OPS->put(&mnt, n);
    }
    check(rc == 0, what);
    unmount_image();
    devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, snap);
    load_snapshot(snap);
    if (mount_image(VFS_MS_RDONLY, "") != 0) {
        check(0, "the medium after the sync mounts");
        return;
    }
    n = walk("/durable.bin", &err);
    check(n != 0 && read_all(n, back, sizeof(back)) == 3000 && memcmp(back, pattern, 3000) == 0,
          "and the file is on the medium with its bytes, nothing pending kept");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
}

/** `durability_row` for each of the three syncs. */
static void durability_rows(void)
{
    fill_pattern();
    durability_row(0, "a file is written and fsynced");
    durability_row(1, "a file is written and the volume synced");
    durability_row(2, "a file is written and the volume unmounted");
}

/* The neighbour of `neighbour_rows`: a file of this many cache blocks. */
#define NEIGHBOUR_BLOCKS 64u

static unsigned char neighbour[NEIGHBOUR_BLOCKS * BCACHE_BLOCK_BYTES];
static uint64_t neighbour_at[NEIGHBOUR_BLOCKS];

/** The block of the image that begins with the cache block's bytes at `what`;
 *  the test fails when none does. */
static uint64_t block_of(const unsigned char *what)
{
    uint64_t blk;

    for (blk = 0; blk < image_sectors / BCACHE_BLOCK_SECTORS; blk++) {
        if (memcmp(image + blk * BCACHE_BLOCK_BYTES, what, BCACHE_BLOCK_BYTES) == 0) {
            return blk;
        }
    }
    check(0, "the bytes the neighbour row wrote are in the image");
    return 0;
}

/** How many of the neighbour's blocks are dirty in the cache. */
static uint32_t neighbour_dirty(void)
{
    uint32_t i, dirty = 0;

    for (i = 0; i < NEIGHBOUR_BLOCKS; i++) {
        struct bbuf *b = bcache_get(&dev, neighbour_at[i]);

        dirty += b && b->dirty ? 1 : 0;
        if (b) {
            bcache_release(b);
        }
    }
    return dirty;
}

/** Find the neighbour's blocks in the image, which allocation around the
 *  fixture's files leaves in pieces. */
static void neighbour_find(void)
{
    uint32_t n = 0;
    uint64_t blk;

    for (blk = 0; blk < image_sectors / BCACHE_BLOCK_SECTORS && n < NEIGHBOUR_BLOCKS; blk++) {
        if (memcmp(image + blk * BCACHE_BLOCK_BYTES, neighbour, BCACHE_BLOCK_BYTES) == 0) {
            neighbour_at[n++] = blk;
        }
    }
    check(n == NEIGHBOUR_BLOCKS, "every block of the neighbour is in the image");
}

/**
 * A file's writes and fsync beside a neighbour of 64 dirty blocks, half of them
 * tagged for another file and half with no tag: the driver leaves no dirty
 * block behind an operation, so the row makes them through the cache. The
 * write costs what it costs alone, `fsync` writes the file's one dirty block
 * and no other, also after a rename, and a stop right after, with the
 * neighbour's new bytes lost, leaves a volume the host's walk allows, the file
 * whole and the neighbour as it was.
 */
static void neighbour_rows(void)
{
    uint32_t heap, first, i;
    uint64_t own;
    void *a, *b, *n;
    struct bbuf *buf;
    int err;

    fill_pattern();
    memset(neighbour, 0x5A, sizeof(neighbour));
    bcache_set_limit(4 * NEIGHBOUR_BLOCKS);
    load("--junk");
    if (mount_rw() != 0) {
        check(0, "the neighbour row's volume mounts");
        return;
    }
    b = make_file(mnt.root, "neighbour.bin");
    a = make_file(mnt.root, "own.bin");
    check(a && b && write_at(b, neighbour, sizeof(neighbour), 0) == 0 &&
              write_at(a, pattern, BCACHE_BLOCK_BYTES, 0) == 0,
          "the file and its neighbour are written");
    neighbour_find();
    own = block_of(pattern);
    heap = image[88] | (image[89] << 8) | (image[90] << 16) | ((uint32_t)image[91] << 24);
    check(image[109] == 3 && heap % BCACHE_BLOCK_SECTORS == 0,
          "the row's clusters are cache blocks");
    first = (uint32_t)(own * BCACHE_BLOCK_SECTORS - heap) / BCACHE_BLOCK_SECTORS + 2;
    for (i = 0; i < NEIGHBOUR_BLOCKS; i++) {
        buf = bcache_get(&dev, neighbour_at[i]);
        memset(buf->data, 0xA5, BCACHE_BLOCK_BYTES);
        if (i % 2 != 0) {
            bcache_dirty_owned(buf, 99);
        } else {
            bcache_dirty(buf);
        }
        bcache_release(buf);
    }
    writes_made = 0;
    check(write_at(a, pattern, BCACHE_BLOCK_BYTES, BCACHE_BLOCK_BYTES) == 0 && writes_made <= 5,
          "a write that grows the file makes its five writes beside the neighbour");
    check(neighbour_dirty() == NEIGHBOUR_BLOCKS, "and leaves the neighbour dirty");
    buf = bcache_get(&dev, own);
    buf->data[0] ^= 0xFF;
    pattern[0] = buf->data[0];
    bcache_dirty_owned(buf, first);
    bcache_release(buf);
    check(OPS->rename(&mnt, mnt.root, "own.bin", mnt.root, "renamed.bin") == 0,
          "the file is renamed");
    writes_made = 0;
    check(OPS->fsync(&mnt, a) == 0 && writes_made == 1,
          "fsync writes the file's one dirty block, by its tag from before the rename");
    check(neighbour_dirty() == NEIGHBOUR_BLOCKS, "and leaves the neighbour dirty");
    devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, snap);
    check(OPS->sync(&mnt) == 0 && neighbour_dirty() == 0, "the mount's sync writes the rest");
    OPS->put(&mnt, a);
    OPS->put(&mnt, b);
    unmount_image();
    check(run_check_on(snap, check_out, sizeof(check_out)) >= 0 && findings_allowed(check_out),
          "a stop after the fsync leaves a volume the walk allows");
    load_snapshot(snap);
    if (mount_image(VFS_MS_RDONLY, "") != 0) {
        check(0, "the medium after the stop mounts");
        return;
    }
    n = walk("/renamed.bin", &err);
    check(n != 0 && read_all(n, back, sizeof(back)) == 2 * BCACHE_BLOCK_BYTES &&
              memcmp(back, pattern, BCACHE_BLOCK_BYTES) == 0,
          "and the file is whole on the medium");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/neighbour.bin", &err);
    check(n != 0 && read_all(n, back, sizeof(back)) == (long)sizeof(neighbour) &&
              memcmp(back, neighbour, sizeof(neighbour)) == 0,
          "with the neighbour's old bytes beside it");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    bcache_set_limit(0);
    fill_pattern();
}

/** The clusters the bitmap in `img` says are in use; on the fixture's
 *  volumes the bitmap is cluster 2, the first of the heap. */
static uint32_t used_clusters(const unsigned char *img)
{
    uint32_t heap = img[88] | (img[89] << 8) | (img[90] << 16) | ((uint32_t)img[91] << 24);
    uint32_t clusters = img[92] | (img[93] << 8) | (img[94] << 16) | ((uint32_t)img[95] << 24);
    const unsigned char *bitmap = img + (uint64_t)heap * 512;
    uint32_t c, used = 0;

    for (c = 0; c < clusters; c++) {
        used += (bitmap[c / 8] >> (c % 8)) & 1u;
    }
    return used;
}

/** Arm the join fault over the loaded volume's active FAT, with what the
 *  cache holds put on the device first. */
static void join_fail_arm(void)
{
    uint32_t fat = rd32(image + 80), length = rd32(image + 84);

    bcache_sync(&dev);
    settle();
    join_fat_at = ((uint64_t)fat + (image[106] & 1 ? length : 0)) * 512;
    join_fat_end = join_fat_at + (uint64_t)length * 512;
    join_clusters = rd32(image + 92);
    join_failed = 0;
    join_fail_armed = 1;
}

/** Judge what a failed join of `what` left: the join's write failed once,
 *  the call failed, and after the unmount drains the cache the walk finds
 *  only what a stop may leave and the run still allocated, `used` being the
 *  clusters in use before the call. */
static void join_fail_judge(int rc, uint32_t used, const char *what)
{
    char line[160];

    join_fail_armed = 0;
    snprintf(line, sizeof(line), "%s: the join's write failed and so did the call", what);
    check(join_failed == 1 && rc != 0, line);
    unmount_image();
    bcache_sync(&dev);
    snprintf(line, sizeof(line), "%s: the volume holds no chain into free clusters", what);
    check_consistent(line, 1);
    snprintf(line, sizeof(line), "%s: and the run stays allocated", what);
    check(used_clusters(image) > used, line);
}

/**
 * A join whose write fails. A failed write through leaves its buffer dirty
 * in the cache, the join in it, and a later sync that succeeds writes it,
 * so the run joined must stay allocated unless the tail's end is written
 * again; here every write through after the failure is refused, as on a
 * device whose write failed, so the end is not. Each of the three joins
 * is failed in turn: a write that grows a file, a truncate that grows one,
 * and a create that grows a directory. Each must fail, and leave a volume
 * whose walk finds at worst a surplus tail or lost clusters, never a chain
 * that reaches a free cluster, with more clusters in use than before.
 */
static void join_fail_rows(void)
{
    uint32_t used, i;
    void *n, *h;
    int err, rc;

    fill_pattern();
    load("--junk");
    check(mount_rw() == 0, "a writable mount for the failed join of a write");
    n = make_file(mnt.root, "join w.bin");
    check(n && write_at(n, pattern, 10, 0) == 0, "a file of one cluster to grow");
    join_fail_arm();
    used = used_clusters(image);
    rc = n ? write_at(n, pattern, 3000, 6000) : -1;
    if (n) {
        OPS->put(&mnt, n);
    }
    join_fail_judge(rc, used, "a write that grows a file");

    load("--junk");
    check(mount_rw() == 0, "a writable mount for the failed join of a truncate");
    n = make_file(mnt.root, "join t.bin");
    check(n && write_at(n, pattern, 10, 0) == 0, "a file of one cluster to grow");
    join_fail_arm();
    used = used_clusters(image);
    rc = -1;
    if (n && OPS->open(&mnt, n, 0, &h) == 0) {
        rc = OPS->truncate(&mnt, h, 9000, 1);
        OPS->release(&mnt, h);
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    join_fail_judge(rc, used, "a truncate that grows a file");

    load("--junk");
    check(mount_rw() == 0 && OPS->mkdir(&mnt, mnt.root, "join d", 0755) == 0,
          "a writable mount and a directory for the failed join of its growth");
    n = walk("/join d", &err);
    check(n != 0, "the directory to grow");
    join_fail_arm();
    used = used_clusters(image);
    rc = 0;
    for (i = 0; n && rc == 0 && join_failed == 0 && i < 1000; i++) {
        char name[24];
        void *f = 0;

        snprintf(name, sizeof(name), "entry %04u.txt", (unsigned)i);
        rc = OPS->create(&mnt, n, name, 0644, &f);
        if (rc == 0) {
            OPS->put(&mnt, f);
        }
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    join_fail_judge(rc, used, "a create that grows a directory");
}

/**
 * A mkdir whose write of the set naming its new directory fails, once or, with
 * `bad`, with every later write of its block. The mkdir must fail, the name
 * must not be there, and once the unmount has drained the cache the walk must
 * find no set that names a free cluster. The directory's cluster is free again,
 * unless the medium could not be given the old entries: then it stays
 * allocated, since the medium may have the set.
 */
static void mkdir_fail_row(int bad)
{
    uint32_t used;
    void *n = 0;
    int rc;

    load("--junk");
    if (mount_rw() != 0) {
        check(0, "a writable mount for the failed publication of a mkdir");
        return;
    }
    bcache_sync(&dev);
    settle();
    used = used_clusters(image);
    set_failed = 0;
    set_fail_armed = bad ? 2 : 1;
    rc = OPS->mkdir(&mnt, mnt.root, SET_FAIL_NAME, 0755);
    set_fail_armed = 0;
    check(set_failed == 1 && rc != 0, "a mkdir whose set's write fails fails");
    check(OPS->lookup(&mnt, mnt.root, SET_FAIL_NAME, &n) == -ENOENT, "and makes no name");
    unmount_image();
    model.bad = 0;
    bcache_sync(&dev);
    check_consistent("and the volume holds no set that names a free cluster", 1);
    check(bad ? used_clusters(image) > used : used_clusters(image) == used,
          bad ? "and the directory's cluster stays allocated" : "and its cluster is free again");
}

/** Mount the volume of the undo rows, read-only with `readonly`. */
static int undo_mount(int readonly)
{
    return readonly ? mount_image(VFS_MS_RDONLY, "") : mount_rw();
}

/** Require of the medium what a stop may leave, and no more. */
static void undo_check(const char *what)
{
    check_consistent(what, 1);
}

#include "fat_undo_rows.h"

/** Whether the volume `img` has VolumeDirty set. */
static int remount_marked(const unsigned char *img)
{
    return (img[106] & 2) != 0;
}

#define REMOUNT_DIRTY     "--dirty"
#define REMOUNT_TAIL      "--dirty-surplus"
#define REMOUNT_TAIL_FILE "/chained.bin"
#define REMOUNT_BAD       "--dirty-overlap"
#include "fat_remount_rows.h"

/** A remount may name an option as the mount has it, and no other. */
static void remount_options_row(void)
{
    static const char *const same[] = {"", "ro", "uid=5,gid=0,umask=027",
                                       "uid=5,fmask=0027,dmask=0027", "umask=27,"};
    static const char *const other[] = {"uid=0",         "gid=1",         "umask=022", "fmask=0022",
                                        "uid=5,dmask=0", "uid",           "umask=",    "umask=028",
                                        "uid=5x",        "nonsense",      "fmask",     "ro=1",
                                        "uid=5,,x",      "uid=4294967301"};
    int writes;
    unsigned i;

    load("");
    check(mount_image(0, "uid=5,umask=027") == 0, "a volume mounts with an owner and a umask");
    for (i = 0; i < sizeof(same) / sizeof(same[0]); i++) {
        check(remount(i % 2 ? VFS_MS_RDONLY : 0, same[i]) == 0, same[i]);
    }
    check(remount(0, 0) == 0, "a remount with no options");
    writes = writes_made;
    for (i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        check(remount(VFS_MS_RDONLY, other[i]) == -EINVAL, other[i]);
    }
    check(writes_made == writes && !(mnt.flags & VFS_MS_RDONLY) && remount_make("first") == 0,
          "and one refused for an option changes nothing");
    remount_end("a volume remounted with options is clean");
}

/** The volume built with `opt`, which the driver only reads, stays read-only at
 * a remount to write, with nothing written. */
static void remount_readonly_row(const char *opt)
{
    int writes = writes_made;

    load(opt);
    check(mount_image(VFS_MS_RDONLY, "") == 0 && remount(0, "") == -EROFS, opt);
    check(writes_made == writes, "with nothing written");
    unmount_image();
}

/** Every row of a remount. */
static void remount_all(void)
{
    remount_rows();
    remount_options_row();
    remount_readonly_row("--bad-backup-checksum");
    remount_readonly_row("--regions-disagree");
    remount_readonly_row("--media-failure");
    remount_readonly_row("--second-bitmap");
}
#include "fat_number_rows.h"

/** The cluster of the sector `lba` of the image, by the boot sector's heap and
 * sectors in a cluster. */
static uint32_t refused_cluster(uint32_t lba)
{
    return ((lba - rd32(image + 88)) >> image[109]) + 2;
}

#include "fat_refused_rows.h"

/** The volumes of the refused rows: clusters of a block of the cache, and of a
 * quarter of one. */
static void refused_all(void)
{
    static const char *const opts[] = {"--junk", "--junk1k"};

    refused_rows(opts, 2);
}

/** Whether the file `name` of the root is on the mount with `size` bytes. */
static int sized(const char *name, uint64_t size)
{
    struct vfs_stat st;
    void *n = 0;
    int ok = OPS->lookup(&mnt, mnt.root, name, &n) == 0 && OPS->getattr(&mnt, n, &st) == 0 &&
             st.size == size;

    if (n) {
        OPS->put(&mnt, n);
    }
    return ok;
}

/** Whether the mount has the new file of `replace_row` under its own name and
 * the fixture's `name` with its `size` bytes, as before the rename, or with
 * `renamed` the new file under `name` and nothing under its own. */
static int replaced_is(const char *name, uint64_t size, int renamed)
{
    void *n = 0;

    return renamed ? sized(name, 3) && OPS->lookup(&mnt, mnt.root, "new.txt", &n) == -ENOENT
                   : sized(name, size) && sized("new.txt", 3);
}

/**
 * A rename of a new file over the fixture's `name`, of `size` bytes, whose set
 * another writer made, with an entry past the name or with its two first
 * entries in two sectors, so that one write cannot give it another file. Whole
 * at first, and then with each of its writes failing in turn: whatever it
 * answers, both files are as before or the rename is done, in the cache and on
 * the medium.
 */
static void replace_row(const char *name, uint64_t size)
{
    int k, writes = 1, rc, renamed;
    char what[160];

    for (k = 0; k <= writes; k++) {
        load("--junk");
        if (mount_rw() != 0 || !undo_make(mnt.root, "new.txt", 0, "one")) {
            check(0, "the replace row's volume and file");
            return;
        }
        bcache_sync(&dev);
        settle();
        rc = writes_made;
        write_fail_in = k;
        renamed = OPS->rename(&mnt, mnt.root, "new.txt", mnt.root, name) == 0;
        write_fail_in = 0;
        if (k == 0) {
            writes = writes_made - rc;
            check(renamed, "a rename over a set that is not replaced in place");
        }
        snprintf(what, sizeof(what), "a rename over %s is whole or undone at write %d of %d", name,
                 k, writes);
        renamed = renamed || !sized("new.txt", 3);
        check(replaced_is(name, size, renamed), what);
        devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, undo_now);
        unmount_image();
        bcache_sync(&dev);
        settle();
        load_snapshot(undo_now);
        check(mount_image(VFS_MS_RDONLY, "") == 0 && replaced_is(name, size, renamed),
              "and so it is on the medium at once");
        unmount_image();
        check_consistent(what, 1);
    }
}

/** Load the volume of the replace rows with the new file on it, all on the
 * medium: whether it is. */
static int replace_setup(void)
{
    void *n;

    load("--junk");
    if (mount_rw() != 0) {
        return 0;
    }
    n = undo_make(mnt.root, "new.txt", 0, "one");
    if (n) {
        OPS->put(&mnt, n);
    }
    bcache_sync(&dev);
    settle();
    return n != 0;
}

/**
 * The rename of `replace_row` stopped after each of its writes, in every state
 * the medium can be in, and mounted to write, with the check of a dirty volume.
 * With `kept` the name then leads to the old file or to the new one. Without it
 * the name may lead to neither, but not while the new file has its own name
 * still, since the source goes first.
 */
static void replace_stop_row(const char *name, uint64_t size, int kept)
{
    int k, keep, keeps, writes;
    char what[160];

    if (!replace_setup()) {
        check(0, "the replace row's volume and file");
        return;
    }
    writes = writes_made;
    check(OPS->rename(&mnt, mnt.root, "new.txt", mnt.root, name) == 0, "a rename to be stopped");
    writes = writes_made - writes;
    unmount_image();
    for (k = 1; k <= writes; k++) {
        if (!replace_setup()) {
            check(0, "the replace row's volume and file");
            return;
        }
        stop_after = writes_made + k;
        (void)OPS->rename(&mnt, mnt.root, "new.txt", mnt.root, name);
        keeps = model.npending < DEVMODEL_KEEP_MOST ? model.npending : DEVMODEL_KEEP_MOST;
        for (keep = 0; keep <= keeps; keep++) {
            devmodel_snapshot(&model, keep, snaps[keep]);
        }
        unmount_image();
        for (keep = 0; keep <= keeps; keep++) {
            load_snapshot(snaps[keep]);
            snprintf(what, sizeof(what),
                     "a rename over %s stopped after write %d of %d, with %d of the pending ones",
                     name, k, writes, keep);
            check(mount_rw() == 0 && !(mnt.flags & VFS_MS_RDONLY), what);
            check(sized(name, size) || sized(name, 3) || (!kept && !sized("new.txt", 3)),
                  "and the name leads to the old file or to the new one");
            unmount_image();
            check_consistent(what, 1);
        }
    }
}

/** A create for whose node the heap has no memory answers -ENOMEM and leaves no
 * name, whichever of its allocations fails. */
static void create_no_memory_row(void)
{
    void *n = 0, *found = 0;
    int k, rc = -ENOMEM;

    load("--junk");
    check(mount_rw() == 0, "a writable mount for the create with no memory");
    for (k = 1; k < 16 && rc == -ENOMEM; k++) {
        kheap_host_fail_in = k;
        rc = OPS->create(&mnt, mnt.root, "none.txt", 0644, &n);
        kheap_host_fail_in = 0;
        check(rc == 0 ||
                  (rc == -ENOMEM && OPS->lookup(&mnt, mnt.root, "none.txt", &found) == -ENOENT),
              "a create that fails for memory leaves no name");
    }
    check(rc == 0 && k > 2, "and one with memory makes the file");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "the clean unmount after it");
    unmount_image();
    check_consistent("and the volume walks clean", 0);
}

/** An empty directory with a critical entry this driver does not know is
 * removed neither by an rmdir nor by a rename over it. */
static void frozen_replace_row(void)
{
    struct vfs_stat st;
    void *n = 0;
    uint64_t at = 0;

    load("--junk");
    check(mount_rw() == 0 && OPS->mkdir(&mnt, mnt.root, "frozen", 0755) == 0 &&
              OPS->mkdir(&mnt, mnt.root, "other", 0755) == 0 &&
              OPS->lookup(&mnt, mnt.root, "frozen", &n) == 0 && OPS->getattr(&mnt, n, &st) == 0,
          "two empty directories");
    if (n) {
        OPS->put(&mnt, n);
        at = (rd32(image + 88) + ((st.ino - 2) << image[109])) * 512;
    }
    check(OPS->prepare_unmount(&mnt) == 0, "and a clean unmount");
    unmount_image();
    settle();
    devmodel_copy(undo_now, image, IMG_BYTES);
    undo_now[at] = 0x84;
    load_snapshot(undo_now);
    check(at != 0 && mount_rw() == 0, "one of them has an unknown critical entry");
    check(OPS->rmdir(&mnt, mnt.root, "frozen") == -EROFS, "an rmdir of it is EROFS");
    check(OPS->rename(&mnt, mnt.root, "other", mnt.root, "frozen") == -EROFS,
          "and so is a rename over it");
    n = 0;
    check(OPS->lookup(&mnt, mnt.root, "frozen", &n) == 0, "and it is there");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
}

/** The rows of a rename over a set that another writer made, whole, failed and
 * stopped, and over a directory that may not go, and of a create with no
 * memory. */
static void replace_rows(void)
{
    replace_row("vendor.txt", 7);
    replace_row("straddle.txt", 9);
    replace_stop_row("vendor.txt", 7, 0);
    replace_stop_row("straddle.txt", 9, 1);
    create_no_memory_row();
    frozen_replace_row();
}

/**
 * What an unlink promises of the clusters it frees. exfat.Readme.md has a
 * freed chain's bitmap bits and FAT entries reach the disk at the sync that
 * precedes the return, followed by the device's own flush, so the medium
 * has them free when the unlink returns. Without that sync, the one at the
 * end of `free_chain`, the frees wait in the cache for the next one; every
 * state a crash can leave is still one the walk allows, a lost cluster
 * among them, so the matrix cannot see it and this row can.
 */
static void free_durability_row(void)
{
    void *n;
    uint32_t before, after;
    int rc = -1;

    fill_pattern();
    load("--junk");
    if (mount_rw() != 0) {
        check(0, "the free-durability row's volume mounts");
        return;
    }
    n = make_file(mnt.root, "freed.bin");
    if (n && write_at(n, pattern, 8192, 0) == 0) {
        rc = OPS->fsync(&mnt, n);
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    check(rc == 0, "a file of two clusters is written and fsynced");
    devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, snap);
    before = used_clusters(snap);
    check(OPS->unlink(&mnt, mnt.root, "freed.bin") == 0, "and unlinked");
    devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, snap);
    after = used_clusters(snap);
    check(before == after + 2,
          "the two clusters an unlink frees are free on the medium when it returns");
    check(OPS->prepare_unmount(&mnt) == 0, "the free-durability row's clean unmount");
    unmount_image();
}

/** The cache's gets so far: each one finds its block or fills it. */
static uint64_t cache_gets(void)
{
    return bcache_stat_hits() + bcache_stat_fills();
}

/**
 * What a create and a lookup cost in a directory of two hundred files,
 * counted in the device's writes and barriers and the cache's gets.
 *
 * A create scans its directory twice, once for the name and once for room,
 * and three costs of that scan would grow with the directory; exfat.c
 * avoids each, and each is a count here. A scan that wrote the filler entry
 * at the last slot of a sector again each time it passed would make a
 * device write for each full sector, forty and more for each of the creates
 * measured; the driver writes a filler once, when the run of free slots
 * first reaches it. A cache get for every 32-byte entry would be six
 * hundred and more gets a scan here, where one get per cache block is about
 * a dozen. And a hash of each set's name that walked the up-case table from
 * its start for each character would cost a get per walk on this volume,
 * whose table is larger than the 16 KiB a mount keeps and is read through
 * the cache; the driver reads the mappings of the first 2048 code points
 * once, at mount. With a table the mount keeps, which the recommended one
 * is, such a walk costs processor time alone and no count sees it.
 *
 * The bounds are several times what the driver takes and far under what
 * each of the three costs would take: the twenty creates after the first
 * two hundred, one of which grows the directory, take at most 60 writes, 4
 * barriers and 4000 gets, and a lookup of the last name at most 200 gets.
 */
static void scan_cost_rows(void)
{
    void *d = 0, *n;
    uint64_t gets = 0;
    int writes = 0, barriers = 0, i, made = 0;
    char name[16];

    load("--big-upcase");
    if (mount_rw() != 0) {
        check(0, "a writable mount for the scan-cost rows");
        return;
    }
    if (OPS->mkdir(&mnt, mnt.root, "many", 0755) != 0 ||
        OPS->lookup(&mnt, mnt.root, "many", &d) != 0) {
        check(0, "the scan-cost rows' directory is made");
        unmount_image();
        return;
    }
    for (i = 0; i < 220; i++) {
        if (i == 200) {
            writes = writes_made;
            barriers = model.barriers;
            gets = cache_gets();
        }
        snprintf(name, sizeof(name), "file %03d", i);
        n = make_file(d, name);
        if (n) {
            made++;
            OPS->put(&mnt, n);
        }
    }
    writes = writes_made - writes;
    barriers = model.barriers - barriers;
    gets = cache_gets() - gets;
    printf("exfat_hosttest: twenty creates after two hundred: %d writes, %d barriers, %llu cache "
           "gets\n",
           writes, barriers, (unsigned long long)gets);
    check(made == 220, "two hundred and twenty files are made in one directory");
    check(writes > 0 && writes <= 60,
          "the twenty creates after the first two hundred write at most 60 times");
    check(barriers <= 4, "and flush the device at most 4 times");
    check(gets > 0 && gets <= 4000, "and take at most 4000 cache gets");
    n = 0;
    gets = cache_gets();
    check(OPS->lookup(&mnt, d, "file 219", &n) == 0, "the last of the names is found");
    gets = cache_gets() - gets;
    if (n) {
        OPS->put(&mnt, n);
    }
    printf("exfat_hosttest: a lookup of the last of 220 names: %llu cache gets\n",
           (unsigned long long)gets);
    check(gets > 0 && gets <= 200,
          "a lookup of the last of 220 names takes at most 200 cache gets");
    OPS->put(&mnt, d);
    check(OPS->prepare_unmount(&mnt) == 0, "the scan-cost rows' clean unmount");
    unmount_image();
    check_consistent("the volume is consistent after two hundred and twenty creates", 0);
}

/**
 * Require `path` to name no file after a sequence that unlinked it: neither
 * the content oracle nor the walk sees an unlink that answered 0 and left the
 * file in place.
 */
static void require_gone(const char *path, const char *what)
{
    int err = 0;
    void *n = walk(path, &err);

    check(n == 0 && err == -ENOENT, what);
    if (n) {
        OPS->put(&mnt, n);
    }
}

/**
 * Require the file the named sequence unlinks to be gone after it: the
 * `unlink` sequence's, unlinked while held, and the `unlink-synced`
 * sequence's, unlinked after a sync.
 */
static void require_unlinked_gone(const char *sequence)
{
    if (strncmp(sequence, "unlink", 7) == 0) {
        require_gone("/w five.txt", "the file unlinked while held is gone");
    }
    if (strncmp(sequence, "unlink-synced", 14) == 0) {
        require_gone("/w seven.txt", "the file unlinked after a sync is gone");
    }
}

/** A set of the format's 256 entries, full/f.txt with one name entry and
 * 253 vendor extensions: a rename to a name of one entry keeps them, and
 * one to a name of seventeen entries, which would take the set past 256, is
 * ENAMETOOLONG and writes nothing. */
static void full_set_rows(void)
{
    char longname[256];
    void *d, *n;
    unsigned long at, first = 0, kept = 0;
    int err, before;

    memset(longname, 'n', 255);
    longname[255] = '\0';
    load("--full-set");
    check(mount_rw() == 0, "a writable mount for the full set rows");
    d = walk("/full", &err);
    check(d && OPS->rename(&mnt, d, "f.txt", d, "g.txt") == 0,
          "a set of 256 entries is renamed to a name of one entry");
    before = writes_made;
    check(d && OPS->rename(&mnt, d, "g.txt", d, longname) == -ENAMETOOLONG,
          "and a name of seventeen entries, past 256, is ENAMETOOLONG");
    check(writes_made == before, "and that rename writes nothing");
    check(d && OPS->rename(&mnt, d, "g.txt", mnt.root, longname) == -ENAMETOOLONG,
          "so is a move to another directory with that name");
    n = walk("/full/g.txt", &err);
    check(n != 0, "the set keeps its name of one entry");
    if (n) {
        OPS->put(&mnt, n);
    }
    if (d) {
        OPS->put(&mnt, d);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "the full set rows' clean unmount");
    unmount_image();
    check_consistent("the volume is consistent after the full set rows", 0);
    for (at = 0; at < (unsigned long)image_sectors * 512; at += 32) {
        if (image[at] == 0xE0 && image[at + 2] == 0xC0 && image[at + 3] == 0xC1 && kept++ == 0) {
            first = at;
        }
    }
    check(kept == 253 && first >= 96 && image[first - 96] == 0x85 && image[first - 95] == 255,
          "and the renamed set has its 253 vendor extensions");
}

/**
 * The write rows. Each sequence runs on a fresh writable mount: the dirty
 * bit is on the image from the mount, the sequence succeeds, its files read
 * what was written, the files it unlinks are gone, the unmount is clean and
 * clears the dirty bit, and the walk finds the volume consistent. Then, on
 * fresh mounts:
 *
 * - the extend and rename sequences run again and their files read back:
 *   the extended file across the cluster boundary, the renamed names gone,
 *   and the file renamed over another with the source's bytes;
 * - a held file renamed into another directory is the same node under its
 *   new name, since its advisory locks are found by the node
 *   (rach2/sys/fs/lock.Readme.md);
 * - a create of a name that up-cases like an existing one is EEXIST;
 * - two hundred files made and remade twice leave a consistent volume;
 * - the unlink of the set with a vendor allocation frees that allocation's
 *   clusters too;
 * - a volume filled to its last cluster answers ENOSPC, and a contiguous
 *   file cannot grow on it; its stream still says NoFatChain, since the
 *   write that failed wrote nothing, and the percent in use in the boot
 *   sector is the bitmap's, rounded down;
 * - no set the driver makes has its file entry in a sector's last slot, so
 *   its file and stream entries share a sector. The rule is read over the
 *   twenty sets made past the fixture's end marker, in the root's first two
 *   clusters, since the fixture's own straddle.txt breaks it on purpose;
 * - neither a mount and a write, while the dirty bit is on the main boot
 *   sector, nor the clean unmount writes the backup boot region;
 * - a root that holds a critical entry the driver does not know is frozen,
 *   a create or a mkdir in it fails with EROFS, while a directory below it
 *   takes a file.
 */
/* The checker may report other findings while listing this stream flag. */
static int listed_nofat(void)
{
    char listing[32768], *line, *end;
    const char *argv[] = {host_tool_path("mkexfatfixture"), "--check", fix_path("exfat_write.img"),
                          "--list", 0};
    if (host_command(argv, 0, 0, listing, sizeof listing) < 0)
        return 0;
    for (line = listing; line && *line; line = end ? end + 1 : 0) {
        end = strchr(line, '\n');
        if (end)
            *end = '\0';
        if (strstr(line, "/hello.txt") && strstr(line, "nofat"))
            return 1;
    }
    return 0;
}

static void write_rows(void)
{
    unsigned i;
    int err;
    void *n;
    struct vfs_stat st;

    fill_pattern();
    for (i = 0; i < sizeof(sequences) / sizeof(sequences[0]); i++) {
        char what[120];

        load("--junk");
        check(mount_rw() == 0, "a writable mount for the write rows");
        check(image[106] & 2, "the dirty bit is on the bytes from the mount");
        snprintf(what, sizeof(what), "the '%s' sequence runs", sequences[i].name);
        check(sequences[i].run() == 0, what);
        check(oracle_ok(), "and its files read what was written");
        require_unlinked_gone(sequences[i].name);
        check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
        unmount_image();
        check(!(image[106] & 2), "and the dirty bit is off after");
        snprintf(what, sizeof(what), "the volume is consistent after '%s'", sequences[i].name);
        check_consistent(what, 0);
        dump_named("seq", sequences[i].name);
    }
    load("--junk");
    check(mount_rw() == 0, "a writable mount for the read-back");
    check(seq_extend() == 0 && seq_rename() == 0, "extend and rename again");
    n = walk("/w two.bin", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.size == 5010 &&
              read_all(n, back, sizeof(back)) == 5010 && memcmp(back, pattern, 5010) == 0,
          "the extended file reads its 5010 bytes across the cluster boundary");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(walk("/R1x.txt", &err) == 0 && walk("/dir/moved name.txt", &err) == 0,
          "the renamed names are gone");
    n = walk("/over.txt", &err);
    check(n && read_all(n, back, sizeof(back)) == 40 && memcmp(back, pattern, 40) == 0,
          "and the file renamed over another has the source's bytes");
    {
        void *d = walk("/dir", &err);

        check(n && d && OPS->rename(&mnt, mnt.root, "over.txt", d, "held over.txt") == 0,
              "a held file renamed into another directory");
        if (d) {
            OPS->put(&mnt, d);
        }
    }
    {
        void *renamed = walk("/dir/held over.txt", &err);

        check(renamed && renamed == n, "the new name of a held file reaches the node it had");
        if (renamed) {
            OPS->put(&mnt, renamed);
        }
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->create(&mnt, mnt.root, "hello.txt", 0644, &n) == -EEXIST &&
              OPS->create(&mnt, mnt.root, "HELLO.TXT", 0644, &n) == -EEXIST,
          "a name that up-cases alike is one name: EEXIST");
    check(OPS->prepare_unmount(&mnt) == 0, "the clean unmount");
    unmount_image();
    load("--junk");
    check(mount_rw() == 0, "a writable mount for the rewrite rows");
    check(rewrite_rows_run() == 0, "two hundred files made and remade twice over");
    check(OPS->prepare_unmount(&mnt) == 0, "the rewrite rows' clean unmount");
    unmount_image();
    check_consistent("the volume is consistent after the rewrites", 0);
    load("--junk");
    check(mount_rw() == 0, "a writable mount for the vendor and boot-state rows");
    check(OPS->unlink(&mnt, mnt.root, "vendor.txt") == 0,
          "the set with a vendor allocation is unlinked");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and its vendor clusters are not left allocated", 0);

    load("--junk");
    check(mount_rw() == 0, "a writable mount for the ENOSPC rows");
    {
        void *big = make_file(mnt.root, "fill.bin");
        int rc = 0;
        uint64_t at = 0;

        while (big && rc == 0 && at < 32u * 1024 * 1024) {
            rc = write_at(big, pattern, 8192, at);
            at += 8192;
        }
        rc = 0;
        while (big && rc == 0) {
            struct vfs_stat st2;

            if (OPS->getattr(&mnt, big, &st2) != 0) {
                break;
            }
            rc = write_at(big, pattern, 4096, st2.size);
        }
        check(big && rc == -ENOSPC, "the volume fills and answers ENOSPC");
        if (big) {
            OPS->put(&mnt, big);
        }
    }
    n = walk("/hello.txt", &err);
    check(n && write_at(n, pattern, 4096, 12) == -ENOSPC,
          "a contiguous file cannot grow on a full volume");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "the full volume's clean unmount");
    unmount_image();
    {
        uint32_t used = 0, c, heap, spc, clusters;
        unsigned char *bitmap;

        run_check(check_out, sizeof(check_out));
        int nofat_seen = listed_nofat();
        check(nofat_seen, "and its stream still says NoFatChain: the refusal wrote nothing");
        heap = image[88] | (image[89] << 8) | (image[90] << 16) | ((uint32_t)image[91] << 24);
        spc = image[109];
        clusters = image[92] | (image[93] << 8) | (image[94] << 16) | ((uint32_t)image[95] << 24);
        /* The bitmap is cluster 2, the first of the heap. */
        bitmap = image + ((uint64_t)heap + (0u << spc)) * 512;
        for (c = 0; c < clusters; c++) {
            if (bitmap[c / 8] & (1u << (c % 8))) {
                used++;
            }
        }
        check(image[112] == (unsigned char)(used * 100u / clusters),
              "the percent in use on the disk is the bitmap's, rounded down");
    }
    load("--junk");
    {
        uint32_t root_cluster, heap, spc, fat, second, first_new = 0, at_last = 0, made = 0;
        unsigned char *c1, *c2;

        root_cluster =
            image[96] | (image[97] << 8) | (image[98] << 16) | ((uint32_t)image[99] << 24);
        heap = image[88] | (image[89] << 8) | (image[90] << 16) | ((uint32_t)image[91] << 24);
        fat = image[80] | (image[81] << 8) | (image[82] << 16) | ((uint32_t)image[83] << 24);
        spc = image[109];
        c1 = image + ((uint64_t)heap + ((uint64_t)(root_cluster - 2) << spc)) * 512;
        while (first_new < 256 && (first_new < 128 ? c1[first_new * 32] : 0) != 0x00) {
            first_new++;
        }
        check(mount_rw() == 0, "a writable mount for the placement rows");
        for (i = 0; i < 20; i++) {
            char name[24];

            snprintf(name, sizeof(name), "place %02u.txt", i);
            n = make_file(mnt.root, name);
            if (n) {
                made++;
                OPS->put(&mnt, n);
            }
        }
        check(OPS->prepare_unmount(&mnt) == 0, "the placement rows' unmount");
        unmount_image();
        second = image[fat * 512 + root_cluster * 4] |
                 (image[fat * 512 + root_cluster * 4 + 1] << 8) |
                 (image[fat * 512 + root_cluster * 4 + 2] << 16) |
                 ((uint32_t)image[fat * 512 + root_cluster * 4 + 3] << 24);
        c2 = second >= 2 && second != 0xFFFFFFFFu
                 ? image + ((uint64_t)heap + ((uint64_t)(second - 2) << spc)) * 512
                 : 0;
        for (i = first_new; i < 256; i++) {
            const unsigned char *e = i < 128 ? c1 + i * 32 : (c2 ? c2 + (i - 128) * 32 : 0);

            if (e && e[0] == 0x85 && i % 16 == 15) {
                at_last++;
            }
        }
        check(made == 20 && at_last == 0,
              "twenty files created and no file entry of theirs in a sector's last slot");
    }
    load("--junk");
    memcpy(back, image + 12 * 512, 12 * 512);
    check(mount_rw() == 0 && seq_create() == 0 && memcmp(back, image + 12 * 512, 12 * 512) == 0,
          "a mount and a write leave the backup boot region byte for byte");
    check(OPS->prepare_unmount(&mnt) == 0 && memcmp(back, image + 12 * 512, 12 * 512) == 0,
          "and so does the clean unmount");
    unmount_image();
    load("--unknown-critical");
    check(mount_rw() == 0, "the volume with an unknown critical entry mounts writable");
    check(OPS->create(&mnt, mnt.root, "x.txt", 0644, &n) == -EROFS &&
              OPS->mkdir(&mnt, mnt.root, "d", 0755) == -EROFS,
          "and its root is frozen: a create or a mkdir in it is EROFS");
    n = walk("/dir", &err);
    check(n && OPS->create(&mnt, n, "x.txt", 0644, &n) == 0,
          "while a directory below it takes a file");
    check(OPS->prepare_unmount(&mnt) == 0, "and the unmount is clean");
    unmount_image();
}

/**
 * A directory moved to another parent, held through it: its `..` is the new
 * one, and the walks are told of the move once, while no lookup of the `..` can
 * run, and of no rename that leaves its parent. Then a directory that nobody
 * holds, moved while a walk that came down through it stands on the one below:
 * two `..` from there climb to its new parent, so the walks are told of it too.
 */
static void move_rows(void)
{
    void *a = 0, *b = 0, *d = 0, *up = 0;

    load("--junk");
    check(mount_rw() == 0, "a writable mount for the move rows");
    check(OPS->mkdir(&mnt, mnt.root, "A", 0755) == 0 && OPS->lookup(&mnt, mnt.root, "A", &a) == 0 &&
              OPS->mkdir(&mnt, a, "B", 0755) == 0 && OPS->lookup(&mnt, a, "B", &b) == 0,
          "a tree A/B");
    dir_moves = 0;
    check(OPS->rename(&mnt, a, "B", a, "a name of three entries, not one") == 0 &&
              OPS->rename(&mnt, a, "a name of three entries, not one", a, "B") == 0 &&
              dir_moves == 0,
          "a directory renamed within its parent has not moved");
    check(OPS->rename(&mnt, a, "B", mnt.root, "C") == 0, "a held directory is renamed away");
    check(dir_moves == 1, "and the walks are told once, under the lock of the names");
    check(OPS->lookup(&mnt, b, "..", &up) == 0 && up == mnt.root, "its .. is its new parent");
    if (up) {
        OPS->put(&mnt, up);
    }
    check(OPS->mkdir(&mnt, b, "D", 0755) == 0 && OPS->lookup(&mnt, b, "D", &d) == 0,
          "a directory below it");
    if (b) {
        OPS->put(&mnt, b);
        b = 0;
    }
    dir_moves = 0;
    check(OPS->rename(&mnt, mnt.root, "C", a, "B") == 0 && dir_moves == 1,
          "the walks are told once of a directory that nobody holds");
    up = 0;
    check(d && OPS->lookup(&mnt, d, "..", &b) == 0 && OPS->lookup(&mnt, b, "..", &up) == 0 &&
              up == a,
          "and two .. from the one below it climb to its new parent");
    if (up) {
        OPS->put(&mnt, up);
    }
    if (d) {
        OPS->put(&mnt, d);
    }
    if (b) {
        OPS->put(&mnt, b);
    }
    if (a) {
        OPS->put(&mnt, a);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "the move rows' clean unmount");
    unmount_image();
    check_consistent("and the tree walks clean", 0);
}

/**
 * A directory that nobody holds, moved to another parent by a rename whose last
 * write, the one that publishes the new set, fails. The rename fails and is
 * undone, so two `..` from the directory below climb to the parent it had.
 */
static void move_fail_row(void)
{
    void *a = 0, *c = 0, *d = 0, *up = 0;
    int rc;

    load("--junk");
    check(mount_rw() == 0, "a writable mount for the failed move");
    check(OPS->mkdir(&mnt, mnt.root, "A", 0755) == 0 && OPS->lookup(&mnt, mnt.root, "A", &a) == 0 &&
              OPS->mkdir(&mnt, mnt.root, "C", 0755) == 0 &&
              OPS->lookup(&mnt, mnt.root, "C", &c) == 0 && OPS->mkdir(&mnt, c, "D", 0755) == 0 &&
              OPS->lookup(&mnt, c, "D", &d) == 0,
          "a directory A beside a tree C/D");
    if (c) {
        OPS->put(&mnt, c);
        c = 0;
    }
    dir_moves = 0;
    publish_failed = 0;
    publish_fail_armed = 1;
    rc = OPS->rename(&mnt, mnt.root, "C", a, "B");
    publish_fail_armed = 0;
    check(publish_failed == 1 && rc != 0, "a rename whose publication's write fails fails");
    check(d && OPS->lookup(&mnt, d, "..", &c) == 0 && OPS->lookup(&mnt, c, "..", &up) == 0 &&
              up == mnt.root,
          "and two .. from below the directory climb to the parent it had");
    check(dir_moves == 0, "and the walks are told of no move");
    if (up) {
        OPS->put(&mnt, up);
    }
    if (c) {
        OPS->put(&mnt, c);
    }
    if (d) {
        OPS->put(&mnt, d);
    }
    if (a) {
        OPS->put(&mnt, a);
    }
    unmount_image();
    bcache_sync(&dev);
    check_consistent("and the tree of the failed move walks clean", 1);
}

/**
 * A held directory, or with `file` a held file, moved to the root by a rename
 * whose last write fails. A lookup finds it under its old name and not under
 * the new one, and must find the node that is held: a file with two nodes has
 * two lengths and two first clusters. The `..` of the directory is the parent
 * it is found in.
 */
static void move_fail_held_row(int file)
{
    void *a = 0, *held = 0, *found = 0, *up = 0;
    int rc;

    load("--junk");
    check(mount_rw() == 0, "a writable mount for the failed move of a held node");
    check(OPS->mkdir(&mnt, mnt.root, "A", 0755) == 0 && OPS->lookup(&mnt, mnt.root, "A", &a) == 0,
          "a directory A");
    rc = file ? OPS->create(&mnt, a, "B", 0644, &held) : OPS->mkdir(&mnt, a, "B", 0755);
    if (rc == 0 && !file) {
        rc = OPS->lookup(&mnt, a, "B", &held);
    }
    check(rc == 0 && held, "and B in it, held");
    publish_failed = 0;
    publish_fail_armed = 1;
    rc = OPS->rename(&mnt, a, "B", mnt.root, "C");
    publish_fail_armed = 0;
    check(publish_failed == 1 && rc != 0, "the last write of its rename fails, and the rename");
    check(OPS->lookup(&mnt, mnt.root, "C", &found) == -ENOENT, "nothing has the new name");
    check(OPS->lookup(&mnt, a, "B", &found) == 0 && found == held,
          file ? "a lookup finds the held file under its old name, and no second node of it"
               : "a lookup finds the held directory under its old name");
    check(file || (held && OPS->lookup(&mnt, held, "..", &up) == 0 && up == a),
          "the directory's .. is the parent it is found in");
    if (up) {
        OPS->put(&mnt, up);
    }
    if (found) {
        OPS->put(&mnt, found);
    }
    if (held) {
        OPS->put(&mnt, held);
    }
    if (a) {
        OPS->put(&mnt, a);
    }
    unmount_image();
}

/**
 * The interruption matrix. Each sequence runs once for the count of its
 * writes and barriers; the mount's own write of the dirty bit is not
 * counted. The sequence is then stopped after each of its writes, and
 * `judge_stop` judges every state the medium can be in at the stop: a
 * barrier left out widens what is pending at the stops after it, and one of
 * the states then shows the write that should have waited. The stop before
 * the last write of each sequence is kept, with every pending write on it,
 * as exfat_stop_NAME.img for the external checker.
 *
 * Then each barrier of the sequence fails in turn: the model puts the older
 * half of what is pending on the medium and the driver is told. The run goes
 * on to its end, whatever the driver answers, and the medium with every
 * write on it must be a state the walk allows. The run is then stopped at
 * the failure and after each of the three writes that follow, and each stop
 * is judged as above, since what the driver does to undo a failed step has
 * an order of its own. The model's count of writes restarts with the
 * sequence's, so that the count at the failure places the stops.
 */
static void matrix_pass(void)
{
    unsigned i;
    int k, total = 0;

    for (i = 0; i < sizeof(sequences) / sizeof(sequences[0]); i++) {
        int n, barriers, b;

        load("--junk");
        stop_after = -1;
        if (mount_rw() != 0) {
            check(0, "the matrix's volume mounts");
            return;
        }
        writes_made = 0;
        model.barriers = 0;
        sequences[i].run();
        n = writes_made;
        OPS->put(&mnt, mnt.root);
        OPS->unmount(&mnt);
        barriers = model.barriers;
        for (k = 1; k <= n; k++) {
            char stage[60];

            load("--junk");
            if (mount_rw() != 0) {
                check(0, "the matrix's volume mounts again");
                stop_after = -1;
                return;
            }
            writes_made = 0;
            stop_after = k;
            sequences[i].run();
            OPS->put(&mnt, mnt.root);
            OPS->unmount(&mnt);
            snprintf(stage, sizeof(stage), "stopped after write %d of %d", k, n);
            if (k == n - 1) {
                devmodel_snapshot(&model, DEVMODEL_PENDING_MAX, snap);
                run_check_on(snap, check_out, sizeof(check_out));
                dump_named("stop",
                           sequences[i].name); /* one stop of each, for the external checker */
            }
            judge_stop(i, stage);
            total++;
        }
        for (b = 1; b <= barriers; b++) {
            char what[200];
            int failed_at, j;

            load("--junk");
            if (mount_rw() != 0) {
                check(0, "the matrix's volume mounts for a failing barrier");
                return;
            }
            writes_made = 0;
            model.writes = 0;
            stop_after = -1;
            model.barriers = 0;
            model.fail_barrier = b;
            sequences[i].run();
            OPS->put(&mnt, mnt.root);
            OPS->unmount(&mnt);
            model.fail_barrier = 0;
            check(model.failed, "the barrier failed as asked");
            failed_at = model.failed_at;
            devmodel_snapshot(&model, DEVMODEL_PENDING_MAX, snap);
            run_check_on(snap, check_out, sizeof(check_out));
            snprintf(what, sizeof(what),
                     "'%s' with barrier %d of %d failed leaves a consistent volume",
                     sequences[i].name, b, barriers);
            check(findings_allowed(check_out), what);
            if (!findings_allowed(check_out)) {
                printf("exfat_hosttest: the check said:\n%s", check_out);
            }
            total++;
            for (j = 0; j <= 3; j++) {
                load("--junk");
                if (mount_rw() != 0) {
                    check(0, "the matrix's volume mounts for a failing barrier and a stop");
                    stop_after = -1;
                    return;
                }
                writes_made = 0;
                model.writes = 0;
                stop_after = failed_at + j;
                model.barriers = 0;
                model.fail_barrier = b;
                sequences[i].run();
                OPS->put(&mnt, mnt.root);
                OPS->unmount(&mnt);
                model.fail_barrier = 0;
                snprintf(what, sizeof(what),
                         "with barrier %d of %d failed and stopped %d writes after", b, barriers,
                         j);
                judge_stop(i, what);
                total++;
            }
        }
    }
    printf("exfat_hosttest: %d stops walked\n", total);
}

/* ---- the dirty rows ---- */

/** Load the volume built with `opt`, keep its image in `image_before`, and
 *  mount it writable: the driver's check runs, and repairs or fails. The
 *  mount must end read-only when `want_ro` is set and writable otherwise;
 *  `what` names the row. */
static void dirty_mount(const char *opt, int want_ro, const char *what)
{
    load(opt);
    memcpy(image_before, image, (unsigned long)image_sectors * 512);
    check(mount_rw() == 0 && ((mnt.flags & VFS_MS_RDONLY) != 0) == want_ro, what);
}

/**
 * The dirty volumes, mounted writable. A clean tree under the dirty bit
 * mounts writable, keeps the bit until the clean unmount clears it, and
 * walks clean. A set that fails only its checksum, orphan secondaries, a
 * surplus tail, orphans in the second cluster of a contiguous directory,
 * and the three repairable states at once are repaired: each volume mounts
 * writable and walks without its fault after the clean unmount, the files
 * beside the fault read, and the cluster freed from a surplus tail is free
 * in statfs. A duplicate name whose earlier set fails only its checksum
 * mounts read-only and is named as the duplicate. A lost chain of two
 * clusters leaves the volume writable, with 23 clusters in use in statfs,
 * the fixture's 21 and the chain's 2; the unmount writes nothing past the
 * boot sector, and the walk counts the chain as lost and finds nothing else.
 *
 * Each fault of `faults` mounts read-only, names in the kernel log the
 * reason beside it, and writes nothing; a loop is named as a cluster reached
 * twice, since the chain returns to a cluster already marked. Then each
 * write of each repair of `repairs` is a stop in turn, at which the mount
 * ends read-only or fails. The state left must be one the walk allows, and
 * a read-only mount of it reads at least 4096 bytes of chained.bin; where
 * hello.txt, whose set the checksum repair rewrites, is found, it reads its
 * 12 bytes right.
 */
static void dirty_rows(void)
{
    int err;
    void *n;
    struct vfs_statfs sf;
    static const char *const faults[][2] = {
        {"--dirty-overlap", "a cluster reached twice"},
        {"--dirty-short-stream", "a stream shorter than its length"},
        {"--dirty-reached-free", "a reached cluster whose bitmap bit is clear"},
        {"--dirty-wrong-name-length", "units past NameLength"},
        {"--dirty-critical", "a critical entry this driver does not know"},
        {"--dirty-dup", "two names that up-case alike in one directory"},
        {"--dirty-loop", "a cluster reached twice"},
        {"--dirty-chain-out", "a chain outside the heap"},
        {"--dirty-hash-and-checksum", "the name hash"},
        {"--dirty-swallow", "an entry of the set that is not an in-use secondary"},
        {"--dirty-label-below", "a root-only critical entry in a subdirectory"}};
    static const char *const repairs[] = {"--dirty-bad-set-checksum", "--dirty-orphan",
                                          "--dirty-surplus", "--dirty-all"};
    unsigned f;
    int k;

    dirty_mount("--dirty", 0, "a dirty volume with a clean tree mounts writable");
    check(image[106] & 2, "with its bit still set");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check(!(image[106] & 2), "and the bit clears only then");
    check_consistent("the clean tree is clean after", 0);

    dirty_mount("--dirty-bad-set-checksum", 0,
                "a set failing only its checksum is repaired and the volume mounts writable");
    check_bytes("/hello.txt", (const unsigned char *)"hello exfat\n", 12,
                "and the file is reachable");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the walk finds the checksum right", 0);

    dirty_mount("--dirty-orphan", 0, "orphan secondaries are freed and the volume mounts writable");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the walk finds no orphan", 0);

    dirty_mount("--dirty-surplus", 0, "a surplus tail is freed and the volume mounts writable");
    n = walk("/chained.bin", &err);
    check(n && read_all(n, back, sizeof(back)) == 12288, "the file the tail hung off reads");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->statfs(&mnt, &sf) == 0 && sf.bfree == 4064 - 21,
          "and the freed cluster is free in the count the check left");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the walk finds no surplus and no lost cluster", 0);

    dirty_mount("--dirty-nofat-orphan", 0,
                "orphans in the second cluster of a contiguous directory are freed");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the walk finds no orphan there", 0);

    dirty_mount("--dirty-dup-checksum", 1,
                "a duplicate name whose earlier set is checksum-only mounts read-only");
    check(strstr(last_klog, "two names that up-case alike") != 0,
          "and names the duplicate, not the checksum");
    unmount_image();

    dirty_mount("--dirty-all", 0, "the three repairable states at once mount writable");
    check_bytes("/hello.txt", (const unsigned char *)"hello exfat\n", 12,
                "the repaired set is reachable");
    n = walk("/chained.bin", &err);
    check(n && read_all(n, back, sizeof(back)) == 12288, "the file the tail hung off reads");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the walk finds none of the three", 0);

    dirty_mount("--dirty-lost", 0, "a lost chain leaves the volume writable");
    check(OPS->statfs(&mnt, &sf) == 0 && sf.bfree == 4064 - 23,
          "with the chain counted as allocated");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check(memcmp(image_before + 512, image + 512, (unsigned long)image_sectors * 512 - 512) == 0,
          "and nothing but the boot state written: the chain's bytes are intact");
    {
        int rc = run_check(check_out, sizeof(check_out));

        check(rc != 0 && strstr(check_out, "lost: 2 cluster(s)") && findings_allowed(check_out),
              "which the walk counts as lost and nothing else");
    }

    for (f = 0; f < sizeof(faults) / sizeof(faults[0]); f++) {
        char what[200];

        snprintf(what, sizeof(what), "%s mounts read-only", faults[f][0]);
        dirty_mount(faults[f][0], 1, what);
        snprintf(what, sizeof(what), "%s names its fault: %s", faults[f][0], faults[f][1]);
        check(strstr(last_klog, faults[f][1]) != 0, what);
        if (!strstr(last_klog, faults[f][1])) {
            printf("exfat_hosttest: the check said instead: %s\n", last_klog);
        }
        check(memcmp(image_before, image, (unsigned long)image_sectors * 512) == 0,
              "and the image is untouched");
        unmount_image();
    }

    for (f = 0; f < sizeof(repairs) / sizeof(repairs[0]); f++) {
        int nwrites;

        load(repairs[f]);
        stop_after = -1;
        writes_made = 0;
        if (mount_rw() != 0) {
            check(0, "the repair matrix's volume mounts");
            return;
        }
        nwrites = writes_made;
        OPS->put(&mnt, mnt.root);
        OPS->unmount(&mnt);
        for (k = 1; k < nwrites; k++) {
            char what[160];

            load(repairs[f]);
            writes_made = 0;
            stop_after = k;
            (void)mount_rw();
            if (mnt.root) {
                OPS->put(&mnt, mnt.root);
                OPS->unmount(&mnt);
            }
            run_check(check_out, sizeof(check_out));
            load_dump();
            snprintf(what, sizeof(what),
                     "%s stopped after repair write %d of %d leaves a state the walk allows",
                     repairs[f], k, nwrites);
            check(findings_allowed(check_out), what);
            if (!findings_allowed(check_out)) {
                printf("exfat_hosttest: the check said:\n%s", check_out);
            }
            snprintf(what, sizeof(what),
                     "%s stopped after repair write %d of %d still reads its files", repairs[f], k,
                     nwrites);
            if (mount_image(VFS_MS_RDONLY, "") == 0) {
                long got;

                n = walk("/chained.bin", &err);
                got = n ? read_all(n, back, sizeof(back)) : -1;
                if (n) {
                    OPS->put(&mnt, n);
                }
                n = walk("/hello.txt", &err);
                if (n) {
                    long h = read_all(n, back, sizeof(back));

                    if (h != 12 || memcmp(back, "hello exfat\n", 12) != 0) {
                        got = -1;
                    }
                    OPS->put(&mnt, n);
                }
                check(got >= 4096, what);
                unmount_image();
            } else {
                check(0, what);
            }
        }
    }
}

/** One thread here, with no lock to pass and nothing to switch to. */
void sched_service_point(void)
{}

/** Run every row. Returns 0 when every check passed, and 1 otherwise. */
int main(int argc, char **argv)
{
    host_command_server();
    proc_a.pid = 1;
    devmodel_init(&model, medium, image, IMG_BYTES);
    if (argc > 1 && strcmp(argv[1], "--publish-only") == 0) {
        fill_pattern();
        mkdir_fail_row(0);
        mkdir_fail_row(1);
        printf("exfat_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    if (argc > 1 && strcmp(argv[1], "--numbers-only") == 0) {
        number_rows();
        printf("exfat_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        if (fails == 0) {
            fix_passed();
        }
        return fails != 0;
    }
    if (argc > 1 && strcmp(argv[1], "--refused-only") == 0) {
        refused_all();
        printf("exfat_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    if (argc > 1 && strcmp(argv[1], "--undo-only") == 0) {
        undo_rows();
        replace_rows();
        printf("exfat_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    if (argc > 1 && strcmp(argv[1], "--remount-only") == 0) {
        fill_pattern();
        remount_all();
        printf("exfat_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    if (argc > 1 && strcmp(argv[1], "--move-only") == 0) {
        move_rows();
        move_fail_row();
        move_fail_held_row(0);
        move_fail_held_row(1);
        printf("exfat_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        if (fails == 0) {
            fix_passed();
        }
        return fails != 0;
    }
    well_formed_rows("", "the held up-case table");
    well_formed_rows("--big-upcase", "the streamed up-case table");
    well_formed_rows("--uncompressed-upcase", "the indexed up-case table");
    damaged_rows();
    birth_rows();
    external_rows();
    write_rows();
    move_rows();
    move_fail_row();
    move_fail_held_row(0);
    move_fail_held_row(1);
    join_fail_rows();
    mkdir_fail_row(0);
    mkdir_fail_row(1);
    undo_rows();
    remount_all();
    number_rows();
    refused_all();
    replace_rows();
    full_set_rows();
    scan_cost_rows();
    durability_rows();
    neighbour_rows();
    free_durability_row();
    matrix_pass();
    dirty_rows();
    check(sleep_locks_held == 0, "every lock is given back");
    if (fails == 0) {
        printf("exfat_hosttest: OK\n");
        fix_passed();
        return 0;
    }
    printf("exfat_hosttest: %d failure(s)\n", fails);
    return 1;
}

/** The service point, as the kernel's with interrupts on: the code under
 * test runs with them on here. */
void sched_give_way(void)
{
    sched_service_point();
}
