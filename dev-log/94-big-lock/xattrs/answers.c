/*
 * answers: what the calls on extended attributes and file handles answer on
 * each type of file system, over many paths, names, sizes, flags, descriptors
 * and callers. Two kernels must print the same lines. Run as init with an
 * empty ext2 as second disk; powers off.
 */
#define _GNU_SOURCE
#include "../other-volumes/fuse.h"
#include <grp.h>
#include <sched.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>

#define BAD ((void *)8)
struct handle { unsigned bytes; int type; unsigned char f[128]; };
static char line[4096], longname[300], big[70000];
static int used;
static const char *who = "root";

static void add(long rc) { used += snprintf(line + used, sizeof(line) - used, rc < 0 ? " -%ld" : " %ld", rc < 0 ? (long)errno : rc); }
static void say(const char *what, const char *p)
{
    printf("answers: %s %s %.60s:%s\n", who, what, !p ? "NULL" : p == BAD ? "bad" : p, line);
    used = 0; line[0] = 0;
}
#define A(x) do { errno = 0; add((long)(x)); } while (0)

/* Every call of one name by the three ways to a file; `fd` is -1 for a path. */
static long put(int way, const char *p, int fd, const char *n, const void *v, size_t s, int f)
{
    return way == 2 ? fsetxattr(fd, n, v, s, f) : way == 1 ? lsetxattr(p, n, v, s, f) : setxattr(p, n, v, s, f);
}
static long got(int way, const char *p, int fd, const char *n, void *v, size_t s)
{
    return way == 2 ? fgetxattr(fd, n, v, s) : way == 1 ? lgetxattr(p, n, v, s) : getxattr(p, n, v, s);
}
static long names(int way, const char *p, int fd, void *v, size_t s)
{
    return way == 2 ? flistxattr(fd, v, s) : way == 1 ? llistxattr(p, v, s) : listxattr(p, v, s);
}
static long gone(int way, const char *p, int fd, const char *n)
{
    return way == 2 ? fremovexattr(fd, n) : way == 1 ? lremovexattr(p, n) : removexattr(p, n);
}
static void attributes(int way, const char *p, int fd)
{
    static const unsigned char acl[] = {2,0,0,0, 1,0,6,0,255,255,255,255, 2,0,4,0,232,3,0,0, 4,0,4,0,255,255,255,255,
                                        16,0,4,0,255,255,255,255, 32,0,0,0,255,255,255,255};
    static const unsigned char caps[] = {1,0,0,2, 0,4,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0};
    const char *all[] = {"user.a", "user.", "user", "trusted.t", "security.s", "security.capability",
                         "system.posix_acl_access", "system.posix_acl_default", "system.none", "none", "", NULL, BAD, longname};
    static char b[70000];
    char w[200];
    unsigned i;
    long n;
    for (i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        const char *k = all[i];
        const void *v = i == 5 ? (const void *)caps : i == 6 || i == 7 ? (const void *)acl : "0123456789";
        size_t s = i == 5 ? sizeof(caps) : i == 6 || i == 7 ? sizeof(acl) : 10;
        A(got(way, p, fd, k, b, sizeof(b)));
        A(put(way, p, fd, k, v, s, XATTR_REPLACE));
        A(put(way, p, fd, k, v, s, XATTR_CREATE));
        A(put(way, p, fd, k, v, s, XATTR_CREATE));
        A(put(way, p, fd, k, v, s, XATTR_REPLACE));
        A(put(way, p, fd, k, v, s, 4));
        A(put(way, p, fd, k, v, s, 3));
        A(put(way, p, fd, k, BAD, s, 0));
        A(put(way, p, fd, k, big, 65537, 0));
        A(put(way, p, fd, k, big, 5000, 0));
        A(got(way, p, fd, k, NULL, 0));
        n = got(way, p, fd, k, b, sizeof(b)); add(n);
        if (n > 0) { unsigned h = 0; long j; for (j = 0; j < n; j++) h = h * 31 + (unsigned char)b[j]; add(h % 1000); }
        A(got(way, p, fd, k, b, 3));
        A(got(way, p, fd, k, BAD, 100));
        A(got(way, p, fd, k, b, 1 << 20));
        A(names(way, p, fd, NULL, 0));
        A(names(way, p, fd, b, 2));
        A(names(way, p, fd, BAD, 1000));
        n = names(way, p, fd, b, sizeof(b)); add(n);
        if (n > 0) { long j; for (j = 0; j < n; j++) if (!b[j]) b[j] = ','; used += snprintf(line + used, 300, " %.*s", (int)n, b); }
        A(put(way, p, fd, k, "", 0, 0));
        A(got(way, p, fd, k, b, 100));
        A(gone(way, p, fd, k));
        A(gone(way, p, fd, k));
        snprintf(w, sizeof(w), "%s %.24s", way == 2 ? "fd" : way ? "link" : "path", !k ? "NULL" : k == BAD ? "bad" : *k ? k : "empty");
        say(w, p);
    }
}

/* What an open by the handle `h` gives beside `st`. */
static void reopened(int mfd, struct handle *h, int flags, const struct stat *st)
{
    struct stat now;
    int fd;
    errno = 0;
    fd = open_by_handle_at(mfd, (struct file_handle *)h, flags);
    if (fd < 0) { add(-1); return; }
    if (fstat(fd, &now) != 0) add(-1); else add(now.st_ino == st->st_ino ? 1 : 2);
    if (st->st_mode && S_ISREG(st->st_mode)) add(now.st_size);
    close(fd);
}
static void handles(const char *p, int beside)
{
    static const int how[] = {0, AT_SYMLINK_FOLLOW, AT_EMPTY_PATH, 0x200, 0x200 | AT_SYMLINK_FOLLOW, 0x4000};
    static const unsigned sizes[] = {0, 4, 12, 128, 129};
    static const int flags[] = {O_RDONLY | O_NONBLOCK, O_PATH, O_WRONLY | O_NONBLOCK, O_RDWR | O_NONBLOCK, O_DIRECTORY, O_NOFOLLOW | O_NONBLOCK,
                                O_CREAT | O_EXCL | O_NONBLOCK, O_TMPFILE | O_RDWR, O_RDWR | O_TRUNC | O_NONBLOCK, O_ACCMODE | O_NONBLOCK};
    struct handle h;
    struct stat st;
    unsigned i, j;
    int m;
    for (i = 0; i < 6; i++) for (j = 0; j < 5; j++) {
        h.bytes = sizes[j]; h.type = -7; m = -7;
        A(name_to_handle_at(AT_FDCWD, p, (struct file_handle *)&h, &m, how[i]));
        add(h.bytes); add(h.type); add(m != -7);
    }
    A(name_to_handle_at(AT_FDCWD, p, BAD, &m, 0));
    h.bytes = 128;
    A(name_to_handle_at(AT_FDCWD, p, (struct file_handle *)&h, BAD, 0));
    A(name_to_handle_at(99, p + 1, (struct file_handle *)&h, &m, 0));
    A(name_to_handle_at(beside, "", (struct file_handle *)&h, &m, AT_EMPTY_PATH));
    say("handle", p);
    h.bytes = 128;
    if (lstat(p, &st) != 0 || name_to_handle_at(AT_FDCWD, p, (struct file_handle *)&h, &m, 0) != 0) return;
    for (i = 0; i < sizeof(flags) / sizeof(flags[0]); i++) reopened(beside, &h, flags[i], &st);
    say("open", p);
}

/* The descriptors that may name the mount, and handles that are wrong. */
static void openers(const char *dir)
{
    char p[100];
    struct handle h, w;
    struct stat st;
    int fd[16], n = 0, i, m, pipes[2];
    snprintf(p, sizeof(p), "%s/f", dir);
    h.bytes = 128;
    if (stat(p, &st) != 0 || name_to_handle_at(AT_FDCWD, p, (struct file_handle *)&h, &m, 0) != 0) return;
    pipe(pipes);
    fd[n++] = open(dir, O_RDONLY); fd[n++] = open(dir, O_PATH); fd[n++] = open(p, O_RDONLY); fd[n++] = open(p, O_PATH);
    snprintf(p, sizeof(p), "%s/p", dir); fd[n++] = open(p, O_RDONLY | O_NONBLOCK); fd[n++] = open(p, O_PATH);
    snprintf(p, sizeof(p), "%s/c", dir); fd[n++] = open(p, O_RDONLY); fd[n++] = open(p, O_PATH);
    fd[n++] = pipes[0]; fd[n++] = open("/", O_RDONLY); fd[n++] = open("/proc", O_RDONLY); fd[n++] = open("/dev/null", O_RDONLY);
    fd[n++] = 99; fd[n++] = AT_FDCWD;
    for (i = 0; i < n; i++) reopened(fd[i], &h, O_RDONLY, &st);
    if (chdir(dir) == 0) reopened(AT_FDCWD, &h, O_RDONLY, &st);
    chdir("/");
    say("mount of", dir);
    w = h; w.bytes = 0; reopened(fd[0], &w, 0, &st); w = h; w.bytes = 129; reopened(fd[0], &w, 0, &st);
    w = h; w.bytes = 8; reopened(fd[0], &w, 0, &st); w = h; w.type = -1; reopened(fd[0], &w, 0, &st);
    w = h; w.type = 1; reopened(fd[0], &w, 0, &st); w = h; w.f[0] ^= 0x55; w.f[1] ^= 0x55; reopened(fd[0], &w, 0, &st);
    w = h; w.f[8] ^= 1; reopened(fd[0], &w, 0, &st); A(open_by_handle_at(fd[0], BAD, 0)); A(open_by_handle_at(99, BAD, 0));
    say("wrong", dir);
    snprintf(p, sizeof(p), "%s/f", dir); snprintf(line, 100, "%s/moved", dir);
    if (rename(p, line) == 0) { char q[100]; strcpy(q, line); reopened(fd[0], &h, 0, &st); rename(q, p); }
    snprintf(p, sizeof(p), "%s/gone", dir); m = open(p, O_CREAT | O_RDWR, 0644); h.bytes = 128; stat(p, &st);
    i = name_to_handle_at(AT_FDCWD, p, (struct file_handle *)&h, &i, 0); unlink(p); used = 0;
    if (i == 0) reopened(fd[0], &h, 0, &st);
    close(m);
    if (i == 0) reopened(fd[0], &h, 0, &st);
    say("moved and gone", dir);
    for (i = 0; i < n; i++) if (fd[i] >= 0 && fd[i] != 99) close(fd[i]);
    close(pipes[1]);
}

static void tree(const char *dir)
{
    char p[100];
    int fd;
#define AT(n) (snprintf(p, sizeof(p), "%s/%s", dir, n), p)
    mkdir(dir, 0755);
    fd = open(AT("f"), O_CREAT | O_RDWR, 0644); write(fd, "0123456789", 10); close(fd);
    close(open(AT("n"), O_CREAT | O_RDWR, 0)); chmod(AT("n"), 0);
    fd = open(AT("own"), O_CREAT | O_RDWR, 0644); fchown(fd, 1000, 1000); close(fd);
    mkdir(AT("d"), 0755); close(open(AT("d/g"), O_CREAT | O_RDWR, 0600)); mkdir(AT("t"), 01777); chmod(AT("t"), 01777);
    symlink("f", AT("l")); symlink("nowhere", AT("x")); mkfifo(AT("p"), 0666); mknod(AT("c"), S_IFCHR | 0666, 0x103);
}

static void one(const char *p, int beside)
{
    char q[64];
    int fd;
    attributes(0, p, -1);
    attributes(1, p, -1);
    fd = open(p, O_RDONLY | O_NONBLOCK);
    if (fd >= 0) { snprintf(q, sizeof(q), "/proc/self/fd/%d", fd); attributes(2, p, fd); attributes(0, q, -1); close(fd); }
    fd = open(p, O_PATH | O_NOFOLLOW);
    if (fd >= 0) { snprintf(q, sizeof(q), "/proc/self/fd/%d", fd); attributes(2, p, fd); attributes(0, q, -1); close(fd); }
    handles(p, beside);
}

static void all(void)
{
    static const char *dirs[] = {"/k", "/tmp/t", "/e/t", "/o", "/ro"};
    static const char *in[] = {"f", "n", "own", "d", "d/g", "t", "l", "x", "p", "c", "f/", "d/", "none", "f/z", "d/../f"};
    static const char *lone[] = {"/", "/proc", "/proc/self/status", "/proc/self/ns/mnt", "/sys", "/sys/kernel", "/dev", "/dev/null", "/dev/pts",
                                 "/u", "/u/f", "", NULL};
    unsigned i, j;
    char p[100];
    int m;
    for (i = 0; i < 5; i++) {
        m = open(dirs[i], O_RDONLY);
        for (j = 0; j < 15; j++) { snprintf(p, sizeof(p), "%s/%s", dirs[i], in[j]); one(p, m); }
        close(m);
        openers(dirs[i]);
    }
    for (i = 0; i < 12; i++) { m = open(lone[i], O_RDONLY); one(lone[i], m); close(m); }
    attributes(0, NULL, -1); attributes(0, BAD, -1); attributes(2, "closed", 99);
}

/* A caller whose root is inside the mount: a file above it and one below. */
static void jailed(void)
{
    struct handle h[2];
    struct stat st[2];
    int i, m, fd = open("/tmp/t", O_RDONLY);
    static const char *p[] = {"/tmp/t/f", "/tmp/t/d/g"};
    for (i = 0; i < 2; i++) {
        h[i].bytes = 128; stat(p[i], &st[i]);
        A(name_to_handle_at(AT_FDCWD, p[i], (struct file_handle *)&h[i], &m, 0));
    }
    A(chroot("/tmp/t/d")); A(chdir("/"));
    for (i = 0; i < 2; i++) { reopened(fd, &h[i], O_RDONLY, &st[i]); reopened(AT_FDCWD, &h[i], O_RDONLY, &st[i]); reopened(fd, &h[i], O_PATH, &st[i]); }
    say("open", "/tmp/t");
}

int main(void)
{
    struct fctl *c = mmap(NULL, sizeof(*c), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    char o[200];
    int fd, st;
    pid_t server, child;
    setvbuf(stdout, NULL, _IOLBF, 1 << 16);
    memset(longname, 'n', sizeof(longname) - 1); memcpy(longname, "user.", 5);
    mkdir("/proc", 0755); mkdir("/dev", 0755); mkdir("/sys", 0755); mkdir("/tmp", 0755); mkdir("/e", 0755); mkdir("/o", 0755); mkdir("/ro", 0755); mkdir("/u", 0755);
    mount("proc", "/proc", "proc", 0, 0); mount("dev", "/dev", "devtmpfs", 0, 0); mount("sys", "/sys", "sysfs", 0, 0); mount("tmp", "/tmp", "tmpfs", 0, 0);
    if (mount("/dev/disk0", "/e", "ext2", 0, "") != 0) printf("answers: ext2 %d\n", errno);
    umask(0);
    tree("/k"); tree("/tmp/t"); tree("/e/t"); tree("/tmp/low"); mkdir("/tmp/up", 0755); mkdir("/tmp/work", 0755);
    if (mount("o", "/o", "overlay", 0, "lowerdir=/tmp/low,upperdir=/tmp/up,workdir=/tmp/work") != 0) printf("answers: overlay %d\n", errno);
    mkdir("/tmp/r", 0755); tree("/tmp/r");
    if (mount("/tmp/r", "/ro", NULL, MS_BIND, NULL) != 0 || mount(NULL, "/ro", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) != 0) printf("answers: bind %d\n", errno);
    fd = open("/dev/fuse", O_RDWR);
    c->valid = 1000;
    fflush(stdout);
    if ((server = fork()) == 0) { fserve(fd, c); _exit(0); }
    snprintf(o, sizeof(o), "fd=%d,rootmode=40000,user_id=0,group_id=0,allow_other,default_permissions", fd);
    if (mount("u", "/u", "fuse", 0, o) != 0) printf("answers: fuse %d\n", errno);
    all();
    fflush(stdout);
    if ((child = fork()) == 0) {
        who = "user";
        if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) printf("answers: ids\n");
        all(); fflush(stdout); _exit(0);
    }
    waitpid(child, &st, 0);
    if ((child = fork()) == 0) {
        who = "inner";
        if (unshare(CLONE_NEWUSER) != 0) printf("answers: unshare %d\n", errno);
        all(); fflush(stdout); _exit(0);
    }
    waitpid(child, &st, 0);
    if ((child = fork()) == 0) {
        who = "jailed";
        jailed(); fflush(stdout); _exit(0);
    }
    waitpid(child, &st, 0);
    printf("answers: end\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
