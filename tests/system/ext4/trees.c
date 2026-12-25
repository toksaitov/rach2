/*
 * trees.c: the load `trees` of the ext4 suite, for two systems and several
 * volumes, each on a partition of the first disk. One system fills a volume,
 * cuts what it made or removes it all, and both look at it: a look writes a
 * line for each name, with all that a program can ask of it, to a file on the
 * second disk, and the host holds the lines of the two systems against each
 * other.
 *
 * What a volume gets is every kind of thing that ext4 keeps in a place of its
 * own: files by each way to a hole, to an unwritten block and to a map of
 * several levels, times, owners and device numbers that need the wide fields,
 * attributes and ACLs in the inode, in a block and in a block of several files,
 * short and long links, and directories of many and of long names.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "../ext2cut/cut.h"

/* What <linux/falloc.h> and <linux/fs.h> have and musl lacks. */
#define KEEP_SIZE 0x01
#define PUNCH     0x02
#define COLLAPSE  0x08
#define ZERO      0x10
#define INSERT    0x20
#define GET_FLAGS _IOR('f', 1, long)
#define SET_FLAGS _IOW('f', 2, long)
#define GET_GEN   _IOR('v', 1, long)
#define FL_SYNC   0x00000008
#define FL_FIXED  0x00000010
#define FL_APPEND 0x00000020
#define FL_NODUMP 0x00000040
#define FL_NOTIME 0x00000080

/* Where the second disk is mounted, an ext2 volume for the lines alone. */
#define DESK      "/desk"
#define PIECE     65536
#define PATHS     8192
/* The file that holds the blocks below 2^32 (`claim_low`). */
#define LOW       VOLUME "/low"
/* A file longer than this is read at its ends and at `far_at` alone. */
#define LONG_FILE (64LL << 20)
/* The names of the directory `names` and of `long`, whose names take a block
 * for every few, and the files that they are links of. */
#define NAMES     2500
#define LONGS     1200
#define TARGETS   8
/* More directories than one without dir_nlink counts, 65,000 with its own two
 * names. */
#define CROWD     65300
/* The directories of a volume that is larger than 2^32 blocks. */
#define WIDE      40
/* The user and the group that `look` asks every permission for. */
#define SOMEBODY  1000
/* The names of a directory for which it asks: an answer takes longer than all
 * else a look does with a name. */
#define ASKED     3000
#define THEIRS    100

static long bs;          /* the volume's block */
static unsigned next_id; /* the number of the next file */
static int paper = -1;   /* the file that takes the lines */
static char sheet[1 << 20];
static size_t on_sheet;

/* ---- the lines ---------------------------------------------------------- */

/** Write what is on the sheet to the file. */
static void turn_over(void)
{
    require(write(paper, sheet, on_sheet) == (ssize_t)on_sheet, "write the look's lines");
    on_sheet = 0;
}

/** Add the `len` bytes at `p` to the look's lines. */
static void note(const char *p, size_t len)
{
    size_t n;

    for (; len > 0; p += n, len -= n) {
        n = sizeof(sheet) - on_sheet < len ? sizeof(sheet) - on_sheet : len;
        memcpy(sheet + on_sheet, p, n);
        on_sheet += n;
        if (on_sheet == sizeof(sheet))
            turn_over();
    }
}

/** Add `text` to the lines, each byte that is no plain character as \xx. */
static void note_text(const char *text)
{
    static const char hex[] = "0123456789abcdef";
    char out[3] = "\\";

    for (; *text != '\0'; text++) {
        unsigned char c = (unsigned char)*text;

        if (c > ' ' && c < 0x7F && c != '\\') {
            note(text, 1);
            continue;
        }
        out[1] = hex[c >> 4];
        out[2] = hex[c & 15];
        note(out, 3);
    }
}

/* ---- making things ------------------------------------------------------ */

/** The path of `name` in the directory `dir` of the volume, in a buffer of the
 * function's, of which the last four are good. */
static const char *in(const char *dir, const char *name)
{
    static char buf[4][PATHS];
    static int n;

    n = (n + 1) % 4;
    snprintf(buf[n], sizeof(buf[n]), VOLUME "/%s%s%s", dir, dir[0] && name[0] ? "/" : "", name);
    return buf[n];
}

/** `name` with the number `k` behind it, in a buffer as `in` has them. */
static const char *numbered(const char *name, long k)
{
    static char buf[4][64];
    static int n;

    n = (n + 1) % 4;
    snprintf(buf[n], sizeof(buf[n]), "%s.%ld", name, k);
    return buf[n];
}

/** Make the directory `dir` of the volume. */
static void directory(const char *dir)
{
    require(mkdir(in(dir, ""), 0755) == 0, dir);
}

/** Write `len` bytes of file `id` at `at`, wherever that is, as those of its
 * generation `gen`. Return 0 when no file of this kind reaches so far. */
static int put(int fd, unsigned id, unsigned gen, long long at, long long len)
{
    static char buf[PIECE + 2 * RECORD];
    long before, n;

    for (; len > 0; at += n, len -= n) {
        before = (long)(at % RECORD);
        n = len < PIECE ? (long)len : PIECE;
        records(buf, id, gen, at - before, (before + n + RECORD - 1) / RECORD * RECORD);
        errno = 0;
        if (pwrite(fd, buf + before, (size_t)n, at) != n) {
            require(errno == EFBIG, "write a file");
            return 0;
        }
    }
    return 1;
}

/** Make an empty file at `p`; return its descriptor. */
static int make(const char *p)
{
    int fd = open(p, O_CREAT | O_EXCL | O_RDWR, 0644);

    require(fd >= 0, p);
    next_id++;
    return fd;
}

/** Make a file of `len` bytes at `p`. */
static void make_whole(const char *p, long long len)
{
    int fd = make(p);

    require(put(fd, next_id, 1, 0, len) && close(fd) == 0, p);
}

/** Change the blocks of a file by fallocate(2), where its kind of map has the
 * mode: one with pointers has few of them. */
static void claim(int fd, int mode, long long at, long long len)
{
    require(fallocate(fd, mode, at, len) == 0 || errno == EOPNOTSUPP || errno == ENOSYS ||
                errno == EINVAL || errno == EFBIG,
            "fallocate");
}

/** Block `k` of the ones far out that a long file is written and read at, or
 * -1 behind the last. */
static long long far_at(int k)
{
    static const long long blocks[] = {1LL << 14, 1LL << 20, 1LL << 24,
                                       1LL << 28, 1LL << 30, (1LL << 32) - 2};

    return k < (int)(sizeof(blocks) / sizeof(blocks[0])) ? blocks[k] : -1;
}

/** Files by their sizes: each edge of a small file's map. */
static void make_sizes(void)
{
    long long size[] = {0,      1,          59,          60,
                        61,     128,        bs - 1,      bs,
                        bs + 1, 12 * bs,    12 * bs + 1, (12 + bs / 4) * (long long)bs,
                        0,      3145728 + 7};
    size_t k;

    size[12] = size[11] + 1;
    for (k = 0; k < sizeof(size) / sizeof(size[0]); k++)
        make_whole(in("files", numbered("size", (long)k)), size[k]);
}

/** Files with a hole behind each block, written from the front, from the back
 * and in no order, enough for a tree of several levels. */
static void make_holes(void)
{
    static const long count[] = {1500, 600, 600, 90};
    long k, i, at;
    int fd;

    for (k = 0; k < 4; k++) {
        fd = make(in("files", numbered("holes", k)));
        for (i = 0; i < count[k]; i++) {
            at = k == 1 ? count[k] - 1 - i : k == 2 ? i * 7 % count[k] : i;
            require(put(fd, next_id, 1, at * 2 * bs + k, bs / 2), "a file of holes");
        }
        require(close(fd) == 0, "a file of holes");
    }
}

/** Files that reach far, one with a block at each distance and one for each. */
static void make_far(void)
{
    int k, n, fd;

    for (n = -1; far_at(n + 1) >= 0; n++) {
        fd = make(in("files", numbered("far", n + 1)));
        for (k = n < 0 ? 0 : n; far_at(k) >= 0 && (n < 0 || k == n); k++)
            if (!put(fd, next_id, 1, far_at(k) * bs, bs))
                break;
        require(close(fd) == 0, "a file that reaches far");
    }
}

/** Files with blocks that nobody wrote, by each mode of fallocate(2). */
static void make_claimed(void)
{
    int k, fd;

    for (k = 0; k < 8; k++) {
        fd = make(in("files", numbered("claimed", k)));
        if (k >= 2)
            require(put(fd, next_id, 1, 0, 64LL * bs - 5), "a file");
        if (k == 0) {
            claim(fd, 0, 0, 64LL * bs);
            require(put(fd, next_id, 2, 5LL * bs + 3, 9) &&
                        put(fd, next_id, 2, 20LL * bs, 10LL * bs) &&
                        put(fd, next_id, 2, 63LL * bs, bs),
                    "a claimed file");
        } else if (k == 1) {
            claim(fd, KEEP_SIZE, 0, 100LL * bs);
            require(put(fd, next_id, 2, 0, 10LL * bs + 100), "a claimed file");
        } else if (k == 2) {
            claim(fd, PUNCH | KEEP_SIZE, 3LL * bs + 100, 7LL * bs);
        } else if (k == 3) {
            claim(fd, ZERO, 5LL * bs + 1, 15LL * bs);
        } else if (k == 4) {
            claim(fd, COLLAPSE, 4LL * bs, 4LL * bs);
        } else if (k == 5) {
            claim(fd, INSERT, 4LL * bs, 4LL * bs);
        } else if (k == 6) {
            claim(fd, KEEP_SIZE, 64LL * bs, 200LL * bs);
        } else {
            require(ftruncate(fd, 7LL * bs + 13) == 0 && ftruncate(fd, 20LL * bs) == 0,
                    "cut a file and lengthen it");
        }
        require(close(fd) == 0, "a claimed file");
    }
}

/** Do `n` things by chance to the open file `fd` of number `id`. */
static void stir(int fd, unsigned id, long n)
{
    long long at, len;
    unsigned gen = 2;

    for (; n > 0; n--, gen++) {
        at = chance(300 * bs);
        len = 1 + chance(12 * bs);
        switch (chance(8)) {
        case 0:
            require(ftruncate(fd, at) == 0, "cut a file");
            break;
        case 1:
            claim(fd, chance(2) ? KEEP_SIZE : 0, at, len);
            break;
        case 2:
            claim(fd, PUNCH | KEEP_SIZE, at, len);
            break;
        case 3:
            claim(fd, chance(2) ? ZERO : ZERO | KEEP_SIZE, at, len);
            break;
        case 4:
            claim(fd, chance(2) ? COLLAPSE : INSERT, at / bs * bs, (len / bs + 1) * bs);
            break;
        default:
            require(put(fd, id, gen, at, len), "write a file");
        }
    }
}

/** Files that grow in turn, one written through a mapping, one past the page
 * cache, and some stirred by chance. */
static void make_mixed(void)
{
    int one = make(in("files", "turn.0")), other, fd, k;
    unsigned id = next_id;
    char *map;
    void *flat = NULL;

    other = make(in("files", "turn.1"));
    for (k = 0; k < 200; k++)
        require(put(one, id, 1, k * 3000LL, 3000) && put(other, next_id, 1, k * 3000LL, 3000),
                "files that grow in turn");
    require(close(one) == 0 && close(other) == 0, "files that grow in turn");
    fd = make(in("files", "mapped"));
    require(ftruncate(fd, 10 * bs + 100) == 0, "a mapped file");
    map = mmap(NULL, (size_t)(11 * bs), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    require(map != MAP_FAILED, "map a file");
    records(map + bs, next_id, 1, bs, bs);
    records(map + 9 * bs, next_id, 1, 9 * bs, bs + 96);
    require(munmap(map, (size_t)(11 * bs)) == 0 && close(fd) == 0, "a mapped file");
    fd = make(in("files", "direct"));
    require(posix_memalign(&flat, 4096, 65536) == 0, "memory");
    records(flat, next_id, 1, 0, 65536);
    require(fcntl(fd, F_SETFL, O_DIRECT) == 0 && pwrite(fd, flat, 65536, 0) == 65536 &&
                pwrite(fd, flat, 4096, 40 * 4096) == 4096 && close(fd) == 0,
            "a file written past the cache");
    free(flat);
    for (k = 0; k < 12; k++) {
        fd = make(in("files", numbered("mixed", k)));
        stir(fd, next_id, 60);
        require(close(fd) == 0, "a file stirred by chance");
    }
}

/** An ACL in the form of setxattr into `v`, its bytes: rights for the owner,
 * SOMEBODY, `more` other users, the group, the mask and the others. */
static size_t acl(unsigned char *v, unsigned some, unsigned mask, unsigned others, unsigned more)
{
    unsigned char *e = v + 4;
    unsigned n, uid;

    memset(v, 0, 4);
    v[0] = 2;
    for (n = 0; n < more + 5; n++, e += 8) {
        int named = n > 0 && n <= more + 1;

        uid = named ? SOMEBODY + (n - 1) * 70001 : 0xFFFFFFFFU;
        e[0] = (unsigned char)(n == 0          ? 1
                               : named         ? 2
                               : n == more + 2 ? 4
                               : n == more + 3 ? 16
                                               : 32);
        e[2] = (unsigned char)(n == 0          ? 7
                               : n == 1        ? some
                               : n == more + 3 ? mask
                               : n == more + 4 ? others
                                               : 5);
        e[1] = e[3] = 0;
        e[4] = (unsigned char)uid;
        e[5] = (unsigned char)(uid >> 8);
        e[6] = (unsigned char)(uid >> 16);
        e[7] = (unsigned char)(uid >> 24);
    }
    return (size_t)(e - v);
}

/** Give the thing at `p` the attribute `name` of `len` bytes; return 0 when its
 * place has no room for it. */
static int own(const char *p, const char *name, long len)
{
    static char value[PIECE];

    value_of(value, (unsigned)strlen(p), len);
    if (lsetxattr(p, name, value, (size_t)len, 0) == 0)
        return 1;
    require(errno == ENOSPC || errno == ERANGE, name);
    return 0;
}

/** Files with attributes: in the inode, in a block, in both, and in a block
 * that several files share. */
static void make_owned(void)
{
    static const char *const kinds[] = {"empty", "small", "block", "both", "many", "full"};
    const char *p;
    size_t k;
    long i;

    directory("owned");
    for (k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
        p = in("owned", kinds[k]);
        make_whole(p, 100);
        if (k == 0)
            require(own(p, "user.nothing", 0), p);
        if (k == 1 || k == 3)
            require(own(p, "user.small", 30) && own(p, "trusted.t", 7), p);
        if (k == 2 || k == 3)
            require(own(p, "user.large", bs * 3 / 5), p);
        for (i = 0; k == 4 && i < 30; i++)
            require(own(p, numbered("user.n", i), 5 + i % 4), p);
        for (i = 0; k == 5 && i < 400; i++)
            if (!own(p, numbered("user.full", i), 60 + i))
                break;
    }
    for (i = 0; i < 6; i++) {
        p = in("owned", numbered("same", i));
        make_whole(p, 10);
        require(own(p, "user.same", bs / 2), p);
    }
}

/** Files with ACLs that let in and shut out, a directory whose ACL its
 * children take, a capability, and attributes of links and a pipe. */
static void make_ruled(void)
{
    static const unsigned char capable[20] = {0, 0, 0, 2, 0, 4};
    unsigned char v[4096];
    const char *p;
    size_t k;
    long i;

    for (i = 0; i < 8; i++) {
        k = acl(v, i & 1 ? 7 : 0, i & 2 ? 7 : 4, i & 4 ? 7 : 0, i == 7 ? 40 : (unsigned)i);
        p = in("owned", numbered("acl", i));
        make_whole(p, 40);
        require(setxattr(p, "system.posix_acl_access", v, k, 0) == 0, p);
        if (i == 3)
            require(own(p, "user.large", bs * 3 / 5), p);
    }
    p = in("owned", "capable");
    make_whole(p, 40);
    require(setxattr(p, "security.capability", capable, sizeof(capable), 0) == 0, p);
    directory("owned/gives");
    require(setxattr(in("owned/gives", ""), "system.posix_acl_default", v, acl(v, 6, 7, 0, 2), 0) ==
                    0 &&
                own(in("owned/gives", ""), "user.dir", 20),
            "a default ACL");
    make_whole(in("owned/gives", "file"), 10);
    directory("owned/gives/dir");
    make_whole(in("owned/gives/dir", "file"), 10);
    require(symlink("nowhere", in("owned", "link")) == 0 &&
                symlink("nowhere", in("owned", "linked")) == 0 &&
                own(in("owned", "linked"), "trusted.link", bs / 2) &&
                own(in("owned", "link"), "trusted.link", 25) &&
                mkfifo(in("owned", "fifo"), 0600) == 0 &&
                own(in("owned", "fifo"), "trusted.fifo", bs / 2),
            "attributes of a link and a pipe");
}

/** Set the times of the thing at `p` to `sec` and `nsec`. */
static void date(const char *p, long long sec, long nsec)
{
    struct timespec t[2];

    t[0].tv_sec = (time_t)sec;
    t[0].tv_nsec = nsec;
    t[1].tv_sec = (time_t)(sec + 3);
    t[1].tv_nsec = 999999999 - nsec;
    require(utimensat(AT_FDCWD, p, t, AT_SYMLINK_NOFOLLOW) == 0, p);
}

/** Change the flags of the thing at `p`: set `set`, clear `clear`. */
static void flag(const char *p, int set, int clear)
{
    int fd = open(p, O_RDONLY | O_NOFOLLOW), flags = 0;

    require(fd >= 0 && ioctl(fd, GET_FLAGS, &flags) == 0, p);
    flags = (flags | set) & ~clear;
    require(ioctl(fd, SET_FLAGS, &flags) == 0 && close(fd) == 0, p);
}

/** Things that are no files, and the wide and rare values of an inode. */
static void make_special(void)
{
    static const long long when[] = {0,
                                     1,
                                     -1000000000,
                                     2147483647,
                                     2147483648LL,
                                     4294967295LL,
                                     4294967296LL,
                                     8589934592LL,
                                     15032385535LL};
    static const int flags[] = {FL_NODUMP, FL_NOTIME, FL_SYNC, FL_FIXED, FL_APPEND};
    static const long lengths[] = {1, 58, 59, 60, 61, 500, 1000};
    static const dev_t numbers[][2] = {{1, 3}, {255, 255}, {256, 0}, {8, 256}, {259, 70000}};
    static char target[4096];
    struct sockaddr_un at;
    const char *p, *dir;
    size_t k;
    int s;

    directory("special");
    for (k = 0; k < sizeof(when) / sizeof(when[0]); k++) {
        p = in("special", numbered("time", (long)k));
        make_whole(p, 5);
        date(p, when[k], (long)k * 111111111);
    }
    for (k = 0; k < sizeof(numbers) / sizeof(numbers[0]); k++) {
        p = in("special", numbered("node", (long)k));
        require(mknod(p, (k & 1 ? S_IFBLK : S_IFCHR) | 0640,
                      makedev(numbers[k][0], numbers[k][1])) == 0,
                p);
        date(p, 1000000 + (long)k, 5);
    }
    for (k = 0; k < sizeof(lengths) / sizeof(lengths[0]) + 2; k++) {
        long len = k < sizeof(lengths) / sizeof(lengths[0]) ? lengths[k] : bs - 9 + (long)k;

        target_of(target, (unsigned)k + 1, len < 4095 ? len : 4095);
        p = in("special", numbered("link", (long)k));
        require(symlink(target, p) == 0 || (len >= bs && errno == ENAMETOOLONG), p);
    }
    require(mkfifo(in("special", "fifo"), 0622) == 0, "a pipe with a name");
    memset(&at, 0, sizeof(at));
    at.sun_family = AF_UNIX;
    snprintf(at.sun_path, sizeof(at.sun_path), "%s", in("special", "socket"));
    s = socket(AF_UNIX, SOCK_STREAM, 0);
    require(s >= 0 && bind(s, (struct sockaddr *)&at, sizeof(at)) == 0 && close(s) == 0,
            "a socket with a name");
    p = in("special", "owner");
    make_whole(p, 5);
    require(chown(p, 70000, 4000000000U) == 0 && chmod(p, 06755) == 0, p);
    p = in("special", "theirs");
    make_whole(p, 5);
    require(chown(p, SOMEBODY, 65536) == 0 && chmod(p, 0460) == 0, p);
    p = in("special", "group");
    make_whole(p, 5);
    require(chown(p, 65535, THEIRS) == 0 && chmod(p, 0726) == 0, p);
    directory("special/sticky");
    require(chmod(in("special/sticky", ""), 01777) == 0, "a sticky directory");
    directory("special/shut");
    make_whole(in("special/shut", "file"), 5);
    require(chmod(in("special/shut", ""), 0700) == 0, "a closed directory");
    for (k = 0; k < sizeof(flags) / sizeof(flags[0]); k++) {
        p = in("special", numbered("flag", (long)k));
        make_whole(p, 5);
        flag(p, flags[k], 0);
        dir = numbered("special/flagged", (long)k);
        directory(dir);
        make_whole(in(dir, "file"), 5);
        flag(in(dir, ""), flags[k], 0);
    }
}

/** The name `k` of the directory `names`: from one byte to 255, of any bytes a
 * name may have. */
static const char *odd_name(long k)
{
    static char buf[256];
    long len = 1 + k * 37 % 255, i;
    int n = snprintf(buf, sizeof(buf), "%lx", k);

    for (i = n; i < len; i++) {
        buf[i] = (char)(1 + (k * 31 + i * i * 7) % 255);
        if (buf[i] == '/')
            buf[i] = '_';
    }
    buf[len > n ? len : n] = '\0';
    return buf;
}

/** Name `k` of the directory `long`, which holds few of them in a block. */
static const char *long_name(long k)
{
    static char buf[256];
    long len = 240 + k % 16, i;
    int n = snprintf(buf, sizeof(buf), "long-%lx-", k);

    for (i = n; i < len; i++)
        buf[i] = (char)('a' + (k + i) % 26);
    buf[len] = '\0';
    return buf;
}

/** Name `k` in `dir` one more of the files that have many names. */
static void name_it(const char *dir, const char *name, long k)
{
    require(link(in("names.of", numbered("file", k % TARGETS)), in(dir, name)) == 0, name);
}

/** Directories: of many names with some removed again, of long names, one in
 * the other, and empty. */
static void make_names(void)
{
    char deep[1000];
    long k;
    int n;

    directory("names");
    directory("names.of");
    for (k = 0; k < TARGETS; k++)
        make_whole(in("names.of", numbered("file", k)), 100 * k);
    for (k = 0; k < NAMES; k++)
        name_it("names", odd_name(k), k);
    for (k = 0; k < NAMES; k += 3)
        require(unlink(in("names", odd_name(k))) == 0, "remove a name");
    directory("long");
    for (k = 0; k < LONGS; k++)
        name_it("long", long_name(k), k);
    n = snprintf(deep, sizeof(deep), "deep");
    directory(deep);
    for (k = 0; k < 40; k++) {
        n += snprintf(deep + n, sizeof(deep) - (size_t)n, "/%s", numbered("level", k));
        directory(deep);
    }
    make_whole(in(deep, "bottom"), 20);
    directory("empty");
    for (k = 0; k < 300; k++)
        directory(numbered("empty/dir", k));
}

/** Fill the volume. */
static void fill(void)
{
    directory("files");
    make_sizes();
    make_holes();
    make_far();
    make_claimed();
    make_mixed();
    make_owned();
    make_ruled();
    make_special();
    make_names();
}

/* ---- going through a volume --------------------------------------------- */

/** Every name but `.` and `..`. */
static int is_name(const struct dirent *e)
{
    return strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0;
}

/** In the order of their bytes, whatever the system. */
static int by_bytes(const struct dirent **a, const struct dirent **b)
{
    return strcmp((*a)->d_name, (*b)->d_name);
}

/** Let the thing at `path` be changed, whatever its flags. */
static void free_flags(const char *path, const struct stat *st)
{
    if (S_ISREG(st->st_mode) || S_ISDIR(st->st_mode))
        flag(path, 0, FL_FIXED | FL_APPEND);
}

/**
 * Call `visit` with each name of the directory at `path`, of `len` bytes in a
 * buffer of PATHS, in the order of their bytes, with its attributes and its
 * place in the directory; a directory's own names come after it, or before it
 * with `last`, when it may be changed. The buffer is as it was when the call
 * returns.
 */
static void walk(char *path, size_t len, int last,
                 void (*visit)(const char *path, const struct stat *st, long k))
{
    struct dirent **names;
    struct stat st;
    int n = scandir(path, &names, is_name, by_bytes), i, m;

    require(n >= 0, path);
    for (i = 0; i < n; i++) {
        m = snprintf(path + len, PATHS - len, "/%s", names[i]->d_name);
        require(m < (int)(PATHS - len) && lstat(path, &st) == 0, path);
        if (st.st_ino != names[i]->d_ino || S_ISDIR(st.st_mode) != (names[i]->d_type == DT_DIR) ||
            (st.st_mode >> 12) != names[i]->d_type)
            fail("%s: the directory says inode %llu, type %d", path,
                 (unsigned long long)names[i]->d_ino, names[i]->d_type);
        if (!last)
            visit(path, &st, i);
        if (S_ISDIR(st.st_mode)) {
            if (last)
                free_flags(path, &st);
            walk(path, len + (size_t)m, last, visit);
        }
        if (last)
            visit(path, &st, i);
        free(names[i]);
    }
    free(names);
    path[len] = '\0';
}

/** Whether `path` is the directory of e2fsck. */
static int is_lost(const char *path)
{
    return strcmp(path, VOLUME "/lost+found") == 0;
}

/** Remove the thing at `path`. */
static void remove_it(const char *path, const struct stat *st, long k)
{
    (void)k;
    if (is_lost(path))
        return;
    free_flags(path, st);
    require(S_ISDIR(st->st_mode) ? rmdir(path) == 0 : unlink(path) == 0, path);
}

/** Take the names of the attributes of the thing at `path` into `names`, of
 * `room` bytes, sorted into `at`, of `most` places; return how many. */
static int attributes(const char *path, char *names, size_t room, char **at, int most)
{
    ssize_t len = llistxattr(path, names, room);
    char *p;
    int n = 0, i;

    require(len >= 0, path);
    for (p = names; p < names + len; p += strlen(p) + 1) {
        require(n < most, "too many attributes");
        for (i = n++; i > 0 && strcmp(at[i - 1], p) > 0; i--)
            at[i] = at[i - 1];
        at[i] = p;
    }
    return n;
}

/** Change, move or remove the thing at `path`, the `k`th of its directory. */
static void cut_it(const char *path, const struct stat *st, long k)
{
    static char names[PIECE], to[PATHS];
    char *at[512];
    int n, i, fd;

    if (is_lost(path) || strncmp(path, VOLUME "/later", strlen(VOLUME "/later")) == 0)
        return;
    free_flags(path, st);
    if (S_ISDIR(st->st_mode)) {
        if (rmdir(path) == 0)
            return;
        require(errno == ENOTEMPTY, path);
        if (k % 3 == 0)
            require(own(path, "user.late", 40), path);
        return;
    }
    n = attributes(path, names, sizeof(names), at, 512);
    for (i = 0; i < n && k % 2 == 0; i++)
        if (i % 2 == 0)
            require(lremovexattr(path, at[i]) == 0, at[i]);
        else if (strncmp(at[i], "user.", 5) == 0)
            (void)own(path, at[i], i % 4 == 1 ? 9 : bs / 3);
    if (!S_ISREG(st->st_mode) || st->st_nlink > 1) {
        if (k % 4 != 1)
            require(unlink(path) == 0, path);
        return;
    }
    if (k % 6 == 0) {
        require(unlink(path) == 0, path);
        return;
    }
    fd = open(path, O_RDWR);
    require(fd >= 0, path);
    next_id++;
    if (k % 6 == 1)
        require(ftruncate(fd, st->st_size / 2 + 3) == 0, path);
    else if (k % 6 == 2)
        require(put(fd, next_id, 9, st->st_size, 5 * bs + 7) || st->st_size > LONG_FILE, path);
    else if (k % 6 == 3)
        stir(fd, next_id, 40);
    else if (k % 6 == 4 && st->st_size > 4 * bs)
        claim(fd, PUNCH | KEEP_SIZE, bs + 1, st->st_size - 3 * bs);
    require(fchmod(fd, 0600 | ((unsigned)k & 077)) == 0 && close(fd) == 0, path);
    if (k % 6 == 5) {
        snprintf(to, sizeof(to), VOLUME "/later/%lx-%llu", k, (unsigned long long)st->st_ino);
        require(rename(path, to) == 0, path);
    }
}

/** Cut the volume: change, move and remove what `fill` made, and make some
 * anew in what that freed. */
static void cut(void)
{
    char path[PATHS] = VOLUME;
    long k;

    directory("later");
    walk(path, strlen(path), 1, cut_it);
    directory("again");
    for (k = 0; k < 400; k++)
        make_whole(in("again", odd_name(k)), chance(3 * bs));
}

/** Remove everything. */
static void empty(void)
{
    char path[PATHS] = VOLUME;

    walk(path, strlen(path), 1, remove_it);
}

/** Make more directories in one than it may count, until none is taken, and
 * then move one in. */
static void crowd(void)
{
    long k;

    directory("many");
    directory("home");
    for (k = 0; k < CROWD && mkdir(in("many", numbered("d", k)), 0755) == 0; k++) {
    }
    require(k == CROWD || errno == EMLINK, "make a directory in a crowd");
    require(rename(in("home", ""), in("many", "home")) == 0 || (k < CROWD && errno == EMLINK),
            "move a directory into a crowd");
}

/** Claim, for a file LOW, the free blocks of a volume below 2^32, unless there
 * is that file, so that what is made next lies past them. Rach2 fills a volume
 * from the front. `free_low` gives them back, a step later: that reads a bitmap
 * for each 128 MiB. */
void claim_low(void)
{
    struct statvfs sv;
    int fd;

    if (access(LOW, F_OK) == 0)
        return;
    fd = open(LOW, O_CREAT | O_EXCL | O_RDWR, 0600);
    require(fd >= 0 && fstatvfs(fd, &sv) == 0, LOW);
    require(fallocate(fd, 0, 0, ((1LL << 32) - 2) * (long long)sv.f_bsize) == 0 && close(fd) == 0,
            "claim the blocks below 2^32");
}

/** Give back what `claim_low` took. */
void free_low(void)
{
    require(unlink(LOW) == 0, "remove " LOW);
}

/** Make WIDE directories in the root, over all of a volume, each with a file,
 * one of many runs, one that is claimed, a block of attributes, a link with a
 * block and a directory with an index. Linux spreads them by itself; on Rach2
 * the first half lies below block 2^32 and the second past it, and what the
 * first left there stays claimed. */
static void wide(void)
{
    char target[200], dir[64];
    long k, i;
    int fd;

    memset(target, 't', sizeof(target) - 1);
    target[sizeof(target) - 1] = '\0';
    for (k = 0; k < WIDE; k++) {
        if (k == WIDE / 2 && word("cut.linux") == NULL)
            claim_low();
        snprintf(dir, sizeof(dir), "w.%ld", k);
        directory(dir);
        make_whole(in(dir, "whole"), 5 * bs + k);
        require(own(in(dir, "whole"), "user.large", bs * 3 / 5), "attributes");
        fd = make(in(dir, "holes"));
        for (i = 0; i < 9; i++)
            require(put(fd, next_id, 1, i * 3 * bs, bs), "a file of holes");
        require(close(fd) == 0, "a file of holes");
        fd = make(in(dir, "claimed"));
        claim(fd, 0, 0, 300LL * bs);
        require(put(fd, next_id, 1, 100LL * bs, 3 * bs) && close(fd) == 0, "a claimed file");
        require(symlink(target, in(dir, "link")) == 0, "a link");
        snprintf(dir, sizeof(dir), "w.%ld/names", k);
        directory(dir);
        for (i = 0; i < 60; i++) {
            snprintf(target, sizeof(target), "%0190ld", i);
            require(symlink("x", in(dir, target)) == 0, "a name");
        }
        memset(target, 't', sizeof(target) - 1);
    }
}

/** Remove some of the crowd, move one out of it and make some anew. */
static void thin(void)
{
    long k;

    for (k = 1; k < CROWD; k += 40)
        require(rmdir(in("many", numbered("d", k))) == 0 || errno == ENOENT, "leave a crowd");
    require(rename(in("many", numbered("d", 2)), in("out", "")) == 0, "move out of a crowd");
    for (k = 0; k < 9; k++)
        directory(numbered("many/later", k));
}

/* ---- looking ------------------------------------------------------------ */

static int ask[2], answer[2];
static pid_t somebody = -1;

/** Start the process of SOMEBODY that `may` asks. */
static void start_somebody(void)
{
    char path[PATHS], c;
    unsigned short len;

    require(pipe(ask) == 0 && pipe(answer) == 0, "pipe");
    somebody = fork();
    require(somebody >= 0, "fork");
    if (somebody > 0)
        return;
    close(ask[1]);
    close(paper);
    if (setgroups(0, NULL) != 0 || setgid(THEIRS) != 0 || setuid(SOMEBODY) != 0)
        _exit(1);
    while (read(ask[0], &len, sizeof(len)) == sizeof(len) && read(ask[0], path, len) == len) {
        c = (char)('0' + (access(path, R_OK) == 0) * 4 + (access(path, W_OK) == 0) * 2 +
                   (access(path, X_OK) == 0));
        if (write(answer[1], &c, 1) != 1)
            break;
    }
    _exit(0);
}

/** What SOMEBODY may do with the thing at `path`: '0' and 4 to read, 2 to
 * write, 1 to execute. */
static char may(const char *path)
{
    unsigned short len = (unsigned short)(strlen(path) + 1);
    char c = '?';

    require(write(ask[1], &len, sizeof(len)) == sizeof(len) && write(ask[1], path, len) == len &&
                read(answer[0], &c, 1) == 1,
            "ask what somebody may do");
    return c;
}

/** Take the CRC-32 `crc` on by the bytes of `fd`, the file at `path`, from `at`
 * to `end`, read in pieces that do not match its blocks. */
static unsigned long sum(int fd, const char *path, unsigned long crc, long long at, long long end)
{
    static char buf[PIECE - 77];
    ssize_t n;

    for (; at < end; at += n) {
        n = pread(fd, buf, end - at < (long long)sizeof(buf) ? (size_t)(end - at) : sizeof(buf),
                  at);
        if (n <= 0)
            fail("%s: read at %lld of %lld: %s", path, at, end,
                 n < 0 ? strerror(errno) : "nothing");
        crc = crc32(crc, buf, (unsigned long)n);
    }
    return crc;
}

/** The CRC-32 of the file `fd` at `path` of `size` bytes, of a long one's ends
 * and of the places where it may have bytes; a short one is read by a mapping
 * too. */
static unsigned long sum_of(int fd, const char *path, long long size)
{
    unsigned long crc;
    void *map;
    int k;

    if (size > LONG_FILE) {
        crc = sum(fd, path, sum(fd, path, 0, 0, PIECE), size - PIECE, size);
        for (k = 0; far_at(k) >= 0; k++)
            if (far_at(k) * bs + 2 * bs < size)
                crc = sum(fd, path, crc, far_at(k) * bs - bs, far_at(k) * bs + 2 * bs);
        return crc;
    }
    if (size > 0 && size < 4LL << 20) {
        map = mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, fd, 0);
        require(map != MAP_FAILED, path);
        crc = crc32(0, map, (unsigned long)size);
        require(munmap(map, (size_t)size) == 0, path);
        if (crc != sum(fd, path, 0, 0, size))
            fail("%s: a mapping has other bytes than a read", path);
        return crc;
    }
    return sum(fd, path, 0, 0, size);
}

/** Add a line for the thing at `path` to the look: its type and mode, its
 * names, owner, group, size and blocks, its inode, generation and flags, a
 * node's numbers, its three times, the sum of its bytes, what SOMEBODY may do,
 * its path, a link's target, and each attribute with its length and sum. */
static void look_at(const char *path, const struct stat *st, long k)
{
    static char names[PIECE], value[PIECE];
    char line[400], *at[512];
    unsigned long crc = 0;
    int fd, flags = 0, gen = 0, n, i;
    ssize_t len;

    if (S_ISREG(st->st_mode) || S_ISDIR(st->st_mode)) {
        fd = open(path, O_RDONLY | O_NOFOLLOW);
        require(fd >= 0 && ioctl(fd, GET_FLAGS, &flags) == 0 && ioctl(fd, GET_GEN, &gen) == 0,
                path);
        if (S_ISREG(st->st_mode))
            crc = sum_of(fd, path, st->st_size);
        require(close(fd) == 0, path);
    }
    n = snprintf(line, sizeof(line),
                 "%06o %lu %lu %lu %lld %lld i%llu g%x f%x %u:%u %lld.%09ld %lld.%09ld %lld.%09ld "
                 "%08lx %c ",
                 (unsigned)st->st_mode, (unsigned long)st->st_nlink, (unsigned long)st->st_uid,
                 (unsigned long)st->st_gid, (long long)st->st_size, (long long)st->st_blocks,
                 (unsigned long long)st->st_ino, (unsigned)gen, (unsigned)flags, major(st->st_rdev),
                 minor(st->st_rdev), (long long)st->st_atim.tv_sec, (long)st->st_atim.tv_nsec,
                 (long long)st->st_mtim.tv_sec, (long)st->st_mtim.tv_nsec,
                 (long long)st->st_ctim.tv_sec, (long)st->st_ctim.tv_nsec, crc,
                 S_ISLNK(st->st_mode) || k >= ASKED ? '-' : may(path));
    note(line, (size_t)n);
    note_text(path[strlen(VOLUME)] ? path + strlen(VOLUME) : "/");
    if (S_ISLNK(st->st_mode)) {
        len = readlink(path, value, sizeof(value) - 1);
        if (len != st->st_size)
            fail("%s: a target of %ld bytes and a size of %lld", path, (long)len,
                 (long long)st->st_size);
        value[len] = '\0';
        note(" -> ", 4);
        note_text(value);
    }
    n = attributes(path, names, sizeof(names), at, 512);
    for (i = 0; i < n; i++) {
        len = lgetxattr(path, at[i], value, sizeof(value));
        require(len >= 0, at[i]);
        note(" ", 1);
        note_text(at[i]);
        k = snprintf(line, sizeof(line), "=%ld:%08lx", (long)len,
                     crc32(0, value, (unsigned long)len));
        note(line, (size_t)k);
    }
    note("\n", 1);
}

/** Write a look at volume `v`, called `how`, to the lines. */
static void look(long v, const char *how)
{
    char path[PATHS] = VOLUME, line[200];
    struct statvfs sv;
    struct stat st;
    int n;

    /* Linux chooses the blocks of a file late, and counts them then. */
    sync();
    require(statvfs(VOLUME, &sv) == 0 && lstat(VOLUME, &st) == 0, "statvfs");
    n = snprintf(
        line, sizeof(line),
        "volume %ld %s\nblocks of %lu: %llu, free %llu; inodes %llu, free %llu; names of %lu\n", v,
        how, (unsigned long)sv.f_bsize, (unsigned long long)sv.f_blocks,
        (unsigned long long)sv.f_bfree, (unsigned long long)sv.f_files,
        (unsigned long long)sv.f_ffree, (unsigned long)sv.f_namemax);
    note(line, (size_t)n);
    if (somebody < 0)
        start_somebody();
    look_at(VOLUME, &st, 0);
    walk(path, strlen(path), 0, look_at);
}

/**
 * On each of `cut.volumes=` partitions of the first disk do what `cut.steps=`
 * names, words joined by dots: `fill`, `crowd`, `wide`, `cut`, `thin`, `swap`
 * and `empty` write, on a mount of their own that they share when one follows
 * the other, `live` looks on that mount, `look` on a new read-only one, and
 * `read` too, on one that asked to write; its look is named `look` when it was
 * given less. The lines go to the file `look` of the second disk, a line `end`
 * behind them. The last volume is left mounted.
 */
void trees_load(void)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } writes[] = {{"fill", fill}, {"cut", cut},   {"empty", empty}, {"crowd", crowd},
                  {"thin", thin}, {"wide", wide}, {"swap", swaps}};
    long v, volumes = opt("cut.volumes=", 1);
    char steps[64], dev[32], *step, *rest;
    struct statvfs sv;
    int mounted = 0;
    size_t i;

    require(mkdir(DESK, 0700) == 0 && mount("/dev/disk1", DESK, "ext2", 0, NULL) == 0,
            "mount the disk of the look's lines");
    paper = open(DESK "/look", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    require(paper >= 0, DESK "/look");
    for (v = 0; v < volumes; v++) {
        snprintf(dev, sizeof(dev), "/dev/disk0p%ld", v + 1);
        enter(opt("cut.seed=", 6988), v);
        next_id = 0;
        argument("cut.steps=", "look", steps, sizeof(steps));
        for (step = strtok_r(steps, ".", &rest); step != NULL; step = strtok_r(NULL, ".", &rest)) {
            int live = strcmp(step, "live") == 0, reads = strcmp(step, "look") == 0;

            if (mounted && (reads || mounted == 2)) {
                require(umount(VOLUME) == 0, "unmount a volume");
                mounted = 0;
            }
            if (!mounted)
                require(mount_volume(dev, reads ? MS_RDONLY : MS_NOATIME) == 0, dev);
            require(statvfs(VOLUME, &sv) == 0, "statvfs");
            bs = (long)sv.f_bsize;
            mounted = reads ? 2 : 1;
            for (i = 0; i < sizeof(writes) / sizeof(writes[0]); i++)
                if (strcmp(writes[i].name, step) == 0)
                    break;
            if (i < sizeof(writes) / sizeof(writes[0]))
                writes[i].run();
            else if (live || reads || strcmp(step, "read") == 0)
                look(v, (sv.f_flag & ST_RDONLY) ? "look" : step);
            else
                fail("no step is named %s", step);
            say("ext2cut: did %s of volume %ld\n", step, v);
        }
        if (v + 1 < volumes) {
            require(umount(VOLUME) == 0, "unmount a volume");
            mounted = 0;
        }
    }
    note("end\n", 4);
    turn_over();
    require(close(paper) == 0 && umount(DESK) == 0, "the look's lines");
    if (somebody > 0) {
        close(ask[1]);
        require(waitpid(somebody, NULL, 0) == somebody, "the process of somebody");
    }
}
