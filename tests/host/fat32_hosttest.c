/*
 * fat32_hosttest.c: the FAT32 driver, rach2/sys/fs/fat32.c, over the buffer
 * cache and the disk model of compat/devmodel.c, on volumes mkfatfixture
 * builds.
 *
 * host-tools: mkfatfixture mdir mcopy
 * host-deps: tests/host/mkfatfixture.c
 * host-cflags: -DFIXTURE_NO_MAIN
 * host-deps: tests/host/compat/command_host.c tools/etude/capture.c
 * host-deps: tools/etude/posix/exec.c tools/etude/posix/keeper.c
 * host-deps: tools/etude/posix/process.c
 * host-cflags: -I tools/etude/include
 * host-deps: rach2/sys/fs/fat32.c rach2/sys/fs/bcache.c rach2/sys/block/chain.c
 * host-deps: rach2/sys/fs/fat32name.c rach2/sys/fs/fatcommon.c
 * host-deps: rach2/sys/fs/fatchange.c rach2/sys/fs/refused.c
 * host-deps: rach2/sys/lib/kstring.c rach2/sys/lib/kctypes.c
 * host-deps: tests/host/compat/kheap_host.c tests/host/compat/devmodel.c
 * host-deps: tests/host/compat/pressure_host.c tests/host/compat/fixdir_host.c
 * host-deps: tests/host/compat/spinlock_host.c tests/host/compat/kirq_none.c
 * host-deps: tests/host/compat/mutex_none.c tests/host/compat/kirq_on.c
 * host-deps: tests/host/compat/psi_none.c tests/host/compat/atomic_host.c
 * host-deps: tests/host/compat/sleeplock_none.c tests/host/compat/rcu_none.c
 * host-deps: tests/host/compat/writes_none.c
 * host-first: its interruption matrices walk every write and barrier
 *
 * The volumes are mkfatfixture's, built here on first use the way the bootctl
 * test builds them, in the test's own fixture directory (compat/fixdir_host.c),
 * so that two runs at once share none. The well-formed volume (`--vfs`) must
 * read back what the builder wrote: the long names, the one across a 4 KiB
 * boundary, the surrogate pair, the bad checksum falling back to a lower-cased
 * short name, the 0x05 short name reachable by its long name, the fragmented
 * file, the empty file, `..` back to the root, and the bytes of every file. The
 * malformed volumes fail the mount or fail at the file they damage, under
 * AddressSanitizer. A create, a mkdir and a rename on a second volume, each
 * with the same operation on the first inside one of its writes, must each
 * write the name it was given. A join that fails in the active FAT or the
 * mirror leaves no chain that reaches a free cluster. The test includes no
 * hosted header: the kernel headers define the fixed-width types, and the C
 * library calls it makes are declared below.
 */

#include "../../rach2/sys/fs/fat32.h"
#include "../../rach2/sys/fs/fatcommon.h"
#include "../../rach2/sys/fs/bcache.h"
#include "../../rach2/sys/lib/kerrno.h"
#include "../../rach2/sys/proc/process.h"
#include "devmodel.h"
#include "refuse_write.h"
#include "fixdir_host.h"
#include "command_host.h"
#include "mkfatfixture.h"

extern int printf(const char *fmt, ...);
extern int snprintf(char *s, unsigned long n, const char *fmt, ...);
extern int access(const char *path, int mode);
extern void exit(int status);
extern void *fopen(const char *path, const char *mode);
extern unsigned long fread(void *buf, unsigned long size, unsigned long n, void *f);
extern unsigned long fwrite(const void *buf, unsigned long size, unsigned long n, void *f);
extern int fclose(void *f);

#define IMG_BYTES (8192u * 512u)

/* ---- stubs for what the driver and the cache reach outside themselves ---- */

/* The takes of sleeping locks not given back (compat/sleeplock_none.c). */
extern int sleep_locks_held;

process_t proc_a;
struct percpu cpu_table[NR_CPUS] = {{.current = &proc_a}};

/** Print the panic's message and exit with status 3. */
void k_panic(const char *s)
{
    printf("fat32_hosttest: panic: %s\n", s);
    exit(3);
}

/* The directories the driver told the walks of with its lock of names held. */
static unsigned int dir_moves;

/** Count a directory that has another parent now. */
void vfs_seq_dir_moved(void)
{
    dir_moves += sleep_locks_held > 0;
}

static char last_log[128];
extern int vsnprintf(char *s, unsigned long n, const char *fmt, __builtin_va_list ap);

/** Keep the record in `last_log`, where `bpb_row` reads it. */
void klog(int level, const char *sys, const char *fmt, ...)
{
    __builtin_va_list ap;

    (void)level;
    (void)sys;
    __builtin_va_start(ap, fmt);
    vsnprintf(last_log, sizeof(last_log), fmt, ap);
    __builtin_va_end(ap);
}

/** Clear the queue. */
void wait_queue_init(wait_queue_t *wq)
{
    __builtin_memset(wq, 0, sizeof(*wq));
}
/** Do nothing: no process sleeps in this test. */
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
/** Return -1 at once, as an interrupted wait does. */
int wq_wait_event(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    (void)wq;
    (void)cond;
    (void)arg;
    return -1;
}

/* ---- the image as a block device ---- */

/* `image` is what the device answers, its medium with the writes pending
   since the last barrier over it; `medium` is what a crash keeps, through
   the model in tests/host/compat/devmodel.c. */
static unsigned char image[IMG_BYTES];
static unsigned char medium[IMG_BYTES];
static unsigned char image_before[IMG_BYTES];
static unsigned char snap[IMG_BYTES];
/* The states the medium can be in at one stop of the matrix. */
static unsigned char snaps[DEVMODEL_KEEP_MOST + 2][IMG_BYTES];
static struct devmodel model;
static int reads_made;

/* The faults `join_rows` arms. `join_faults` writes that carry a join, an
   entry of FAT copy `join_copy` that is an end of chain on the device made
   a cluster's number, fail with -5 (EIO); with `join_mirror_read` set, the
   join to the active FAT lands and the next read of the mirror's block of
   the same entry fails instead. `faults_fired` counts what failed. */
static int join_faults;
static int join_copy;
static int join_mirror_read;
static int64_t fault_read_lba = -1;
/* The cache block that every read of fails, or 0 for none. */
static uint64_t bad_block;
static int faults_fired;

/* The device under the image in the loop row (`exchange_loop_row`), a disk
   of zeros that drops its writes: while `loop_holds` is above 0 the image
   stands on it, as a loop device stands on the volume of its file, and
   each read and write of the image first holds `loop_holds` of its blocks
   at once, as the file system of that volume does in the read or the write
   of the file that a loop device's request makes. `loop_calls` counts them. */
static int loop_holds, loop_calls;

/** Read `count` sectors of zeros for the device under the image. */
static int under_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    (void)lba;
    __builtin_memset(buf, 0, count * 512);
    return 0;
}

/** Take a write of the device under the image and drop it. */
static int under_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    (void)d;
    (void)lba;
    (void)count;
    (void)buf;
    return 0;
}

static block_device_t under = {.sector_size = 512,
                               .sector_count = 64u,
                               .flags = BLOCK_FAULT_SAFE,
                               .read = under_read,
                               .write = under_write};

/** Hold `loop_holds` blocks of the device under the image at once and let
 * them go, as a request through a loop device does on the volume under it;
 * the cache panics when the caller already holds too many. */
static void through_loop(void)
{
    struct bbuf *held[BCACHE_HOLD_MAX];
    int n = 0;

    while (n < loop_holds && n < BCACHE_HOLD_MAX) {
        held[n] = bcache_get(&under, (uint64_t)n);
        if (!held[n]) {
            break;
        }
        n++;
    }
    while (n > 0) {
        bcache_release(held[--n]);
    }
    loop_calls++;
}

/** Read `count` sectors at `lba` from the model, counting the read; a read
 * of the sector `fault_read_lba` fails once with -5 (EIO). */
static int img_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    reads_made++;
    if (loop_holds > 0) {
        through_loop();
    }
    if (fault_read_lba >= 0 && (uint64_t)fault_read_lba >= lba &&
        (uint64_t)fault_read_lba < lba + count) {
        fault_read_lba = -1;
        faults_fired++;
        return -5;
    }
    if (bad_block != 0 && lba < (bad_block + 1) * BCACHE_BLOCK_SECTORS &&
        lba + count > bad_block * BCACHE_BLOCK_SECTORS) {
        return -5;
    }
    return devmodel_read(&model, lba, count, buf);
}

/** The little-endian word at `p`. */
static uint32_t get32(const unsigned char *p)
{
    return p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/**
 * The byte offset in the image of the entry of FAT copy `copy` that a
 * write of `count` sectors at `lba`, from `buf`, makes a join: an end of
 * chain in the image, which is what the device holds, given a cluster's
 * number. 0 when the write makes none.
 */
static uint64_t join_in(int copy, uint64_t lba, uint32_t count, const unsigned char *buf)
{
    uint64_t bps = image[11] | ((uint32_t)image[12] << 8);
    uint64_t fat =
        (image[14] | ((uint32_t)image[15] << 8)) * bps + (uint64_t)copy * get32(image + 36) * bps;
    uint64_t fat_end = fat + get32(image + 36) * bps;
    uint64_t at = lba * 512, end = (lba + count) * 512;

    if (at < fat) {
        at = fat;
    }
    if (end > fat_end) {
        end = fat_end;
    }
    for (at = fat + (at - fat + 3) / 4 * 4; at + 4 <= end; at += 4) {
        uint32_t was = get32(image + at) & 0x0fffffffu;
        uint32_t now = get32(buf + (at - lba * 512)) & 0x0fffffffu;

        if (was >= 0x0ffffff8u && now >= 2 && now < 0x0ffffff7u) {
            return at;
        }
    }
    return 0;
}

/* The entry fault: while `entry_fail_armed`, the first write that puts a
   directory's short entry whose name begins `ENTRY_FAIL_ALIAS` where the
   device holds no such entry fails with -5 (EIO), and counts in
   `faults_fired`: once, or at 2 with every later write of its first sector. */
#define ENTRY_FAIL_NAME  "mkdir fail"
#define ENTRY_FAIL_ALIAS "MKDIRF"
static int entry_fail_armed;

/** Whether the write of `count` sectors of `buf` at `lba` puts a new short
 * entry of a directory whose name begins `ENTRY_FAIL_ALIAS`. */
static int writes_entry(uint64_t lba, uint32_t count, const unsigned char *buf)
{
    uint32_t o;

    for (o = 0; o + 32 <= count * 512; o += 32) {
        const unsigned char *e = buf + o;

        if (__builtin_memcmp(e, ENTRY_FAIL_ALIAS, 6) == 0 && e[11] == 0x10 &&
            __builtin_memcmp(image + lba * 512 + o, e, 32) != 0) {
            return 1;
        }
    }
    return 0;
}

/* The write fault of the undo rows: while `write_fail_in` is
   above 0 it counts down at each write, and the write that brings it to 0
   fails with -5 (EIO) and counts in `faults_fired`. */
static int write_fail_in;
/* What a row does after each write that lands, or NULL. */
static void (*write_hook)(void);

/* Writes go to the model, pending until the driver's next barrier.
   `stop_after` is the interruption matrix's crash: the writes after that
   many fail, as a machine stopped after the Nth write would, and what the
   crash leaves is the model's snapshot. */
static int writes_made;
static int stop_after = -1;

/**
 * Write `count` sectors at `lba` to the model, pending until the next
 * barrier. Once `stop_after` writes are made, every later write fails with
 * -5 (EIO); the write that reaches the count is the last to land, and marks
 * the model stopped.
 */
static int img_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    (void)d;
    int rc;

    if (loop_holds > 0) {
        through_loop();
    }
    if (fails_again(lba, count) || refuse_write(lba, count, buf)) {
        return -5;
    }

    if (join_faults > 0 && join_in(join_copy, lba, count, buf) != 0) {
        join_faults--;
        faults_fired++;
        return -5;
    }
    if (entry_fail_armed && writes_entry(lba, count, buf)) {
        model.bad = entry_fail_armed == 2;
        model.bad_lba = lba;
        entry_fail_armed = 0;
        faults_fired++;
        return -5;
    }
    if (join_mirror_read) {
        uint64_t at = join_in(0, lba, count, buf);

        if (at != 0) {
            join_mirror_read = 0;
            uint64_t bps = image[11] | ((uint32_t)image[12] << 8);

            fault_read_lba = (int64_t)((at + get32(image + 36) * bps) / BCACHE_BLOCK_BYTES *
                                       BCACHE_BLOCK_SECTORS);
        }
    }
    if (write_fail_in > 0 && --write_fail_in == 0) {
        faults_fired++;
        fail_write(lba, count);
        return -5;
    }
    if (stop_after >= 0 && writes_made >= stop_after) {
        return -5;
    }
    writes_made++;
    rc = devmodel_write(&model, lba, count, buf);
    if (write_hook) {
        write_hook();
    }
    if (stop_after >= 0 && writes_made >= stop_after) {
        model.stopped = 1;
    }
    return rc;
}

/**
 * Make every pending write durable, so that the image is the medium with
 * nothing pending: what the rows that judge the image directly see, since
 * a barrier came before them.
 */
static void settle(void)
{
    if (model.npending) {
        devmodel_barrier(&model);
    }
}

static block_device_t dev = {.sector_size = 512,
                             .sector_count = 8192u,
                             .flags = BLOCK_FAULT_SAFE,
                             .read = img_read,
                             .write = img_write};

/** Call the device's read or write. */
int block_request(block_device_t *device, int write, uint64_t lba, uint32_t count, void *data)
{
    if (write) {
        return device->write(device, lba, count, data);
    }
    return device->read(device, lba, count, data);
}

/* ---- the rows ---- */

static int fails;

/** Count and print a failed row. */
static void check(int ok, const char *what)
{
    if (!ok) {
        fails++;
        printf("FAIL: %s\n", what);
    }
}

/** Whether the two strings are equal. */
static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/* The image the builder made last and the option it was made with: the
   matrix loads one fixture again at every stop, and the builder makes the
   same bytes each time. */
static unsigned char built[IMG_BYTES];
static char built_opt[200];
static int built_kept;

/**
 * Build the fixture the builder's option `opt` names and load it into the
 * image and the model. Preparation compiles the builder and fingerprints
 * its source and binary. The option built last is loaded again
 * from the copy kept of its image. What the cache still holds of the
 * previous image is written into that image before it is replaced, so that
 * the cache empties, and a stop is over. Exits the test when a step fails.
 */
static void load(const char *opt)
{
    const char *argv[] = {host_tool_path("mkfatfixture"), fix_path("fat32_case.img"),
                          opt[0] ? opt : 0, 0};
    void *f;

    if (!built_kept || !streq(opt, built_opt)) {
        if (host_command(argv, 0, 0, 0, 0) != 0) {
            printf("fat32_hosttest: fixture builder failed for %s\n", opt);
            exit(1);
        }
        f = fopen(fix_path("fat32_case.img"), "rb");
        if (!f || fread(built, 1, IMG_BYTES, f) != IMG_BYTES) {
            printf("fat32_hosttest: fixture did not load\n");
            exit(1);
        }
        fclose(f);
        built_kept = snprintf(built_opt, sizeof(built_opt), "%s", opt) < (int)sizeof(built_opt);
    }
    stop_after = -1;
    model.stopped = 0;
    bcache_sync(&dev);
    devmodel_copy(image, built, IMG_BYTES);
    if (bcache_invalidate(&dev) != 0) {
        printf("fat32_hosttest: the cache did not empty for a new fixture\n");
        exit(1);
    }
    devmodel_load(&model);
}

static struct vfs_mount mnt;

/**
 * Mount the loaded image read-only with `options`, and take the namespace
 * lock, which the test holds in place of the system call layer while the
 * mount is up. Returns the mount's result.
 */
static int mount_image(const char *options)
{
    int rc;

    __builtin_memset(&mnt, 0, sizeof(mnt));
    mnt.type = &vfs_vfat_type;
    mnt.dev = &dev;
    mnt.flags = VFS_MS_RDONLY;
    mnt.ns.holder = -1;
    rc = vfs_vfat_type.mount(&mnt, &dev, VFS_MS_RDONLY, options);
    if (rc == 0) {
        vfs_ns_lock(&mnt);
    }
    return rc;
}

/** Drop the root and unmount, when a mount is up. */
static void unmount_image(void)
{
    if (mnt.root) {
        vfs_vfat_type.ops->put(&mnt, mnt.root);
        vfs_vfat_type.ops->unmount(&mnt);
    }
}

#define OPS (vfs_vfat_type.ops)

/**
 * Resolve `path` under the root by a lookup per component. Returns the node,
 * held, which the caller puts; or NULL with the lookup's error in `*err`.
 */
static void *walk(const char *path, int *err)
{
    void *cur = mnt.root;
    char comp[256];

    OPS->hold(&mnt, cur);
    *err = 0;
    while (*path) {
        int n = 0;
        void *next;
        int rc;

        while (*path == '/') {
            path++;
        }
        if (!*path) {
            break;
        }
        while (*path && *path != '/') {
            comp[n++] = *path++;
        }
        comp[n] = '\0';
        rc = OPS->lookup(&mnt, cur, comp, &next);
        OPS->put(&mnt, cur);
        if (rc != 0) {
            *err = rc;
            return 0;
        }
        cur = next;
    }
    return cur;
}

/** Whether `path` resolves under the root; the node `walk` holds is put. */
static int found(const char *path)
{
    int err;
    void *n = walk(path, &err);

    if (n == 0) {
        return 0;
    }
    OPS->put(&mnt, n);
    return 1;
}

/**
 * Read a whole file into `buf`, at most `cap` bytes; the count, or a
 * negative errno, -1 when the open fails.
 */
static int read_all(void *node, unsigned char *buf, uint32_t cap)
{
    void *h;
    int32_t got, total = 0;

    if (OPS->open(&mnt, node, 0, &h) != 0) {
        return -1;
    }
    for (;;) {
        got = OPS->read(&mnt, h, buf + total, cap - (uint32_t)total, (uint64_t)total);
        if (got < 0) {
            OPS->release(&mnt, h);
            return got;
        }
        if (got == 0) {
            break;
        }
        total += got;
    }
    OPS->release(&mnt, h);
    return total;
}

/* The inode numbers `list_dir` collects, `ino_count` of them. */
static uint64_t inos[64];
static int ino_count;

/**
 * Count the entries a directory lists and set `*seen` when `name` is among
 * them. Every inode number listed but those of `.` and `..` goes into
 * `inos`, while it has room. Returns the count, the error that ended the
 * listing, or -1 when the open fails.
 */
static int list_dir(void *dir, const char *name, int *seen)
{
    void *h;
    uint32_t cursor = 0;
    int count = 0;
    int got;
    struct vfs_dirent de;

    *seen = 0;
    if (OPS->open(&mnt, dir, 0, &h) != 0) {
        return -1;
    }
    while ((got = OPS->readdir(&mnt, h, &cursor, &de)) == 1) {
        count++;
        if (streq(de.name, name)) {
            *seen = 1;
        }
        if (ino_count < 64 && !streq(de.name, ".") && !streq(de.name, "..")) {
            inos[ino_count++] = de.ino;
        }
    }
    OPS->release(&mnt, h);
    return got < 0 ? got : count;
}

/** Whether every inode number in `inos` is distinct. */
static int inos_distinct(void)
{
    int i, j;

    for (i = 0; i < ino_count; i++) {
        for (j = i + 1; j < ino_count; j++) {
            if (inos[i] == inos[j]) {
                printf("fat32_hosttest: entries %d and %d share inode %lu of %d listed\n", i, j,
                       (unsigned long)inos[i], ino_count);
                return 0;
            }
        }
    }
    return 1;
}

/**
 * Mount the `--vfs` volume read-only and read it back:
 *
 * - long names, with ASCII case folded, by their aliases too, and the bytes
 *   behind them; a surrogate pair; a bad checksum, whose short name is
 *   shown lower-cased by the case bits; a 0x05 short name; a listing of
 *   fifteen entries, without the label or the deleted entry;
 * - long names no writer produces, which are not names and are shown by
 *   their aliases; and the 58 entries the root, /sub and /many list, whose
 *   inode numbers must be distinct. The walks of the aliases keep their
 *   nodes, so each alias is walked again and put twice;
 * - times: local time read as UTC, hundredths added to the creation
 *   second, and a field out of range reading as 1980-01-01;
 * - the long name across the 4 KiB boundary;
 * - the fragmented file, across its jump, whole and in pieces, and a
 *   second read served by the cache;
 * - the empty file, the owner and mode the mount options give, `..` back
 *   to the root by cluster zero and to a deeper parent, statfs, and the
 *   errors of a missing name and of a file searched as a directory.
 */
static void well_formed_rows(void)
{
    unsigned char buf[2048];
    struct vfs_stat st;
    void *n, *sub, *up;
    int err, seen, count, i, ok;
    static const char crossing[] =
        "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz"
        "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz"
        "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuv.txt";

    load("--vfs");
    check(mount_image("umask=022,uid=7,gid=9") == 0, "the well-formed volume mounts");

    n = walk("/long name with spaces.txt", &err);
    check(n != 0, "a long name is found");
    check(n && read_all(n, buf, sizeof(buf)) == 27 &&
              __builtin_memcmp(buf, "the long-named file's bytes", 27) == 0,
          "and reads its bytes");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/LONG NAME WITH SPACES.TXT", &err);
    check(n != 0, "a long name matches with ASCII case folded");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/longna~1.txt", &err);
    check(n != 0, "the short alias is reachable too");
    if (n) {
        OPS->put(&mnt, n);
    }

    n = walk("/\xF0\x9F\x98\x80.txt", &err);
    check(n != 0, "a surrogate pair becomes one UTF-8 character");
    check(n && read_all(n, buf, sizeof(buf)) == 5 && __builtin_memcmp(buf, "smile", 5) == 0,
          "and the file behind it reads");
    if (n) {
        OPS->put(&mnt, n);
    }

    n = walk("/should-not-appear.txt", &err);
    check(n == 0 && err == -ENOENT, "a long name with a bad checksum is not a name");
    n = walk("/badsum.txt", &err);
    check(n != 0, "its short name is shown, lower-cased by the case bits");
    check(n && read_all(n, buf, sizeof(buf)) == 6 && __builtin_memcmp(buf, "badsum", 6) == 0,
          "and reads");
    if (n) {
        OPS->put(&mnt, n);
    }

    n = walk("/e5file.txt", &err);
    check(n != 0, "a 0x05 short name is reachable by its long name");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/\xCF\x83"
             "5file.txt",
             &err);
    check(n != 0, "and by its short alias, 0xE5 shown as sigma, as code page 437 has it");
    if (n) {
        OPS->put(&mnt, n);
    }
    ino_count = 0;
    count = list_dir(mnt.root, "e5file.txt", &seen);
    check(seen, "the listing shows the long name");
    check(count == 15, "the root lists fifteen entries: no label, no deleted entry");

    check(found("/badord.txt") && list_dir(mnt.root, "BADORD.TXT", &seen) > 0 && seen,
          "a long name with a reserved ordinal bit is shown by its alias");
    check(found("/badattr.txt") && list_dir(mnt.root, "BADATTR.TXT", &seen) > 0 && seen,
          "a long name with a wrong attribute byte is shown by its alias");
    check(found("/badpad.txt") && list_dir(mnt.root, "BADPAD.TXT", &seen) > 0 && seen,
          "a long name with a unit past its terminator is shown by its alias");
    check(found("/lone.txt") && list_dir(mnt.root, "LONE.TXT", &seen) > 0 && seen,
          "a long name with an unpaired surrogate is shown by its alias");
    ino_count = 0;
    list_dir(mnt.root, "", &seen);
    n = walk("/sub", &err);
    if (n) {
        list_dir(n, "", &seen);
        OPS->put(&mnt, n);
    }
    n = walk("/many", &err);
    if (n) {
        list_dir(n, "", &seen);
        OPS->put(&mnt, n);
    }
    check(ino_count == 58 && inos_distinct(),
          "no two of the 58 entries listed share an inode number");

    n = walk("/stamp.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.mtime_sec == 946684798 &&
              st.ctime_sec == 1583323201 && st.ctime_nsec == 500000000,
          "the stamped file reports its creation and modification times");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/baddate.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.mtime_sec == 315532800,
          "a date naming month 13 reads as 1980-01-01");
    if (n) {
        OPS->put(&mnt, n);
    }

    n = walk(crossing, &err);
    check(n != 0, "a long name across the 4 KiB boundary is found");
    check(n && read_all(n, buf, sizeof(buf)) == 8 && __builtin_memcmp(buf, "crossing", 8) == 0,
          "and reads");
    if (n) {
        OPS->put(&mnt, n);
    }

    n = walk("/frag.bin", &err);
    check(n != 0, "the fragmented file is found by its folded name");
    ok = n && read_all(n, buf, sizeof(buf)) == 1536;
    {
        int before = reads_made;

        check(ok && read_all(n, buf, sizeof(buf)) == 1536 && reads_made == before,
              "a second read of the file makes no device read");
    }
    for (i = 0; ok && i < 1536; i++) {
        if (buf[i] != (unsigned char)((i * 7) & 0xFF)) {
            ok = 0;
        }
    }
    check(ok, "and reads every byte across the jump");
    if (n) {
        void *h;

        OPS->open(&mnt, n, 0, &h);
        check(OPS->read(&mnt, h, buf, 100, 1500) == 36, "a read at the tail is cut to the size");
        check(OPS->read(&mnt, h, buf, 10, 1536) == 0, "and a read at the end is empty");
        check(OPS->read(&mnt, h, buf, 4, 1020) == 4 && buf[0] == (unsigned char)((1020 * 7) & 0xFF),
              "a read straddling the jump lands on the right cluster");
        OPS->release(&mnt, h);
        OPS->put(&mnt, n);
    }

    n = walk("/BOOT/EXTRA/EMPTY", &err);
    check(n != 0, "the empty file is found");
    check(n && read_all(n, buf, sizeof(buf)) == 0, "and reads as empty");
    if (n && OPS->getattr(&mnt, n, &st) == 0) {
        check(st.size == 0 && (st.mode & 0777) == 0755 && st.uid == 7 && st.gid == 9,
              "a file reports the mount's owner and the umask's mode");
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    if (OPS->getattr(&mnt, mnt.root, &st) == 0) {
        check((st.mode & 0170000) == 0040000 && (st.mode & 0777) == 0755,
              "a directory reports the umask's mode");
    }

    sub = walk("/sub", &err);
    check(sub != 0, "the subdirectory is found");
    if (sub) {
        check(OPS->lookup(&mnt, sub, "..", &up) == 0 && up == mnt.root, "its .. is the root node");
        if (up) {
            OPS->put(&mnt, up);
        }
        n = walk("/sub/inner.txt", &err);
        check(n != 0 && read_all(n, buf, sizeof(buf)) == 5, "a file inside it reads");
        if (n) {
            OPS->put(&mnt, n);
        }
        OPS->put(&mnt, sub);
    }
    n = walk("/BOOT/EXTRA", &err);
    if (n) {
        void *parent;

        check(OPS->lookup(&mnt, n, "..", &parent) == 0, "a deeper .. resolves");
        if (parent) {
            void *boot = walk("/BOOT", &err);

            check(parent == boot, "to the same node as its parent's own name");
            if (boot) {
                OPS->put(&mnt, boot);
            }
            OPS->put(&mnt, parent);
        }
        OPS->put(&mnt, n);
    }

    {
        struct vfs_statfs sf;

        check(OPS->statfs(&mnt, &sf) == 0 && sf.bsize == 512 && sf.blocks == 8032 && sf.bfree > 0 &&
                  sf.bfree < 8032 && sf.magic == 0x4d44 && sf.namelen == 255,
              "statfs reports the cluster geometry, a free count, vfat's magic and name limit");
    }
    check(walk("/nosuch", &err) == 0 && err == -ENOENT, "a missing name is ENOENT");
    check(walk("/frag.bin/x", &err) == 0 && err == -ENOENT,
          "a file is not searched as a directory");
    unmount_image();
}

/** The time a file was made is its entry's creation time; the root, which has
 * no entry, has none. */
static void birth_rows(void)
{
    struct vfs_stat st;
    void *n;
    int err;

    load("--vfs");
    check(mount_image("") == 0, "the well-formed volume mounts for its creation times");
    n = walk("/stamp.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.btime_known && st.btime_sec == 1583323201 &&
              st.btime_nsec == 500000000,
          "the stamped file says when it was made");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->getattr(&mnt, mnt.root, &st) == 0 && !st.btime_known,
          "the root does not say when it was made");
    unmount_image();
}

/**
 * The default fixture, a valid FAT32 of 8032 clusters, far below the 65525
 * the specification names for formatting, must mount and read. With
 * mirroring off, the second FAT active and the first wrong, the kernel
 * file must read through the second. The reserved high bits of a FAT entry
 * must be masked before the entry is judged.
 */
static void small_and_active_rows(void)
{
    unsigned char buf[64];
    void *n;
    int err;

    load("");
    check(mount_image("") == 0, "a valid FAT32 below 65525 clusters mounts");
    n = walk("/BOOT/GRUB/GRUB.CFG", &err);
    check(n != 0 && read_all(n, buf, sizeof(buf)) == 40 && buf[0] == 'x', "and a file on it reads");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();

    load("--active-second");
    check(mount_image("") == 0, "the active-second volume mounts");
    n = walk("/BOOT/KERNEL", &err);
    check(n != 0, "the kernel file is found");
    if (n) {
        void *h;
        int32_t got;
        static unsigned char big[4096];

        OPS->open(&mnt, n, 0, &h);
        got = OPS->read(&mnt, h, big, sizeof(big), 4 * 512);
        check(got == (int32_t)sizeof(big),
              "and reads through the second FAT, not the first's wrong entries");
        OPS->release(&mnt, h);
        OPS->put(&mnt, n);
    }
    unmount_image();

    load("--unmasked");
    check(mount_image("") == 0, "the unmasked volume mounts");
    n = walk("/BOOT/KERNEL", &err);
    check(n != 0, "the kernel file on the unmasked volume is found");
    if (n) {
        void *h;
        static unsigned char big[4096];

        OPS->open(&mnt, n, 0, &h);
        check(OPS->read(&mnt, h, big, sizeof(big), 8 * 512) == (int32_t)sizeof(big),
              "a chain whose entries carry high bits still reads");
        OPS->release(&mnt, h);
        OPS->put(&mnt, n);
    }
    unmount_image();
}

/**
 * Load the `--vfs` volume, set `width` bytes at `off` of its boot sector to
 * `value`, little-endian, and mount: the mount must fail with `EINVAL` and
 * log "refused: " and `field`.
 */
static void bpb_row(unsigned off, int width, uint32_t value, const char *field)
{
    char want[96];
    int i;

    load("--vfs");
    for (i = 0; i < width; i++) {
        image[off + (unsigned)i] = (unsigned char)(value >> (8 * i));
    }
    if (off == 32) {
        image[19] = 0; /* the 32-bit total counts when the 16-bit one is 0 */
        image[20] = 0;
    }
    bcache_invalidate(&dev);
    last_log[0] = '\0';
    snprintf(want, sizeof(want), "refused: %s", field);
    check(mount_image("") == -EINVAL && streq(last_log, want), field);
    if (!streq(last_log, want)) {
        printf("fat32_hosttest: the log said '%s'\n", last_log);
    }
}

/**
 * Each field of the boot sector the driver checks, when wrong, fails the
 * mount with `EINVAL` and a log line that names it, as does a total of
 * sectors for a cluster count no 28-bit FAT can name; the builder's
 * malformed boot sectors fail it too. A looped directory lists to `EIO` at
 * the volume's bound. A file whose chain leaves the data region reads its
 * sound clusters and fails with `EIO` at the bad link, as does a read past
 * a chain shorter than the file's size. An unknown mount option is
 * `EINVAL`, and a writable mount is accepted.
 */
static void malformed_rows(void)
{
    void *n;
    int err;
    static unsigned char big[8192];

    bpb_row(510, 1, 0, "boot-sector signature");
    bpb_row(22, 2, 1, "not a FAT32 volume");
    bpb_row(36, 4, 0, "not a FAT32 volume");
    bpb_row(17, 2, 512, "not a FAT32 volume");
    bpb_row(42, 2, 1, "not a FAT32 volume");
    bpb_row(11, 2, 1024, "sector size");
    bpb_row(13, 1, 0, "sectors per cluster");
    bpb_row(13, 1, 3, "sectors per cluster");
    bpb_row(13, 1, 128, "sectors per cluster");
    bpb_row(14, 2, 0, "reserved sectors");
    bpb_row(16, 1, 3, "FAT count");
    bpb_row(32, 4, 0, "total sectors");
    bpb_row(32, 4, (uint32_t)dev.sector_count + 1, "total sectors");
    bpb_row(14, 2, 0xFFFF, "FAT regions");
    bpb_row(44, 4, 1, "root cluster");
    bpb_row(44, 4, 0x0FFFFFF0, "root cluster");
    bpb_row(40, 2, 0x0085, "active FAT");
    {
        uint64_t saved = dev.sector_count;

        dev.sector_count = 0xFFFFFFFFu;
        bpb_row(32, 4, 0xFFFFFFF0u, "cluster count");
        dev.sector_count = saved;
    }

    load("--bpb-sector-size");
    check(mount_image("") == -EINVAL, "a 4096-byte sector volume is refused");
    load("--bpb-root-out");
    check(mount_image("") == -EINVAL, "a root cluster past the data region is refused");
    load("--bpb-fat-oversized");
    check(mount_image("") == -EINVAL, "a FAT larger than the volume is refused");
    load("--bpb-overflow");
    check(mount_image("") == -EINVAL, "a reserved count that wraps is refused");

    load("--dir-loop");
    check(mount_image("") == 0, "a volume with a looped directory mounts");
    n = walk("/sub", &err);
    check(n != 0, "the looped directory is found");
    if (n) {
        void *h;
        uint32_t cursor = 0;
        struct vfs_dirent de;
        int got;

        OPS->open(&mnt, n, 0, &h);
        do {
            got = OPS->readdir(&mnt, h, &cursor, &de);
        } while (got == 1);
        check(got == -EIO, "and listing it ends in EIO at the volume's bound, not never");
        OPS->release(&mnt, h);
        OPS->put(&mnt, n);
    }
    n = walk("/sub/outrange.bin", &err);
    check(n != 0, "the file with a link outside the data region is found");
    if (n) {
        void *h;

        OPS->open(&mnt, n, 0, &h);
        check(OPS->read(&mnt, h, big, 512, 0) == 512, "the damaged file reads its sound clusters");
        check(OPS->read(&mnt, h, big, 512, 1024) == -EIO,
              "and a read reaching the cluster outside the data region fails with EIO");
        OPS->release(&mnt, h);
        OPS->put(&mnt, n);
    }
    n = walk("/sub/shortch.bin", &err);
    check(n != 0, "the file with the short chain is found");
    if (n) {
        void *h;

        OPS->open(&mnt, n, 0, &h);
        check(OPS->read(&mnt, h, big, 512, 512) == -EIO,
              "a read past a chain shorter than the size fails with EIO");
        OPS->release(&mnt, h);
        OPS->put(&mnt, n);
    }
    unmount_image();

    load("");
    {
        int rc1 = mount_image("umask=0");
        int rc2;

        unmount_image();
        rc2 = mount_image("nosuch=1");
        if (rc1 != 0 || rc2 != -EINVAL) {
            printf("fat32_hosttest: umask=0 mounted %d, nosuch=1 mounted %d\n", rc1, rc2);
        }
        check(rc1 == 0 && rc2 == -EINVAL, "an unknown option is EINVAL");
    }
    check(vfs_vfat_type.mount(&mnt, &dev, 0, "") == 0, "a writable mount is accepted");
    unmount_image();
}

/* ---- the write half ---- */

extern char *fgets(char *s, int n, void *f);
extern char *strstr(const char *hay, const char *needle);
extern char *strchr(const char *s, int c);
extern int strncmp(const char *a, const char *b, unsigned long n);
extern unsigned long strlen(const char *s);

/**
 * Mount the loaded image read-write with `options`, and take the namespace
 * lock in place of the system call layer. Returns the mount's result.
 */
static int mount_rw(const char *options)
{
    int rc;

    __builtin_memset(&mnt, 0, sizeof(mnt));
    mnt.type = &vfs_vfat_type;
    mnt.dev = &dev;
    mnt.flags = 0;
    mnt.ns.holder = -1;
    rc = vfs_vfat_type.mount(&mnt, &dev, 0, options);
    if (rc == 0) {
        vfs_ns_lock(&mnt);
    }
    return rc;
}

/**
 * Write the image `what` to a file and run `mkfatfixture --check` over it,
 * its output in `out`, at most `cap` bytes. Returns the check's exit
 * status, or -1; exits the test when the file or the check cannot be made.
 */
static int run_check_on(const unsigned char *what, char *out, unsigned long cap)
{
    void *f;

    f = fopen(fix_path("fat32_write.img"), "wb");
    if (!f || fwrite(what, 1, IMG_BYTES, f) != IMG_BYTES) {
        printf("fat32_hosttest: cannot dump the image\n");
        exit(1);
    }
    fclose(f);
    {
        const char *argv[] = {host_tool_path("mkfatfixture"), "--check",
                              fix_path("fat32_write.img"), 0};
        return host_command(argv, 0, 0, out, cap);
    }
}

/** The same checker must give the CLI's exact status and complete output. */
static void checker_equivalence(void)
{
    const char *options[] = {"--fsinfo", "--cross-link", "--no-signature", "--fsinfo"};
    const int expected[] = {0, 1, 1, 0};
    char cli[16384], memory[16384];
    unsigned i;

    for (i = 0; i < sizeof(options) / sizeof(options[0]); i++) {
        int status, repeat;

        load(options[i]);
        devmodel_copy(image_before, image, IMG_BYTES);
        status = run_check_on(image, cli, sizeof(cli));
        repeat = mkfatfixture_check(image, IMG_BYTES, 0, memory, sizeof(memory));
        check(status == expected[i] && repeat == status && streq(cli, memory),
              "the memory checker matches the prepared CLI for valid and malformed volumes");
        repeat = mkfatfixture_check(image, IMG_BYTES, 0, memory, sizeof(memory));
        check(repeat == status && streq(cli, memory), "each checker call has fresh state");
        check(__builtin_memcmp(image, image_before, IMG_BYTES) == 0,
              "the independent checker does not mutate the input volume");
    }
    memory[0] = 'x';
    check(mkfatfixture_check(image, IMG_BYTES, 0, memory, 1) == 2 && !memory[0],
          "output truncation is an error with a bounded terminator");
    check(mkfatfixture_check(0, IMG_BYTES, 0, memory, sizeof(memory)) == 2,
          "a missing nonempty input is refused");
}

/**
 * Run the check over the image the device answers, settled: what a checker
 * sees after a clean end, where every write reached the medium.
 */
static int run_check(char *out, unsigned long cap)
{
    settle();
    return run_check_on(image, out, cap);
}

/**
 * Whether every line of the check's output `out` is a finding the driver's
 * own order may leave behind a crash, or the dirty flag of a mounted
 * volume; anything else is a fault.
 */
static int findings_allowed(const char *out)
{
    const char *p = out;

    while (*p) {
        const char *nl = strstr(p, "\n");
        unsigned long len = nl ? (unsigned long)(nl - p) : strlen(p);

        if (strncmp(p, "check: OK: ", 11) != 0 && strncmp(p, "check: FAIL: ", 13) != 0 &&
            strncmp(p, "check: dirty: ", 14) != 0 && strncmp(p, "check: lost: ", 13) != 0 &&
            strncmp(p, "check: surplus: ", 16) != 0 &&
            strncmp(p, "check: orphan long-name", 23) != 0 &&
            strncmp(p, "check: mirrors differ", 21) != 0 &&
            strncmp(p, "check: fsinfo: ", 15) != 0) {
            return 0;
        }
        p += len + (nl ? 1 : 0);
    }
    return 1;
}

static char check_out[16384];

/**
 * Check that the volume is consistent: no finding at all. With `mounted`,
 * the dirty flag's lines and a FSInfo count are allowed too, since a
 * mounted volume is dirty by design and its FSInfo lags until a sync or
 * the unmount writes it.
 */
static void check_consistent(const char *what, int mounted)
{
    int rc = run_check(check_out, sizeof(check_out));
    int ok;

    if (mounted) {
        const char *p = check_out;

        ok = 1;
        while (*p) {
            const char *nl = strstr(p, "\n");

            if (strncmp(p, "check: OK: ", 11) != 0 && strncmp(p, "check: FAIL: ", 13) != 0 &&
                strncmp(p, "check: dirty: ", 14) != 0 && strncmp(p, "check: fsinfo: ", 15) != 0) {
                ok = 0;
            }
            p += nl ? (unsigned long)(nl - p) + 1 : strlen(p);
        }
    } else {
        ok = rc == 0;
    }
    check(ok, what);
    if (!ok) {
        printf("fat32_hosttest: the check said:\n%s", check_out);
    }
}

/** Create `name`, mode 0644, under `dir`; the node, held, or NULL. */
static void *make_file(void *dir, const char *name)
{
    void *n = 0;

    if (OPS->create(&mnt, dir, name, 0644, &n) != 0) {
        return 0;
    }
    return n;
}

/**
 * Write `n` bytes at `off` through a description. Returns 0, a negative
 * errno, or -1 for a short write or a failed open.
 */
static int write_at(void *node, const void *buf, uint32_t n, uint64_t off)
{
    void *h;
    int32_t got;

    if (OPS->open(&mnt, node, 0, &h) != 0) {
        return -1;
    }
    got = OPS->write(&mnt, h, buf, n, off);
    OPS->release(&mnt, h);
    return got == (int32_t)n ? 0 : (got < 0 ? got : -1);
}

static unsigned char pattern[4096];
static unsigned char back[8192];

/* The names the sequences use, short or, in the matrix's second pass, long:
   every kind of long name is among them, with entries spanning a sector. */
static int long_names;

/** The name for `shortname`: itself, or in the long-name pass its long name. */
static const char *nm(const char *shortname)
{
    static const char *const map[][2] = {
        {"W1.TXT", "write one.txt"},
        {"W2.TXT", "Write Two.txt"},
        {"W3.TXT", "write three, a long name past one entry.txt"},
        {"W6.TXT", "Grow In Place.txt"},
        {"W4.TXT", "truncate me.txt"},
        {"W5.TXT", "unlink me.txt"},
        {"W7.TXT", "unlink me after a sync.txt"},
        {"W8.TXT", "truncate me after a sync.txt"},
        {"D1", "Dir One"},
        {"D2", "Dir Two"},
        {"R1.TXT", "rename one.txt"},
        {"R2.TXT", "rename two.txt"},
        {"R3.TXT", "rename three.txt"},
        {"RD", "Rename Dir"},
        {"RD2", "Rename Dir Two"},
        {"O1.TXT", "over one.txt"},
        {"O2.TXT", "over two.txt"},
        {"MANY", "Many Files"},
    };
    unsigned i;

    if (!long_names) {
        return shortname;
    }
    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (streq(map[i][0], shortname)) {
            return map[i][1];
        }
    }
    return shortname;
}

/** The name of file `i` of the many-files sequence, short or long. */
static const char *nmf(int i)
{
    static char name[40];

    snprintf(name, sizeof(name), long_names ? "file number %02d.txt" : "F%02d", i);
    return name;
}

/** Fill `pattern` with bytes that repeat only every 256. */
static void fill_pattern(void)
{
    unsigned i;

    for (i = 0; i < sizeof(pattern); i++) {
        pattern[i] = (unsigned char)((i * 13 + 7) & 0xFF);
    }
}

/**
 * Create a file and write five bytes. This and the sequences after it are
 * the matrix's: each stands alone on a fresh volume and returns 0 or the
 * first error.
 */
static int seq_create_write(void)
{
    void *n = make_file(mnt.root, nm("W1.TXT"));
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, "hello", 5, 0);
    OPS->put(&mnt, n);
    return rc;
}

/** Write 1200 bytes in two calls, across a cluster. */
static int seq_extend(void)
{
    void *n = make_file(mnt.root, nm("W2.TXT"));
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 600, 0);
    if (rc == 0) {
        rc = write_at(n, pattern + 600, 600, 600);
    }
    OPS->put(&mnt, n);
    return rc;
}

/** Write 10 bytes, then 10 more at 2000, leaving a gap of zeros. */
static int seq_past_end(void)
{
    void *n = make_file(mnt.root, nm("W3.TXT"));
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 10, 0);
    if (rc == 0) {
        rc = write_at(n, pattern + 10, 10, 2000);
    }
    OPS->put(&mnt, n);
    return rc;
}

/**
 * Make two writes into one cluster: the second grows the size over bytes
 * that are junk on the disk until the data reaches it.
 */
static int seq_grow_in_place(void)
{
    void *n = make_file(mnt.root, nm("W6.TXT"));
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 100, 0);
    if (rc == 0) {
        rc = write_at(n, pattern + 100, 100, 100);
    }
    OPS->put(&mnt, n);
    return rc;
}

/** Make twenty files in a new directory, which grows past its first cluster. */
static int seq_many_files(void)
{
    void *d;
    int i, rc = OPS->mkdir(&mnt, mnt.root, nm("MANY"), 0755);

    if (rc != 0) {
        return rc;
    }
    if (OPS->lookup(&mnt, mnt.root, nm("MANY"), &d) != 0) {
        return -1;
    }
    for (i = 0; i < 20 && rc == 0; i++) {
        void *n;

        rc = OPS->create(&mnt, d, nmf(i), 0644, &n);
        if (rc == 0) {
            rc = write_at(n, "f", 1, 0);
            OPS->put(&mnt, n);
        }
    }
    OPS->put(&mnt, d);
    return rc;
}

/**
 * Write 2010 bytes, then truncate to 700, grow to 1000 inside the last
 * cluster and to 2600 across a cluster, cut to 0, and grow to 1500.
 */
static int seq_truncate(void)
{
    void *n = make_file(mnt.root, nm("W4.TXT"));
    void *h;
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 2010, 0);
    if (rc == 0 && OPS->open(&mnt, n, 0, &h) == 0) {
        rc = OPS->truncate(&mnt, h, 700, 1);
        if (rc == 0) {
            rc = OPS->truncate(&mnt, h, 1000, 1);
        }
        if (rc == 0) {
            rc = OPS->truncate(&mnt, h, 2600, 1);
        }
        if (rc == 0) {
            rc = OPS->truncate(&mnt, h, 0, 1);
        }
        if (rc == 0) {
            rc = OPS->truncate(&mnt, h, 1500, 1);
        }
        OPS->release(&mnt, h);
    }
    OPS->put(&mnt, n);
    return rc;
}

/** Write 1000 bytes to a new file and unlink it. */
static int seq_unlink(void)
{
    void *n = make_file(mnt.root, nm("W5.TXT"));
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 1000, 0);
    OPS->put(&mnt, n);
    if (rc == 0) {
        rc = OPS->unlink(&mnt, mnt.root, nm("W5.TXT"));
    }
    return rc;
}

/**
 * Unlink a file already on the medium. Its name and its chain are durable
 * before the unlink, so the flush `free_chain` begins with is all that
 * keeps a crash from leaving the name over a freed chain. `seq_unlink`
 * follows its file's own creation, whose size and first cluster are still
 * pending in the block the unlink rewrites, and there no order of the two
 * can show a name over a freed chain; rmdir flushes before it frees.
 */
static int seq_unlink_synced(void)
{
    void *n = make_file(mnt.root, nm("W7.TXT"));
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 1000, 0);
    if (rc == 0) {
        rc = OPS->fsync(&mnt, n);
    }
    OPS->put(&mnt, n);
    if (rc == 0) {
        rc = OPS->unlink(&mnt, mnt.root, nm("W7.TXT"));
    }
    return rc;
}

/**
 * Cut a file already on the medium to part of its chain. Its size and its
 * chain are durable before the truncate, so the flush between the shorter
 * size and the cut is all that keeps a crash from leaving the old size
 * over a chain that ends early. `seq_truncate` follows its file's own
 * write, whose size is still pending in the block the truncate rewrites,
 * and there no order of the two can show the old size over the cut chain.
 */
static int seq_truncate_synced(void)
{
    void *n = make_file(mnt.root, nm("W8.TXT"));
    void *h;
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 2010, 0);
    if (rc == 0) {
        rc = OPS->fsync(&mnt, n);
    }
    if (rc == 0 && OPS->open(&mnt, n, 0, &h) == 0) {
        rc = OPS->truncate(&mnt, h, 700, 1);
        OPS->release(&mnt, h);
    }
    OPS->put(&mnt, n);
    return rc;
}

/** Make D1 and D1/D2, then remove both. */
static int seq_mkdir_rmdir(void)
{
    void *d;
    int rc = OPS->mkdir(&mnt, mnt.root, nm("D1"), 0755);

    if (rc != 0) {
        return rc;
    }
    if (OPS->lookup(&mnt, mnt.root, nm("D1"), &d) != 0) {
        return -1;
    }
    rc = OPS->mkdir(&mnt, d, nm("D2"), 0755);
    if (rc == 0) {
        rc = OPS->rmdir(&mnt, d, nm("D2"));
    }
    OPS->put(&mnt, d);
    if (rc == 0) {
        rc = OPS->rmdir(&mnt, mnt.root, nm("D1"));
    }
    return rc;
}

/**
 * Write 700 bytes to a new file and rename it in the root, then into /BOOT;
 * make a directory and move it into /BOOT as well.
 */
static int seq_rename(void)
{
    void *n = make_file(mnt.root, nm("R1.TXT"));
    void *boot;
    int rc;

    if (!n) {
        return -1;
    }
    rc = write_at(n, pattern, 700, 0);
    OPS->put(&mnt, n);
    if (rc == 0) {
        rc = OPS->rename(&mnt, mnt.root, nm("R1.TXT"), mnt.root, nm("R2.TXT"));
    }
    if (rc == 0 && OPS->lookup(&mnt, mnt.root, "BOOT", &boot) == 0) {
        rc = OPS->rename(&mnt, mnt.root, nm("R2.TXT"), boot, nm("R3.TXT"));
        if (rc == 0) {
            rc = OPS->mkdir(&mnt, mnt.root, nm("RD"), 0755);
        }
        if (rc == 0) {
            rc = OPS->rename(&mnt, mnt.root, nm("RD"), boot, nm("RD2"));
        }
        OPS->put(&mnt, boot);
    }
    return rc;
}

/** Write two files and rename the first over the second. */
static int seq_rename_over(void)
{
    void *a = make_file(mnt.root, nm("O1.TXT"));
    void *b = a ? make_file(mnt.root, nm("O2.TXT")) : 0;
    int rc = a && b ? 0 : -1;

    if (rc == 0) {
        rc = write_at(a, "one", 3, 0);
    }
    if (rc == 0) {
        rc = write_at(b, "two", 3, 0);
    }
    if (a) {
        OPS->put(&mnt, a);
    }
    if (b) {
        OPS->put(&mnt, b);
    }
    if (rc == 0) {
        rc = OPS->rename(&mnt, mnt.root, nm("O1.TXT"), mnt.root, nm("O2.TXT"));
    }
    return rc;
}

struct sequence {
    const char *name;
    int (*run)(void);
};

static const struct sequence sequences[] = {
    {"create and write", seq_create_write},
    {"extend across a cluster", seq_extend},
    {"write past the end", seq_past_end},
    {"grow in place", seq_grow_in_place},
    {"truncate", seq_truncate},
    {"unlink", seq_unlink},
    {"mkdir and rmdir", seq_mkdir_rmdir},
    {"rename", seq_rename},
    {"rename over", seq_rename_over},
    {"many files", seq_many_files},
    {"unlink after a sync", seq_unlink_synced},
    {"truncate after a sync", seq_truncate_synced},
};

/**
 * Read the crash state back from the dump: the cache's dirty buffers go
 * into the image the dump replaces, so nothing of them survives.
 */
static void load_dump(void)
{
    void *f;

    stop_after = -1;
    model.stopped = 0;
    bcache_sync(&dev);
    f = fopen(fix_path("fat32_write.img"), "rb");
    if (!f || fread(image, 1, IMG_BYTES, f) != IMG_BYTES) {
        printf("fat32_hosttest: cannot read the dump back\n");
        exit(1);
    }
    fclose(f);
    bcache_invalidate(&dev);
    devmodel_load(&model);
}

/**
 * Make `what` the device's whole state, medium and all, for a mount over a
 * crash state. What the cache still holds of the stopped run drains into
 * the image about to be replaced, so that the cache is empty for the
 * snapshot.
 */
static void load_snapshot(const unsigned char *what)
{
    stop_after = -1;
    model.stopped = 0;
    bcache_sync(&dev);
    if (bcache_invalidate(&dev) != 0) {
        printf("fat32_hosttest: the cache did not empty for a snapshot\n");
        exit(1);
    }
    devmodel_copy(image, what, IMG_BYTES);
    devmodel_load(&model);
}

/**
 * The content oracle: whether, after a stop, every file a data sequence
 * writes reads, within its published size, either the bytes written to it
 * or zeros, and nothing else. The truncate sequence's file may hold any of
 * its sizes, and one grown by truncation reads zeros past what it kept.
 */
static int oracle_ok(void)
{
    static const char *const names[] = {"W1.TXT", "W2.TXT", "W3.TXT", "W6.TXT", "W4.TXT"};
    int f, i, err;

    for (f = 0; f < 5; f++) {
        void *n;

        if (OPS->lookup(&mnt, mnt.root, nm(names[f]), &n) != 0) {
            n = 0;
            err = -ENOENT;
        }
        int got, zeros = 1, written = 1;

        if (!n) {
            continue;
        }
        got = read_all(n, back, sizeof(back));
        OPS->put(&mnt, n);
        if (got < 0) {
            return 0;
        }
        for (i = 0; i < got; i++) {
            unsigned char want;

            if (f == 0) {
                want = i < 5 ? (unsigned char)"hello"[i] : 0;
            } else if (f == 2) {
                want = i < 10 ? pattern[i] : (i >= 2000 ? pattern[10 + i - 2000] : 0);
            } else if (f == 4 && got == 1500) {
                want = 0;
            } else if (f == 4 && (got == 1000 || got == 2600)) {
                want = i < 700 ? pattern[i] : 0;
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
            printf("fat32_hosttest: %s holds bytes nobody wrote (%d bytes)\n", nm(names[f]), got);
            return 0;
        }
    }
    return 1;
}

/**
 * Run `mkfatfixture --check --list` over the image, for the long names it
 * shows, its output in `out`. Returns the check's exit status, or -1;
 * exits the test when the file or the check cannot be made.
 */
static int run_check_list(char *out, unsigned long cap)
{
    void *f;

    f = fopen(fix_path("fat32_write.img"), "wb");
    if (!f || fwrite(image, 1, IMG_BYTES, f) != IMG_BYTES) {
        exit(1);
    }
    fclose(f);
    {
        const char *argv[] = {host_tool_path("mkfatfixture"), "--check",
                              fix_path("fat32_write.img"), "--list", 0};
        return host_command(argv, 0, 0, out, cap);
    }
}

/* Compare the driver's completed long names with the independent reader. */
static void long_names_mtools(void)
{
    {
        char out[32768];
        const char *boot[] = {host_tool_path("mdir"), "-i", fix_path("fat32_write.img"), "::/BOOT",
                              0};
        const char *root[] = {host_tool_path("mdir"), "-i", fix_path("fat32_write.img"), "::/", 0};
        char *alias, *name, *end;
        int status = host_command(boot, 0, 0, out, sizeof out);
        check(status == 0 && strstr(out, "moved name.txt") != 0,
              "mtools lists the long name this driver wrote");
        status = host_command(root, 0, 0, out, sizeof out);
        alias = strstr(out, "LONGNA~2 TXT");
        name = alias ? strstr(alias, "longname1.txt") : 0;
        end = alias ? strchr(alias, '\n') : 0;
        check(status == 0 && name != 0 && (end == 0 || name < end),
              "and the alias this driver gave beside it");
    }
}

/** The mode rule of a chmod on other umasks than the fixture's mount has,
 * judged by `fat_mode_change`, which both drivers' `setattr` call. */
static void mode_rows(void)
{
    int ro = 2;

    check(fat_mode_change(077, 0755, &ro) == 0 && ro == 0,
          "under umask=077 a mode of 0755 is cut to the mount's 0700, as on Linux");
    check(fat_mode_change(077, 0555, &ro) == 0 && ro == 1,
          "and 0555 to 0500, which sets the read-only attribute");
    check(fat_mode_change(0, 0755, &ro) == -EPERM, "under umask=0 one write bit of three is EPERM");
    check(fat_mode_change(0222, 0555, &ro) == 0 && ro == -1,
          "a umask that allows no write bit leaves the attribute alone");
    check(fat_mode_change(022, 04755, &ro) == -EPERM, "a set-user-ID bit is EPERM");
}

/**
 * Long names of every kind, written and read back by name and by alias,
 * listed by the check and by mtools; the names that fail with `EINVAL`,
 * `EEXIST` and `ENAMETOOLONG`; renames with long names, in place at the
 * same count of entries and moved otherwise; an unlinked long name, whose
 * entries are freed; a rename of an open file across directories, after
 * which the description writes at the new place and the new name reaches
 * the node the file had, as its advisory locks need
 * (rach2/sys/fs/lock.Readme.md); and the attributes a volume can store.
 */
static void long_rows(void)
{
    struct vfs_stat st;
    void *n, *h, *boot;
    int err, i;
    static char name[300];

    fill_pattern();
    load("--junk");
    check(mount_rw("") == 0, "a writable mount for the long-name rows");
    n = make_file(mnt.root, "Long Name One.txt");
    check(n && write_at(n, pattern, 700, 0) == 0, "a long name with spaces and case is created");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(found("/Long Name One.txt"), "and found by its long name");
    n = walk("/long name one.txt", &err);
    check(n != 0, "with case folded");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/LONGNA~1.TXT", &err);
    check(n != 0 && read_all(n, back, sizeof(back)) == 700 &&
              __builtin_memcmp(back, pattern, 700) == 0,
          "and by its alias, reading the bytes written");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(make_file(mnt.root, "longname1.txt") != 0 && make_file(mnt.root, "longname2.txt") != 0,
          "two names whose alias base is taken");
    check(found("/LONGNA~2.TXT") && found("/LONGNA~3.TXT"),
          "take the next numbers, as mtools numbered them");
    n = make_file(mnt.root, "Mixed.txt");
    check(n != 0 && found("/MIXED~1.TXT"), "a name of mixed case takes an alias");
    n = make_file(mnt.root, "a.b.c");
    check(n != 0 && found("/AB~1.C"), "two dots take an alias");
    n = make_file(mnt.root, "\xc3\xa9t\xc3\xa9.txt");
    check(n != 0 && found("/\xc3\xa9t\xc3\xa9.txt") && found("/\xc3\x89T\xc3\x89~1.TXT"),
          "a name outside ASCII is stored in UTF-16 and read back, its alias in code page 437");
    for (i = 0; i < 200; i++) {
        name[i] = (char)('a' + i % 26);
    }
    name[200] = '\0';
    n = make_file(mnt.root, name);
    check(n != 0 && write_at(n, "long", 4, 0) == 0,
          "a name of two hundred characters, sixteen entries, is created");
    if (n) {
        OPS->put(&mnt, n);
    }
    {
        static char path[300];

        path[0] = '/';
        __builtin_memcpy(path + 1, name, 201);
        n = walk(path, &err);
        check(n != 0 && read_all(n, back, sizeof(back)) == 4, "and read back by it");
        if (!n) {
            printf("fat32_hosttest: the long name's lookup said %d\n", err);
        }
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->create(&mnt, mnt.root, "bad:name.txt", 0644, &n) == -EINVAL &&
              OPS->create(&mnt, mnt.root, "trailing.", 0644, &n) == -EINVAL &&
              OPS->create(&mnt, mnt.root, "trailing ", 0644, &n) == -EINVAL &&
              OPS->create(&mnt, mnt.root, "..", 0644, &n) == -EINVAL,
          "a name FAT cannot store is EINVAL");
    check(OPS->create(&mnt, mnt.root, "twice.txt", 0644, &n) == 0 &&
              OPS->create(&mnt, mnt.root, "twice.txt", 0644, &n) == -EEXIST &&
              OPS->mkdir(&mnt, mnt.root, "twice.txt", 0755) == -EEXIST,
          "a second create or a mkdir of an existing name is EEXIST");
    OPS->put(&mnt, n);
    name[255] = 'a';
    name[256] = '\0';
    for (i = 200; i < 255; i++) {
        name[i] = 'b';
    }
    check(OPS->create(&mnt, mnt.root, name, 0644, &n) == -ENAMETOOLONG,
          "and one past 255 units is ENAMETOOLONG");
    check_consistent("the volume is consistent with the long names on it", 1);
    run_check_list(check_out, sizeof(check_out));
    check(strstr(check_out, "long Long Name One.txt") != 0 &&
              strstr(check_out, "long longname1.txt") != 0 &&
              strstr(check_out, "long \xc3\xa9t\xc3\xa9.txt") != 0,
          "the check lists the long names");

    check(OPS->rename(&mnt, mnt.root, "Long Name One.txt", mnt.root, "Long Name Two.txt") == 0 &&
              found("/Long Name Two.txt") && walk("/Long Name One.txt", &err) == 0,
          "a long name renamed in place");
    check(OPS->rename(&mnt, mnt.root, "Long Name Two.txt", mnt.root, "SHORT.TXT") == 0 &&
              found("/SHORT.TXT"),
          "a long name renamed to a short one");
    check(OPS->unlink(&mnt, mnt.root, "longname2.txt") == 0 && walk("/longname2.txt", &err) == 0,
          "a long name unlinked");
    check_consistent("the volume is consistent after the long renames and the unlink", 1);

    n = walk("/SHORT.TXT", &err);
    boot = walk("/BOOT", &err);
    check(n && boot && OPS->open(&mnt, n, 0, &h) == 0, "an open file to rename");
    check(OPS->rename(&mnt, mnt.root, "SHORT.TXT", boot, "moved name.txt") == 0,
          "renamed across directories while open");
    {
        void *renamed = walk("/BOOT/moved name.txt", &err);

        check(renamed && renamed == n, "the new name of a held file reaches the node it had");
        if (renamed) {
            OPS->put(&mnt, renamed);
        }
    }
    check(OPS->write(&mnt, h, pattern, 900, 700) == 900, "and written through its description");
    OPS->release(&mnt, h);
    if (n) {
        OPS->put(&mnt, n);
    }
    if (boot) {
        OPS->put(&mnt, boot);
    }
    n = walk("/BOOT/moved name.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.size == 1600,
          "the new name has the size the write gave it");
    if (n) {
        OPS->put(&mnt, n);
    }
    check_consistent("the volume is consistent after the open file's rename", 1);

    n = walk("/BOOT/moved name.txt", &err);
    check(n != 0, "the file for the attribute rows");
    if (n) {
        st.mode = 0555;
        check(OPS->setattr(&mnt, n, VFS_SET_MODE, &st) == 0 && OPS->getattr(&mnt, n, &st) == 0 &&
                  (st.mode & 0777) == 0555,
              "clearing the write bits sets the read-only attribute");
        st.mode = 0755;
        check(OPS->setattr(&mnt, n, VFS_SET_MODE, &st) == 0 && OPS->getattr(&mnt, n, &st) == 0 &&
                  (st.mode & 0777) == 0755,
              "and setting them clears it");
        st.mode = 0700;
        check(OPS->setattr(&mnt, n, VFS_SET_MODE, &st) == -EPERM,
              "a mode change outside the write bits is EPERM");
        mode_rows();
        st.uid = 5;
        check(OPS->setattr(&mnt, n, VFS_SET_UID, &st) == -EPERM, "an owner change is EPERM");
        st.size = 3;
        check(OPS->setattr(&mnt, n, VFS_SET_SIZE, &st) == -EPERM,
              "a field the call does not store is EPERM, not silence");
        {
            struct vfs_stat before;

            check(OPS->getattr(&mnt, n, &before) == 0 && write_at(n, pattern, 100, 0) == 0 &&
                      OPS->getattr(&mnt, n, &st) == 0 && st.ctime_sec == before.ctime_sec &&
                      st.ctime_nsec == before.ctime_nsec,
                  "a write leaves the creation time, hundredths included, alone");
        }
        st.mtime_sec = 946684800;
        st.atime_sec = 1000000000;
        check(OPS->setattr(&mnt, n, VFS_SET_MTIME | VFS_SET_ATIME, &st) == 0 &&
                  OPS->getattr(&mnt, n, &st) == 0 && st.mtime_sec == 946684800 &&
                  st.atime_sec == 1000000000 - 1000000000 % 86400,
              "the times are stored to FAT's resolution");
        OPS->put(&mnt, n);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "the clean unmount");
    unmount_image();
    check_consistent("the volume is consistent and clean after the long-name rows", 0);
    long_names_mtools();
}

/**
 * The count of free entries in the first FAT, read from the image, which
 * the driver's free count must agree with; 0xffffffff when statfs fails.
 */
static uint32_t free_in_fat(void)
{
    uint32_t bps = image[11] | ((uint32_t)image[12] << 8);
    uint32_t reserved = image[14] | ((uint32_t)image[15] << 8);
    uint32_t fat = reserved * bps;
    struct vfs_statfs sf;
    uint32_t c;
    uint32_t n = 0;

    if (OPS->statfs(&mnt, &sf) != 0) {
        return 0xffffffffu;
    }
    for (c = 2; c < sf.blocks + 2; c++) {
        uint32_t off = fat + c * 4;
        uint32_t v = image[off] | ((uint32_t)image[off + 1] << 8) |
                     ((uint32_t)image[off + 2] << 16) | ((uint32_t)image[off + 3] << 24);

        if ((v & 0x0fffffffu) == 0) {
            n++;
        }
    }
    return n;
}

/**
 * The directory tree under rename: a directory cannot move into itself,
 * and a held directory follows its move, so that a setattr through the
 * held node writes the entry where it now is, as a later mount reads it
 * from the disk. The walks are told of the move while no lookup of the
 * directory's `..` can run, and of no rename that leaves its parent.
 */
static void tree_rows(void)
{
    void *a = 0, *b = 0, *c = 0, *up = 0;
    struct vfs_stat st;

    load("--junk");
    check(mount_rw("") == 0, "a writable mount for the tree rows");
    check(OPS->mkdir(&mnt, mnt.root, "A", 0755) == 0 && OPS->lookup(&mnt, mnt.root, "A", &a) == 0 &&
              OPS->mkdir(&mnt, a, "B", 0755) == 0 && OPS->lookup(&mnt, a, "B", &b) == 0,
          "a tree A/B");
    check(OPS->rename(&mnt, mnt.root, "A", b, "X") == -EINVAL,
          "a directory renamed under itself is EINVAL");
    check(OPS->rename(&mnt, mnt.root, "A", a, "X") == -EINVAL, "and into itself");
    dir_moves = 0;
    check(OPS->rename(&mnt, a, "B", a, "a longer name") == 0 &&
              OPS->rename(&mnt, a, "a longer name", a, "B") == 0 && dir_moves == 0,
          "a directory renamed within its parent has not moved");
    check(OPS->rename(&mnt, a, "B", mnt.root, "C") == 0, "a held directory is renamed away");
    check(dir_moves == 1, "and the walks are told once, under the lock of the names");
    check(OPS->lookup(&mnt, b, "..", &up) == 0 && up == mnt.root, "its .. is its new parent");
    if (up) {
        OPS->put(&mnt, up);
    }
    st.mode = 0555;
    check(OPS->setattr(&mnt, b, VFS_SET_MODE, &st) == 0, "and set through its held node");
    if (b) {
        OPS->put(&mnt, b);
    }
    if (a) {
        OPS->put(&mnt, a);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the tree walks clean", 0);
    check(mount_image("") == 0 && OPS->lookup(&mnt, mnt.root, "C", &c) == 0 &&
              OPS->getattr(&mnt, c, &st) == 0 && (st.mode & 0222) == 0,
          "which wrote the entry where it now is");
    if (c) {
        OPS->put(&mnt, c);
    }
    unmount_image();
}

/**
 * renameat2's RENAME_EXCHANGE, as Linux's vfat makes it: two files in two
 * directories swap the files their names reach, a held node follows its file, a
 * directory swapped with a file across directories moves with its `..`
 * rewritten, of which the walks are told, a directory swapped below itself is
 * EINVAL, and so is RENAME_WHITEOUT; a later mount reads every name where the
 * exchanges put it, and the volume walks clean.
 */
static void exchange_rows(void)
{
    void *a = 0, *f = 0, *g = 0, *n = 0;
    unsigned char buf[16];
    struct vfs_stat st;
    int err;

    load("--junk");
    check(mount_rw("") == 0, "a writable mount for the exchange rows");
    check(OPS->rename_flags != 0, "vfat has rename_flags");
    if (!OPS->rename_flags) {
        unmount_image();
        return;
    }
    check(OPS->mkdir(&mnt, mnt.root, "A", 0755) == 0 && OPS->lookup(&mnt, mnt.root, "A", &a) == 0,
          "a directory A");
    f = make_file(mnt.root, "ONE.TXT");
    g = a ? make_file(a, "Second Name.txt") : 0;
    check(f && g && write_at(f, "one", 3, 0) == 0 && write_at(g, "second", 6, 0) == 0,
          "a file in the root and one in A");
    check(OPS->mkdir(&mnt, mnt.root, "D", 0755) == 0, "a directory D in the root");
    dir_moves = 0;
    check(OPS->rename_flags(&mnt, mnt.root, "ONE.TXT", a, "Second Name.txt", VFS_RENAME_EXCHANGE) ==
              0,
          "two files in two directories are exchanged");
    check(OPS->lookup(&mnt, mnt.root, "ONE.TXT", &n) == 0 && n == g,
          "the root's name reaches the held node of the file from A");
    if (n) {
        OPS->put(&mnt, n);
        n = 0;
    }
    check(OPS->lookup(&mnt, a, "Second Name.txt", &n) == 0 && n == f &&
              read_all(n, buf, sizeof(buf)) == 3 && __builtin_memcmp(buf, "one", 3) == 0,
          "and A's name the file from the root, with its bytes");
    if (n) {
        OPS->put(&mnt, n);
        n = 0;
    }
    check(OPS->rename_flags(&mnt, mnt.root, "D", a, "Second Name.txt", VFS_RENAME_EXCHANGE) == 0,
          "a directory and a file across directories are exchanged");
    check(dir_moves == 1, "and the walks are told of the directory and not of the files before");
    check(OPS->rename_flags(&mnt, mnt.root, "A", a, "Second Name.txt", VFS_RENAME_EXCHANGE) ==
              -EINVAL,
          "a directory exchanged below itself is EINVAL");
    check(OPS->rename_flags(&mnt, mnt.root, "ONE.TXT", mnt.root, "D", VFS_RENAME_WHITEOUT) ==
              -EINVAL,
          "RENAME_WHITEOUT is EINVAL, as on Linux's vfat");
    if (f) {
        OPS->put(&mnt, f);
    }
    if (g) {
        OPS->put(&mnt, g);
    }
    if (a) {
        OPS->put(&mnt, a);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "the exchanges' clean unmount");
    unmount_image();
    check_consistent("and the exchanged tree walks clean", 0);
    check(mount_image("") == 0, "the volume mounts again");
    n = walk("/ONE.TXT", &err);
    check(n && read_all(n, buf, sizeof(buf)) == 6 && __builtin_memcmp(buf, "second", 6) == 0,
          "ONE.TXT has the bytes of the file from A");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/D", &err);
    check(n && read_all(n, buf, sizeof(buf)) == 3 && __builtin_memcmp(buf, "one", 3) == 0,
          "D is the file from the root");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/A/Second Name.txt", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && (st.mode & 0170000u) == 0040000u,
          "A's name is the directory D, whose .. the walk found to be A");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
}

/* The exchange of the undo rows: D1 in the root and D2 in A, two
   directories whose exchange writes both short entries and both `..`
   entries; the nodes are held from `exchange_setup` to `exchange_teardown`,
   and `xdot1` and `xdot2` keep the `..` entries as they stood before. */
static void *xa, *xd1, *xd2;
static uint64_t xdot1_at, xdot2_at, xino1, xino2;
static unsigned char xdot1[32], xdot2[32];

/** The byte offset in the image of the `..` entry of the directory whose
 * chain starts at cluster `first`. */
static uint64_t dotdot_at(uint32_t first)
{
    uint64_t bps = image[11] | ((uint32_t)image[12] << 8);
    uint64_t reserved = image[14] | ((uint32_t)image[15] << 8);
    uint64_t data = reserved + (uint64_t)image[16] * get32(image + 36);

    return (data + (uint64_t)(first - 2) * image[13]) * bps + 32;
}

/** Whether the cache holds the 32 bytes `want` at byte `off` of the volume. */
static int cached_is(uint64_t off, const unsigned char *want)
{
    unsigned char got[32];

    return bcache_copy_cached(&dev, off / BCACHE_BLOCK_BYTES, (uint32_t)(off % BCACHE_BLOCK_BYTES),
                              got, 32) == 1 &&
           __builtin_memcmp(got, want, 32) == 0;
}

/** Load a volume, mount it and make the undo rows' directories, with every
 * write on the medium; 0, or -1 when a step fails. A filler of two cache
 * blocks before D2 puts its `..` in a block of its own, away from the
 * directories the exchange's lookups read. */
static int exchange_setup(void)
{
    static unsigned char filler[2 * BCACHE_BLOCK_BYTES];
    struct vfs_stat st1, st2;
    void *f;

    xa = xd1 = xd2 = 0;
    load("--junk");
    if (mount_rw("") != 0) {
        return -1;
    }
    if (OPS->mkdir(&mnt, mnt.root, "A", 0755) != 0 || OPS->lookup(&mnt, mnt.root, "A", &xa) != 0 ||
        OPS->mkdir(&mnt, mnt.root, "D1", 0755) != 0 ||
        OPS->lookup(&mnt, mnt.root, "D1", &xd1) != 0) {
        return -1;
    }
    f = make_file(mnt.root, "FILLER.BIN");
    if (!f || write_at(f, filler, sizeof(filler), 0) != 0) {
        return -1;
    }
    OPS->put(&mnt, f);
    if (OPS->mkdir(&mnt, xa, "D2", 0755) != 0 || OPS->lookup(&mnt, xa, "D2", &xd2) != 0 ||
        OPS->getattr(&mnt, xd1, &st1) != 0 || OPS->getattr(&mnt, xd2, &st2) != 0) {
        return -1;
    }
    bcache_sync(&dev);
    settle();
    xino1 = st1.ino;
    xino2 = st2.ino;
    xdot1_at = dotdot_at((uint32_t)st1.ino);
    xdot2_at = dotdot_at((uint32_t)st2.ino);
    __builtin_memcpy(xdot1, image + xdot1_at, 32);
    __builtin_memcpy(xdot2, image + xdot2_at, 32);
    return 0;
}

/** Put the undo rows' nodes and unmount. */
static void exchange_teardown(void)
{
    void **held[3];
    int i;

    held[0] = &xd1;
    held[1] = &xd2;
    held[2] = &xa;
    for (i = 0; i < 3; i++) {
        if (*held[i]) {
            OPS->put(&mnt, *held[i]);
            *held[i] = 0;
        }
    }
    bcache_sync(&dev);
    if (mnt.root) {
        OPS->put(&mnt, mnt.root);
        OPS->unmount(&mnt);
        mnt.root = 0;
    }
}

/** Whether the names of the undo rows reach the directories they named. */
static int exchange_names_kept(void)
{
    void *n1 = 0, *n2 = 0;
    int ok = OPS->lookup(&mnt, mnt.root, "D1", &n1) == 0 && n1 == xd1 &&
             OPS->lookup(&mnt, xa, "D2", &n2) == 0 && n2 == xd2;

    if (n1) {
        OPS->put(&mnt, n1);
    }
    if (n2) {
        OPS->put(&mnt, n2);
    }
    return ok;
}

/** Whether the names of the undo rows reach the directories they named and
 * the cache holds both `..` entries as they were. */
static int exchange_unchanged(void)
{
    return exchange_names_kept() && cached_is(xdot1_at, xdot1) && cached_is(xdot2_at, xdot2);
}

/** The inode number of the node `path` names on the mount, or 0 when the
 * walk or its getattr fails. */
static uint64_t ino_at(const char *path)
{
    struct vfs_stat st;
    int err;
    void *n = walk(path, &err);
    uint64_t ino = 0;

    if (n && OPS->getattr(&mnt, n, &st) == 0) {
        ino = st.ino;
    }
    if (n) {
        OPS->put(&mnt, n);
    }
    return ino;
}

/**
 * Whether the medium, after the undo rows' teardown, which syncs, has both
 * `..` entries as they were and, mounted again from it alone, each name on
 * its own directory: what a failed exchange must leave on the disk, not
 * only in the cache. The cache is emptied first, which clears the device's
 * failed write, so that the mount reads the medium.
 */
static int exchange_on_medium(void)
{
    int ok;

    settle();
    if (__builtin_memcmp(image + xdot1_at, xdot1, 32) != 0 ||
        __builtin_memcmp(image + xdot2_at, xdot2, 32) != 0 || bcache_invalidate(&dev) != 0 ||
        mount_image("") != 0) {
        return 0;
    }
    ok = ino_at("/D1") == xino1 && ino_at("/A/D2") == xino2;
    unmount_image();
    mnt.root = 0;
    return ok;
}

/**
 * The undo of a failed RENAME_EXCHANGE, as Linux's `vfat_rename_exchange`
 * restores what it changed: the exchange of two directories across parents
 * is counted in writes and barriers, then made to fail at each write and at
 * each barrier in turn, and each time it must fail with every name reaching
 * its directory and both `..` entries as they were in the cache, and, once
 * a sync has run, on the medium mounted again (`exchange_on_medium`). An
 * exchange whose `..` block cannot be read fails with -EIO before it writes
 * anything.
 */
static void exchange_undo_rows(void)
{
    int writes, barriers, k, rc, failed;
    char what[160];

    if (exchange_setup() != 0) {
        check(0, "the undo rows' directories");
        exchange_teardown();
        return;
    }
    writes = writes_made;
    barriers = model.barriers;
    rc = OPS->rename_flags(&mnt, mnt.root, "D1", xa, "D2", VFS_RENAME_EXCHANGE);
    writes = writes_made - writes;
    barriers = model.barriers - barriers;
    check(rc == 0 && writes >= 4 && barriers >= 1,
          "an exchange of two directories across parents writes four places and flushes");
    exchange_teardown();
    for (k = 1; k <= writes; k++) {
        if (exchange_setup() != 0) {
            check(0, "the undo rows' directories for a failed write");
            exchange_teardown();
            return;
        }
        faults_fired = 0;
        write_fail_in = k;
        rc = OPS->rename_flags(&mnt, mnt.root, "D1", xa, "D2", VFS_RENAME_EXCHANGE);
        write_fail_in = 0;
        snprintf(what, sizeof(what),
                 "an exchange whose write %d of %d fails fails with every name as it was", k,
                 writes);
        check(rc != 0 && faults_fired == 1 && exchange_unchanged(), what);
        exchange_teardown();
        snprintf(what, sizeof(what),
                 "and after a sync every name and both `..` entries of the medium are as they "
                 "were (write %d)",
                 k);
        check(exchange_on_medium(), what);
    }
    for (k = 1; k <= barriers; k++) {
        if (exchange_setup() != 0) {
            check(0, "the undo rows' directories for a failed barrier");
            exchange_teardown();
            return;
        }
        model.fail_barrier = model.barriers + k;
        rc = OPS->rename_flags(&mnt, mnt.root, "D1", xa, "D2", VFS_RENAME_EXCHANGE);
        failed = model.failed;
        model.fail_barrier = 0;
        snprintf(what, sizeof(what),
                 "an exchange whose barrier %d of %d fails fails with every name as it was", k,
                 barriers);
        check(rc != 0 && failed && exchange_unchanged(), what);
        exchange_teardown();
        snprintf(what, sizeof(what),
                 "and after a sync every name and both `..` entries of the medium are as they "
                 "were (barrier %d)",
                 k);
        check(exchange_on_medium(), what);
    }
    if (exchange_setup() != 0) {
        check(0, "the undo rows' directories for a failed read");
        exchange_teardown();
        return;
    }
    bcache_forget(&dev, xdot2_at / BCACHE_BLOCK_BYTES);
    faults_fired = 0;
    writes = writes_made;
    fault_read_lba = (int64_t)(xdot2_at / 512);
    rc = OPS->rename_flags(&mnt, mnt.root, "D1", xa, "D2", VFS_RENAME_EXCHANGE);
    fault_read_lba = -1;
    check(rc == -EIO && faults_fired == 1 && writes_made == writes,
          "an exchange whose `..` block cannot be read fails with EIO and writes nothing");
    settle();
    check(exchange_names_kept() && __builtin_memcmp(image + xdot1_at, xdot1, 32) == 0 &&
              __builtin_memcmp(image + xdot2_at, xdot2, 32) == 0,
          "and every name and both `..` entries are as they were");
    exchange_teardown();
}

/**
 * The exchange of the undo rows on an image that stands on another device,
 * as a FAT image on a loop device stands on the volume of its file: each
 * read and write of the image holds three blocks of the device under it at
 * once (`through_loop`), which leaves the exchange one block of the
 * `BCACHE_HOLD_MAX` a process may hold. The `..` block of D2 is dropped from
 * the cache first, so that a read goes down too. The exchange must succeed
 * without a panic of the hold rules, with each name on the other's
 * directory.
 */
static void exchange_loop_row(void)
{
    void *n1 = 0, *n2 = 0;
    int rc;

    if (exchange_setup() != 0) {
        check(0, "the loop row's directories");
        exchange_teardown();
        return;
    }
    bcache_forget(&dev, xdot2_at / BCACHE_BLOCK_BYTES);
    dev.backing = &under;
    loop_holds = BCACHE_HOLD_MAX - 1;
    loop_calls = 0;
    rc = OPS->rename_flags(&mnt, mnt.root, "D1", xa, "D2", VFS_RENAME_EXCHANGE);
    loop_holds = 0;
    dev.backing = 0;
    check(rc == 0 && loop_calls >= 5,
          "an exchange of two directories across parents on a device over another, which "
          "holds three of its blocks in each request, holds one block at a time");
    check(OPS->lookup(&mnt, mnt.root, "D1", &n1) == 0 && n1 == xd2 &&
              OPS->lookup(&mnt, xa, "D2", &n2) == 0 && n2 == xd1,
          "and each name reaches the other's directory");
    if (n1) {
        OPS->put(&mnt, n1);
    }
    if (n2) {
        OPS->put(&mnt, n2);
    }
    exchange_teardown();
    check(bcache_invalidate(&under) == 0, "the device under the image is let go");
}

/**
 * The uncache of an O_DIRECT transfer: once a file's bytes are on the
 * medium, `uncache` drops their blocks from the buffer cache, so that the
 * next read of them goes to the device, as Linux's FAT reads O_DIRECT
 * around the page cache.
 */
static void uncache_rows(void)
{
    void *f = 0, *h = 0;
    int before;

    load("--junk");
    check(mount_rw("") == 0, "a writable mount for the uncache rows");
    check(OPS->uncache != 0, "vfat has uncache");
    fill_pattern();
    f = make_file(mnt.root, "DIRECT.BIN");
    check(f && write_at(f, pattern, sizeof(pattern), 0) == 0 && OPS->open(&mnt, f, 0, &h) == 0 &&
              OPS->fsync(&mnt, h) == 0,
          "a file written and synced");
    if (h && OPS->uncache) {
        check(OPS->read(&mnt, h, back, sizeof(pattern), 0) == (int32_t)sizeof(pattern), "its read");
        before = reads_made;
        check(OPS->read(&mnt, h, back, sizeof(pattern), 0) == (int32_t)sizeof(pattern) &&
                  reads_made == before,
              "a second read is the cache's");
        OPS->uncache(&mnt, h, 0, sizeof(pattern));
        check(OPS->read(&mnt, h, back, sizeof(pattern), 0) == (int32_t)sizeof(pattern) &&
                  reads_made > before && __builtin_memcmp(back, pattern, sizeof(pattern)) == 0,
              "a read after the uncache goes to the device for the same bytes");
    }
    if (h) {
        OPS->release(&mnt, h);
    }
    if (f) {
        OPS->put(&mnt, f);
    }
    unmount_image();
}

/* ---- two mounts at once ---- */

/* A second volume on a device of its own, read and written in place. The
   first write after `interleave` is set stands for a write in flight, during
   which the kernel may run another process: the same operation on the first
   mount by `proc_b` runs inside it, under that mount's namespace lock. */
static process_t proc_b;
static unsigned char image_b[IMG_BYTES];
static struct vfs_mount mnt_b;
enum { NOTHING, CREATE, MKDIR, RENAME };
static int interleave; /* the operation to run inside the next write */
static int interleaved;
static char first_name[64];

/** Read `count` sectors at `lba` of the second volume. */
static int img_b_read(block_device_t *d, uint64_t lba, uint32_t count, void *buf)
{
    (void)d;
    __builtin_memcpy(buf, image_b + lba * 512, (unsigned long)count * 512);
    return 0;
}

/**
 * Write `count` sectors at `lba` of the second volume. When `interleave`
 * names an operation, first run it once on the first mount as `proc_b`,
 * under that mount's namespace lock, with the new name in `first_name`,
 * and count it in `interleaved` when it succeeds.
 */
static int img_b_write(block_device_t *d, uint64_t lba, uint32_t count, const void *buf)
{
    void *n = 0;
    int op = interleave, rc;

    (void)d;
    if (op != NOTHING) {
        interleave = NOTHING;
        snprintf(first_name, sizeof(first_name), "Made On The First Mount %d.txt", interleaved + 1);
        cpu_table[0].current = &proc_b;
        vfs_ns_lock(&mnt);
        if (op == CREATE) {
            rc = OPS->create(&mnt, mnt.root, first_name, 0644, &n);
            if (rc == 0) {
                OPS->put(&mnt, n);
            }
        } else if (op == MKDIR) {
            rc = OPS->mkdir(&mnt, mnt.root, first_name, 0755);
        } else {
            rc = OPS->rename(&mnt, mnt.root, "plain.txt", mnt.root, first_name);
        }
        if (rc == 0) {
            interleaved++;
        }
        vfs_ns_unlock(&mnt);
        cpu_table[0].current = &proc_a;
    }
    __builtin_memcpy(image_b + lba * 512, buf, (unsigned long)count * 512);
    return 0;
}

static block_device_t dev_b = {.sector_size = 512,
                               .sector_count = 8192u,
                               .flags = BLOCK_FAULT_SAFE,
                               .read = img_b_read,
                               .write = img_b_write};

/** Whether `name` is in the root of `m`. */
static int in_root(struct vfs_mount *m, const char *name)
{
    void *n;

    if (OPS->lookup(m, m->root, name, &n) != 0) {
        return 0;
    }
    OPS->put(m, n);
    return 1;
}

/**
 * A create, a mkdir and a rename on the second mount, each with the same
 * operation on the first inside its first device write, after the new name
 * is prepared and before it is written. Each mount must write the name it
 * was given.
 */
static void interleaved_rows(void)
{
    void *n = 0;
    int before;

    load("--junk");
    __builtin_memcpy(image_b, image, IMG_BYTES);
    proc_b.pid = 2;
    check(mount_rw("") == 0, "a writable first mount for the interleaved rows");
    vfs_ns_unlock(&mnt);
    __builtin_memset(&mnt_b, 0, sizeof(mnt_b));
    mnt_b.type = &vfs_vfat_type;
    mnt_b.dev = &dev_b;
    mnt_b.ns.holder = -1;
    check(vfs_vfat_type.mount(&mnt_b, &dev_b, 0, "") == 0, "and a second on a device of its own");
    vfs_ns_lock(&mnt_b);
    interleaved = 0;

    interleave = CREATE;
    check(OPS->create(&mnt_b, mnt_b.root, "Created On The Second Mount.txt", 0644, &n) == 0 &&
              interleaved == 1,
          "a create on the second mount with one on the first inside it");
    if (n) {
        OPS->put(&mnt_b, n);
    }
    check(in_root(&mnt_b, "Created On The Second Mount.txt") && !in_root(&mnt_b, first_name) &&
              in_root(&mnt, first_name),
          "the create writes its own name, and the first mount its own");

    interleave = MKDIR;
    check(OPS->mkdir(&mnt_b, mnt_b.root, "Directory On The Second Mount", 0755) == 0 &&
              interleaved == 2,
          "a mkdir with one inside it");
    check(in_root(&mnt_b, "Directory On The Second Mount") && !in_root(&mnt_b, first_name) &&
              in_root(&mnt, first_name),
          "the mkdir writes its own name");

    n = 0;
    check(OPS->create(&mnt_b, mnt_b.root, "plain.txt", 0644, &n) == 0, "a short name to rename");
    if (n) {
        OPS->put(&mnt_b, n);
    }
    n = 0;
    vfs_ns_lock(&mnt);
    check(OPS->create(&mnt, mnt.root, "plain.txt", 0644, &n) == 0, "and one on the first mount");
    if (n) {
        OPS->put(&mnt, n);
    }
    vfs_ns_unlock(&mnt);
    before = interleaved;
    interleave = RENAME;
    check(OPS->rename(&mnt_b, mnt_b.root, "plain.txt", mnt_b.root,
                      "Renamed On The Second Mount.txt") == 0 &&
              interleaved == before + 1,
          "a rename with one inside it");
    check(in_root(&mnt_b, "Renamed On The Second Mount.txt") && !in_root(&mnt_b, "plain.txt") &&
              !in_root(&mnt_b, first_name) && in_root(&mnt, first_name),
          "the rename writes its own name");

    interleave = NOTHING;
    check(OPS->prepare_unmount(&mnt_b) == 0, "the second mount's clean unmount");
    OPS->put(&mnt_b, mnt_b.root);
    OPS->unmount(&mnt_b);
    bcache_sync(&dev_b);
    check(bcache_invalidate(&dev_b) == 0, "and the cache keeps none of its blocks");
    vfs_ns_lock(&mnt);
    check(OPS->prepare_unmount(&mnt) == 0, "the first mount's clean unmount");
    unmount_image();
    check_consistent("and the first volume walks clean", 0);
}

/**
 * A dirty volume at mount: clean, repaired, or mounted read-only. A
 * consistent one mounts writable and its clean unmount clears the flag; a
 * surplus tail, orphan long-name entries and a lagging mirror are repaired;
 * a cross-link, a surplus tail that is another file's chain, and a file of
 * size zero with a cluster mount read-only with the image untouched, and a
 * write to them is `EROFS`. A wrong FSInfo count is not used: the driver
 * counts the FAT, and the clean unmount rewrites FSInfo.
 */
static void dirty_rows(void)
{
    void *n;
    int err;

    load("--dirty");
    check(mount_rw("") == 0 && !(mnt.flags & VFS_MS_RDONLY),
          "a dirty but consistent volume mounts writable");
    check(OPS->prepare_unmount(&mnt) == 0 && (image[65] & 1) == 0,
          "and its clean unmount clears the flag");
    unmount_image();
    check_consistent("after which the walk calls it clean", 0);

    load("--dirty-surplus");
    check(mount_rw("") == 0 && !(mnt.flags & VFS_MS_RDONLY),
          "a surplus tail is repaired and the volume mounts writable");
    {
        struct vfs_statfs sf;

        check(OPS->statfs(&mnt, &sf) == 0 && sf.bfree == free_in_fat(),
              "the free count after the repair is the FAT's, freed tail included");
    }
    n = walk("/BOOT/GRUB/GRUB.CFG", &err);
    check(n && read_all(n, back, sizeof(back)) == 40 && back[0] == 'x',
          "the file the tail hung off reads");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the walk finds no surplus and no lost cluster", 0);

    load("--dirty-orphan");
    check(mount_rw("") == 0 && !(mnt.flags & VFS_MS_RDONLY),
          "orphan long-name entries are freed and the volume mounts writable");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the walk finds no orphan", 0);

    load("--dirty-mirror");
    check(mount_rw("") == 0 && !(mnt.flags & VFS_MS_RDONLY),
          "a lagging mirror is rewritten and the volume mounts writable");
    check(OPS->prepare_unmount(&mnt) == 0, "its clean unmount");
    unmount_image();
    check_consistent("and the mirrors agree", 0);

    load("--dirty-cross");
    __builtin_memcpy(image_before, image, sizeof(image));
    check(mount_rw("") == 0 && (mnt.flags & VFS_MS_RDONLY),
          "a cross-linked volume mounts read-only");
    check(__builtin_memcmp(image_before, image, sizeof(image)) == 0, "with the image untouched");
    n = walk("/BOOT/GRUB/GRUB.CFG", &err);
    check(n && read_all(n, back, sizeof(back)) == 40, "and still reads");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->create(&mnt, mnt.root, "NO.TXT", 0644, &n) == -EROFS, "and refuses a write");
    unmount_image();

    load("--dirty-surplus-cross");
    __builtin_memcpy(image_before, image, sizeof(image));
    check(mount_rw("") == 0 && (mnt.flags & VFS_MS_RDONLY),
          "a surplus tail that is another file's chain is a cross-link, not a repair");
    check(__builtin_memcmp(image_before, image, sizeof(image)) == 0, "and the image is untouched");
    n = walk("/BOOT/GRUB/GRUB.CFG", &err);
    check(n && read_all(n, back, sizeof(back)) == 40 && back[0] == 'x',
          "the file the tail ran into still reads");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    check((image[65] & 1) == 1, "with its dirty flag left set");

    load("--dirty-empty-chain");
    __builtin_memcpy(image_before, image, sizeof(image));
    check(mount_rw("") == 0 && (mnt.flags & VFS_MS_RDONLY),
          "a file of size zero with a cluster mounts read-only");
    check(__builtin_memcmp(image_before, image, sizeof(image)) == 0,
          "and its chain is not freed under the entry");
    unmount_image();

    load("--fsinfo-wrong");
    {
        struct vfs_statfs sf;

        check(mount_rw("") == 0 && OPS->statfs(&mnt, &sf) == 0 && sf.bfree != 12345,
              "a wrong FSInfo count is not what statfs reports");
        check(OPS->prepare_unmount(&mnt) == 0, "the clean unmount rewrites FSInfo");
        unmount_image();
        check_consistent("and the walk finds the count right", 0);
    }
}

/**
 * Check what the two sequences on a file its `fsync` put on the medium
 * left: the unlinked file is gone, and the truncated one reads its first
 * 700 bytes.
 */
static void synced_rows_left(void)
{
    struct vfs_stat st;
    void *n;
    int err;

    check(walk("/W7.TXT", &err) == 0 && err == -ENOENT, "the file unlinked after a sync is gone");
    n = walk("/W8.TXT", &err);
    check(n && OPS->getattr(&mnt, n, &st) == 0 && st.size == 700 &&
              read_all(n, back, sizeof(back)) == 700 && __builtin_memcmp(back, pattern, 700) == 0,
          "the file truncated after a sync reads back its first 700 bytes");
    if (n) {
        OPS->put(&mnt, n);
    }
}

/** A directory removed while a node holds it: its name goes and its clusters
 * stay until the last put, meanwhile nothing is found, listed or made in it,
 * and its `..` is the directory it was in. */
static void held_dir_row(void)
{
    struct vfs_statfs sf, sf2;
    struct vfs_dirent de;
    uint32_t cursor = 0;
    void *d, *up = 0, *n = 0;
    int err, back;

    check(OPS->mkdir(&mnt, mnt.root, "HELD", 0755) == 0, "a directory to hold");
    d = walk("/HELD", &err);
    check(d && OPS->statfs(&mnt, &sf) == 0 && OPS->rmdir(&mnt, mnt.root, "HELD") == 0,
          "rmdir of a held directory");
    check(walk("/HELD", &err) == 0 && err == -ENOENT, "which no lookup finds");
    check(OPS->statfs(&mnt, &sf2) == 0 && sf2.bfree == sf.bfree,
          "its cluster stays until the last put");
    if (!d) {
        return;
    }
    check(OPS->lookup(&mnt, d, "X", &n) == -ENOENT &&
              OPS->readdir(&mnt, d, &cursor, &de) == -ENOENT,
          "nothing is found or listed in a removed directory");
    check(OPS->create(&mnt, d, "X", 0644, &n) == -ENOENT &&
              OPS->mkdir(&mnt, d, "Y", 0755) == -ENOENT,
          "and nothing is made there");
    check(OPS->lookup(&mnt, d, "..", &up) == 0 && up == mnt.root, "its .. is where it was");
    if (up) {
        OPS->put(&mnt, up);
    }
    OPS->put(&mnt, d);
    back = OPS->statfs(&mnt, &sf2) == 0 && sf2.bfree == sf.bfree + 1;
    check(back, "and its cluster goes at the last put");
    check_consistent("the volume is consistent after the removed directory's last put", 1);
}

/** A directory whose node a child's `..` made: a change of its attributes
 * reaches its own entry, not the child's cluster. */
static void dotdot_node_row(void)
{
    struct vfs_stat st;
    void *d, *up = 0;
    int err, ok;

    check(OPS->mkdir(&mnt, mnt.root, "UPPER", 0755) == 0, "a directory with a child");
    d = walk("/UPPER", &err);
    check(d && OPS->mkdir(&mnt, d, "LOWER", 0755) == 0, "the child");
    if (d) {
        OPS->put(&mnt, d);
    }
    d = walk("/UPPER/LOWER", &err);
    check(d && OPS->lookup(&mnt, d, "..", &up) == 0, "the parent by the child's ..");
    if (d) {
        OPS->put(&mnt, d);
    }
    __builtin_memset(&st, 0, sizeof(st));
    st.mode = 0555;
    check(up && OPS->setattr(&mnt, up, VFS_SET_MODE, &st) == 0, "a chmod of that parent");
    if (up) {
        OPS->put(&mnt, up);
    }
    d = walk("/UPPER", &err);
    ok = d && OPS->getattr(&mnt, d, &st) == 0 && (st.mode & 0222) == 0;
    check(ok, "is in the parent's own entry");
    st.mode = 0755;
    check(d && OPS->setattr(&mnt, d, VFS_SET_MODE, &st) == 0 && OPS->rmdir(&mnt, d, "LOWER") == 0,
          "the child goes");
    if (d) {
        OPS->put(&mnt, d);
    }
    check(OPS->rmdir(&mnt, mnt.root, "UPPER") == 0, "and the parent");
}

/**
 * On the `--junk` volume, run every sequence in turn with the volume
 * consistent after each, and check what they left; then an unlinked open
 * file, kept until its last close; a rename over an open file; an rmdir of
 * a held and of a full directory; `ENOSPC` decided before anything is
 * written; and the clean unmount, which clears the flags and writes
 * FSInfo, with mtools reading what was written where it is installed.
 */
static void write_rows(void)
{
    struct vfs_stat st;
    struct vfs_statfs sf, sf2;
    void *n, *h, *d, *up, *boot;
    int err, i, ok;
    static unsigned char big[512 * 1024];

    fill_pattern();
    load("--junk");
    check(mount_rw("") == 0, "a writable mount of the FSInfo volume");
    check(image[65] == 0, "the boot-sector dirty flag is clear before the first write");

    for (i = 0; i < (int)(sizeof(sequences) / sizeof(sequences[0])); i++) {
        char what[120];

        snprintf(what, sizeof(what), "the sequence '%s' runs", sequences[i].name);
        check(sequences[i].run() == 0, what);
        snprintf(what, sizeof(what), "the volume is consistent after '%s'", sequences[i].name);
        check_consistent(what, 1);
    }
    check((image[65] & 1) == 1, "the boot-sector dirty flag is set by the first write");

    n = walk("/W1.TXT", &err);
    check(n && read_all(n, back, sizeof(back)) == 5 && __builtin_memcmp(back, "hello", 5) == 0,
          "the created file reads back");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/W2.TXT", &err);
    check(n && read_all(n, back, sizeof(back)) == 1200 &&
              __builtin_memcmp(back, pattern, 1200) == 0,
          "the file extended across a cluster reads back");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(walk("/R1.TXT", &err) == 0 && walk("/R2.TXT", &err) == 0,
          "the renamed file is gone from its old names");
    n = walk("/W3.TXT", &err);
    ok = n && read_all(n, back, sizeof(back)) == 2010 && __builtin_memcmp(back, pattern, 10) == 0 &&
         __builtin_memcmp(back + 2000, pattern + 10, 10) == 0;
    for (i = 10; ok && i < 2000; i++) {
        if (back[i] != 0) {
            ok = 0;
        }
    }
    check(ok, "a write past the end reads zeros between");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk("/W4.TXT", &err);
    ok = n && OPS->getattr(&mnt, n, &st) == 0 && st.size == 1500 &&
         read_all(n, back, sizeof(back)) == 1500;
    for (i = 0; ok && i < 1500; i++) {
        if (back[i] != 0) {
            ok = 0;
        }
    }
    check(ok, "a file truncated to zero and grown reads zeros");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(walk("/W5.TXT", &err) == 0 && err == -ENOENT, "the unlinked file is gone");
    n = walk("/W6.TXT", &err);
    check(n && read_all(n, back, sizeof(back)) == 200 && __builtin_memcmp(back, pattern, 200) == 0,
          "the file grown in place reads back");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(walk("/D1", &err) == 0 && err == -ENOENT, "the removed directory is gone");
    synced_rows_left();
    {
        int seen, count;

        d = walk("/MANY", &err);
        ino_count = 0;
        count = d ? list_dir(d, "F19", &seen) : -1;
        check(count == 22 && seen, "the directory grown past its cluster lists its twenty files");
        if (d) {
            OPS->put(&mnt, d);
        }
    }
    n = walk("/BOOT/R3.TXT", &err);
    check(n && read_all(n, back, sizeof(back)) == 700 && __builtin_memcmp(back, pattern, 700) == 0,
          "the file renamed across directories reads back");
    if (n) {
        OPS->put(&mnt, n);
    }
    d = walk("/BOOT/RD2", &err);
    boot = walk("/BOOT", &err);
    check(d && boot && OPS->lookup(&mnt, d, "..", &up) == 0 && up == boot,
          "the moved directory's .. is its new parent");
    if (d && boot) {
        OPS->put(&mnt, up);
    }
    if (d) {
        OPS->put(&mnt, d);
    }
    if (boot) {
        OPS->put(&mnt, boot);
    }
    n = walk("/O2.TXT", &err);
    check(n && read_all(n, back, sizeof(back)) == 3 && __builtin_memcmp(back, "one", 3) == 0,
          "a rename over a file replaces it");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(walk("/O1.TXT", &err) == 0, "and the source name is gone");

    n = make_file(mnt.root, "OPEN.TXT");
    check(n && write_at(n, "open", 4, 0) == 0 && OPS->open(&mnt, n, 0, &h) == 0, "an open file");
    check(OPS->statfs(&mnt, &sf) == 0, "the free count before an unlink");
    check(OPS->unlink(&mnt, mnt.root, "OPEN.TXT") == 0, "unlink of the open file");
    check(walk("/OPEN.TXT", &err) == 0, "which no lookup finds");
    check(OPS->read(&mnt, h, back, 4, 0) == 4 && __builtin_memcmp(back, "open", 4) == 0,
          "while the description still reads it");
    check(OPS->write(&mnt, h, "more", 4, 4) == 4 && OPS->read(&mnt, h, back, 8, 0) == 8,
          "and writes it");
    check(OPS->statfs(&mnt, &sf2) == 0 && sf2.bfree == sf.bfree,
          "its clusters stay until the last close");
    OPS->release(&mnt, h);
    OPS->put(&mnt, n);
    check(OPS->statfs(&mnt, &sf2) == 0 && sf2.bfree == sf.bfree + 1, "and go at the last close");
    check_consistent("the volume is consistent after the unlinked file's last close", 1);

    n = walk("/O2.TXT", &err);
    check(n && OPS->open(&mnt, n, 0, &h) == 0, "a description on a file about to be replaced");
    d = make_file(mnt.root, "O3.TXT");
    check(d && write_at(d, "three", 5, 0) == 0, "the replacing file");
    if (d) {
        OPS->put(&mnt, d);
    }
    check(OPS->rename(&mnt, mnt.root, "O3.TXT", mnt.root, "O2.TXT") == 0,
          "rename over the open file");
    check(OPS->read(&mnt, h, back, 3, 0) == 3 && __builtin_memcmp(back, "one", 3) == 0,
          "the old description keeps the file it opened");
    OPS->release(&mnt, h);
    OPS->put(&mnt, n);
    n = walk("/O2.TXT", &err);
    check(n && read_all(n, back, sizeof(back)) == 5 && __builtin_memcmp(back, "three", 5) == 0,
          "and the name reads the new file");
    if (n) {
        OPS->put(&mnt, n);
    }
    check_consistent("the volume is consistent after the replacing rename", 1);

    held_dir_row();
    dotdot_node_row();
    check(OPS->rmdir(&mnt, mnt.root, "BOOT") == -ENOTEMPTY,
          "rmdir of a full directory is ENOTEMPTY");

    n = make_file(mnt.root, "BIG.BIN");
    check(OPS->statfs(&mnt, &sf) == 0, "the free count before a full write");
    check(n && write_at(n, big, sizeof(big), 0) == 0, "half a megabyte is written");
    {
        int before = writes_made;

        check(n && write_at(n, big, sizeof(big), 8 * 1024 * 1024) == -ENOSPC &&
                  writes_made == before,
              "a write past the volume's room is ENOSPC, with no sector written");
    }
    ok = n && OPS->getattr(&mnt, n, &st) == 0 && st.size == sizeof(big);
    check(ok, "and the file keeps the size it had");
    if (n) {
        OPS->put(&mnt, n);
    }
    check(OPS->statfs(&mnt, &sf2) == 0 && sf2.bfree + sizeof(big) / 512 == sf.bfree,
          "the free count is what the successful write took");
    check_consistent("the volume is consistent after ENOSPC", 1);

    check(OPS->prepare_unmount(&mnt) == 0, "prepare_unmount");
    check((image[65] & 1) == 0, "the boot-sector dirty flag is clear after it");
    unmount_image();
    check_consistent("the volume is consistent and clean after the unmount", 0);
    {
        char out[32768];
        const char *copy[] = {
            host_tool_path("mcopy"),      "-n", "-i", fix_path("fat32_write.img"), "::/BOOT/R3.TXT",
            fix_path("fat32_mtools.out"), 0};
        const char *list[] = {host_tool_path("mdir"), "-i", fix_path("fat32_write.img"), "::/BOOT",
                              0};
        void *f;
        unsigned long got;

        check(host_command(copy, 0, 0, 0, 0) == 0, "mtools copies a file this driver wrote");
        f = fopen(fix_path("fat32_mtools.out"), "rb");
        got = f ? fread(back, 1, sizeof(back), f) : 0;
        if (f)
            fclose(f);
        check(got == 700 && __builtin_memcmp(back, pattern, 700) == 0,
              "with the bytes this driver wrote");
        check(host_command(list, 0, 0, out, sizeof out) == 0 && strstr(out, "RD2") != 0,
              "and lists the directory this driver moved");
    }
}

/** How many of the `pending` writes a state keeps, as a row names it. */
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
 * Judge the states one stop of sequence `i` can leave: the walk of each,
 * and the oracle where the sequence has one. Every state is taken before
 * any is loaded, since loading one settles the model's pending writes.
 */
static void judge_stop(int i, const char *stage)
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

        if (mkfatfixture_check(snaps[keep], IMG_BYTES, 0, check_out, sizeof(check_out)) > 1 ||
            check_out[0] == '\0') {
            check(0, "the check ran over the state and said something");
        }
        load_snapshot(snaps[keep]);
        if (i < 5) {
            snprintf(what, sizeof(what),
                     "'%s' %s, %s of the pending writes kept, reads only "
                     "what was written",
                     sequences[i].name, stage, name);
            if (mount_image("") == 0) {
                check(oracle_ok(), what);
                unmount_image();
            } else {
                check(0, what);
            }
        }
        snprintf(what, sizeof(what),
                 "'%s' %s, %s of the pending writes kept, leaves a consistent volume",
                 sequences[i].name, stage, name);
        check(findings_allowed(check_out), what);
        if (!findings_allowed(check_out)) {
            printf("fat32_hosttest: the check said:\n%s", check_out);
        }
    }
}

/* The volume of a pass of the matrix: 512-byte clusters, whose data blocks are
   shared between files, or 4 KiB clusters, which are each one file's. */
static const char *matrix_fixture = "--junk";

/**
 * One pass of the interruption matrix: every sequence stopped after each
 * of its writes, and at each stop the states the medium can be in, with
 * none, the newest one, two, and so on, or all of the writes pending since
 * the driver's last barrier, each judged by the walk and, for the data
 * sequences, by the content oracle. A barrier the driver leaves out widens
 * what is pending at the stops after it, and one of the states then shows
 * the write that should have waited. Then each barrier of the sequence is
 * made to fail, the driver's answer whatever it is, and the medium is
 * judged with the older half of what was pending at it; and the
 * machine is stopped at each of the four writes after the failure and the
 * states judged again, since what the driver does to undo a failed step
 * has an order of its own.
 */
static void matrix_pass(void)
{
    int i, k, total = 0;

    for (i = 0; i < (int)(sizeof(sequences) / sizeof(sequences[0])); i++) {
        int n, barriers, b;

        load(matrix_fixture);
        stop_after = -1;
        writes_made = 0;
        if (mount_rw("") != 0) {
            check(0, "the matrix's volume mounts");
            return;
        }
        sequences[i].run();
        n = writes_made;
        OPS->put(&mnt, mnt.root);
        OPS->unmount(&mnt);
        barriers = model.barriers;
        for (k = 1; k <= n; k++) {
            char stage[60];

            load(matrix_fixture);
            writes_made = 0;
            stop_after = k;
            if (mount_rw("") != 0) {
                check(0, "the matrix's volume mounts again");
                stop_after = -1;
                return;
            }
            sequences[i].run();
            OPS->put(&mnt, mnt.root);
            OPS->unmount(&mnt);
            snprintf(stage, sizeof(stage), "stopped after write %d of %d", k, n);
            judge_stop(i, stage);
            total++;
        }
        for (b = 1; b <= barriers; b++) {
            char what[200];
            int failed_at, j;

            load(matrix_fixture);
            writes_made = 0;
            stop_after = -1;
            model.fail_barrier = b;
            if (mount_rw("") != 0) {
                check(0, "the matrix's volume mounts for a failing barrier");
                model.fail_barrier = 0;
                return;
            }
            sequences[i].run();
            OPS->put(&mnt, mnt.root);
            OPS->unmount(&mnt);
            model.fail_barrier = 0;
            check(model.failed, "the barrier failed as asked");
            failed_at = model.failed_at;
            devmodel_snapshot(&model, DEVMODEL_PENDING_MAX, snap);
            check(mkfatfixture_check(snap, IMG_BYTES, 0, check_out, sizeof(check_out)) <= 1,
                  "the independent snapshot checker completed");
            snprintf(what, sizeof(what),
                     "'%s' with barrier %d of %d failed leaves a consistent volume",
                     sequences[i].name, b, barriers);
            check(findings_allowed(check_out), what);
            if (!findings_allowed(check_out)) {
                printf("fat32_hosttest: the check said:\n%s", check_out);
            }
            total++;
            for (j = 0; j <= 3; j++) {
                load(matrix_fixture);
                writes_made = 0;
                stop_after = failed_at + j;
                model.fail_barrier = b;
                if (mount_rw("") != 0) {
                    check(0, "the matrix's volume mounts for a failing barrier and a stop");
                    model.fail_barrier = 0;
                    stop_after = -1;
                    return;
                }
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
    printf("fat32_hosttest: %d stops walked with %s names\n", total, long_names ? "long" : "short");
}

/**
 * The contract of a sync: a file written and then synced, through `fsync`
 * (`how` 0), the mount's `sync` (1) or the unmount (2), is on the medium
 * the moment the call returns, so that a crash right after, one that keeps
 * nothing of what was still pending, keeps the file. A sync that does not
 * reach the medium passes every other row, since the cache answers the
 * reads.
 */
static void durability_row(int how, const char *what)
{
    void *n;
    int err, rc = -1;

    load("--junk");
    if (mount_rw("") != 0) {
        check(0, "the durability row's volume mounts");
        return;
    }
    n = make_file(mnt.root, nm("D1.TXT"));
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
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
    devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, snap);
    load_snapshot(snap);
    if (mount_image("") != 0) {
        check(0, "the medium after the sync mounts");
        return;
    }
    n = walk(nm("/D1.TXT"), &err);
    check(n != 0 && read_all(n, back, sizeof(back)) == 3000 &&
              __builtin_memcmp(back, pattern, 3000) == 0,
          "and the file is on the medium with its bytes, nothing pending kept");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
}

/** Run `durability_row` for `fsync`, `sync` and the unmount. */
static void durability_rows(void)
{
    fill_pattern();
    durability_row(0, "a file is written and fsynced");
    durability_row(1, "a file is written and the volume synced");
    durability_row(2, "a file is written and the volume unmounted");
}

/**
 * Grow, by one cluster, the file `n` (`how` 0, a write; 1, a truncate) or
 * the directory `n` (2, by creating files in it until it takes a cluster or
 * a create fails). Returns 0, or the first error.
 */
static int join_grow(void *n, int how)
{
    void *h, *f;
    int rc, i;

    if (how == 0) {
        return write_at(n, pattern, 512, 512);
    }
    if (how == 1) {
        if (OPS->open(&mnt, n, 0, &h) != 0) {
            return -1;
        }
        rc = OPS->truncate(&mnt, h, 1024, 1);
        OPS->release(&mnt, h);
        return rc;
    }
    for (i = 0; i < 40; i++) {
        char name[16];

        snprintf(name, sizeof(name), "G%02d", i);
        rc = OPS->create(&mnt, n, name, 0644, &f);
        if (rc != 0) {
            return rc;
        }
        OPS->put(&mnt, f);
    }
    return 0;
}

/**
 * A join of a new run to a chain that fails part way frees the run only
 * once the old tail is ended again in every FAT that may hold the join.
 * For a write, a growing truncate and a directory's growth, the write that
 * carries the join to the active FAT fails, or the active FAT takes it and
 * the mirror's write fails; the failed write marks the device failed, so
 * the tail cannot be ended and the run must stay allocated. A sync then
 * tries the dirty blocks again, as the device works once more, and the
 * volume must have no chain that reaches a free cluster. Last, the active
 * FAT takes the join of a write and the read of the mirror's block fails;
 * the tail is then ended in both and the run freed, the volume consistent
 * with no lost cluster and the file as it was.
 */
static void join_rows(void)
{
    static const char *const paths[] = {"a write", "a growing truncate", "a directory's growth"};
    static unsigned char filler[1100 * 512];
    struct vfs_statfs sf, sf2;
    char what[160];
    void *n, *h;
    int copy, how, rc, err;

    fill_pattern();
    for (copy = 0; copy < 2; copy++) {
        for (how = 0; how < 3; how++) {
            load("--junk");
            if (mount_rw("") != 0) {
                check(0, "the join rows' volume mounts");
                return;
            }
            n = 0;
            if (how < 2) {
                n = make_file(mnt.root, "J.TXT");
                if (n && write_at(n, pattern, 512, 0) != 0) {
                    OPS->put(&mnt, n);
                    n = 0;
                }
            } else if (OPS->mkdir(&mnt, mnt.root, "JD", 0755) == 0) {
                n = walk("/JD", &err);
            }
            check(n != 0, "the file or directory a join row grows");
            faults_fired = 0;
            join_copy = copy;
            join_faults = 1;
            rc = n ? join_grow(n, how) : -1;
            join_faults = 0;
            snprintf(what, sizeof(what), "%s whose join to the %s FAT fails fails", paths[how],
                     copy ? "mirror" : "active");
            check(rc != 0 && faults_fired == 1, what);
            if (n) {
                OPS->put(&mnt, n);
            }
            bcache_sync(&dev);
            OPS->put(&mnt, mnt.root);
            OPS->unmount(&mnt);
            settle();
            check(mkfatfixture_check(image, IMG_BYTES, 0, check_out, sizeof(check_out)) <= 1,
                  "the independent checker completed");
            check(findings_allowed(check_out),
                  "and leaves no chain that reaches a free cluster once a sync writes its blocks");
            if (!findings_allowed(check_out)) {
                printf("fat32_hosttest: %s, %s FAT: the check said:\n%s", paths[how],
                       copy ? "mirror" : "active", check_out);
            }
        }
    }

    load("--junk");
    if (mount_rw("") != 0) {
        check(0, "the join rows' volume mounts");
        return;
    }
    n = make_file(mnt.root, "J.TXT");
    h = make_file(mnt.root, "FILLER.BIN");
    check(n && h && write_at(n, pattern, 512, 0) == 0 &&
              write_at(h, filler, sizeof(filler), 0) == 0,
          "a file of one cluster, and a filler that puts the next run a FAT block away");
    if (h) {
        OPS->put(&mnt, h);
    }
    bcache_sync(&dev);
    settle();
    check(bcache_invalidate(&dev) == 0, "the cache empties, so the mirror's block is read");
    check(OPS->statfs(&mnt, &sf) == 0, "the free count before the join");
    faults_fired = 0;
    join_mirror_read = 1;
    rc = n ? write_at(n, pattern, 512, 512) : -1;
    join_mirror_read = 0;
    fault_read_lba = -1;
    check(rc != 0 && faults_fired == 1,
          "a write whose join reaches the active FAT and not the mirror fails");
    check(OPS->statfs(&mnt, &sf2) == 0 && sf2.bfree == sf.bfree,
          "and frees its run, the tail ended in both FATs");
    check(n && read_all(n, back, sizeof(back)) == 512 && __builtin_memcmp(back, pattern, 512) == 0,
          "and the file reads what it held before");
    if (n) {
        OPS->put(&mnt, n);
    }
    check_consistent("and the volume has no lost cluster and no chain into a free one", 1);
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
}

/** The clusters in use in the active FAT of the image: its entries past
 * the two reserved ones that are not 0. */
static uint32_t used_clusters(void)
{
    uint64_t bps = image[11] | ((uint32_t)image[12] << 8);
    uint64_t fat = (image[14] | ((uint32_t)image[15] << 8)) * bps;
    uint32_t sectors = get32(image + 32) ? get32(image + 32) : (image[19] | (image[20] << 8));
    uint32_t data = (uint32_t)(fat / bps) + image[16] * get32(image + 36);
    uint32_t clusters = (sectors - data) / image[13];
    uint32_t c, used = 0;

    for (c = 2; c < clusters + 2; c++) {
        used += (get32(image + fat + 4 * c) & 0x0fffffffu) != 0;
    }
    return used;
}

/**
 * A mkdir whose write of the short entry naming its new directory fails, once
 * or, with `bad`, with every later write of its block. The mkdir must fail, the
 * name must not be there, and once a sync has written the cache's blocks the
 * check must find no entry that names a free cluster. The directory's cluster
 * is free again, unless the medium could not be given the old entry: then it
 * stays allocated, since the medium may have the new one.
 */
static void mkdir_fail_row(int bad)
{
    uint32_t used;
    void *n = 0;
    int rc;

    load("--junk");
    if (mount_rw("") != 0) {
        check(0, "a writable mount for the failed entry of a mkdir");
        return;
    }
    bcache_sync(&dev);
    settle();
    used = used_clusters();
    faults_fired = 0;
    entry_fail_armed = bad ? 2 : 1;
    rc = OPS->mkdir(&mnt, mnt.root, ENTRY_FAIL_NAME, 0755);
    entry_fail_armed = 0;
    check(rc != 0 && faults_fired == 1, "a mkdir whose entry's write fails fails");
    check(OPS->lookup(&mnt, mnt.root, ENTRY_FAIL_NAME, &n) == -ENOENT, "and makes no name");
    bcache_sync(&dev);
    model.bad = 0;
    bcache_sync(&dev);
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
    settle();
    check(mkfatfixture_check(image, IMG_BYTES, 0, check_out, sizeof(check_out)) <= 1,
          "the independent checker completed");
    check(findings_allowed(check_out), "and finds no entry that names a free cluster");
    if (!findings_allowed(check_out)) {
        printf("fat32_hosttest: the check said:\n%s", check_out);
    }
    check(bad ? used_clusters() > used : used_clusters() == used,
          bad ? "and the directory's cluster stays allocated" : "and its cluster is free again");
}

/** Mount the volume of the undo rows, read-only with `readonly`. */
static int undo_mount(int readonly)
{
    return readonly ? mount_image("") : mount_rw("");
}

/** Require of the medium what a stop may leave, and no more. */
static void undo_check(const char *what)
{
    check(run_check(check_out, sizeof(check_out)) <= 1 && findings_allowed(check_out), what);
}

#include "fat_undo_rows.h"

/* What runs, once, at the next take of the namespace lock, or NULL. */
static void (*ns_hook)(void);

/** Whether the volume `img` is marked dirty, in either of the two places. */
static int remount_marked(const unsigned char *img)
{
    uint32_t reserved = img[14] | ((uint32_t)img[15] << 8);

    return (img[65] & 1) || !(img[reserved * 512 + 7] & 0x08);
}

#define REMOUNT_DIRTY     "--dirty"
#define REMOUNT_TAIL      "--dirty-surplus"
#define REMOUNT_TAIL_FILE "/BOOT/GRUB/GRUB.CFG"
#define REMOUNT_BAD       "--dirty-cross"
#include "fat_remount_rows.h"

/** Every option is ignored at a remount, as Linux's vfat ignores it. */
static void remount_options_row(void)
{
    struct vfs_stat st;

    load("");
    check(mount_rw("uid=5") == 0 && remount(VFS_MS_RDONLY, "uid=7,nonsense") == 0,
          "a remount ignores its options");
    check(OPS->getattr(&mnt, mnt.root, &st) == 0 && st.uid == 5, "and the owner stays");
    unmount_image();
}
#include "fat_number_rows.h"

/** The sector of cluster 2, from the image's boot sector. */
static uint32_t data_start_of(void)
{
    return (uint32_t)(image[14] | image[15] << 8) + image[16] * get32(image + 36);
}

/** The cluster of the sector `lba` of the image. */
static uint32_t refused_cluster(uint32_t lba)
{
    return (lba - data_start_of()) / image[13] + 2;
}

#include "fat_refused_rows.h"

/** A truncation that grows a file writes zeros, which the disk refuses: the
 * file keeps its size, no cluster is lost, and the volume goes on. */
static void refused_zeros_row(const char *opt)
{
    void *file, *other, *h;
    struct vfs_stat st;
    uint32_t used;

    if (!refused_setup(opt, REFUSED_OLD, &file, &other)) {
        return;
    }
    settle();
    used = used_clusters();
    refuse_from = data_start_of();
    refuse_to = IMG_BYTES / 512;
    check(OPS->open(&mnt, file, 0, &h) == 0 && OPS->truncate(&mnt, h, 40000, 1) == -EIO &&
              refused_writes_made > 0,
          "a truncation whose zeros the disk refuses fails");
    OPS->release(&mnt, h);
    refuse_from = refuse_to = 0;
    check(!refused_stopped() && refused_told(file) == 1, "with an error for the file alone");
    check(OPS->getattr(&mnt, file, &st) == 0 && st.size == REFUSED_OLD, "and its old size");
    settle();
    check(used_clusters() == used, "and the clusters it took are free again");
    refused_again(file, other, "the volume of the refused zeros has nothing to find");
    unmount_image();
}

/** The volumes of the refused rows: clusters of a sector and of a block. */
static void refused_all(void)
{
    static const char *const opts[] = {"--junk", "--junk8"};

    refused_rows(opts, 2);
    refused_zeros_row(opts[0]);
    refused_zeros_row(opts[1]);
}

/* The neighbour of `neighbour_rows`: a file of this many cache blocks. */
#define NEIGHBOUR_BLOCKS 64u

static unsigned char neighbour[NEIGHBOUR_BLOCKS * BCACHE_BLOCK_BYTES];
static uint64_t neighbour_at[NEIGHBOUR_BLOCKS];
static unsigned char neighbour_back[NEIGHBOUR_BLOCKS * BCACHE_BLOCK_BYTES];

/** The block of the image that begins with the cache block's bytes at `what`;
 * the test fails when none does. */
static uint64_t block_of(const unsigned char *what)
{
    uint64_t blk;

    for (blk = 0; blk < IMG_BYTES / BCACHE_BLOCK_BYTES; blk++) {
        if (__builtin_memcmp(image + blk * BCACHE_BLOCK_BYTES, what, BCACHE_BLOCK_BYTES) == 0) {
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
 * fixture's files leaves in pieces. */
static void neighbour_find(void)
{
    uint32_t n = 0;
    uint64_t blk;

    for (blk = 0; blk < IMG_BYTES / BCACHE_BLOCK_BYTES && n < NEIGHBOUR_BLOCKS; blk++) {
        if (__builtin_memcmp(image + blk * BCACHE_BLOCK_BYTES, neighbour, BCACHE_BLOCK_BYTES) ==
            0) {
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
    uint32_t data_start, first, i;
    uint64_t own;
    void *a, *b, *n;
    struct bbuf *buf;
    int err;

    fill_pattern();
    __builtin_memset(neighbour, 0x5A, sizeof(neighbour));
    bcache_set_limit(4 * NEIGHBOUR_BLOCKS);
    load("--junk8");
    if (mount_rw("") != 0) {
        check(0, "the neighbour row's volume mounts");
        return;
    }
    b = make_file(mnt.root, nm("N1.TXT"));
    a = make_file(mnt.root, nm("A1.TXT"));
    check(a && b && write_at(b, neighbour, sizeof(neighbour), 0) == 0 &&
              write_at(a, pattern, sizeof(pattern), 0) == 0,
          "the file and its neighbour are written");
    neighbour_find();
    own = block_of(pattern);
    data_start = (uint32_t)(image[14] | image[15] << 8) +
                 image[16] * (uint32_t)(image[36] | image[37] << 8 | image[38] << 16);
    check(data_start % BCACHE_BLOCK_SECTORS == 0, "the row's clusters are cache blocks");
    first = (uint32_t)(own * BCACHE_BLOCK_SECTORS - data_start) / BCACHE_BLOCK_SECTORS + 2;
    for (i = 0; i < NEIGHBOUR_BLOCKS; i++) {
        buf = bcache_get(&dev, neighbour_at[i]);
        __builtin_memset(buf->data, 0xA5, BCACHE_BLOCK_BYTES);
        if (i % 2 != 0) {
            bcache_dirty_owned(buf, 99);
        } else {
            bcache_dirty(buf);
        }
        bcache_release(buf);
    }
    writes_made = 0;
    check(write_at(a, pattern, sizeof(pattern), sizeof(pattern)) == 0 && writes_made <= 6,
          "a write that grows the file makes its six writes beside the neighbour");
    check(neighbour_dirty() == NEIGHBOUR_BLOCKS, "and leaves the neighbour dirty");
    buf = bcache_get(&dev, own);
    buf->data[0] ^= 0xFF;
    pattern[0] = buf->data[0];
    bcache_dirty_owned(buf, first);
    bcache_release(buf);
    check(OPS->rename(&mnt, mnt.root, nm("A1.TXT"), mnt.root, nm("A2.TXT")) == 0,
          "the file is renamed");
    writes_made = 0;
    check(OPS->fsync(&mnt, a) == 0 && writes_made == 1,
          "fsync writes the file's one dirty block, by its tag from before the rename");
    check(neighbour_dirty() == NEIGHBOUR_BLOCKS, "and leaves the neighbour dirty");
    devmodel_snapshot(&model, DEVMODEL_KEEP_NONE, snap);
    check(OPS->sync(&mnt) == 0 && neighbour_dirty() == 0, "the mount's sync writes the rest");
    OPS->put(&mnt, a);
    OPS->put(&mnt, b);
    OPS->put(&mnt, mnt.root);
    OPS->unmount(&mnt);
    check(mkfatfixture_check(snap, IMG_BYTES, 0, check_out, sizeof(check_out)) <= 1 &&
              findings_allowed(check_out),
          "a stop after the fsync leaves a volume the walk allows");
    load_snapshot(snap);
    if (mount_image("") != 0) {
        check(0, "the medium after the stop mounts");
        return;
    }
    n = walk(nm("/A2.TXT"), &err);
    check(n != 0 && read_all(n, back, sizeof(back)) == 8192 &&
              __builtin_memcmp(back, pattern, sizeof(pattern)) == 0,
          "and the file is whole on the medium");
    if (n) {
        OPS->put(&mnt, n);
    }
    n = walk(nm("/N1.TXT"), &err);
    check(n != 0 &&
              read_all(n, neighbour_back, sizeof(neighbour_back)) == (long)sizeof(neighbour) &&
              __builtin_memcmp(neighbour_back, neighbour, sizeof(neighbour)) == 0,
          "with the neighbour's old bytes beside it");
    if (n) {
        OPS->put(&mnt, n);
    }
    unmount_image();
    bcache_set_limit(0);
    fill_pattern();
}

/** Run the matrix with short names, then with long names, then on clusters of
 * a cache block. */
static void matrix_rows(void)
{
    fill_pattern();
    long_names = 0;
    matrix_pass();
    long_names = 1;
    matrix_pass();
    long_names = 0;
    matrix_fixture = "--junk8";
    matrix_pass();
    matrix_fixture = "--junk";
}

/**
 * Hold all forty files of /many at once, with the root and the directory,
 * and require a held name looked up again to be the held node.
 */
static void node_rows(void)
{
    void *held[40];
    int i, err, took = 0;

    load("--vfs");
    err = mount_image("");
    if (err != 0) {
        printf("fat32_hosttest: the node row's mount said %d\n", err);
    }
    check(err == 0, "the volume mounts for the node row");
    {
        void *many = walk("/many", &err);
        char name[8];

        check(many != 0, "the directory of forty files is found");
        for (i = 0; many && i < 40; i++) {
            name[0] = 'M';
            name[1] = (char)('0' + i / 10);
            name[2] = (char)('0' + i % 10);
            name[3] = '\0';
            err = OPS->lookup(&mnt, many, name, &held[took]);
            if (err == 0) {
                took++;
            }
        }
        check(took == 40, "forty files are held at once");
        {
            void *again;

            check(OPS->lookup(&mnt, many, "M05", &again) == 0 && again == held[5],
                  "a held name looked up again is the held node");
            if (again) {
                OPS->put(&mnt, again);
            }
        }
        for (i = 0; i < took; i++) {
            OPS->put(&mnt, held[i]);
        }
        if (many) {
            OPS->put(&mnt, many);
        }
    }
    unmount_image();
}

/* The levels of namespace lock held, over every mount. */
static int ns_locked;

/**
 * Take the namespace lock as the kernel keeps it: re-entrant by holder,
 * and what the driver's assertion at every mutation reads. The rows call
 * the namespace operations the way the common layer does, with the lock
 * held.
 */
void vfs_ns_lock(struct vfs_mount *mnt)
{
    void (*hook)(void) = ns_hook;

    if (hook) {
        ns_hook = 0;
        hook();
    }
    mnt->ns.holder = (int)current_proc->pid;
    mnt->ns.depth++;
    ns_locked++;
}

/** Release one level of the namespace lock. */
void vfs_ns_unlock(struct vfs_mount *mnt)
{
    if (--mnt->ns.depth == 0) {
        mnt->ns.holder = -1;
    }
    ns_locked--;
}

/**
 * A fixed second, 2020-03-04 12:00:00 UTC, whose hundredths move from call
 * to call, so that a stamp that touches the creation hundredths is seen.
 */
void rtc_realtime(int64_t *seconds, int64_t *nanoseconds)
{
    static int calls;

    *seconds = 1583323200;
    *nanoseconds = (int64_t)(++calls % 100) * 10000000;
}

/** Return 0, as for a caller that does not hold the namespace lock. */
int vfs_ns_held_by_caller(void)
{
    return 0;
}

/** Do nothing. */
void vfs_device_failed(block_device_t *dev, uint64_t lba, int rc)
{
    (void)dev;
    (void)lba;
    (void)rc;
}

/** The killable wait, which no row kills: the uninterruptible one. */
int wq_wait_event_killable(wait_queue_t *wq, wq_cond_fn cond, void *arg, const char *name)
{
    (void)name;
    return wq_wait_event_nointr(wq, cond, arg);
}

/** As `wq_wait_event`. */
int wq_wait_event_nointr(wait_queue_t *wq, wq_cond_fn cond, void *arg)
{
    return wq_wait_event(wq, cond, arg);
}

/** One thread here, with no lock to pass and nothing to switch to. */
void sched_service_point(void)
{}

/**
 * Run every row. Returns 0 when every row passed and 1 otherwise. The count of
 * failures would make a poor status, since an exit status keeps its low eight
 * bits and 256 failures would read as a pass.
 */
int main(int argc, char **argv)
{
    host_command_server();
    proc_a.pid = 1;
    devmodel_init(&model, medium, image, IMG_BYTES);
    if (argc > 1 && streq(argv[1], "--publish-only")) {
        mkdir_fail_row(0);
        mkdir_fail_row(1);
        printf("fat32_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    if (argc > 1 && streq(argv[1], "--numbers-only")) {
        number_rows();
        printf("fat32_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        if (fails == 0) {
            fix_passed();
        }
        return fails != 0;
    }
    if (argc > 1 && streq(argv[1], "--refused-only")) {
        refused_all();
        printf("fat32_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    if (argc > 1 && streq(argv[1], "--undo-only")) {
        undo_rows();
        printf("fat32_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    if (argc > 1 && streq(argv[1], "--remount-only")) {
        fill_pattern();
        remount_rows();
        remount_options_row();
        printf("fat32_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    if (argc > 1 && streq(argv[1], "--exchange-only")) {
        exchange_rows();
        exchange_undo_rows();
        exchange_loop_row();
        printf("fat32_hosttest: %s\n", fails == 0 ? "OK" : "failed");
        return fails != 0;
    }
    checker_equivalence();
    well_formed_rows();
    birth_rows();
    small_and_active_rows();
    malformed_rows();
    node_rows();
    write_rows();
    long_rows();
    tree_rows();
    exchange_rows();
    exchange_undo_rows();
    exchange_loop_row();
    uncache_rows();
    interleaved_rows();
    dirty_rows();
    matrix_rows();
    durability_rows();
    neighbour_rows();
    join_rows();
    mkdir_fail_row(0);
    mkdir_fail_row(1);
    undo_rows();
    remount_rows();
    remount_options_row();
    number_rows();
    refused_all();
    check(sleep_locks_held == 0, "every lock is given back");
    if (fails == 0) {
        printf("fat32_hosttest: OK\n");
        fix_passed();
        return 0;
    }
    printf("fat32_hosttest: %d failure(s)\n", fails);
    return 1;
}

/** The service point, as the kernel's with interrupts on: the code under
 * test runs with them on here. */
void sched_give_way(void)
{
    sched_service_point();
}
