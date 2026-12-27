/**
 * krffsprobe: a mounted KRFFS volume, from a program.
 *
 * `krffsprobe read` mounts /dev/disk0p1, the volume tests/system/krffsvol.sh
 * builds, on /k read-only and checks what a mounted volume must give: every
 * byte of a file whose contents follow a rule, the names in the root and in
 * a subdirectory, a stat of each kind, a read past the end, a name that is
 * not there, a private mapping of the file, and a write refused because the
 * mount is read-only. Then it unmounts.
 *
 * `krffsprobe write` mounts it for writing and does what a file system is
 * for: creates, writes, reads back, grows, truncates, renames, removes,
 * makes and removes a directory, changes a mode, syncs and unmounts.
 * `krffsprobe readback` is the next boot, which must find every one of those
 * where the write boot left it. `krffsprobe crash` writes and never unmounts,
 * for a machine the case ends from outside, and `krffsprobe writers` runs
 * two writers on one mount.
 *
 * `krffsprobe refuse` mounts the same device expecting the kernel to refuse
 * it: the case gives it a volume broken on purpose, and checks the errno and
 * the kernel's own line on the console. `krffsprobe failed` writes until the
 * device fails a write, `krffsprobe three` mounts three volumes at once, and
 * `krffsprobe pull` maps a file of a stick's volume privately and then
 * writes until the stick under the mount is pulled;
 * `probe_main` says what each requires.
 *
 * The mount directories, k, k2 and k3, are made in the working directory,
 * which is `/` on the test image, so that they are /k, /k2 and /k3 there. A
 * native run gives the volumes as loop devices (probe_args.h): the devices
 * that `loops=DEVICE,...` names, in order, take the places of /dev/disk0p1
 * to /dev/disk0p3.
 *
 * Prints "KRFFSPROBE OK (mode)" or "KRFFSPROBE FAIL: reason". Freestanding;
 * direct system calls (probe.h).
 */

#include "probe.h"
#include "probe_args.h"

#define O_RDONLY 0
#define O_WRONLY 1
#define O_RDWR   2
#define O_CREAT  0100
#define O_TRUNC  01000

#define MS_RDONLY 1

#define PROT_READ   1
#define PROT_WRITE  2
#define MAP_PRIVATE 2

#define EPERM   1
#define ENOENT  2
#define ENOMEM  12
#define ENOTDIR 20
#define EISDIR  21
#define EINVAL  22
#define EROFS   30

static int fixture_owner;
static int fixture_dirs; /* Bits 0 to 2 mark /k, /k2 and /k3. */

/** The device of volume `i`, 0 to 2: the device at place `i` of `loops=`,
 * counted from 0, or /dev/disk0p1 to /dev/disk0p3 without it. */
static const char *device(int i)
{
    static char devices[3][64];
    static const char *const disks[3] = {"/dev/disk0p1", "/dev/disk0p2", "/dev/disk0p3"};
    const char *loops = probe_arg("loops", "");
    int n, skip = i;

    while (skip > 0 && *loops != '\0') {
        if (*loops++ == ',') {
            skip--;
        }
    }
    if (skip > 0 || *loops == '\0' || *loops == ',') {
        return disks[i];
    }
    for (n = 0; n < 63 && loops[n] != '\0' && loops[n] != ','; n++) {
        devices[i][n] = loops[n];
    }
    devices[i][n] = '\0';
    return devices[i];
}

/** Remove this parent's empty mount directories; return 1 on an error. */
static int cleanup_dirs(void)
{
    const char *dirs[3] = {"k", "k2", "k3"};
    int i, failed = 0;

    if (syscall1(SYS_GETPID, 0) != fixture_owner) {
        return 0;
    }
    for (i = 0; i < 3; i++) {
        if ((fixture_dirs & (1 << i)) && syscall1(SYS_RMDIR, (long)dirs[i]) != 0) {
            failed = 1;
        }
    }
    fixture_dirs = 0;
    return failed;
}

/** exit(2) with `status`; does not return. */
static void sys_exit(int status) __attribute__((noreturn));
static void sys_exit(int status)
{
    if (cleanup_dirs()) {
        status = 1;
    }
    syscall1(SYS_EXIT, status);
    __builtin_unreachable();
}

/** The length of the string `s`. */
static size_t strlen(const char *s)
{
    size_t n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

/** Write `s` and a newline to standard output. */
static void puts(const char *s)
{
    syscall3(SYS_WRITE, 1, (long)s, (int)strlen(s));
    syscall3(SYS_WRITE, 1, (long)"\n", 1);
}

/** Print "KRFFSPROBE FAIL: " and `why`, and exit 1. */
static void fail(const char *why) __attribute__((noreturn));
static void fail(const char *why)
{
    syscall3(SYS_WRITE, 1, (long)"KRFFSPROBE FAIL: ", 17);
    puts(why);
    sys_exit(1);
}

/** Print "KRFFSPROBE FAIL: ", `why` and the answer `n` it got, and exit 1. */
static void fail_with(const char *why, int n) __attribute__((noreturn));
static void fail_with(const char *why, int n)
{
    char digits[12];
    int i = 11;
    unsigned v = n < 0 ? (unsigned)-n : (unsigned)n;

    digits[i] = '\0';
    do {
        digits[--i] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    if (n < 0) {
        digits[--i] = '-';
    }
    syscall3(SYS_WRITE, 1, (long)"KRFFSPROBE FAIL: ", 17);
    syscall3(SYS_WRITE, 1, (long)why, (int)strlen(why));
    syscall3(SYS_WRITE, 1, (long)" (got ", 6);
    syscall3(SYS_WRITE, 1, (long)(digits + i), (int)strlen(digits + i));
    puts(")");
    sys_exit(1);
}

/** Make an empty mount target and record its bit in `fixture_dirs`. */
static void make_mount_dir(const char *path, int bit)
{
    if (syscall2(SYS_MKDIR, (long)path, 0755) != 0) {
        fail(path);
    }
    fixture_dirs |= bit;
}

/** Remove the mount targets, report success for `mode` and exit 0. */
static void success(const char *mode) __attribute__((noreturn));
static void success(const char *mode)
{
    if (cleanup_dirs()) {
        fail("remove mount directories");
    }
    probe_line("KRFFSPROBE OK (", mode, ")");
    sys_exit(0);
}

/** Whether the strings `a` and `b` are equal. */
static int streq(const char *a, const char *b)
{
    size_t i;

    for (i = 0; a[i] && a[i] == b[i]; i++) {
    }
    return a[i] == b[i];
}

/** What the suite wrote into /pattern.bin: the byte at `i` is a rule, so a
 * volume that reads back wrong says where. */
static unsigned char pattern_byte(unsigned i)
{
    return (unsigned char)((i * 31u + 7u) & 0xFFu);
}

#define PATTERN_BYTES 65536u

/** The mode stat gives for `path`, with the whole stat left in `st`; fail
 * when stat does. */
static unsigned stat_mode(const char *path, unsigned char *st)
{
    if (syscall2(SYS_STAT, (long)path, (long)st) != 0) {
        fail("stat");
    }
    return *(unsigned *)(st + KSTAT_MODE);
}

/**
 * `krffs` is among the types `/proc/filesystems` names.
 *
 * A type mount(2) accepts and does not list is one nobody can find without
 * reading the kernel.
 */
static void listed_rows(void)
{
    char buf[512];
    int fd = syscall3(SYS_OPEN, (long)"/proc/filesystems", O_RDONLY, 0);
    int n;
    int i;

    if (fd < 0) {
        fail_with("opening /proc/filesystems", fd);
    }
    n = syscall3(SYS_READ, fd, (long)buf, (int)sizeof(buf) - 1);
    syscall1(SYS_CLOSE, fd);
    if (n <= 0) {
        fail_with("reading /proc/filesystems", n);
    }
    buf[n] = '\0';
    for (i = 0; i + 5 <= n; i++) {
        if (buf[i] == 'k' && buf[i + 1] == 'r' && buf[i + 2] == 'f' && buf[i + 3] == 'f' &&
            buf[i + 4] == 's') {
            return;
        }
    }
    fail("/proc/filesystems does not name krffs");
}

/** The read mode's rows: every byte of /k/pattern.bin and a read past its
 * end, a file in a subdirectory, a missing name, a stat of each kind, and
 * the root's names through getdents. */
static void read_rows(void)
{
    unsigned char st[144];
    char buf[4096];
    unsigned at = 0;
    unsigned mode;
    int fd;
    int n;

    fd = syscall3(SYS_OPEN, (long)"k/pattern.bin", O_RDONLY, 0);
    if (fd < 0) {
        fail_with("opening /k/pattern.bin", fd);
    }
    while (at < PATTERN_BYTES) {
        int i;

        n = syscall3(SYS_READ, fd, (long)buf, (int)sizeof(buf));
        if (n <= 0) {
            fail_with("reading /k/pattern.bin", n);
        }
        for (i = 0; i < n; i++) {
            if ((unsigned char)buf[i] != pattern_byte(at + (unsigned)i)) {
                fail_with("a byte of /k/pattern.bin", (int)(at + (unsigned)i));
            }
        }
        at += (unsigned)n;
    }
    if (at != PATTERN_BYTES) {
        fail_with("the length of /k/pattern.bin", (int)at);
    }
    n = syscall3(SYS_READ, fd, (long)buf, (int)sizeof(buf));
    if (n != 0) {
        fail_with("a read past the end", n);
    }
    syscall1(SYS_CLOSE, fd);

    fd = syscall3(SYS_OPEN, (long)"k/sub/inner.txt", O_RDONLY, 0);
    if (fd < 0) {
        fail_with("opening a file in a subdirectory", fd);
    }
    n = syscall3(SYS_READ, fd, (long)buf, (int)sizeof(buf));
    if (n != 6 || buf[0] != 'i' || buf[5] != '\n') {
        fail_with("the bytes of /k/sub/inner.txt", n);
    }
    syscall1(SYS_CLOSE, fd);

    if (syscall3(SYS_OPEN, (long)"k/nothing", O_RDONLY, 0) != -ENOENT) {
        fail("a name that is not there");
    }

    mode = stat_mode("k", st);
    if ((mode & 0170000u) != 0040000u) {
        fail_with("the root of the mount is not a directory", (int)mode);
    }
    mode = stat_mode("k/sub", st);
    if ((mode & 0170000u) != 0040000u) {
        fail_with("/k/sub is not a directory", (int)mode);
    }
    mode = stat_mode("k/pattern.bin", st);
    if ((mode & 0170000u) != 0100000u) {
        fail_with("/k/pattern.bin is not a regular file", (int)mode);
    }
    if (*(unsigned *)(st + KSTAT_SIZE_AT) != PATTERN_BYTES) {
        fail_with("the size stat reports", (int)*(unsigned *)(st + KSTAT_SIZE_AT));
    }

    {
        int saw_pattern = 0;
        int saw_sub = 0;
        int off = 0;

        fd = syscall3(SYS_OPEN, (long)"k", O_RDONLY, 0);
        if (fd < 0) {
            fail_with("opening the mount as a directory", fd);
        }
        n = syscall3(SYS_GETDENTS64, fd, (long)buf, (int)sizeof(buf));
        if (n <= 0) {
            fail_with("getdents on the mount", n);
        }
        while (off + 19 < n) {
            unsigned short reclen = *(unsigned short *)(buf + off + 16);
            const char *name = buf + off + 19;

            if (streq(name, "pattern.bin")) {
                saw_pattern = 1;
            }
            if (streq(name, "sub")) {
                saw_sub = 1;
            }
            if (reclen == 0) {
                break;
            }
            off += reclen;
        }
        syscall1(SYS_CLOSE, fd);
        if (!saw_pattern || !saw_sub) {
            fail("the listing of the mount");
        }
    }
}

/**
 * A private mapping of two pages of /k/pattern.bin, from its second page,
 * reads the file's bytes on both, and a store through it changes the mapping
 * and not the file. The volume is a disk's under QEMU and a loop device's in
 * a native run; a page fault reads the page from either, before any read
 * of the file has brought its blocks in.
 */
static void map_rows(void)
{
    volatile unsigned char *m;
    unsigned char one = 0;
    long addr;
    int fd;

    fd = syscall3(SYS_OPEN, (long)"k/pattern.bin", O_RDONLY, 0);
    if (fd < 0) {
        fail_with("opening /k/pattern.bin to map it", fd);
    }
    addr = probe_mmap(0, 2 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 4096);
    if (sys_failed(addr)) {
        fail_with("a private mapping of /k/pattern.bin", (int)addr);
    }
    m = (volatile unsigned char *)addr;
    if (m[0] != pattern_byte(4096) || m[4095] != pattern_byte(8191) ||
        m[4096] != pattern_byte(8192) || m[8191] != pattern_byte(12287)) {
        fail("the bytes of a private mapping of /k/pattern.bin");
    }
    m[0] = (unsigned char)~pattern_byte(4096);
    if (m[0] != (unsigned char)~pattern_byte(4096)) {
        fail("a store through a private mapping of /k/pattern.bin");
    }
    if (syscall3(SYS_LSEEK, fd, 4096, 0) != 4096 || syscall3(SYS_READ, fd, (long)&one, 1) != 1 ||
        one != pattern_byte(4096)) {
        fail("a store through a private mapping reached /k/pattern.bin");
    }
    syscall1(SYS_CLOSE, fd);
    if (syscall2(SYS_MUNMAP, addr, 2 * 4096) != 0) {
        fail("unmapping /k/pattern.bin");
    }
}

/** `/proc/mounts` calls the volume at k read-only, as the read mode mounted
 * it: the line is where a caller sees what it got. The middle of the line is
 * " DIR/k krffs ro", DIR being the working directory, `/` on the test image,
 * and no other mount is at that path. */
static void mounts_say_ro(void)
{
    {
        static char own_ro_line[300];
        static const char tail[] = "k krffs ro";
        char mounts[1024];
        int len, t;
        int fd = syscall3(SYS_OPEN, (long)"/proc/mounts", O_RDONLY, 0);
        int n;
        int i;
        int saw = 0;

        if (fd < 0) {
            fail_with("opening /proc/mounts", fd);
        }
        n = syscall3(SYS_READ, fd, (long)mounts, (int)sizeof(mounts) - 1);
        syscall1(SYS_CLOSE, fd);
        if (n <= 0) {
            fail_with("reading /proc/mounts", n);
        }
        mounts[n] = '\0';
        own_ro_line[0] = ' ';
        if (syscall2(SYS_GETCWD, (long)(own_ro_line + 1), 256) < 0) {
            fail("reading the working directory");
        }
        len = (int)strlen(own_ro_line);
        if (own_ro_line[len - 1] != '/') {
            own_ro_line[len++] = '/';
        }
        for (t = 0; tail[t] != '\0'; t++) {
            own_ro_line[len++] = tail[t];
        }
        own_ro_line[len] = '\0';
        for (i = 0; i + len <= n && !saw; i++) {
            int k;

            for (k = 0; own_ro_line[k] && mounts[i + k] == own_ro_line[k]; k++) {
            }
            saw = !own_ro_line[k];
        }
        if (!saw) {
            fail("/proc/mounts does not call the volume at /k read-only");
        }
    }
}

/** A read-only mount refuses every way of changing it. */
static void refusal_rows(void)
{
    int rc = syscall3(SYS_OPEN, (long)"k/pattern.bin", O_WRONLY, 0);

    if (rc != -EROFS) {
        fail_with("opening a file for writing on a read-only mount", rc);
    }
    rc = syscall3(SYS_OPEN, (long)"k/made", O_WRONLY | O_CREAT, 0644);
    if (rc != -EROFS) {
        fail_with("creating a file on a read-only mount", rc);
    }
}

/** Write `bytes` bytes of the pattern to `fd`, from byte `start` of it: the
 * bytes a write boot leaves, and the boot after it reads. Fail at a short
 * write. */
static void write_pattern_from(int fd, unsigned start, unsigned bytes)
{
    char buf[512];
    unsigned at = start;

    bytes += start;
    while (at < bytes) {
        unsigned i;
        unsigned take = bytes - at > sizeof(buf) ? (unsigned)sizeof(buf) : bytes - at;
        int n;

        for (i = 0; i < take; i++) {
            buf[i] = (char)pattern_byte(at + i);
        }
        n = syscall3(SYS_WRITE, fd, (long)buf, (int)take);
        if (n != (int)take) {
            fail_with("writing the pattern", n);
        }
        at += take;
    }
}

/** The pattern from its start, which is what a fresh file gets. */
static void write_pattern(int fd, unsigned bytes)
{
    write_pattern_from(fd, 0, bytes);
}

/** Require the file `path` to hold the first `bytes` bytes of the pattern
 * and nothing more. */
static void read_pattern(const char *path, unsigned bytes)
{
    char buf[512];
    unsigned at = 0;
    int fd = syscall3(SYS_OPEN, (long)path, O_RDONLY, 0);
    int n;

    if (fd < 0) {
        fail_with("opening what was written", fd);
    }
    while (at < bytes) {
        int i;

        n = syscall3(SYS_READ, fd, (long)buf, (int)sizeof(buf));
        if (n <= 0) {
            fail_with("reading what was written", n);
        }
        for (i = 0; i < n; i++) {
            if ((unsigned char)buf[i] != pattern_byte(at + (unsigned)i)) {
                fail_with("a byte of what was written", (int)(at + (unsigned)i));
            }
        }
        at += (unsigned)n;
    }
    n = syscall3(SYS_READ, fd, (long)buf, (int)sizeof(buf));
    if (n != 0) {
        fail_with("the length of what was written", n);
    }
    syscall1(SYS_CLOSE, fd);
}

/**
 * A rename or an rmdir the volume refuses answers the boot root's errno: a
 * missing name, a directory moved, a file moved over a directory, and a
 * file given to rmdir. The names are k/after.txt and k/made, which the write
 * rows have made, and the refusals leave both as they were.
 */
static void refused_names(void)
{
    int rc = syscall2(SYS_RENAME, (long)"k/absent", (long)"k/new");

    if (rc != -ENOENT) {
        fail_with("a rename of a missing name is not ENOENT", rc);
    }
    rc = syscall2(SYS_RENAME, (long)"k/made", (long)"k/new");
    if (rc != -EPERM) {
        fail_with("a rename of a directory is not EPERM", rc);
    }
    rc = syscall2(SYS_RENAME, (long)"k/after.txt", (long)"k/made");
    if (rc != -EISDIR) {
        fail_with("a rename over a directory is not EISDIR", rc);
    }
    rc = syscall1(SYS_RMDIR, (long)"k/after.txt");
    if (rc != -ENOTDIR) {
        fail_with("an rmdir of a file is not ENOTDIR", rc);
    }
    rc = syscall1(SYS_RMDIR, (long)"k/absent");
    if (rc != -ENOENT) {
        fail_with("an rmdir of a missing name is not ENOENT", rc);
    }
}

/** Remove a directory of the volume that a descriptor has: its name goes, for
 * another to take, and the descriptor lists nothing but -ENOENT. */
static void busy_directory(void)
{
    static char list[256];
    int dirfd, rc;

    if (syscall2(SYS_MKDIR, (long)"k/busydir", 0755) != 0) {
        fail("the directory to hold open");
    }
    dirfd = syscall3(SYS_OPEN, (long)"k/busydir", O_RDONLY, 0);
    if (dirfd < 0) {
        fail_with("opening a directory of the volume", dirfd);
    }
    if (syscall1(SYS_RMDIR, (long)"k/busydir") != 0) {
        fail("removing a directory somebody has open");
    }
    if (syscall2(SYS_MKDIR, (long)"k/busydir", 0755) != 0 ||
        syscall1(SYS_RMDIR, (long)"k/busydir") != 0) {
        fail("another directory of the name of one somebody has open");
    }
    rc = syscall3(SYS_GETDENTS64, dirfd, (long)list, (int)sizeof(list));
    if (rc != -ENOENT) {
        fail_with("a list of a directory that was removed is not ENOENT", rc);
    }
    syscall1(SYS_CLOSE, dirfd);
}

/**
 * What a write boot leaves behind, which the boot after it checks: a file
 * written and read back, a grow and a truncate, a directory, a rename and
 * removals and the refusals of both, a file whose name went while it was
 * open, a directory held open and a rename over an open file, the
 * truncation of a nameless file, a file that moves under its descriptors as
 * a write or ftruncate grows it, an overwrite in place, and the modes chmod,
 * creat and mkdir give.
 *
 * The rows run twice in one suite: once on a volume nobody has written and
 * once on the volume a killed machine left, so they start by taking away
 * what they are about to make. What is not there does not matter. A nameless
 * file has no path, and the one its parent and empty name spell reaches the
 * directory it was in; its truncation must reach the file itself and leave
 * that directory and everything else in it as they were.
 */
static void write_rows(void)
{
    unsigned char st[144];
    int fd;
    int rc;

    syscall1(SYS_UNLINK, (long)"k/made/inside");
    syscall1(SYS_RMDIR, (long)"k/made");
    syscall1(SYS_UNLINK, (long)"k/after.txt");
    syscall1(SYS_UNLINK, (long)"k/before.txt");
    syscall1(SYS_UNLINK, (long)"k/gone.txt");
    syscall1(SYS_UNLINK, (long)"k/grown.bin");
    syscall1(SYS_UNLINK, (long)"k/held.bin");
    syscall1(SYS_UNLINK, (long)"k/moved.bin");
    syscall1(SYS_UNLINK, (long)"k/blocker.bin");
    syscall1(SYS_RMDIR, (long)"k/empty");
    syscall1(SYS_UNLINK, (long)"k/secret.txt");
    syscall1(SYS_RMDIR, (long)"k/private");
    syscall1(SYS_UNLINK, (long)"k/hold/keep.txt");
    syscall1(SYS_UNLINK, (long)"k/hold/gone.bin");
    syscall1(SYS_RMDIR, (long)"k/hold");
    syscall1(SYS_RMDIR, (long)"k/busydir");
    syscall1(SYS_UNLINK, (long)"k/over.txt");
    syscall1(SYS_UNLINK, (long)"k/spare.txt");
    syscall1(SYS_UNLINK, (long)"k/cut.bin");
    syscall1(SYS_UNLINK, (long)"k/cutblock.bin");
    syscall1(SYS_UNLINK, (long)"k/over.bin");

    fd = syscall3(SYS_OPEN, (long)"k/written.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fail_with("creating a file on the volume", fd);
    }
    write_pattern(fd, 20000);
    if (syscall1(SYS_FSYNC, fd) != 0) {
        fail("fsync");
    }
    syscall1(SYS_CLOSE, fd);
    read_pattern("k/written.bin", 20000);

    fd = syscall3(SYS_OPEN, (long)"k/grown.bin", O_WRONLY | O_CREAT, 0644);
    if (fd < 0) {
        fail_with("creating the file to grow", fd);
    }
    write_pattern(fd, 100);
    write_pattern_from(fd, 100, 7900);
    syscall1(SYS_CLOSE, fd);
    fd = syscall3(SYS_OPEN, (long)"k/grown.bin", O_WRONLY, 0);
    if (fd < 0) {
        fail_with("opening the file to truncate", fd);
    }
    rc = syscall2(SYS_FTRUNCATE, fd, 4000);
    if (rc != 0) {
        fail_with("truncating", rc);
    }
    syscall1(SYS_CLOSE, fd);
    if (syscall2(SYS_STAT, (long)"k/grown.bin", (long)st) != 0 ||
        *(unsigned *)(st + KSTAT_SIZE_AT) != 4000) {
        fail("the size after a truncate");
    }

    if (syscall2(SYS_MKDIR, (long)"k/made", 0755) != 0) {
        fail("mkdir on the volume");
    }
    fd = syscall3(SYS_OPEN, (long)"k/made/inside", O_WRONLY | O_CREAT, 0644);
    if (fd < 0) {
        fail_with("creating a file in a new directory", fd);
    }
    if (syscall3(SYS_WRITE, fd, (long)"inside\n", 7) != 7) {
        fail("writing in a new directory");
    }
    syscall1(SYS_CLOSE, fd);
    fd = syscall3(SYS_OPEN, (long)"k/gone.txt", O_WRONLY | O_CREAT, 0644);
    if (fd < 0) {
        fail_with("creating the file to remove", fd);
    }
    syscall1(SYS_CLOSE, fd);
    if (syscall1(SYS_UNLINK, (long)"k/gone.txt") != 0) {
        fail("unlink on the volume");
    }
    fd = syscall3(SYS_OPEN, (long)"k/before.txt", O_WRONLY | O_CREAT, 0644);
    if (fd < 0) {
        fail_with("creating the file to rename", fd);
    }
    if (syscall3(SYS_WRITE, fd, (long)"renamed\n", 8) != 8) {
        fail("writing the file to rename");
    }
    syscall1(SYS_CLOSE, fd);
    if (syscall2(SYS_RENAME, (long)"k/before.txt", (long)"k/after.txt") != 0) {
        fail("rename on the volume");
    }
    if (syscall2(SYS_MKDIR, (long)"k/empty", 0755) != 0) {
        fail("the directory to remove");
    }
    if (syscall1(SYS_RMDIR, (long)"k/empty") != 0) {
        fail("rmdir on the volume");
    }
    refused_names();
    fd = syscall3(SYS_OPEN, (long)"k/held.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fail_with("creating the file to hold open", fd);
    }
    write_pattern(fd, 200);
    syscall1(SYS_CLOSE, fd);
    fd = syscall3(SYS_OPEN, (long)"k/held.bin", O_RDONLY, 0);
    if (fd < 0) {
        fail_with("opening the file to hold", fd);
    }
    if (syscall1(SYS_UNLINK, (long)"k/held.bin") != 0) {
        fail("unlinking a file that is open");
    }
    if (syscall3(SYS_OPEN, (long)"k/held.bin", O_RDONLY, 0) != -ENOENT) {
        fail("the name of an unlinked file is still there");
    }
    {
        char held[200];
        int n = syscall3(SYS_READ, fd, (long)held, (int)sizeof(held));
        int i;

        if (n != 200) {
            fail_with("reading a file whose name was taken away", n);
        }
        for (i = 0; i < n; i++) {
            if ((unsigned char)held[i] != pattern_byte((unsigned)i)) {
                fail_with("a byte of the file whose name was taken away", i);
            }
        }
    }
    syscall1(SYS_CLOSE, fd);

    busy_directory();
    fd = syscall3(SYS_OPEN, (long)"k/over.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fail_with("creating the file to be renamed over", fd);
    }
    if (syscall3(SYS_WRITE, fd, (long)"under\n", 6) != 6) {
        fail("writing the file to be renamed over");
    }
    syscall1(SYS_CLOSE, fd);
    fd = syscall3(SYS_OPEN, (long)"k/over.txt", O_RDONLY, 0);
    if (fd < 0) {
        fail_with("holding the file to be renamed over", fd);
    }
    {
        int spare = syscall3(SYS_OPEN, (long)"k/spare.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        char kept[8];
        int n;

        if (spare < 0) {
            fail_with("the file to rename over it", spare);
        }
        if (syscall3(SYS_WRITE, spare, (long)"spare\n", 6) != 6) {
            fail("writing the file to rename over it");
        }
        syscall1(SYS_CLOSE, spare);
        if (syscall2(SYS_RENAME, (long)"k/spare.txt", (long)"k/over.txt") != 0) {
            fail("renaming over a file somebody has open");
        }
        n = syscall3(SYS_READ, fd, (long)kept, (int)sizeof(kept));
        if (n != 6 || kept[0] != 'u') {
            fail_with("the bytes of a file renamed over while it was open", n);
        }
        syscall1(SYS_CLOSE, fd);
        fd = syscall3(SYS_OPEN, (long)"k/over.txt", O_RDONLY, 0);
        if (fd < 0) {
            fail_with("the file that took the name", fd);
        }
        n = syscall3(SYS_READ, fd, (long)kept, (int)sizeof(kept));
        if (n != 6 || kept[0] != 's') {
            fail_with("the bytes of the file that took the name", n);
        }
        syscall1(SYS_CLOSE, fd);
    }

    if (syscall2(SYS_MKDIR, (long)"k/hold", 0755) != 0) {
        fail("the directory for the truncation of a nameless file");
    }
    fd = syscall3(SYS_OPEN, (long)"k/hold/keep.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fail_with("the file that must survive", fd);
    }
    if (syscall3(SYS_WRITE, fd, (long)"keep\n", 5) != 5) {
        fail("writing the file that must survive");
    }
    syscall1(SYS_CLOSE, fd);
    fd = syscall3(SYS_OPEN, (long)"k/hold/gone.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fail_with("the file to truncate after its name goes", fd);
    }
    write_pattern(fd, 300);
    if (syscall1(SYS_UNLINK, (long)"k/hold/gone.bin") != 0) {
        fail("unlinking the file to truncate");
    }
    syscall3(SYS_FTRUNCATE, fd, 0, 0);
    syscall1(SYS_CLOSE, fd);
    if (syscall2(SYS_STAT, (long)"k/hold", (long)st) != 0) {
        fail("the directory of a nameless file that was truncated");
    }
    {
        char keep[8];
        int n;

        fd = syscall3(SYS_OPEN, (long)"k/hold/keep.txt", O_RDONLY, 0);
        if (fd < 0) {
            fail_with("the file beside the nameless one that was truncated", fd);
        }
        n = syscall3(SYS_READ, fd, (long)keep, (int)sizeof(keep));
        if (n != 5 || keep[0] != 'k') {
            fail_with("the bytes beside the nameless file that was truncated", n);
        }
        syscall1(SYS_CLOSE, fd);
    }

    fd = syscall3(SYS_OPEN, (long)"k/moved.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        fail_with("creating the file to move", fd);
    }
    write_pattern(fd, 64);
    {
        int blocker = syscall3(SYS_OPEN, (long)"k/blocker.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);

        if (blocker < 0) {
            fail_with("creating the file that boxes it in", blocker);
        }
        write_pattern(blocker, 64);
        syscall1(SYS_CLOSE, blocker);
    }
    write_pattern_from(fd, 64, 6000);
    if (syscall3(SYS_LSEEK, fd, 0, 0) != 0) {
        fail("seeking back through a descriptor whose file moved");
    }
    {
        char moved[512];
        int n = syscall3(SYS_READ, fd, (long)moved, (int)sizeof(moved));
        int i;

        if (n != (int)sizeof(moved)) {
            fail_with("reading through a descriptor whose file moved", n);
        }
        for (i = 0; i < n; i++) {
            if ((unsigned char)moved[i] != pattern_byte((unsigned)i)) {
                fail_with("a byte read through a descriptor whose file moved", i);
            }
        }
    }
    syscall1(SYS_CLOSE, fd);

    {
        int one = syscall3(SYS_OPEN, (long)"k/cut.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
        int two;
        int blocker;
        char got[512];
        int n;
        int i;

        if (one < 0) {
            fail_with("creating the file to grow by truncation", one);
        }
        write_pattern(one, 256);
        two = syscall3(SYS_OPEN, (long)"k/cut.bin", O_RDONLY, 0);
        if (two < 0) {
            fail_with("opening it a second time", two);
        }
        blocker = syscall3(SYS_OPEN, (long)"k/cutblock.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (blocker < 0) {
            fail_with("creating the file that boxes the truncation in", blocker);
        }
        write_pattern(blocker, 64);
        syscall1(SYS_CLOSE, blocker);
        if (syscall3(SYS_FTRUNCATE, one, 8192, 0) != 0) {
            fail("growing a boxed-in file through ftruncate");
        }
        if (syscall2(SYS_STAT, (long)"k/cut.bin", (long)st) != 0) {
            fail("stat after a grow through ftruncate");
        }
        if (*(unsigned *)(st + KSTAT_SIZE_AT) != 8192) {
            fail_with("the size after a grow through ftruncate",
                      (int)*(unsigned *)(st + KSTAT_SIZE_AT));
        }
        n = syscall3(SYS_READ, two, (long)got, (int)sizeof(got));
        if (n != (int)sizeof(got)) {
            fail_with("reading through the second descriptor after the move", n);
        }
        for (i = 0; i < 256; i++) {
            if ((unsigned char)got[i] != pattern_byte((unsigned)i)) {
                fail_with("a byte the file had before it was moved", i);
            }
        }
        for (i = 256; i < n; i++) {
            if (got[i] != 0) {
                fail_with("a byte of the length a truncation added", i);
            }
        }
        if (syscall3(SYS_LSEEK, one, 0, 0) != 0) {
            fail("seeking the writing descriptor after the move");
        }
        if (syscall3(SYS_WRITE, one, (long)"after\n", 6) != 6) {
            fail("writing through the descriptor whose file was moved");
        }
        syscall1(SYS_CLOSE, one);
        syscall1(SYS_CLOSE, two);
    }

    {
        int over = syscall3(SYS_OPEN, (long)"k/over.bin", O_RDWR | O_CREAT | O_TRUNC, 0644);
        char got[16];
        int n;

        got[0] = 0; /* the read below fills it, which cppcheck cannot see */
        if (over < 0) {
            fail_with("creating the file to overwrite", over);
        }
        if (syscall3(SYS_WRITE, over, (long)"aaaaaaaaaaaaaaaa", 16) != 16) {
            fail("writing the file to overwrite");
        }
        if (syscall3(SYS_LSEEK, over, 4, 0) != 4) {
            fail("seeking into the file to overwrite");
        }
        if (syscall3(SYS_WRITE, over, (long)"bbbb", 4) != 4) {
            fail("overwriting inside a file");
        }
        if (syscall3(SYS_LSEEK, over, 0, 0) != 0) {
            fail("seeking back over the overwrite");
        }
        n = syscall3(SYS_READ, over, (long)got, 16);
        if (n != 16 || got[3] != 'a' || got[4] != 'b' || got[7] != 'b' || got[8] != 'a') {
            fail_with("the bytes an overwrite inside a file left", n);
        }
        syscall1(SYS_CLOSE, over);
    }

    if (syscall2(SYS_CHMOD, (long)"k/written.bin", 0600) != 0) {
        fail("chmod on the volume");
    }
    rc = (int)stat_mode("k/written.bin", st);
    if ((rc & 07777) != 0600) {
        fail_with("the mode after a chmod", rc & 07777);
    }

    fd = syscall3(SYS_OPEN, (long)"k/secret.txt", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        fail_with("creating a file with a mode of its own", fd);
    }
    syscall1(SYS_CLOSE, fd);
    rc = (int)stat_mode("k/secret.txt", st);
    if ((rc & 07777) != 0600) {
        fail_with("the mode of a file created 0600", rc & 07777);
    }
    if (syscall2(SYS_MKDIR, (long)"k/private", 0700) != 0) {
        fail("making a directory with a mode of its own");
    }
    rc = (int)stat_mode("k/private", st);
    if ((rc & 07777) != 0700) {
        fail_with("the mode of a directory made 0700", rc & 07777);
    }
}

/** What the boot after a write boot must find. */
static void readback_rows(void)
{
    unsigned char st[144];
    char buf[32];
    int fd;

    read_pattern("k/written.bin", 20000);
    if (syscall2(SYS_STAT, (long)"k/grown.bin", (long)st) != 0 ||
        *(unsigned *)(st + KSTAT_SIZE_AT) != 4000) {
        fail("the truncated file's size after a reboot");
    }
    if ((stat_mode("k/written.bin", st) & 07777) != 0600) {
        fail("the mode after a reboot");
    }
    if ((stat_mode("k/secret.txt", st) & 07777) != 0600) {
        fail("the created file's own mode after a reboot");
    }
    if ((stat_mode("k/private", st) & 07777) != 0700) {
        fail("the made directory's own mode after a reboot");
    }
    {
        int fd2 = syscall3(SYS_OPEN, (long)"k/over.bin", O_RDONLY, 0);
        char got[16];
        int n;

        got[0] = 0; /* as above: filled by the read, not by this */
        if (fd2 < 0) {
            fail_with("the overwritten file after a reboot", fd2);
        }
        n = syscall3(SYS_READ, fd2, (long)got, 16);
        if (n != 16 || got[3] != 'a' || got[4] != 'b' || got[7] != 'b' || got[8] != 'a') {
            fail_with("the bytes of the overwritten file after a reboot", n);
        }
        syscall1(SYS_CLOSE, fd2);
    }
    if (syscall2(SYS_STAT, (long)"k/cut.bin", (long)st) != 0 ||
        *(unsigned *)(st + KSTAT_SIZE_AT) != 8192) {
        fail("the size of the file grown by truncation after a reboot");
    }
    fd = syscall3(SYS_OPEN, (long)"k/made/inside", O_RDONLY, 0);
    if (fd < 0) {
        fail_with("the file in the new directory after a reboot", fd);
    }
    if (syscall3(SYS_READ, fd, (long)buf, (int)sizeof(buf)) != 7) {
        fail("the bytes in the new directory after a reboot");
    }
    syscall1(SYS_CLOSE, fd);
    fd = syscall3(SYS_OPEN, (long)"k/after.txt", O_RDONLY, 0);
    if (fd < 0) {
        fail_with("the renamed file after a reboot", fd);
    }
    syscall1(SYS_CLOSE, fd);
    if (syscall3(SYS_OPEN, (long)"k/before.txt", O_RDONLY, 0) != -ENOENT) {
        fail("the old name is still there after a reboot");
    }
    if (syscall3(SYS_OPEN, (long)"k/gone.txt", O_RDONLY, 0) != -ENOENT) {
        fail("the removed file is still there after a reboot");
    }
    if (syscall3(SYS_OPEN, (long)"k/empty", O_RDONLY, 0) != -ENOENT) {
        fail("the removed directory is still there after a reboot");
    }
}

PROBE_SP_ENTRY;

/** Whether /proc/usb has a line for `disk`, a name with its trailing space,
 * that says the stick is ready: read, its table given to the disk and its
 * nodes published. Fails the probe when the file cannot be read. */
static int usb_disk_ready(const char *disk)
{
    static char text[4096];
    int fd = syscall3(SYS_OPEN, (long)"/proc/usb", O_RDONLY, 0);
    int n = 0, got, i;

    if (fd < 0) {
        fail_with("opening /proc/usb", fd);
    }
    while ((got = syscall3(SYS_READ, fd, (long)(text + n), (int)sizeof(text) - 1 - n)) > 0) {
        n += got;
    }
    syscall1(SYS_CLOSE, fd);
    if (got < 0) {
        fail_with("reading /proc/usb", got);
    }
    text[n] = '\0';
    for (i = 0; i < n; i++) {
        int k;

        if (i > 0 && text[i - 1] != '\n') {
            continue;
        }
        for (k = 0; disk[k] && text[i + k] == disk[k]; k++) {
        }
        if (disk[k]) {
            continue;
        }
        for (k = i; k < n && text[k] != '\n'; k++) {
            if (k + 6 <= n && text[k] == ' ' && text[k + 1] == 'r' && text[k + 2] == 'e' &&
                text[k + 3] == 'a' && text[k + 4] == 'd' && text[k + 5] == 'y') {
                return 1;
            }
        }
    }
    return 0;
}

/**
 * Wait for the replacement stick, disk1 while the old mount holds disk0, to
 * be witnessed ready in /proc/usb, then require its first partition to read
 * 512 bytes. The look at /proc/usb is repeated, with a yield between, until
 * the line says ready; the count of looks decides nothing, and the suite's
 * limit ends a run whose stick never arrives.
 */
static void wait_replacement(void)
{
    char one[512];
    int fd, got;

    while (!usb_disk_ready("disk1 ")) {
        syscall0(SYS_SCHED_YIELD);
    }
    fd = syscall3(SYS_OPEN, (long)"/dev/disk1p1", O_RDONLY, 0);
    if (fd < 0) {
        fail_with("opening the first partition of the replacement stick", fd);
    }
    got = syscall3(SYS_READ, fd, (long)one, (int)sizeof(one));
    syscall1(SYS_CLOSE, fd);
    if (got != (int)sizeof(one)) {
        fail_with("reading the first partition of the replacement stick", got);
    }
}

/**
 * Make k and run the mode the first positional argument names.
 *
 * `failed`: a write the device fails takes the mount read-only, and the
 * unmount that follows writes nothing: the next mount of the volume must
 * check it, and the flag that says so must still be set when the host reads
 * it. `three`: three volumes at once, each of its own, so that what one
 * mount writes is in that volume and in no other.
 *
 * `pull`: a stick pulled from under a mounted volume. First the first byte
 * of a file on the stick, read through a private mapping before read(2)
 * reads it, must be the byte read(2) gives: a page fault reads it from a
 * device that answers only through its interrupts. What the machine must
 * give then is an error from what was in flight, no writes to a device that is
 * not there, and an unmount that takes the mount down rather than failing
 * its sync for ever. The row writes until a write or the open before it
 * fails, which is the removal witnessed, however many writes that takes;
 * `KRFFSPROBE HOLDING` is said after the first write, so the pull the suite
 * makes on the word lands on a process writing, and the case's watchdog
 * ends a run whose writes never fail. The mount stays while the stick is
 * plugged back in: the driver finds a second device with the first still
 * held, and a machine that gave the new one the old one's slot would be
 * handing this mount a pointer into it, so the mount over the device that
 * went must read nothing of the new stick, for which `wait_replacement`
 * waits.
 *
 * `crash` rewrites the same bytes until the machine is killed: a volume
 * that filled up would say nothing about what a stop leaves behind, and the
 * token comes after the first round, so what the kill interrupts is a write
 * and not a mount.
 */
void probe_main(unsigned long *sp)
{
    const char *mode;
    int rc;

    probe_args((int)sp[0], (char **)(sp + 1));
    mode = probe_word(1) != 0 ? probe_word(1) : "";
    fixture_owner = syscall1(SYS_GETPID, 0);
    make_mount_dir("k", 1);

    if (streq(mode, "refuse")) {
        rc = syscall5(SYS_MOUNT, (long)device(0), (long)"k", (long)"krffs", MS_RDONLY, 0);
        if (rc == 0) {
            fail("the kernel mounted a volume it should have refused");
        }
        if (rc != -EINVAL) {
            fail_with("the errno of a refused mount", rc);
        }
        success("refuse");
    }

    if (streq(mode, "failed")) {
        int fd;
        int i;
        int refused = 0;

        rc = syscall5(SYS_MOUNT, (long)device(0), (long)"k", (long)"krffs", 0, 0);
        if (rc != 0) {
            fail_with("mounting the volume the device will fail", rc);
        }
        for (i = 0; i < 64 && !refused; i++) {
            fd = syscall3(SYS_OPEN, (long)"k/failing.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) {
                refused = 1;
                break;
            }
            if (syscall3(SYS_WRITE, fd, (long)"failing\n", 8) != 8) {
                refused = 1;
            }
            if (syscall1(SYS_FSYNC, fd) != 0) {
                refused = 1;
            }
            syscall1(SYS_CLOSE, fd);
        }
        if (!refused) {
            fail("the device never failed a write");
        }
        rc = syscall2(SYS_UMOUNT2, (long)"k", 0);
        if (rc != 0) {
            fail_with("unmounting a volume the device took read-only", rc);
        }
        success("failed");
    }

    if (streq(mode, "three")) {
        int fd;
        char got[16];

        make_mount_dir("k2", 2);
        make_mount_dir("k3", 4);
        rc = syscall5(SYS_MOUNT, (long)device(0), (long)"k", (long)"krffs", 0, 0);
        if (rc != 0) {
            fail_with("mounting the first volume", rc);
        }
        rc = syscall5(SYS_MOUNT, (long)device(1), (long)"k2", (long)"krffs", 0, 0);
        if (rc != 0) {
            fail_with("mounting the second volume", rc);
        }
        rc = syscall5(SYS_MOUNT, (long)device(2), (long)"k3", (long)"krffs", 0, 0);
        if (rc != 0) {
            fail_with("mounting the third volume", rc);
        }
        fd = syscall3(SYS_OPEN, (long)"k3/third.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || syscall3(SYS_WRITE, fd, (long)"third\n", 6) != 6) {
            fail("writing the third volume");
        }
        syscall1(SYS_CLOSE, fd);
        if (syscall3(SYS_OPEN, (long)"k/third.txt", O_RDONLY, 0) != -ENOENT ||
            syscall3(SYS_OPEN, (long)"k2/third.txt", O_RDONLY, 0) != -ENOENT) {
            fail("a file of the third volume is in another");
        }
        fd = syscall3(SYS_OPEN, (long)"k/first.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || syscall3(SYS_WRITE, fd, (long)"first\n", 6) != 6) {
            fail("writing the first volume");
        }
        syscall1(SYS_CLOSE, fd);
        fd = syscall3(SYS_OPEN, (long)"k2/second.txt", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0 || syscall3(SYS_WRITE, fd, (long)"second\n", 7) != 7) {
            fail("writing the second volume");
        }
        syscall1(SYS_CLOSE, fd);
        if (syscall3(SYS_OPEN, (long)"k2/first.txt", O_RDONLY, 0) != -ENOENT) {
            fail("a file of one volume is in the other");
        }
        if (syscall3(SYS_OPEN, (long)"k/second.txt", O_RDONLY, 0) != -ENOENT) {
            fail("a file of the other volume is in the one");
        }
        got[0] = 0;
        fd = syscall3(SYS_OPEN, (long)"k2/second.txt", O_RDONLY, 0);
        if (fd < 0 || syscall3(SYS_READ, fd, (long)got, 7) != 7 || got[0] != 's') {
            fail("reading back the second volume");
        }
        syscall1(SYS_CLOSE, fd);
        if (syscall2(SYS_UMOUNT2, (long)"k", 0) != 0) {
            fail("unmounting the first volume");
        }
        if (syscall2(SYS_UMOUNT2, (long)"k3", 0) != 0) {
            fail("unmounting the third volume");
        }
        if (syscall2(SYS_UMOUNT2, (long)"k2", 0) != 0) {
            fail("unmounting the second volume");
        }
        success("three");
    }

    if (streq(mode, "pull")) {
        int writes = 0;

        rc = syscall5(SYS_MOUNT, (long)device(0), (long)"k", (long)"krffs", 0, 0);
        if (rc != 0) {
            fail_with("mounting the stick's volume", rc);
        }
        {
            int fd = syscall3(SYS_OPEN, (long)"k/hello.txt", O_RDONLY, 0);
            char one[8];
            char mapped;
            long addr;

            one[0] = 0;
            if (fd < 0) {
                fail_with("opening a file on the stick", fd);
            }
            addr = probe_mmap(0, 4096, PROT_READ, MAP_PRIVATE, fd, 0);
            if (sys_failed(addr)) {
                fail_with("a private mapping of a file on the stick", (int)addr);
            }
            mapped = *(volatile char *)addr;
            if (syscall3(SYS_READ, fd, (long)one, (int)sizeof(one)) <= 0) {
                fail("reading the stick's volume before the pull");
            }
            if (mapped != one[0]) {
                fail("the first byte of a private mapping of a file on the stick");
            }
            syscall2(SYS_MUNMAP, addr, 4096);
            syscall1(SYS_CLOSE, fd);
        }
        for (;;) {
            int fd = syscall3(SYS_OPEN, (long)"k/pulled.bin", O_WRONLY | O_CREAT | O_TRUNC, 0644);
            int wrote;

            if (fd < 0) {
                break;
            }
            wrote = syscall3(SYS_WRITE, fd, (long)"pull\n", 5);
            syscall1(SYS_FSYNC, fd);
            if (++writes == 1) {
                puts("KRFFSPROBE HOLDING");
            }
            syscall1(SYS_CLOSE, fd);
            if (wrote != 5) {
                break;
            }
        }
        puts("KRFFSPROBE GONE");
        wait_replacement();
        {
            int fd = syscall3(SYS_OPEN, (long)"k/hello.txt", O_RDONLY, 0);
            char one[8];

            one[0] = 0;
            if (fd >= 0) {
                if (syscall3(SYS_READ, fd, (long)one, (int)sizeof(one)) > 0) {
                    fail("a mount whose stick went read the stick that replaced it");
                }
                syscall1(SYS_CLOSE, fd);
            }
        }
        syscall1(SYS_SYNC, 0);
        rc = syscall2(SYS_UMOUNT2, (long)"k", 0);
        if (rc != 0) {
            fail_with("unmounting a volume whose stick has gone", rc);
        }
        success("pull");
    }

    if (streq(mode, "write") || streq(mode, "crash") || streq(mode, "writers")) {
        rc = syscall5(SYS_MOUNT, (long)device(0), (long)"k", (long)"krffs", 0, 0);
        if (rc != 0) {
            fail_with("mounting the volume for writing", rc);
        }
        if (streq(mode, "crash")) {
            int fd = syscall3(SYS_OPEN, (long)"k/killed.bin", O_WRONLY | O_CREAT, 0644);

            if (fd < 0) {
                fail_with("creating the file to be killed", fd);
            }
            for (;;) {
                syscall3(SYS_LSEEK, fd, 0, 0);
                write_pattern(fd, 4096);
                syscall1(SYS_FSYNC, fd);
                puts("KRFFSPROBE WRITING");
            }
        }
        if (streq(mode, "writers")) {
            int child = syscall1(SYS_FORK, 0);
            const char *name = child == 0 ? "k/child.bin" : "k/parent.bin";
            int fd = syscall3(SYS_OPEN, (long)name, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            int i;

            if (fd < 0) {
                fail_with("a writer's file", fd);
            }
            for (i = 0; i < 8; i++) {
                write_pattern_from(fd, (unsigned)i * 2000, 2000);
            }
            syscall1(SYS_FSYNC, fd);
            syscall1(SYS_CLOSE, fd);
            if (child == 0) {
                sys_exit(0);
            }
            {
                int status = 0;

                if (syscall3(SYS_WAITPID, child, (long)&status, 0) != child) {
                    fail("waiting for the other writer");
                }
                if (status != 0) {
                    fail_with("the other writer's status", status);
                }
            }
            read_pattern("k/parent.bin", 16000);
            read_pattern("k/child.bin", 16000);
        } else {
            write_rows();
        }
        rc = syscall2(SYS_UMOUNT2, (long)"k", 0);
        if (rc != 0) {
            fail_with("unmounting after writing", rc);
        }
        success(mode);
    }

    if (streq(mode, "readback")) {
        rc = syscall5(SYS_MOUNT, (long)device(0), (long)"k", (long)"krffs", MS_RDONLY, 0);
        if (rc != 0) {
            fail_with("mounting the volume to read it back", rc);
        }
        readback_rows();
        rc = syscall2(SYS_UMOUNT2, (long)"k", 0);
        if (rc != 0) {
            fail_with("unmounting after reading back", rc);
        }
        success("readback");
    }

    if (!streq(mode, "read")) {
        fail("unknown mode");
    }

    listed_rows();
    rc = syscall5(SYS_MOUNT, (long)device(0), (long)"k", (long)"krffs", MS_RDONLY, 0);
    if (rc != 0) {
        fail_with("mounting the volume", rc);
    }
    map_rows();
    read_rows();
    mounts_say_ro();
    refusal_rows();
    rc = syscall2(SYS_UMOUNT2, (long)"k", 0);
    if (rc != 0) {
        fail_with("unmounting the volume", rc);
    }

    if (syscall3(SYS_OPEN, (long)"k/pattern.bin", O_RDONLY, 0) >= 0) {
        fail("a file of the volume is still there after the unmount");
    }
    success("read");
}
