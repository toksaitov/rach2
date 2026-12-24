/**
 * openat2probe: openat2(2) and its RESOLVE_ flags, on a tree in a tmpfs, as
 * Linux 6.12 answers them.
 *
 * The tree is D/a, D/a/f, D/a/b, and the links D/a/up -> "..",
 * D/a/lnk -> "f", D/a/b/in -> ".", D/a/abs -> "/a/f" and
 * D/a/out -> "../../..", where D is the root of a tmpfs: the directory
 * `dir=PATH` names, or o2probe.d in the working directory, on which the probe
 * mounts one of its own.
 *
 * * size: a struct open_how of 23 bytes is EINVAL and one past a page E2BIG;
 *   40 bytes open with zeros past the 24, and are E2BIG with a byte that is
 *   not.
 * * flags: an unknown open flag, a mode without O_CREAT, a mode bit above
 *   07777, an unknown RESOLVE_ flag, BENEATH with IN_ROOT, O_PATH with
 *   O_RDWR and O_CREAT with O_DIRECTORY are EINVAL, and CACHED with O_CREAT
 *   EAGAIN.
 * * nosymlinks: NO_SYMLINKS is ELOOP for a link at the end and on the way,
 *   /proc/self among them, and gives O_PATH with O_NOFOLLOW the link.
 * * nomagic: NO_MAGICLINKS is ELOOP for /proc/self/fd/N at the end and on
 *   the way, and lets an ordinary link through.
 * * noxdev: NO_XDEV is EXDEV for `..` out of the tmpfs and for /proc from
 *   the root, and for a final descriptor link to another mount. It opens
 *   a file or descriptor target on the same mount and the link itself.
 * * beneath: BENEATH from D/a opens f and b/../f, and is EXDEV for ../a/f,
 *   an absolute path, `..` at D/a through a link, and an absolute link.
 * * inroot: IN_ROOT from D reaches D/a/f by /a/f, ../../a/f, the absolute
 *   link and the link that climbs past D, and finds no /proc in D. Names
 *   matching the working directory do not bypass the anchor's search mode.
 * * cached: CACHED opens ".", a file just looked up and a directory.
 * * create: O_CREAT under BENEATH makes b/new, ../new is EXDEV and makes
 *   nothing, and O_CREAT with O_EXCL under IN_ROOT makes /a/b/new2 in D.
 * * renames: a child's open of b/in/../f from D/a under BENEATH, which the
 *   walk gate (debugfs(5)) stops before its `..`, while the probe renames
 *   D/a/b, where the walk stands, to D/a/c and back RENAMES times, opens f
 *   once let go: the walk goes round again, and the caller sees no EAGAIN.
 * * eagain: CACHED with O_TRUNC is EAGAIN, as with O_CREAT, and is answered
 *   before any walk, which the walk gate counts.
 * * exe: a child runs a copy of the probe in D, D/o2copy, whose file has
 *   its entry there, and CACHED of /proc/CHILD/exe opens that copy, or is
 *   EAGAIN as Linux's walk under it is for a link of /proc, and opens no
 *   other file, such as D/exe.
 * * cleanup: the tree is removed, and the probe's own tmpfs unmounted.
 *
 * Prints "OPENAT2PROBE OK" or "OPENAT2PROBE FAIL: why". etude's report
 * (probe_report.h), for the case ETUDE_CASE names, has an assertion for each
 * group above in order; the first failure fails its assertion and leaves the
 * rest not run. Freestanding; direct system calls (probe.h).
 */

#include "probe.h"
#include "probe_args.h"
#include "probe_report.h"

#define O_RDONLY    0
#define O_WRONLY    1
#define O_RDWR      2
#define O_CREAT     0100
#define O_EXCL      0200
#define O_DIRECTORY 0200000
#define O_NOFOLLOW  0400000
#define O_PATH      010000000

#define RESOLVE_NO_XDEV       0x01
#define RESOLVE_NO_MAGICLINKS 0x02
#define RESOLVE_NO_SYMLINKS   0x04
#define RESOLVE_BENEATH       0x08
#define RESOLVE_IN_ROOT       0x10
#define RESOLVE_CACHED        0x20

#define ENOENT 2
#define E2BIG  7
#define EAGAIN 11
#define EACCES 13
#define EXDEV  18
#define EINVAL 22
#define ELOOP  40

#define AT_FDCWD   (-100)
#define MNT_DETACH 2
#define O_TRUNC    01000
#define SIGKILL    9
#define WNOHANG    1
#define SEEK_SET   0

/* The walk gate of debugfs (debugfs(5)), which stops a chosen process at a
 * walk event until a write lets it go. */
#define WALK_GATE "/sys/kernel/debug/vfs/walk_gate"

/* The renames the renames row makes while the walk is stopped, an even
 * number, so that D/a/b has its name again at the end. */
#define RENAMES 8

/* The copy of the probe the exe row runs in D, named other than "exe". */
#define EXE_COPY "o2copy"

/* Linux's struct open_how, 24 bytes on both architectures, with room past
 * it for the size rows. */
struct open_how {
    unsigned long long flags;
    unsigned long long mode;
    unsigned long long resolve;
};

static union {
    struct open_how how;
    unsigned char bytes[40];
} big;

static const char *dir = "o2probe.d";
static int mounted, made_dir, made_tree;
static unsigned long long ino_f;
static int gate_wfd = -1, gate_rfd = -1; /* the walk gate, written and read */
static int gate_child;                   /* the renames row's child, or 0 */
static int gate_pipe[2] = {-1, -1};      /* the renames row's start signal */
static int exe_child;                    /* the exe row's child, or 0 */

/** The length of the string `s`. */
static size_t strlen(const char *s)
{
    size_t n = 0;

    while (s[n]) {
        n++;
    }
    return n;
}

/** Zero the `n` bytes at `p`, a buffer the kernel fills. */
static void clear(void *p, size_t n)
{
    char *d = p;

    while (n--) {
        *d++ = 0;
    }
}

/** Copy `n` bytes from `src` to `dst`. */
static void copy(void *dst, const void *src, size_t n)
{
    char *d = dst;
    const char *s = src;

    while (n--) {
        *d++ = *s++;
    }
}

/** Write `s` and a newline to standard output, in one write. */
static void puts(const char *s)
{
    char line[160];
    size_t n = strlen(s);

    if (n > sizeof(line) - 1) {
        n = sizeof(line) - 1;
    }
    copy(line, s, n);
    line[n] = '\n';
    syscall3(SYS_WRITE, 1, (long)line, (long)n + 1);
}

/** The path `name` under the tree's root, in a static buffer. */
static const char *in_dir(const char *name)
{
    static char path[256];
    size_t n = strlen(dir), m = strlen(name);

    copy(path, dir, n);
    path[n] = '/';
    copy(path + n + 1, name, m + 1);
    return path;
}

/** Write the decimal `v` into `out`, ended with a NUL; return the end. */
static char *decimal(char *out, unsigned long v)
{
    char digits[24];
    int n = 0;

    do {
        digits[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n) {
        *out++ = digits[--n];
    }
    *out = '\0';
    return out;
}

/** Let the walk gate go and reap the renames row's child, if it runs. */
static void stop_gate(void)
{
    int status;

    if (gate_wfd >= 0) {
        syscall3(SYS_WRITE, gate_wfd, (long)"off", 3);
    }
    if (gate_child > 0) {
        syscall3(SYS_KILL, gate_child, SIGKILL, 0);
        syscall4(SYS_WAIT4, gate_child, (long)&status, 0, 0);
        gate_child = 0;
    }
    if (gate_wfd >= 0) {
        syscall1(SYS_CLOSE, gate_wfd);
        syscall1(SYS_CLOSE, gate_rfd);
        gate_wfd = gate_rfd = -1;
    }
}

/** Remove what the probe made; 0, or -1 when a removal failed. */
static int cleanup(void)
{
    static const char *const files[] = {"a/b/new", "a/b/new2", "a/f",   "a/up", "a/lnk",
                                        "a/b/in",  "a/abs",    "a/out", "new",  EXE_COPY};
    char c[256];
    int bad = 0;
    int status;
    int i;

    stop_gate();
    if (exe_child > 0) {
        syscall3(SYS_KILL, exe_child, SIGKILL, 0);
        syscall4(SYS_WAIT4, exe_child, (long)&status, 0, 0);
        exe_child = 0;
    }
    if (made_tree) {
        /* The renames row may have stopped with D/a/b named D/a/c. */
        copy(c, in_dir("a/c"), strlen(in_dir("a/c")) + 1);
        syscall2(SYS_RENAME, (long)c, (long)in_dir("a/b"));
        for (i = 0; i < (int)(sizeof(files) / sizeof(files[0])); i++) {
            syscall1(SYS_UNLINK, (long)in_dir(files[i]));
        }
        syscall1(SYS_RMDIR, (long)in_dir("tmp"));
        bad |= syscall1(SYS_RMDIR, (long)in_dir("a/b")) != 0;
        bad |= syscall1(SYS_RMDIR, (long)in_dir("a")) != 0;
        made_tree = 0;
    }
    if (mounted) {
        bad |= syscall2(SYS_UMOUNT2, (long)dir, MNT_DETACH) != 0;
        mounted = 0;
    }
    if (made_dir) {
        bad |= syscall1(SYS_RMDIR, (long)dir) != 0;
        made_dir = 0;
    }
    return bad ? -1 : 0;
}

/** Print the failure `why`, end the report, remove the tree and exit 1. */
static void fail(const char *why)
{
    static const char head[] = "OPENAT2PROBE FAIL: ";
    char line[160];
    size_t n = sizeof(head) - 1, m = strlen(why);

    copy(line, head, n);

    if (n + m > sizeof(line) - 1) {
        m = sizeof(line) - 1 - n;
    }
    copy(line + n, why, m);
    line[n + m] = '\0';
    puts(line);
    report_stop(why);
    cleanup();
    syscall1(SYS_EXIT, 1);
    __builtin_unreachable();
}

/** openat2 of `path` from `dfd` with `flags`, `mode` and `resolve`, and a
 * struct of its own size. */
static long o2(int dfd, const char *path, unsigned long long flags, unsigned long long mode,
               unsigned long long resolve)
{
    struct open_how how;

    how.flags = flags;
    how.mode = mode;
    how.resolve = resolve;
    return syscall4(SYS_OPENAT2, dfd, (long)path, (long)&how, sizeof(how));
}

/** Fail with `why` unless `got` is the error `err`. */
static void want_err(long got, int err, const char *why)
{
    if (got >= 0) {
        syscall1(SYS_CLOSE, got);
    }
    if (got != -err) {
        char line[160];
        size_t n = strlen(why);

        if (n > sizeof(line) - 24) {
            n = sizeof(line) - 24;
        }
        copy(line, why, n);
        copy(line + n, ": got ", 6);
        n += 6;
        if (got < 0) {
            line[n++] = '-';
            got = -got;
        }
        decimal(line + n, (unsigned long)got);
        fail(line);
    }
}

/** The inode number of the open file `fd`, or 0 when fstat fails. */
static unsigned long long ino_of(int fd)
{
    unsigned char st[KSTAT_SIZE];
    unsigned long long ino;

    clear(st, sizeof(st));
    if (syscall2(SYS_FSTAT, fd, (long)st) != 0) {
        return 0;
    }
    copy(&ino, st + KSTAT_INO, sizeof(ino));
    return ino;
}

/** Fail with `why` unless `got` is a descriptor, of the file D/a/f when
 * `is_f`; close it. */
static void want_open(long got, int is_f, const char *why)
{
    unsigned long long ino;

    if (got < 0) {
        fail(why);
    }
    ino = ino_of((int)got);
    syscall1(SYS_CLOSE, got);
    if (is_f && ino != ino_f) {
        fail(why);
    }
}

/** Make the tree, and return the descriptors of D in `*dfd` and D/a in
 * `*afd`. */
static void make_tree(int *dfd, int *afd)
{
    long fd;

    if (syscall2(SYS_MKDIR, (long)in_dir("a"), 0755) != 0 ||
        syscall2(SYS_MKDIR, (long)in_dir("a/b"), 0755) != 0) {
        fail("make D/a and D/a/b");
    }
    made_tree = 1;
    fd = syscall3(SYS_OPEN, (long)in_dir("a/f"), O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0 || syscall3(SYS_WRITE, fd, (long)"x", 1) != 1) {
        fail("make D/a/f");
    }
    syscall1(SYS_CLOSE, fd);
    if (syscall2(SYS_SYMLINK, (long)"..", (long)in_dir("a/up")) != 0 ||
        syscall2(SYS_SYMLINK, (long)"f", (long)in_dir("a/lnk")) != 0 ||
        syscall2(SYS_SYMLINK, (long)".", (long)in_dir("a/b/in")) != 0 ||
        syscall2(SYS_SYMLINK, (long)"/a/f", (long)in_dir("a/abs")) != 0 ||
        syscall2(SYS_SYMLINK, (long)"../../..", (long)in_dir("a/out")) != 0) {
        fail("make the links in D/a");
    }
    *dfd = (int)syscall3(SYS_OPEN, (long)dir, O_RDONLY | O_DIRECTORY, 0);
    *afd = (int)syscall3(SYS_OPEN, (long)in_dir("a"), O_RDONLY | O_DIRECTORY, 0);
    fd = syscall3(SYS_OPEN, (long)in_dir("a/f"), O_RDONLY, 0);
    if (*dfd < 0 || *afd < 0 || fd < 0) {
        fail("open D, D/a and D/a/f");
    }
    ino_f = ino_of((int)fd);
    syscall1(SYS_CLOSE, fd);
}

/** The size rows, from D/a. */
static void size_rows(int afd)
{
    long r;

    big.how.flags = O_RDONLY;
    want_err(syscall4(SYS_OPENAT2, afd, (long)"f", (long)&big, 23), EINVAL,
             "size: 23 bytes was not EINVAL");
    want_err(syscall4(SYS_OPENAT2, afd, (long)"f", (long)&big, 4097), E2BIG,
             "size: a page and a byte was not E2BIG");
    r = syscall4(SYS_OPENAT2, afd, (long)"f", (long)&big, sizeof(big));
    want_open(r, 1, "size: 40 bytes with zeros past 24 did not open D/a/f");
    big.bytes[30] = 1;
    want_err(syscall4(SYS_OPENAT2, afd, (long)"f", (long)&big, sizeof(big)), E2BIG,
             "size: a byte past 24 that is not zero was not E2BIG");
    big.bytes[30] = 0;
}

/** The checks of the flags and the mode, from D/a. */
static void flag_rows(int afd)
{
    want_err(o2(afd, "f", 1ull << 40, 0, 0), EINVAL, "flags: an unknown flag was not EINVAL");
    want_err(o2(afd, "f", O_RDONLY, 0644, 0), EINVAL,
             "flags: a mode without O_CREAT was not EINVAL");
    want_err(o2(afd, "n", O_WRONLY | O_CREAT, 010644, 0), EINVAL,
             "flags: a mode bit above 07777 was not EINVAL");
    want_err(o2(afd, "f", O_RDONLY, 0, 0x40), EINVAL,
             "flags: an unknown RESOLVE_ flag was not EINVAL");
    want_err(o2(afd, "f", O_RDONLY, 0, RESOLVE_BENEATH | RESOLVE_IN_ROOT), EINVAL,
             "flags: BENEATH with IN_ROOT was not EINVAL");
    want_err(o2(afd, "f", O_PATH | O_RDWR, 0, 0), EINVAL,
             "flags: O_PATH with O_RDWR was not EINVAL");
    want_err(o2(afd, "n", O_CREAT | O_DIRECTORY, 0644, 0), EINVAL,
             "flags: O_CREAT with O_DIRECTORY was not EINVAL");
    want_err(o2(afd, "n", O_WRONLY | O_CREAT, 0644, RESOLVE_CACHED), EAGAIN,
             "flags: CACHED with O_CREAT was not EAGAIN");
}

/** Write "/proc/self/fd/" and the decimal `fd`, then `tail`, into `out`. */
static void fd_path(char *out, int fd, const char *tail)
{
    static const char head[] = "/proc/self/fd/";
    char digits[12];
    int n = 0;

    copy(out, head, sizeof(head) - 1);
    out += sizeof(head) - 1;
    do {
        digits[n++] = (char)('0' + fd % 10);
        fd /= 10;
    } while (fd);
    while (n) {
        *out++ = digits[--n];
    }
    copy(out, tail, strlen(tail) + 1);
}

/** The rows of NO_SYMLINKS and NO_MAGICLINKS. */
static void link_rows(int afd)
{
    char path[48];

    want_err(o2(afd, "lnk", O_RDONLY, 0, RESOLVE_NO_SYMLINKS), ELOOP,
             "nosymlinks: a link at the end was not ELOOP");
    want_err(o2(afd, "up/a/f", O_RDONLY, 0, RESOLVE_NO_SYMLINKS), ELOOP,
             "nosymlinks: a link on the way was not ELOOP");
    want_open(o2(afd, "lnk", O_PATH | O_NOFOLLOW, 0, RESOLVE_NO_SYMLINKS), 0,
              "nosymlinks: O_PATH with O_NOFOLLOW did not open the link");
    want_open(o2(afd, "f", O_RDONLY, 0, RESOLVE_NO_SYMLINKS), 1,
              "nosymlinks: a path with no link did not open");
    want_err(o2(AT_FDCWD, "/proc/self/status", O_RDONLY, 0, RESOLVE_NO_SYMLINKS), ELOOP,
             "nosymlinks: /proc/self on the way was not ELOOP");
    want_err(o2(AT_FDCWD, "/proc/self", O_RDONLY, 0, RESOLVE_NO_SYMLINKS), ELOOP,
             "nosymlinks: /proc/self at the end was not ELOOP");
    want_open(o2(AT_FDCWD, "/proc/self", O_PATH | O_NOFOLLOW, 0, RESOLVE_NO_SYMLINKS), 0,
              "nosymlinks: O_PATH did not keep the self link");
    report_held();

    fd_path(path, afd, "");
    want_err(o2(AT_FDCWD, path, O_RDONLY | O_DIRECTORY, 0, RESOLVE_NO_MAGICLINKS), ELOOP,
             "nomagic: /proc/self/fd/N at the end was not ELOOP");
    fd_path(path, afd, "/f");
    want_err(o2(AT_FDCWD, path, O_RDONLY, 0, RESOLVE_NO_MAGICLINKS), ELOOP,
             "nomagic: /proc/self/fd/N on the way was not ELOOP");
    want_open(o2(afd, "lnk", O_RDONLY, 0, RESOLVE_NO_MAGICLINKS), 1,
              "nomagic: an ordinary link was not followed");
}

/** A scoped absolute walk checks its anchor even when its names match
 * the caller's working directory. Keep all changes in a child; 0 on pass. */
static int inroot_search(int dfd)
{
    long pid;
    int status = 0;

    if (syscall2(SYS_MKDIR, (long)in_dir("tmp"), 0755) != 0 ||
        syscall2(SYS_FCHMOD, dfd, 0700) != 0) {
        return -1;
    }
    pid = syscall0(SYS_FORK);
    if (pid == 0) {
        long rc;

        if (syscall1(SYS_CHDIR, (long)"/tmp") != 0 || syscall1(SYS_SETUID, 65534) != 0) {
            syscall1(SYS_EXIT, 2);
        }
        rc = o2(dfd, "/tmp", O_RDONLY | O_DIRECTORY, 0, RESOLVE_IN_ROOT);
        if (rc >= 0) {
            syscall1(SYS_CLOSE, rc);
        }
        syscall1(SYS_EXIT, rc == -EACCES ? 0 : 3);
    }
    if (pid < 0 || syscall3(SYS_WAITPID, pid, (long)&status, 0) != pid) {
        status = 1;
    }
    syscall2(SYS_FCHMOD, dfd, 0755);
    return status == 0 ? 0 : -1;
}

/** A final descriptor link must stay on the mount of its /proc directory.
 * Check both a target on tmpfs and a target on this same proc mount. */
static void fd_mount_rows(int afd)
{
    char number[24];
    long proc = syscall3(SYS_OPEN, (long)"/proc/self/fd", O_RDONLY | O_DIRECTORY, 0);
    long status = syscall3(SYS_OPEN, (long)"/proc/self/status", O_RDONLY, 0);

    if (proc < 0 || status < 0) {
        fail("noxdev: open proc directory and status");
    }
    decimal(number, (unsigned long)afd);
    want_err(o2((int)proc, number, O_RDONLY | O_DIRECTORY, 0, RESOLVE_NO_XDEV), EXDEV,
             "noxdev: the final descriptor link crossed to tmpfs");
    want_open(o2((int)proc, number, O_PATH | O_NOFOLLOW, 0, RESOLVE_NO_XDEV), 0,
              "noxdev: the descriptor link itself did not open");
    decimal(number, (unsigned long)status);
    want_open(o2((int)proc, number, O_RDONLY, 0, RESOLVE_NO_XDEV), 0,
              "noxdev: a target on the same proc mount did not open");
    syscall1(SYS_CLOSE, status);
    syscall1(SYS_CLOSE, proc);
}

/** The rows of NO_XDEV, BENEATH and IN_ROOT. */
static void scope_rows(int dfd, int afd)
{
    want_err(o2(dfd, "..", O_RDONLY | O_DIRECTORY, 0, RESOLVE_NO_XDEV), EXDEV,
             "noxdev: .. out of the tmpfs was not EXDEV");
    want_err(o2(AT_FDCWD, "/proc/self/status", O_RDONLY, 0, RESOLVE_NO_XDEV), EXDEV,
             "noxdev: /proc from the root was not EXDEV");
    want_open(o2(dfd, "a/f", O_RDONLY, 0, RESOLVE_NO_XDEV), 1,
              "noxdev: a file on the same mount did not open");
    fd_mount_rows(afd);
    report_held();

    want_open(o2(afd, "f", O_RDONLY, 0, RESOLVE_BENEATH), 1, "beneath: f did not open");
    want_open(o2(afd, "b/../f", O_RDONLY, 0, RESOLVE_BENEATH), 1, "beneath: b/../f did not open");
    want_err(o2(afd, "../a/f", O_RDONLY, 0, RESOLVE_BENEATH), EXDEV,
             "beneath: ../a/f was not EXDEV");
    want_err(o2(afd, "/a/f", O_RDONLY, 0, RESOLVE_BENEATH), EXDEV,
             "beneath: an absolute path was not EXDEV");
    want_err(o2(afd, "up/a/f", O_RDONLY, 0, RESOLVE_BENEATH), EXDEV,
             "beneath: .. through a link was not EXDEV");
    want_err(o2(afd, "abs", O_RDONLY, 0, RESOLVE_BENEATH), EXDEV,
             "beneath: an absolute link was not EXDEV");
    report_held();

    want_open(o2(dfd, "/a/f", O_RDONLY, 0, RESOLVE_IN_ROOT), 1, "inroot: /a/f did not reach D/a/f");
    want_open(o2(dfd, "../../a/f", O_RDONLY, 0, RESOLVE_IN_ROOT), 1,
              "inroot: ../../a/f did not reach D/a/f");
    want_open(o2(dfd, "a/abs", O_RDONLY, 0, RESOLVE_IN_ROOT), 1,
              "inroot: the absolute link did not reach D/a/f");
    want_open(o2(dfd, "a/out/a/f", O_RDONLY, 0, RESOLVE_IN_ROOT), 1,
              "inroot: a link that climbs past D did not stay at D");
    want_err(o2(dfd, "/proc/self/status", O_RDONLY, 0, RESOLVE_IN_ROOT), ENOENT,
             "inroot: /proc was found in D");
    if (inroot_search(dfd) != 0) {
        fail("inroot: a working-directory name bypassed the anchor's search check");
    }
}

/** The rows of CACHED and of O_CREAT under BENEATH and IN_ROOT. */
static void create_rows(int dfd, int afd)
{
    unsigned char st[KSTAT_SIZE];

    clear(st, sizeof(st));
    syscall2(SYS_STAT, (long)in_dir("a/f"), (long)st);
    want_open(o2(afd, ".", O_RDONLY | O_DIRECTORY, 0, RESOLVE_CACHED), 0, "cached: . did not open");
    want_open(o2(afd, "f", O_RDONLY, 0, RESOLVE_CACHED), 1,
              "cached: a file just looked up did not open");
    want_open(o2(afd, "b", O_RDONLY | O_DIRECTORY, 0, RESOLVE_CACHED), 0,
              "cached: a directory did not open");
    report_held();

    want_open(o2(afd, "b/new", O_WRONLY | O_CREAT, 0600, RESOLVE_BENEATH), 0,
              "create: b/new under BENEATH was not made");
    want_open(syscall3(SYS_OPEN, (long)in_dir("a/b/new"), O_RDONLY, 0), 0,
              "create: D/a/b/new is not there");
    want_err(o2(afd, "../new", O_WRONLY | O_CREAT, 0600, RESOLVE_BENEATH), EXDEV,
             "create: ../new under BENEATH was not EXDEV");
    want_err(syscall3(SYS_OPEN, (long)in_dir("new"), O_RDONLY, 0), ENOENT,
             "create: the refused ../new was made");
    want_open(o2(dfd, "/a/b/new2", O_WRONLY | O_CREAT | O_EXCL, 0600, RESOLVE_IN_ROOT), 0,
              "create: /a/b/new2 under IN_ROOT was not made");
    want_open(syscall3(SYS_OPEN, (long)in_dir("a/b/new2"), O_RDONLY, 0), 0,
              "create: D/a/b/new2 is not there");
}

/** Write `text` to the walk gate, or fail `why`. */
static void gate_write(const char *text, const char *why)
{
    long n = (long)strlen(text);

    if (syscall3(SYS_WRITE, gate_wfd, (long)text, n) != n) {
        fail(why);
    }
}

/** The walk gate's count of `name`, from its line (debugfs(5)), or fail
 * `why`. */
static unsigned gate_count(const char *name, const char *why)
{
    char line[512];
    long n = syscall3(SYS_LSEEK, gate_rfd, 0, SEEK_SET) != 0
                 ? -1
                 : syscall3(SYS_READ, gate_rfd, (long)line, sizeof(line) - 1);
    size_t m = strlen(name), k;
    unsigned value = 0;
    long i;

    if (n <= 0) {
        fail(why);
    }
    line[n] = '\0';
    for (i = 0; i + (long)m + 2 <= n; i++) {
        for (k = 0; k < m && line[i + 1 + (long)k] == name[k]; k++) {
        }
        if (line[i] == ' ' && k == m && line[i + 1 + (long)m] == ' ') {
            break;
        }
    }
    if (i + (long)m + 2 > n) {
        fail(why);
    }
    for (i += (long)m + 2; line[i] >= '0' && line[i] <= '9'; i++) {
        value = value * 10u + (unsigned)(line[i] - '0');
    }
    return value;
}

/** Arm the walk gate for the process `pid` at the event `event`, or
 * "count" for none, with its counts from zero, or fail `why`. */
static void gate_arm(int pid, const char *event, const char *why)
{
    char text[40];
    char *end;

    copy(text, "arm ", 4);
    end = decimal(text + 4, (unsigned long)pid);
    *end++ = ' ';
    copy(end, event, strlen(event) + 1);
    gate_write(text, why);
}

/** Open the walk gate for writing and reading, or fail. */
static void gate_open(void)
{
    gate_wfd = (int)syscall3(SYS_OPEN, (long)WALK_GATE, O_WRONLY, 0);
    gate_rfd = (int)syscall3(SYS_OPEN, (long)WALK_GATE, O_RDONLY, 0);
    if (gate_wfd < 0 || gate_rfd < 0) {
        fail("renames: open " WALK_GATE);
    }
}

/**
 * The renames row's child: wait for a byte on `in`, open b/in/../f from D/a,
 * `afd`, under BENEATH, and exit 0 when that opened D/a/f, 11 for EAGAIN
 * and 12 for anything else. It does not return.
 */
static void gate_child_run(int in, int afd)
{
    char byte;
    long fd;

    if (syscall3(SYS_READ, in, (long)&byte, 1) != 1) {
        syscall1(SYS_EXIT, 12);
    }
    fd = o2(afd, "b/in/../f", O_RDONLY, 0, RESOLVE_BENEATH);
    if (fd == -EAGAIN) {
        syscall1(SYS_EXIT, 11);
    }
    syscall1(SYS_EXIT, fd >= 0 && ino_of((int)fd) == ino_f ? 0 : 12);
}

/**
 * The renames row: a child opens b/in/../f from D/a, `afd`, under BENEATH;
 * the walk gate stops its walk before the `..`, once it has followed the link
 * `in` of b, which leads to b; the probe renames D/a/b to D/a/c and back
 * RENAMES times and lets the walk go on. The child must open D/a/f, and the
 * gate must count the walk's giving up or going round.
 */
static void rename_rows(int afd)
{
    char b[256], c[256];
    int status, i;
    long r;

    copy(b, in_dir("a/b"), strlen(in_dir("a/b")) + 1);
    copy(c, in_dir("a/c"), strlen(in_dir("a/c")) + 1);
    gate_open();
    if (syscall1(SYS_PIPE, (long)gate_pipe) != 0) {
        fail("renames: pipe");
    }
    gate_child = (int)syscall1(SYS_FORK, 0);
    if (gate_child == 0) {
        syscall1(SYS_CLOSE, gate_pipe[1]);
        gate_child_run(gate_pipe[0], afd);
    }
    syscall1(SYS_CLOSE, gate_pipe[0]);
    if (gate_child < 0) {
        gate_child = 0;
        syscall1(SYS_CLOSE, gate_pipe[1]);
        fail("renames: fork");
    }
    gate_arm(gate_child, "cached", "renames: arm the walk gate");
    r = syscall3(SYS_WRITE, gate_pipe[1], (long)"x", 1);
    syscall1(SYS_CLOSE, gate_pipe[1]);
    if (r != 1) {
        fail("renames: start the child");
    }
    while (gate_count("waiting", "renames: read the walk gate") != 1) {
        if (syscall4(SYS_WAIT4, gate_child, (long)&status, WNOHANG, 0) == gate_child) {
            gate_child = 0;
            fail("renames: the child's walk did not stop past its link");
        }
        syscall0(SYS_SCHED_YIELD);
    }
    for (i = 0; i < RENAMES; i++) {
        if (syscall2(SYS_RENAME, (long)(i % 2 ? c : b), (long)(i % 2 ? b : c)) != 0) {
            fail("renames: rename D/a/b while the walk stands in it");
        }
    }
    gate_write("release", "renames: release the walk gate");
    r = syscall4(SYS_WAIT4, gate_child, (long)&status, 0, 0);
    gate_child = 0;
    if (r <= 0 || (status & 0x7f) != 0) {
        fail("renames: the child did not exit");
    }
    if (((status >> 8) & 0xff) == 11) {
        fail("renames: b/in/../f under BENEATH was EAGAIN after renames during its walk");
    }
    if (((status >> 8) & 0xff) != 0) {
        fail("renames: b/in/../f under BENEATH did not open f after renames during its walk");
    }
    if (gate_count("miss", "renames: read the walk gate") == 0 &&
        gate_count("restart", "renames: read the walk gate") == 0) {
        fail("renames: the walk did not go round again after the renames");
    }
    gate_write("off", "renames: stop the walk gate");
}

/** The eagain row: CACHED with O_TRUNC is EAGAIN from D/a, `afd`, and the
 * walk gate, armed for the probe, counts no walk for it. */
static void eagain_rows(int afd)
{
    gate_arm((int)syscall0(SYS_GETPID), "count", "eagain: arm the walk gate");
    want_err(o2(afd, "f", O_RDONLY | O_TRUNC, 0, RESOLVE_BENEATH | RESOLVE_CACHED), EAGAIN,
             "eagain: CACHED with O_TRUNC was not EAGAIN");
    if (gate_count("full", "eagain: read the walk gate") != 0 ||
        gate_count("unlocked", "eagain: read the walk gate") != 0) {
        fail("eagain: CACHED with O_TRUNC walked before its EAGAIN");
    }
    gate_write("off", "eagain: stop the walk gate");
}

/** Whether the strings `a` and `b` are the same. */
static int same(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

/**
 * Copy the program the probe runs, /proc/self/exe, to D/o2copy with mode
 * 0755, and return the copy's inode number, or fail.
 */
static unsigned long long exe_copy(void)
{
    static char buf[4096];
    unsigned long long ino;
    long in, out, n;

    in = syscall3(SYS_OPEN, (long)"/proc/self/exe", O_RDONLY, 0);
    out = syscall3(SYS_OPEN, (long)in_dir(EXE_COPY), O_WRONLY | O_CREAT | O_EXCL, 0755);
    if (in < 0 || out < 0) {
        fail("exe: open /proc/self/exe and make D/" EXE_COPY);
    }
    while ((n = syscall3(SYS_READ, in, (long)buf, sizeof(buf))) > 0 &&
           syscall3(SYS_WRITE, out, (long)buf, n) == n) {
    }
    ino = ino_of((int)out);
    syscall1(SYS_CLOSE, in);
    syscall1(SYS_CLOSE, out);
    if (n != 0 || ino == 0) {
        fail("exe: copy the probe to D/" EXE_COPY);
    }
    return ino;
}

/**
 * The exe row's child: run D/o2copy with "hold", its standard input the
 * read end of `go` and its standard output the write end of `ready`, and
 * exit 12 when that fails. It does not return.
 */
static void exe_child_run(const int go[2], const int ready[2])
{
    char *argv[3];
    char *envp[1];

    argv[0] = (char *)"openat2probe";
    argv[1] = (char *)"hold";
    argv[2] = 0;
    envp[0] = 0;
    if (syscall2(SYS_DUP2, go[0], 0) != 0 || syscall2(SYS_DUP2, ready[1], 1) != 1) {
        syscall1(SYS_EXIT, 12);
    }
    syscall1(SYS_CLOSE, go[1]);
    syscall1(SYS_CLOSE, ready[0]);
    if (go[0] != 0) {
        syscall1(SYS_CLOSE, go[0]);
    }
    if (ready[1] != 1) {
        syscall1(SYS_CLOSE, ready[1]);
    }
    syscall3(SYS_EXECVE, (long)in_dir(EXE_COPY), (long)argv, (long)envp);
    syscall1(SYS_EXIT, 12);
}

/**
 * The exe row: a child runs D/o2copy, which writes a byte once it runs and
 * exits at the end of its input, and the probe opens /proc/CHILD/exe under
 * CACHED. The walk reaches the copy through the link and records its entry,
 * D/o2copy; the open must give the copy, or EAGAIN, as Linux's walk under
 * RESOLVE_CACHED answers a link of /proc, and never a file of another name.
 */
static void exe_rows(void)
{
    unsigned long long ino = exe_copy(), got = 0;
    int go[2], ready[2], status;
    char path[40], *end;
    char byte;
    long fd, r;

    if (syscall1(SYS_PIPE, (long)go) != 0) {
        fail("exe: pipe");
    }
    if (syscall1(SYS_PIPE, (long)ready) != 0) {
        syscall1(SYS_CLOSE, go[0]);
        syscall1(SYS_CLOSE, go[1]);
        fail("exe: pipe");
    }
    exe_child = (int)syscall1(SYS_FORK, 0);
    if (exe_child == 0) {
        exe_child_run(go, ready);
    }
    syscall1(SYS_CLOSE, go[0]);
    syscall1(SYS_CLOSE, ready[1]);
    r = exe_child > 0 ? syscall3(SYS_READ, ready[0], (long)&byte, 1) : -1;
    syscall1(SYS_CLOSE, ready[0]);
    copy(path, "/proc/", 6);
    end = decimal(path + 6, (unsigned long)(exe_child > 0 ? exe_child : 0));
    copy(end, "/exe", 5);
    fd = r == 1 ? o2(AT_FDCWD, path, O_RDONLY, 0, RESOLVE_CACHED) : -1;
    if (fd >= 0) {
        got = ino_of((int)fd);
        syscall1(SYS_CLOSE, fd);
    }
    syscall1(SYS_CLOSE, go[1]);
    if (exe_child < 0) {
        exe_child = 0;
        fail("exe: fork");
    }
    if (r != 1) {
        fail("exe: the copy in D did not start");
    }
    r = syscall4(SYS_WAIT4, exe_child, (long)&status, 0, 0);
    exe_child = 0;
    if (r <= 0 || status != 0) {
        fail("exe: the copy in D did not exit 0");
    }
    if (fd < 0) {
        want_err(fd, EAGAIN,
                 "exe: CACHED of /proc/PID/exe neither opened the program nor was EAGAIN");
    } else if (got != ino) {
        fail("exe: CACHED of /proc/PID/exe opened a file other than the program's");
    }
}

void probe_main(unsigned long *sp);

PROBE_SP_ENTRY;

/**
 * Take `dir=PATH` from the arguments (probe_args.h), make the tree, run
 * the groups in order and remove the tree. `_start` calls it with the
 * initial stack.
 */
void probe_main(unsigned long *sp)
{
    static const char *const plan[] = {"size",    "flags",  "nosymlinks", "nomagic", "noxdev",
                                       "beneath", "inroot", "cached",     "create",  "renames",
                                       "eagain",  "exe",    "cleanup"};
    char **argv = (char **)(sp + 1);
    int dfd = -1, afd = -1;
    char byte;
    int i;

    if (sp[0] == 2 && same(argv[1], "hold")) {
        syscall3(SYS_WRITE, 1, (long)"x", 1);
        while (syscall3(SYS_READ, 0, (long)&byte, 1) > 0) {
        }
        syscall1(SYS_EXIT, 0);
    }
    report_begin(report_case(argv + sp[0] + 1, "guest.default.openat2probe"));
    for (i = 0; i < (int)(sizeof(plan) / sizeof(plan[0])); i++) {
        report_plan(plan[i]);
    }
    probe_args((int)sp[0], argv);
    dir = probe_arg("dir", dir);
    if (!probe_arg("dir", 0)) {
        if (syscall2(SYS_MKDIR, (long)dir, 0755) != 0) {
            fail("make o2probe.d");
        }
        made_dir = 1;
        if (syscall5(SYS_MOUNT, (long)"tmpfs", (long)dir, (long)"tmpfs", 0, 0) != 0) {
            fail("mount a tmpfs on o2probe.d");
        }
        mounted = 1;
    }
    make_tree(&dfd, &afd);

    size_rows(afd);
    report_held();
    flag_rows(afd);
    report_held();
    link_rows(afd);
    report_held();
    scope_rows(dfd, afd);
    report_held();
    create_rows(dfd, afd);
    report_held();
    rename_rows(afd);
    report_held();
    eagain_rows(afd);
    report_held();
    exe_rows();
    report_held();

    syscall1(SYS_CLOSE, dfd);
    syscall1(SYS_CLOSE, afd);
    if (cleanup() != 0) {
        fail("cleanup: the tree or the tmpfs was not removed");
    }
    report_held();
    report_end();
    puts("OPENAT2PROBE OK");
    syscall1(SYS_EXIT, 0);
    __builtin_unreachable();
}
