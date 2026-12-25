/**
 * tmpwalkmusl: a manual check that a path walked through a tmpfs gives the
 * right file while its names, links, mounts and access ACLs change beside the
 * walk, and that no walk leaves a hold that keeps a removed file's memory
 * (rach2/sys/fs/vfs.c, rach2/sys/fs/tmpfs.c).
 *
 * Usage: tmpwalkmusl SECONDS [DEVICE]
 *
 * It mounts a tmpfs and in it DEVICE, when given, an ext2 volume with nothing
 * on it to keep, and runs:
 *
 *     CHANGERS processes that keep some paths there and change what they lead
 *              to: two directories are exchanged, a symbolic link of a short
 *              or a long target and a file are replaced by a rename over
 *              them, a directory is covered by a bind mount and uncovered, by
 *              umount and by MNT_DETACH, an access ACL is replaced by another
 *              that grants the same, one that shuts out the directory's group
 *              is set and taken away again, as setfacl -b does, and a tmpfs
 *              with a file is mounted and detached;
 *     MOVERS   processes that make, rename, exchange, link and unlink files,
 *              symbolic links and directories of random names;
 *     WALKERS  processes that take these paths by stat, access, open and
 *              readlink, one of them as a user whom only the ACL lets
 *              through, who also tries to reach DEVICE by way of the shut
 *              directory, and keep some files open past their removal.
 *
 * A path that is always there must be found by every walk, and lead to one of
 * the files that it may name, whole; the shut directory must refuse its group
 * at every moment, since neither state lets it in; an unmount that waits for a
 * call in the mount or is refused is no reason for EBUSY. None of these paths
 * climbs out of the bind mount, since `..` stays in one that was detached
 * during the walk. A random name is found or is ENOENT, and a file opened by
 * it holds its own bytes. A name never made is ENOENT.
 *
 * Every BUSY_MS all rest: the walkers close their files, the random names are
 * removed, and the tmpfs must have as many blocks and inodes free as at the
 * start, the machine as few mounts, and, with DEVICE, as little shared
 * memory, so that a hold or a detached mount left behind shows. At the end it
 * must unmount.
 *
 * It prints its counts every ten seconds, then TMPWALKMUSL OK, and exits 0, or
 * TMPWALKMUSL FAIL and exits 1. Run it as root on a machine of four processors
 * that does nothing else, then e2fsck -fn the volume:
 *
 *     exec /musl/tmpwalkmusl 60 /dev/disk0
 */
#define _GNU_SOURCE /* O_PATH, MNT_DETACH */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define PAGE     4096u
#define ROOT     "/tmpwalk"
#define CHANGERS 2u
#define MOVERS   2u
#define WALKERS  5u
#define ALL      (CHANGERS + MOVERS + WALKERS)
#define DIRS     6u
#define NAMES    20u
#define CROWD    200u /* the names of a directory too large to be read with interrupts off */
#define HELD     24u  /* the files a walker keeps open */
#define SHUTS    100u /* how often one change shuts ROOT/shut, a few microseconds each */
#define BUSY_MS  400
#define USER     1000u
#define NO_ID    0xFFFFFFFFu
#define MAGIC    0x57414C4Bu

#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif

/* The short target of ROOT/cur and the long one. */
#define TARGET0 "v0/file"
#define TARGET1 \
    "././././././././././././././././././././././././././././././././././././././v1/file"

/* The target of a link on the volume, longer than the 59 bytes that an inode of
 * ext2 holds in itself. */
#define FAR ROOT "/././././././././././././././././././././././././././././././x/keep"

/* The kept files' tags, a bit each. */
#define T_X    1u
#define T_Y    2u
#define T_V0   4u
#define T_V1   8u
#define T_M    16u
#define T_N    32u
#define T_F    64u
#define T_ACL  128u
#define T_MANY 256u
#define T_DISK 512u

/* A path that is always there, and the tags of the files it may name. */
static const struct kept {
    const char *path;
    uint32_t tags;
} KEPT[] = {
    {"acl/keep", T_ACL},        {"x/keep", T_X | T_Y},         {"y/keep", T_X | T_Y},
    {"x/../y/keep", T_X | T_Y}, {"cur", T_V0 | T_V1},          {"m/keep", T_M | T_N},
    {"m/a/b/keep", T_M | T_N},  {"m/a/../keep", T_M | T_N},    {"f", T_F},
    {"abs/keep", T_X | T_Y},    {"rel/b/keep", T_M | T_N},     {"many/keep", T_MANY},
    {"disk/keep", T_DISK},      {"disk/up/x/keep", T_X | T_Y}, {"disk/f", T_F},
    {"disk/../f", T_F},         {"disk/far", T_X | T_Y},
};
#define KEPTS     ((unsigned)(sizeof(KEPT) / sizeof(KEPT[0])))
#define DISKPATHS 5u /* the last of them, on or through the volume */

/* What the processes share. `phase` is odd while all must rest. */
static struct board {
    volatile unsigned phase, parked, stop, failures;
    volatile unsigned exchanges, targets, files, binds, acls, detached, busy;
    volatile unsigned made, moved, removed, walks, opened, absent, rests;
} *board;

static uint32_t rnd;
static int have_user, have_disk;

/** The next number of this process's xorshift generator, below `n`. */
static uint32_t draw(uint32_t n)
{
    rnd ^= rnd << 13;
    rnd ^= rnd >> 17;
    rnd ^= rnd << 5;
    return rnd % n;
}

/** Count one more of `*n`, which the processes share. */
static void count(volatile unsigned *n)
{
    (void)__sync_fetch_and_add(n, 1);
}

/** Report a failed check, the first 40 of them. */
static void fail(const char *fmt, ...)
{
    char line[600];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (__sync_fetch_and_add(&board->failures, 1) < 40) {
        dprintf(1, "tmpwalkmusl: fail: %s\n", line);
    }
}

/** End the process for the call `what`, which failed. */
static __attribute__((noreturn)) void refused(const char *what)
{
    dprintf(1, "tmpwalkmusl: %s: errno %d\n", what, errno);
    if (board) {
        count(&board->failures);
    }
    _exit(2);
}

/** Fail for the call `what`, unless `rc` is 0. */
static void must(int rc, const char *what)
{
    if (rc != 0) {
        fail("%s: errno %d", what, errno);
    }
}

/** Make the file `path` of a page, each word of which is MAGIC with `tag`
 * and, in the odd words, `serial`, or the file's inode number for 0. */
static void make(const char *path, uint32_t tag, uint32_t serial)
{
    uint32_t page[PAGE / 4];
    struct stat st;
    unsigned i;
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);

    if (fd < 0 || fstat(fd, &st) != 0) {
        fail("make %s: errno %d", path, errno);
        return;
    }
    if (serial == 0) {
        serial = (uint32_t)st.st_ino;
    }
    for (i = 0; i < PAGE / 4; i += 2) {
        page[i] = MAGIC ^ tag;
        page[i + 1] = serial;
    }
    if (write(fd, page, PAGE) != (ssize_t)PAGE) {
        fail("write %s: errno %d", path, errno);
    }
    close(fd);
}

/** Judge the open file `fd` of `path`: a whole page of one tag of `tags`, or
 * with `tags` 0 one that holds its own inode's number. */
static void judge(int fd, const char *path, uint32_t tags)
{
    uint32_t page[PAGE / 4], tag;
    struct stat st;
    unsigned i;
    ssize_t n = pread(fd, page, PAGE, 0);

    if (n != (ssize_t)PAGE || fstat(fd, &st) != 0) {
        fail("read of %s: %ld, errno %d", path, (long)n, errno);
        return;
    }
    tag = page[0] ^ MAGIC;
    if (tags ? (tag & tags) == 0 || (tag & (tag - 1)) != 0 || tag > T_DISK
             : tag != 0 || page[1] != (uint32_t)st.st_ino) {
        fail("%s led to a file of tag 0x%x and number %u, inode %lu", path, tag, page[1],
             (unsigned long)st.st_ino);
    }
    for (i = 2; i < PAGE / 4; i++) {
        if (page[i] != page[i & 1]) {
            fail("%s: word %u is 0x%x, not 0x%x", path, i, page[i], page[i & 1]);
            return;
        }
    }
}

/* An entry of an access ACL, as acl(5) numbers the tags: 1 the owner, 2 the
 * user `id`, 4 the group, 16 the mask and 32 the others. */
struct entry {
    uint16_t tag, perm;
    uint32_t id;
};

/** Give `path` the access ACL of the `n` entries at `e`, at most six. */
static void put_acl(const char *path, const struct entry *e, unsigned n)
{
    struct {
        uint32_t version;
        struct entry e[6];
    } a;

    a.version = 2;
    memcpy(a.e, e, n * sizeof(*e));
    if (setxattr(path, "system.posix_acl_access", &a, 4 + 8 * n, 0) != 0) {
        fail("setxattr of the ACL of %s: errno %d", path, errno);
    }
}

/** Give ROOT/acl the access ACL number `k` of two: only root and USER may
 * search it by either. */
static void set_acl(unsigned k)
{
    static const struct entry ONE[] = {
        {1, 7, NO_ID}, {2, 5, USER}, {4, 0, NO_ID}, {16, 7, NO_ID}, {32, 0, NO_ID}};
    static const struct entry TWO[] = {{1, 7, NO_ID}, {2, 5, USER},   {2, 7, USER + 1},
                                       {4, 0, NO_ID}, {16, 7, NO_ID}, {32, 0, NO_ID}};

    put_acl(ROOT "/acl", k ? TWO : ONE, k ? 6 : 5);
}

/** Give ROOT/shut an access ACL, whose mask is then the mode's group bits,
 * and take it away by one of three entries that equals the mode 0700, SHUTS
 * times. Its group, USER's, may not search it by either. */
static void shut(void)
{
    static const struct entry LIST[] = {
        {1, 7, NO_ID}, {2, 7, USER + 1}, {4, 0, NO_ID}, {16, 7, NO_ID}, {32, 0, NO_ID}};
    static const struct entry MODE[] = {{1, 7, NO_ID}, {4, 0, NO_ID}, {32, 0, NO_ID}};

    unsigned i;

    for (i = 0; i < SHUTS; i++) {
        put_acl(ROOT "/shut", LIST, 5);
        put_acl(ROOT "/shut", MODE, 3);
    }
}

/** Point ROOT/cur at target `k` by a rename over it, by way of `self`'s
 * temporary name. */
static void set_target(unsigned self, unsigned k)
{
    char temp[64];

    snprintf(temp, sizeof(temp), ROOT "/cur.%u", self);
    must(symlink(k ? TARGET1 : TARGET0, temp), "symlink");
    must(rename(temp, ROOT "/cur"), "rename of the link");
}

/** Replace the file f below `top` by another with a number of its own. */
static void set_file(unsigned self, const char *top)
{
    char temp[96], path[96];

    snprintf(temp, sizeof(temp), "%s/f.%u", top, self);
    snprintf(path, sizeof(path), "%s/f", top);
    make(temp, T_F, 1 + draw(1u << 30));
    must(rename(temp, path), "rename over the file");
}

/** One change of what a kept path leads to. Only changer 0 mounts, so that
 * one bind at most covers ROOT/m. */
static void change(unsigned self)
{
    unsigned k = self == 0 ? draw(8) : 2 + draw(6);

    switch (k) {
    case 0:
        must(mount(ROOT "/n", ROOT "/m", NULL, MS_BIND, NULL), "bind");
        if (draw(2) && umount(ROOT "/m") == 0) {
            count(&board->binds);
            break;
        }
        must(umount2(ROOT "/m", MNT_DETACH), "detach of the bind");
        count(&board->binds);
        break;
    case 1:
        must(mount("none", ROOT "/t", "tmpfs", 0, NULL), "mount");
        make(ROOT "/t/file", 0, 0);
        must(umount2(ROOT "/t", MNT_DETACH), "detach");
        count(&board->detached);
        break;
    case 2:
    case 3:
        if (self == 0) {
            must((int)syscall(SYS_renameat2, AT_FDCWD, ROOT "/x", AT_FDCWD, ROOT "/y",
                              RENAME_EXCHANGE),
                 "exchange");
            count(&board->exchanges);
            break;
        }
        set_acl(draw(2));
        shut();
        count(&board->acls);
        break;
    case 4:
    case 5:
        set_target(self, draw(2));
        count(&board->targets);
        break;
    default:
        set_file(self, have_disk && draw(4) == 0 ? ROOT "/disk" : ROOT);
        count(&board->files);
        break;
    }
}

/** A random name of the movers', into `out` of 64 bytes. */
static void any_name(char *out)
{
    snprintf(out, 64, ROOT "/d%u/n%u", (unsigned)draw(DIRS), (unsigned)draw(NAMES));
}

/** Whether `rc` is a success; fail for `what` when its errno is none that
 * another mover explains. */
static int settled(int rc, const char *what, const char *path)
{
    if (rc == 0) {
        return 1;
    }
    if (errno != ENOENT && errno != EEXIST && errno != ENOTEMPTY && errno != EISDIR &&
        errno != ENOTDIR && errno != EPERM && errno != EINVAL && errno != ELOOP) {
        fail("%s %s: errno %d", what, path, errno);
    }
    return 0;
}

/** Remove the name `path`, of whatever kind it is. */
static int removed(const char *path)
{
    return unlink(path) == 0 || rmdir(path) == 0;
}

/** One change of the random names. */
static void move(unsigned self)
{
    char a[64], b[64], temp[64];

    any_name(a);
    any_name(b);
    switch (draw(10)) {
    case 0:
        if (settled(mkdir(a, 0755), "mkdir", a)) {
            count(&board->made);
        }
        break;
    case 1:
        if (settled(symlink(draw(2) ? "../x/keep" : b, a), "symlink", a)) {
            count(&board->made);
        }
        break;
    case 2:
        (void)settled(link(a, b), "link", b);
        break;
    case 3:
    case 4:
        if (settled(rename(a, b), "rename", a)) {
            count(&board->moved);
        }
        break;
    case 5:
        if (settled((int)syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, RENAME_EXCHANGE),
                    "exchange", a)) {
            count(&board->moved);
        }
        break;
    case 6:
        if (removed(a)) {
            count(&board->removed);
        }
        break;
    default:
        snprintf(temp, sizeof(temp), ROOT "/new.%u", self);
        make(temp, 0, 0);
        if (!settled(rename(temp, a), "rename to", a)) {
            must(unlink(temp), "unlink of the new file");
        }
        count(&board->made);
        break;
    }
}

/** Keep the descriptor `fd` in one of the walker's places, whose file it
 * closes. */
static void hold(int held[HELD], int fd)
{
    unsigned i = draw(HELD);

    if (held[i] >= 0) {
        close(held[i]);
    }
    held[i] = fd;
}

/** Walk a path that is always there, by one of the calls. */
static void walk_kept(int held[HELD], int user)
{
    const struct kept *k = &KEPT[user ? 0 : draw(have_disk ? KEPTS : KEPTS - DISKPATHS)];
    char path[128], text[128];
    struct stat st;
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), ROOT "/%s", k->path);
    switch (draw(5)) {
    case 0:
        if (stat(path, &st) != 0) {
            fail("stat %s, which is always there: errno %d", path, errno);
        } else if (!S_ISREG(st.st_mode) || st.st_size != (off_t)PAGE) {
            fail("stat %s: mode 0%o, size %ld", path, (unsigned)st.st_mode, (long)st.st_size);
        }
        break;
    case 1:
        if (access(path, R_OK) != 0) {
            fail("access %s, which is always there: errno %d", path, errno);
        }
        break;
    case 2:
        n = readlink(ROOT "/cur", text, sizeof(text));
        if (n < 0 || ((n != (ssize_t)strlen(TARGET0) || memcmp(text, TARGET0, (size_t)n) != 0) &&
                      (n != (ssize_t)strlen(TARGET1) || memcmp(text, TARGET1, (size_t)n) != 0))) {
            fail("readlink of cur: %ld, errno %d", (long)n, errno);
        }
        break;
    default:
        fd = open(path, O_RDONLY);
        if (fd < 0) {
            fail("open %s, which is always there: errno %d", path, errno);
            break;
        }
        judge(fd, path, k->tags);
        count(&board->opened);
        hold(held, fd);
        break;
    }
    count(&board->walks);
}

/** Try, as USER, a file of the volume by way of ROOT/shut, where the volume is
 * bound: a cached walk that ends on ext2 goes through a tmpfs. */
static void walk_shut(void)
{
    struct stat st;

    if (stat(ROOT "/shut/in/keep", &st) == 0) {
        fail("stat went through shut, which refuses its group");
    } else if (errno != EACCES) {
        fail("stat through shut: errno %d", errno);
    }
    count(&board->walks);
}

/** Walk a random name, or one that no process makes. */
static void walk_random(int held[HELD])
{
    char path[80], text[128];
    struct stat st;
    int fd;

    any_name(path);
    count(&board->walks);
    switch (draw(6)) {
    case 0:
        (void)settled(stat(path, &st), "stat", path);
        return;
    case 1:
        (void)settled(access(path, F_OK), "access", path);
        return;
    case 2:
        (void)settled(readlink(path, text, sizeof(text)) < 0 ? -1 : 0, "readlink", path);
        return;
    case 3:
        strcat(path, ".never");
        if (stat(path, &st) == 0 || errno != ENOENT) {
            fail("stat %s, which was never made: errno %d", path, errno);
        }
        count(&board->absent);
        return;
    case 4:
        fd = open(ROOT "/t/file", O_RDONLY);
        if (settled(fd < 0 ? -1 : 0, "open", ROOT "/t/file")) {
            hold(held, fd);
        }
        return;
    default:
        fd = open(path, O_RDONLY | O_NOFOLLOW);
        if (!settled(fd < 0 ? -1 : 0, "open", path)) {
            return;
        }
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
            judge(fd, path, 0);
        }
        count(&board->opened);
        hold(held, fd);
    }
}

/** Rest while the phase is odd, with the files of `held` closed. */
static void rest(int held[HELD])
{
    unsigned phase = board->phase, i;

    if (phase % 2 == 0) {
        return;
    }
    for (i = 0; i < HELD; i++) {
        if (held[i] >= 0) {
            close(held[i]);
            held[i] = -1;
        }
    }
    count(&board->parked);
    while (board->phase == phase && !board->stop) {
        usleep(100); /* interval: a flag of another process is looked at every 100 us */
    }
}

/** A process of the check, number `self`: its part until the end. */
static void run(unsigned self)
{
    int held[HELD], user = self == ALL - 1 && have_user;
    unsigned i;

    for (i = 0; i < HELD; i++) {
        held[i] = -1;
    }
    rnd = 2463534242u + 7919u * self;
    if (user && (setgid(USER) != 0 || setuid(USER) != 0)) {
        refused("setuid");
    }
    while (!board->stop) {
        rest(held);
        if (self < CHANGERS) {
            change(self);
        } else if (self < CHANGERS + MOVERS) {
            move(self);
        } else if (user || draw(3) != 0) {
            walk_kept(held, user);
            if (user && have_disk) {
                walk_shut();
            }
        } else {
            walk_random(held);
        }
    }
    _exit(0);
}

/* What the tmpfs and the machine have free and in use at a rest. */
struct room {
    unsigned long blocks, inodes, mounts, shared;
};

/** Read the counts, with every process at rest. */
static void measure(struct room *r)
{
    struct statvfs sv;
    struct sysinfo si;
    FILE *f = fopen("/proc/self/mounts", "r");
    int c;

    memset(r, 0, sizeof(*r));
    if (!f || statvfs(ROOT, &sv) != 0 || sysinfo(&si) != 0) {
        refused("the counts");
    }
    while ((c = getc(f)) != EOF) {
        r->mounts += c == '\n';
    }
    fclose(f);
    r->blocks = sv.f_bfree;
    r->inodes = sv.f_ffree;
    r->shared = have_disk ? si.sharedram : 0;
}

/** Remove the random names and bring the kept paths to one state. */
static void clean(void)
{
    char path[64];
    unsigned d, n;

    for (d = 0; d < DIRS; d++) {
        for (n = 0; n < NAMES; n++) {
            snprintf(path, sizeof(path), ROOT "/d%u/n%u", d, n);
            (void)removed(path);
        }
    }
    set_target(ALL, 0);
    set_acl(0);
}

/** Make the kept paths and the movers' directories. */
static void prepare(const char *device)
{
    static const struct {
        const char *path;
        uint32_t tag;
    } FILES[] = {
        {"x/keep", T_X},     {"y/keep", T_Y}, {"v0/file", T_V0},     {"v1/file", T_V1},
        {"m/keep", T_M},     {"n/keep", T_N}, {"m/a/b/keep", T_M},   {"n/a/b/keep", T_N},
        {"acl/keep", T_ACL}, {"f", T_F},      {"many/keep", T_MANY},
    };
    static const char *const NEW[] = {"x",   "y",    "v0",    "v1",     "m",   "n",
                                      "m/a", "n/a",  "m/a/b", "n/a/b",  "acl", "many",
                                      "t",   "disk", "shut",  "shut/in"};
    char path[96];
    unsigned i;

    if ((mkdir(ROOT, 0755) != 0 && errno != EEXIST) ||
        mount("none", ROOT, "tmpfs", 0, "mode=0755,size=64m,nr_inodes=8192") != 0) {
        refused("mount");
    }
    for (i = 0; i < sizeof(NEW) / sizeof(NEW[0]); i++) {
        snprintf(path, sizeof(path), ROOT "/%s", NEW[i]);
        must(mkdir(path, 0755), path);
    }
    must(chmod(ROOT "/shut", 0700), "chmod");
    must(chown(ROOT "/shut", 0, USER), "chown");
    for (i = 0; i < DIRS; i++) {
        snprintf(path, sizeof(path), ROOT "/d%u", i);
        must(mkdir(path, 0755), path);
    }
    for (i = 0; i < sizeof(FILES) / sizeof(FILES[0]); i++) {
        snprintf(path, sizeof(path), ROOT "/%s", FILES[i].path);
        make(path, FILES[i].tag, 1);
    }
    for (i = 0; i < CROWD; i++) {
        snprintf(path, sizeof(path), ROOT "/many/%u", i);
        make(path, T_MANY, 1);
    }
    must(symlink(ROOT "/x", ROOT "/abs"), "symlink");
    must(symlink("m/a", ROOT "/rel"), "symlink");
    must(symlink(TARGET0, ROOT "/cur"), "symlink");
    if (device) {
        if (mount(device, ROOT "/disk", "ext2", 0, NULL) != 0) {
            refused("mount of the volume");
        }
        make(ROOT "/disk/keep", T_DISK, 1);
        make(ROOT "/disk/f", T_F, 1);
        must(symlink(ROOT, ROOT "/disk/up"), "symlink");
        must(symlink(FAR, ROOT "/disk/far"), "symlink");
        must(mount(ROOT "/disk", ROOT "/shut/in", NULL, MS_BIND, NULL), "bind of the volume");
        have_disk = 1;
    }
}

/** Print the counts at `ms` milliseconds. */
static void counts(unsigned ms)
{
    dprintf(1,
            "tmpwalkmusl: %u s: %u walks, %u opens, %u of names never made; %u exchanges, %u "
            "links, %u files, %u binds, %u ACLs, %u tmpfs put in place; %u names made, %u moved, "
            "%u removed; %u rests\n",
            ms / 1000, board->walks, board->opened, board->absent, board->exchanges, board->targets,
            board->files, board->binds, board->acls, board->detached, board->made, board->moved,
            board->removed, board->rests);
}

/** Have every process rest, and ask that nothing stayed since `was`. */
static void judge_rest(const struct room *was, const pid_t pid[ALL])
{
    struct room now;
    unsigned i;

    board->parked = 0;
    board->phase++;
    while (board->parked < ALL && board->failures == 0) {
        usleep(100); /* interval: a flag of another process is looked at every 100 us */
        for (i = 0; i < ALL; i++) {
            if (waitpid(pid[i], NULL, WNOHANG) == pid[i]) {
                fail("process %u ended", i);
            }
        }
    }
    if (board->failures) {
        return;
    }
    clean();
    measure(&now);
    if (memcmp(&now, was, sizeof(now)) != 0) {
        fail("at rest %u: %lu blocks and %lu inodes free, %lu mounts, %lu shared; at the start "
             "%lu, %lu, %lu, %lu",
             board->rests, now.blocks, now.inodes, now.mounts, now.shared, was->blocks, was->inodes,
             was->mounts, was->shared);
    }
    board->rests++;
    board->phase++;
}

int main(int argc, char **argv)
{
    unsigned i, ms, told = 0, seconds;
    struct room start;
    pid_t pid[ALL];

    if (argc < 2) {
        dprintf(2, "usage: tmpwalkmusl SECONDS [DEVICE]\n");
        return 2;
    }
    seconds = (unsigned)strtoul(argv[1], NULL, 10);
    board = mmap(NULL, sizeof(*board), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (board == MAP_FAILED) {
        board = NULL;
        refused("mmap");
    }
    prepare(argc > 2 ? argv[2] : NULL);
    pid[0] = fork();
    if (pid[0] == 0) {
        _exit(setgid(USER) != 0 || setuid(USER) != 0);
    }
    have_user = waitpid(pid[0], (int *)&i, 0) == pid[0] && i == 0;
    if (have_user) {
        clean();
    }
    dprintf(1, "tmpwalkmusl: %s volume, %s user\n", have_disk ? "with a" : "no",
            have_user ? "with a" : "no");
    measure(&start);
    for (i = 0; i < ALL; i++) {
        pid[i] = fork();
        if (pid[i] < 0) {
            refused("fork");
        }
        if (pid[i] == 0) {
            run(i);
        }
    }
    for (ms = 0; ms < seconds * 1000 && board->failures == 0; ms += BUSY_MS) {
        usleep(BUSY_MS * 1000); /* interval: all rest every BUSY_MS */
        judge_rest(&start, pid);
        if (ms / 10000 != told) {
            told = ms / 10000;
            counts(ms);
        }
    }
    board->stop = 1;
    for (i = 0; i < ALL; i++) {
        (void)waitpid(pid[i], NULL, 0);
    }
    counts(ms);
    if (have_disk) {
        must(umount(ROOT "/shut/in"), "umount of the volume's bind");
        must(umount(ROOT "/disk"), "umount of the volume");
    }
    must(umount(ROOT), "umount");
    dprintf(1, "TMPWALKMUSL %s\n", board->failures ? "FAIL" : "OK");
    return board->failures != 0;
}
