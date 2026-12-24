/*
 * trees.c: as process 1 of a guest, the answers of calls on random paths
 * through a tree with something of everything a path can meet, to compare one
 * kernel with another and with Linux; then the same names while others rename
 * them, with answers that must be one state or the other.
 *
 * Every file's size and every directory's owner is a number of its own, so
 * that an answer says which one a path reached.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <grp.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define PATHS 60000
#define SECONDS 3

static unsigned int seed = 11;
static int ids = 100;

static unsigned int next(unsigned int below)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 12) % below;
}

static unsigned long sum, groups;
static void say(long v)
{
    sum = (sum ^ (unsigned long)v) * 1099511628211ul;
    sum ^= sum >> 29;
}

static void dir(const char *p, int mode, int uid)
{
    mkdir(p, 0755);
    chmod(p, mode);
    ids++;
    if (chown(p, uid ? 2000 + ids : 0, uid ? uid : 2000 + ids) != 0) {
        perror(p);
    }
}

static void file(const char *p, int mode)
{
    int fd = open(p, O_CREAT | O_WRONLY, 0644);

    if (ftruncate(fd, ++ids) != 0) {
        perror(p);
    }
    close(fd);
    chmod(p, mode);
}

/* The parts the random paths are made of, some of them at the edges of a
 * machine word, and those of the tree. */
#define LONG "a-name-of-two-hundred-and-fifty-five-bytes-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-0123456789-01"
static const char *const parts[] = {
    "a", "bb", "ccc", "sevenby", "eightbyt", "ninebytes", "fifteen-bytes-n", "sixteen-bytes-na",
    "seventeen-bytes-n", "seventeen-bytes-m", ".hidden", "..two", "...", LONG,
};
#define PARTS (int)(sizeof(parts) / sizeof(parts[0]))
static const char *const others[] = {
    ".", "..", "", "file", "link", "up", "abs", "loop", "gone", "private", "searchonly",
    "group", "acl", "bind", "none", "file/", "dangling", "acldeny", "tofile", "fifo", LONG "x",
};
#define OTHERS (int)(sizeof(others) / sizeof(others[0]))

static void fill(const char *top, int depth)
{
    char p[1500];
    int i;

    for (i = 0; i < 6; i++) {
        snprintf(p, sizeof(p), "%s/%s", top, parts[depth == 0 ? i * 2 : next(PARTS)]);
        dir(p, 0755, 0);
        if (depth < 3 && i < 4) {
            fill(p, depth + 1);
        }
    }
#define AT(n) (snprintf(p, sizeof(p), "%s/%s", top, n), p)
    file(AT("file"), 0644);
    symlink(parts[next(PARTS)], AT("link"));
    symlink("..", AT("up"));
    symlink("/a/ccc", AT("abs"));
    symlink("loop", AT("loop"));
    symlink("no/such", AT("dangling"));
    symlink("file", AT("tofile"));
    mkfifo(AT("fifo"), 0600);
    dir(AT("private"), 0700, 0);
    dir(AT("searchonly"), 0711, 0);
    dir(AT("group"), 0750, 1000);
    dir(AT("acl"), 0755, 0);
    dir(AT("acldeny"), 0755, 0);
    {
        /* user::rwx user:1000:--- or r-x, group::r-x, mask::r-x, other::r-x */
        unsigned char acl[4 + 5 * 8] = {2, 0, 0, 0, 1, 0, 7, 0, 0xff, 0xff, 0xff, 0xff,
                                        2, 0, 0, 0, 0xe8, 3, 0, 0, 4, 0, 5, 0, 0xff, 0xff, 0xff,
                                        0xff, 0x10, 0, 5, 0, 0xff, 0xff, 0xff, 0xff, 0x20, 0, 5, 0,
                                        0xff, 0xff, 0xff, 0xff};
        if (setxattr(AT("acldeny"), "system.posix_acl_access", acl, sizeof(acl), 0) != 0 &&
            depth == 0) {
            printf("trees: no access lists: %s\n", strerror(errno));
        }
        acl[14] = 5;
        setxattr(AT("acl"), "system.posix_acl_access", acl, sizeof(acl), 0);
    }
    for (i = 0; i < 5; i++) {
        static const char *const in[] = {"private", "searchonly", "group", "acl", "acldeny"};
        char q[1700];

        snprintf(q, sizeof(q), "%s/%s/a", top, in[i]);
        dir(q, 0755, 0);
        snprintf(q, sizeof(q), "%s/%s/file", top, in[i]);
        file(q, 0644);
        snprintf(q, sizeof(q), "%s/%s/a/file", top, in[i]);
        file(q, 0644);
    }
    dir(AT("bind"), 0755, 0);
}

static void one(const char *p, int at)
{
    char text[2000];
    struct stat st;
    int fd, rc;

    rc = fstatat(at, p, &st, 0);
    say(rc ? -errno : (long)st.st_mode);
    say(rc ? 0 : S_ISDIR(st.st_mode) ? (long)(st.st_uid + st.st_gid) : S_ISREG(st.st_mode) ? st.st_size : 0);
    rc = fstatat(at, p, &st, AT_SYMLINK_NOFOLLOW);
    say(rc ? -errno : (long)st.st_mode);
    say(rc ? 0 : S_ISDIR(st.st_mode) ? (long)(st.st_uid + st.st_gid) : S_ISREG(st.st_mode) ? st.st_size : 0);
    rc = readlinkat(at, p, text, sizeof(text));
    say(rc < 0 ? -errno : rc);
    rc = faccessat(at, p, X_OK, 0);
    say(rc ? -errno : 0);
    fd = openat(at, p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    say(fd < 0 ? -errno : 1);
    if (fd >= 0) {
        fstat(fd, &st);
        say(S_ISDIR(st.st_mode) ? (long)(st.st_uid + st.st_gid) : S_ISREG(st.st_mode) ? st.st_size : 0);
        close(fd);
    }
    fd = openat(at, p, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    say(fd < 0 ? -errno : 1);
    if (fd >= 0) {
        close(fd);
    }
    fd = openat(at, p, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    say(fd < 0 ? -errno : 1);
    if (fd >= 0) {
        close(fd);
    }
    fd = openat(at, p, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    say(fd < 0 ? -errno : 1);
    if (fd >= 0) {
        close(fd);
        unlinkat(at, p, 0);
    }
}

/* `PATHS` random paths by `who`, from the root, a directory and the working
 * one, with a line for each 2000 of them. */
static void walk(const char *who, unsigned int with)
{
    char p[3000];
    int i, n, k, at, fd = open("/a/ccc", O_RDONLY | O_DIRECTORY);

    seed = with;
    sum = 1469598103934665603ul;
    if (chdir("/ccc") != 0) {
        printf("trees: chdir: %s\n", strerror(errno));
    }
    for (i = 0; i < PATHS; i++) {
        at = next(4);
        p[0] = '\0';
        if (at > 1) {
            strcpy(p, next(8) ? "/" : "//");
        }
        n = 1 + (int)next(7);
        for (k = 0; k < n && strlen(p) < 2200; k++) {
            strcat(p, next(5) ? parts[next(next(3) ? 8 : PARTS)] : others[next(OTHERS)]);
            strcat(p, k + 1 < n ? next(12) ? "/" : "//" : next(12) ? "" : "/");
        }
        one(p, at == 1 ? fd : AT_FDCWD);
        if (i % 2000 == 1999) {
            printf("trees: %s %3lu %016lx\n", who, ++groups, sum);
        }
    }
    close(fd);
}

/* Strings that end at a page's end, by each length and alignment, with and
 * without the NUL there: the answers of access. */
static void edges(void)
{
    char *m = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int len, nul, gap, got, want, wrong = 0, count = 0;

    munmap(m + 4096, 4096);
    for (len = 0; len < 40; len++) {
        for (gap = 0; gap < 20; gap++) {
            for (nul = 0; nul < 2; nul++) {
                char *s = m + 4096 - gap - len - nul;

                memset(m, 'x', 4096);
                if (nul) {
                    s[len] = '\0';
                } else if (gap) {
                    continue;
                }
                got = access(s, F_OK) == 0 ? 0 : errno;
                want = !nul ? EFAULT : ENOENT;
                wrong += got != want;
                count++;
            }
        }
    }
    for (len = 4085; len < 4099; len++) {
        char *b = mmap(NULL, 12288, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        for (gap = 0; gap < 9; gap++) {
            for (got = 0; got < len; got++) {
                b[gap + got] = got % 2 ? '/' : '.';
            }
            b[gap + len] = '\0';
            got = access(b + gap, F_OK) == 0 ? 0 : errno;
            want = len < 4096 ? 0 : ENAMETOOLONG;
            if (got != want && gap == 0) {
                printf("trees: a path of %d bytes: %s\n", len, strerror(got));
            }
            wrong += got != want;
            count++;
        }
        munmap(b, 12288);
    }
    printf("trees: %d strings at a page's edge, %d wrong\n", count, wrong);
}

static struct shared {
    volatile int stop;
    volatile long wrong, calls, changes;
} *shared;

static void bad(const char *what, long got)
{
    if (__atomic_add_fetch(&shared->wrong, 1, __ATOMIC_RELAXED) < 10) {
        printf("trees: race: %s: %ld\n", what, got);
    }
}

/* What a path must be while the names change: /r/x and /r/y are exchanged,
 * /r/open/d goes into /r/priv, which is root's, and back, and a mount comes
 * over /r/m/over and goes. */
static void *mover(void *none)
{
    while (!shared->stop) {
        if (chdir("/r/x") != 0 || chdir("/r/y") != 0) {
            bad("chdir", -errno);
        }
    }
    return none;
}

static void looker(void)
{
    pthread_t t;
    struct stat st;
    long n = 0;
    int rc, fd;

    setresgid(1000, 1000, 1000);
    setresuid(1000, 1000, 1000);
    chdir("/r/x");
    pthread_create(&t, NULL, mover, NULL);
    while (!shared->stop) {
        rc = stat("in/deeper/file", &st) ? -errno : 0;
        if (rc || (st.st_size != 1 && st.st_size != 2)) {
            bad("relative", rc ? rc : st.st_size);
        }
        rc = access("in/deeper/none", F_OK) ? -errno : 0;
        if (rc != -ENOENT) {
            bad("relative, none", rc);
        }
        rc = stat("/r/x/in/deeper/file", &st) ? -errno : 0;
        if (rc || (st.st_size != 1 && st.st_size != 2)) {
            bad("exchanged", rc ? rc : st.st_size);
        }
        fd = open("/r/y/in/deeper/file", O_RDONLY);
        if (fd < 0 || fstat(fd, &st) != 0 || (st.st_size != 1 && st.st_size != 2)) {
            bad("exchanged, open", fd < 0 ? -errno : st.st_size);
        }
        close(fd);
        rc = stat("/r/open/d/in/file", &st) ? -errno : 0;
        if (rc != 0 && rc != -ENOENT) {
            bad("moved", rc);
        }
        rc = stat("/r/priv/d/in/file", &st) ? -errno : 0;
        if (rc != -EACCES) {
            bad("private", rc);
        }
        rc = stat("/r/m/over/in/file", &st) ? -errno : 0;
        if (rc || (st.st_size != 5 && st.st_size != 6)) {
            bad("mounted", rc ? rc : st.st_size);
        }
        rc = stat("/r/shut/in/file", &st) ? -errno : 0;
        if (rc != 0 && rc != -EACCES) {
            bad("shut", rc);
        }
        n += 8;
    }
    pthread_join(t, NULL);
    __atomic_add_fetch(&shared->calls, n, __ATOMIC_RELAXED);
    _exit(0);
}

static void mark(const char *p, long size)
{
    int fd = open(p, O_CREAT | O_WRONLY, 0644);

    if (ftruncate(fd, size) != 0) {
        perror(p);
    }
    close(fd);
}

static void race(void)
{
    static const char *const dirs[] = {"/r", "/r/x", "/r/x/in", "/r/x/in/deeper", "/r/y",
                                       "/r/y/in", "/r/y/in/deeper", "/r/open", "/r/open/d",
                                       "/r/open/d/in", "/r/priv", "/r/m", "/r/m/over",
                                       "/r/m/over/in", "/r/m/other", "/r/m/other/in", "/r/shut",
                                       "/r/shut/in"};
    struct timespec t;
    double end;
    int i, st;

    for (i = 0; i < (int)(sizeof(dirs) / sizeof(dirs[0])); i++) {
        mkdir(dirs[i], 0755);
    }
    chmod("/r/priv", 0700);
    mark("/r/x/in/deeper/file", 1);
    mark("/r/y/in/deeper/file", 2);
    mark("/r/open/d/in/file", 3);
    mark("/r/m/over/in/file", 5);
    mark("/r/m/other/in/file", 6);
    mark("/r/shut/in/file", 7);
    for (i = 0; i < 3; i++) {
        if (fork() == 0) {
            looker();
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t);
    end = t.tv_sec + t.tv_nsec / 1e9 + SECONDS;
    while (t.tv_sec + t.tv_nsec / 1e9 < end) {
        syscall(SYS_renameat2, AT_FDCWD, "/r/x", AT_FDCWD, "/r/y", 2);
        rename("/r/open/d", "/r/priv/d");
        rename("/r/priv/d", "/r/open/d");
        mount("/r/m/other", "/r/m/over", NULL, MS_BIND, NULL);
        umount2("/r/m/over", MNT_DETACH);
        chmod("/r/shut", 0700);
        if (syscall(SYS_faccessat, AT_FDCWD, "/r/shut/in/file", F_OK) != 0) {
            bad("root", -errno);
        }
        chmod("/r/shut", 0755);
        shared->changes += 7;
        clock_gettime(CLOCK_MONOTONIC, &t);
    }
    shared->stop = 1;
    for (i = 0; i < 3; i++) {
        wait(&st);
    }
    printf("trees: race: %ld calls beside %ld changes, %ld wrong\n", shared->calls, shared->changes,
           shared->wrong);
}

int main(void)
{
    int fd, i;

    mkdir("/dev", 0755);
    mkdir("/mnt", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    fd = open("/dev/console", O_RDWR);
    dup2(fd, 1);
    setvbuf(stdout, NULL, _IOLBF, 0);
    while (fd > 2) {
        close(fd--);
    }
    if (mount("/dev/vda", "/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/disk0", "/mnt", "ext2", 0, NULL) != 0 &&
        mount("/dev/disk1", "/mnt", "ext2", 0, NULL) != 0) {
        mount("tmpfs", "/mnt", "tmpfs", 0, NULL);
        rmdir("/mnt/lost+found");
    }
    chmod("/mnt", 0755);
    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (chroot("/mnt") != 0 || chdir("/") != 0) {
        printf("trees: chroot: %s\n", strerror(errno));
    }
    umask(0);
    edges();
    fill("", 0);
    for (i = 0; i < 3; i++) {
        static const char *const over[] = {"/bind", "/a/bind", "/ccc/bind"};
        static const char *const from[] = {"/a", "/ccc", "/eightbyt"};
        if (mount(from[i], over[i], NULL, MS_BIND, NULL) != 0) {
            printf("trees: bind: %s\n", strerror(errno));
        }
    }
    walk("root", 1);
    fflush(stdout);
    if (fork() == 0) {
        setgroups(0, NULL);
        if (setresgid(1000, 1000, 1000) == 0 && setresuid(1000, 1000, 1000) == 0) {
            walk("user", 2);
        }
        _exit(0);
    }
    wait(NULL);
    if (fork() == 0) {
        if (unshare(CLONE_NEWNS) == 0 && chroot("/a") == 0) {
            printf("trees: in /a: %s\n", access("/ccc", F_OK) ? strerror(errno) : "ok");
        }
        _exit(0);
    }
    wait(NULL);
    race();
    printf("trees: done\n");
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
