/*
 * tmpf: files in memory made with no name (O_TMPFILE) and named after by
 * linkat: what the calls answer and leave, one line each; then how often they
 * take the big lock; and then both beside removals of the directory and of the
 * name, renames and changes of rights.
 *
 * Run as init of a guest it mounts what it needs and powers off at the end.
 * Under another pid it works in the directory of its argument, an empty tmpfs,
 * and leaves out what only Rach2 counts.
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef O_TMPFILE
#define O_TMPFILE (020000000 | O_DIRECTORY)
#endif

static int row, watch = -1, calls = -1;

static const char *error(void)
{
    static char num[16];

    sprintf(num, "error %d", errno);
    return num;
}

static long say(const char *what, long rc)
{
    printf("tmpf: %3d %-58.58s %s\n", ++row, what, rc < 0 ? error() : "0");
    return rc;
}

/* The path a descriptor shows, its inode number and the directory apart. */
static void shown(int fd, const char *cwd)
{
    char link[64], path[512], *p, *q;
    ssize_t n;

    sprintf(link, "/proc/self/fd/%d", fd);
    n = readlink(link, path, sizeof(path) - 1);
    if (n < 0) {
        printf("tmpf: %3d   path: %s\n", ++row, error());
        return;
    }
    path[n] = 0;
    p = strncmp(path, cwd, strlen(cwd)) == 0 ? path + strlen(cwd) : path;
    q = strchr(p, '#');
    if (q) {
        char *end = q + 1;

        while (isdigit((unsigned char)*end)) {
            end++;
        }
        memmove(q + 1, end, strlen(end) + 1);
    }
    printf("tmpf: %3d   path: %s\n", ++row, p);
}

static void state(int fd, const char *name)
{
    struct stat st;

    if ((name ? lstat(name, &st) : fstat(fd, &st)) != 0) {
        printf("tmpf: %3d   %s: %s\n", ++row, name ? name : "file", error());
        return;
    }
    printf("tmpf: %3d   %s: mode %o links %d uid %d gid %d size %ld flags %x\n", ++row,
           name ? name : "file", (unsigned)st.st_mode, (int)st.st_nlink, (int)st.st_uid,
           (int)st.st_gid, (long)st.st_size, name ? 0 : (unsigned)fcntl(fd, F_GETFL) & ~0100000u);
}

static void heard(const char *after)
{
    char buf[4096], *p;
    ssize_t n = read(watch, buf, sizeof(buf));

    for (p = buf; n > 0 && p < buf + n;) {
        struct inotify_event *e = (struct inotify_event *)p;

        printf("tmpf: %3d   after %s: mask %x name %.1s%s\n", ++row, after, (unsigned)e->mask,
               e->len ? e->name : "-", e->len && e->name[0] != '#' ? e->name + 1 : "");
        p += sizeof(*e) + e->len;
    }
    if (n <= 0) {
        printf("tmpf: %3d   after %s: nothing\n", ++row, after);
    }
}

static int make(const char *dir, int flags, int mode)
{
    char what[128];
    int fd = open(dir, O_TMPFILE | flags, mode);

    sprintf(what, "open %s O_TMPFILE|%x %o", dir, (unsigned)flags, (unsigned)mode);
    say(what, fd);
    return fd;
}

static long name(int fd, const char *to)
{
    char what[128];
    long rc = linkat(fd, "", AT_FDCWD, to, AT_EMPTY_PATH);

    sprintf(what, "linkat fd \"\" %s AT_EMPTY_PATH", to);
    return say(what, rc);
}

static void answers(void)
{
    char cwd[256], whole[300], buf[8];
    struct rlimit rl, few;
    int fd, other, dir, p[2];
    char *m;

    umask(027);
    getcwd(cwd, sizeof(cwd));
    mkdir("d", 0755);
    mkdir("d/sub", 0755);
    mkdir("ro", 0755);
    mkdir("shut", 0700);
    symlink("d", "todir");
    symlink("d/file", "tofile");
    close(open("d/file", O_CREAT | O_WRONLY, 0644));
    mkdir("sgid", 0777);
    chown("sgid", 0, 0);
    chmod("sgid", 02777);

    fd = make("d", O_RDWR, 0666);
    state(fd, NULL);
    shown(fd, cwd);
    say("write", write(fd, "hello", 5));
    say("pread", pread(fd, buf, 5, 0) == 5 && memcmp(buf, "hello", 5) == 0 ? 0 : -1);
    m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    say("mmap", m == MAP_FAILED || m[1] != 'e' ? -1 : 0);
    name(fd, "d/one");
    state(fd, NULL);
    state(-1, "d/one");
    shown(fd, cwd);
    name(fd, "d/two");
    name(fd, "d/one");
    state(-1, "d/two");
    unlink("d/one");
    unlink("d/two");
    state(fd, NULL);
    name(fd, "d/three");
    shown(fd, cwd);
    close(fd);
    munmap(m, 4096);

    fd = make("d", O_RDWR | O_EXCL, 0600);
    name(fd, "d/excl");
    close(fd);
    fd = make("d", O_WRONLY | O_TRUNC | O_CLOEXEC | O_APPEND, 0644);
    state(fd, NULL);
    say("F_GETFD", fcntl(fd, F_GETFD) == FD_CLOEXEC ? 0 : -1);
    say("read", read(fd, buf, 1));
    name(fd, "d/sub/new");
    name(fd, "d/none/new");
    name(fd, "d/sub");
    name(fd, "d/new/");
    name(fd, "d/.");
    name(fd, "");
    close(fd);
    make("d", O_RDONLY, 0644);
    make("d", O_ACCMODE, 0644);
    say("open d/sub O_RDWR", open("d/sub", O_RDWR));
    close(make("d/", O_RDWR, 0644));
    close(make("todir", O_RDWR, 0644));
    make("todir", O_RDWR | O_NOFOLLOW, 0644);
    close(make("todir/", O_RDWR | O_NOFOLLOW, 0644));
    make("tofile", O_RDWR, 0644);
    make("d/file", O_RDWR, 0644);
    make("d/none", O_RDWR, 0644);
    make("", O_RDWR, 0644);
    make("/proc", O_RDWR, 0644);
    make("/proc/self/fd", O_RDWR, 0644);
    close(make(".", O_RDWR, 0644));
    close(make("d/sub/..", O_RDWR, 0644));
    snprintf(whole, sizeof(whole), "%s/d//sub/", cwd);
    fd = open(whole, O_TMPFILE | O_RDWR, 0644);
    say("open WD/d//sub/", fd);
    shown(fd, cwd);
    close(fd);
    dir = open("d/sub", O_RDONLY | O_DIRECTORY);
    fd = openat(dir, ".", O_TMPFILE | O_RDWR, 0644);
    say("openat d/sub .", fd);
    shown(fd, cwd);
    say("linkat to dir", linkat(fd, "", dir, "at", AT_EMPTY_PATH));
    state(-1, "d/sub/at");
    say("linkat of dir", linkat(dir, "", AT_FDCWD, "d/dirlink", AT_EMPTY_PATH));
    say("linkat dir at", linkat(dir, "at", AT_FDCWD, "d/at2", AT_EMPTY_PATH));
    say("linkat 99", linkat(99, "", AT_FDCWD, "d/x", AT_EMPTY_PATH));
    say("linkat -1", linkat(-1, "", AT_FDCWD, "d/x", AT_EMPTY_PATH));
    say("linkat cwd", linkat(AT_FDCWD, "", AT_FDCWD, "d/x", AT_EMPTY_PATH));
    pipe(p);
    say("linkat pipe", linkat(p[0], "", AT_FDCWD, "d/x", AT_EMPTY_PATH));
    close(p[0]);
    close(p[1]);
    other = memfd_create("m", 0);
    say("linkat memfd", linkat(other, "", AT_FDCWD, "d/x", AT_EMPTY_PATH));
    close(other);
    other = open("d/file", O_PATH);
    say("linkat O_PATH", linkat(other, "", AT_FDCWD, "d/opath", AT_EMPTY_PATH));
    close(other);
    say("linkat no flag", linkat(fd, "", AT_FDCWD, "d/x", 0));
    sprintf(whole, "/proc/self/fd/%d", fd);
    say("linkat /proc/self/fd", linkat(AT_FDCWD, whole, AT_FDCWD, "d/proc", AT_SYMLINK_FOLLOW));
    close(fd);

    /* a directory removed, a full table, a set-group-ID directory */
    unlink("d/sub/at");
    unlink("d/sub/new");
    fd = openat(dir, ".", O_TMPFILE | O_RDWR, 0644);
    say("rmdir d/sub", rmdir("d/sub"));
    say("openat removed .", openat(dir, ".", O_TMPFILE | O_RDWR, 0644));
    shown(fd, cwd);
    name(fd, "d/after");
    close(fd);
    close(dir);
    getrlimit(RLIMIT_NOFILE, &rl);
    few = rl;
    few.rlim_cur = 3;
    setrlimit(RLIMIT_NOFILE, &few);
    make("d", O_RDWR, 0644);
    make("d/none", O_RDWR, 0644);
    setrlimit(RLIMIT_NOFILE, &rl);
    fd = make("sgid", O_RDWR, 02755);
    state(fd, NULL);
    close(fd);

    /* a mount of its own: read only, and full of inodes */
    say("mount", mount("none", "ro", "tmpfs", 0, "size=64k,nr_inodes=3"));
    fd = make("ro", O_RDWR, 0644);
    other = make("ro", O_RDWR, 0644);
    make("ro", O_RDWR, 0644);
    say("umount", umount("ro"));
    name(fd, "ro/a");
    name(other, "d/cross");
    close(other);
    close(make("ro", O_RDWR, 0644));
    unlink("ro/a");
    close(fd);
    say("remount", mount(NULL, "ro", NULL, MS_REMOUNT | MS_RDONLY, NULL));
    make("ro", O_RDWR, 0644);
    say("umount", umount("ro"));

    /* another user, with a descriptor of root's */
    fd = make("d", O_RDWR, 0600);
    fflush(stdout);
    if (fork() == 0) {
        setgid(1000);
        setuid(1000);
        make("d", O_RDWR, 0644);
        make("shut", O_RDWR, 0644);
        name(fd, "sgid/given");
        other = make("sgid", O_RDWR, 0644);
        state(other, NULL);
        name(other, "sgid/own");
        name(other, "d/own");
        fflush(stdout);
        _exit(0);
    }
    wait(NULL);
    row += 8;
    close(fd);

    watch = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(watch, "d", IN_ALL_EVENTS);
    fd = make("d", O_RDWR, 0644);
    heard("the open");
    write(fd, "x", 1);
    heard("the write");
    name(fd, "d/heard");
    heard("the link");
    fchmod(fd, 0600);
    heard("the chmod");
    close(fd);
    heard("the close");
    close(watch);
}

static void count(const char *what, void (*call)(void))
{
    static char text[1 << 18];
    unsigned n, c, wall, holds, us, all = 0, held = 0;
    char kind[16], line[64], *at;
    ssize_t got;
    int i;

    snprintf(line, sizeof(line), "thread %d", (int)syscall(SYS_gettid));
    if (write(calls, line, strlen(line)) < 0) {
        printf("tmpf+ bkl/calls: %s\n", strerror(errno));
    }
    for (i = 0; i < 100; i++) {
        call();
    }
    got = pread(calls, text, sizeof(text) - 1, 0);
    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n")) {
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &n, &c, &wall, &holds, &us) == 6) {
            all += c;
            held += holds;
        }
    }
    printf("tmpf+ %-36s %5u calls %4u holds\n", what, all, held);
}

static void once_open(void)
{
    close(open("d", O_TMPFILE | O_RDWR, 0644));
}

static void once_link(void)
{
    int fd = open("d", O_TMPFILE | O_RDWR, 0644);

    linkat(fd, "", AT_FDCWD, "d/count", AT_EMPTY_PATH);
    close(fd);
    unlink("d/count");
}

/* The load: files made in l0..l3, which come and go, and named n0..n3 there. */
static volatile int stop;
static unsigned long made, linked, wrong;

static void *maker(void *arg)
{
    unsigned seed = (unsigned)(size_t)arg;
    char dir[32], path[64], buf[16];

    while (!stop) {
        struct stat st;
        int fd, rc;

        sprintf(dir, "l%d", rand_r(&seed) & 3);
        fd = open(dir, O_TMPFILE | O_RDWR, 0644);
        if (fd < 0) {
            if (errno != ENOENT) {
                printf("tmpf+ open: %s\n", strerror(errno));
                __sync_fetch_and_add(&wrong, 1);
            }
            continue;
        }
        __sync_fetch_and_add(&made, 1);
        write(fd, dir, 3);
        sprintf(path, "l%d/n%d", rand_r(&seed) & 3, rand_r(&seed) & 3);
        rc = linkat(fd, "", AT_FDCWD, path, AT_EMPTY_PATH);
        if (rc == 0) {
            __sync_fetch_and_add(&linked, 1);
        } else if (errno != ENOENT && errno != EEXIST) {
            printf("tmpf+ linkat: %s\n", strerror(errno));
            __sync_fetch_and_add(&wrong, 1);
        }
        if (fstat(fd, &st) != 0 || st.st_size != 3 || (rc != 0 && st.st_nlink != 0) ||
            pread(fd, buf, 3, 0) != 3 || memcmp(buf, dir, 3) != 0) {
            __sync_fetch_and_add(&wrong, 1);
        }
        close(fd);
    }
    return NULL;
}

static void *remover(void *arg)
{
    unsigned seed = (unsigned)(size_t)arg;
    char path[64], to[64];
    int d, n;

    while (!stop) {
        d = rand_r(&seed) & 3;
        for (n = 0; n < 4; n++) {
            sprintf(path, "l%d/n%d", d, n);
            sprintf(to, "l%d/n%d", rand_r(&seed) & 3, n);
            if (rand_r(&seed) & 1) {
                rename(path, to);
            }
            unlink(path);
        }
        sprintf(path, "l%d", d);
        if (rmdir(path) == 0 || rand_r(&seed) % 8 == 0) {
            mkdir(path, 0755);
        }
    }
    return NULL;
}

static void load(int seconds)
{
    pthread_t t[6];
    struct stat st;
    int i, n, left = 0;
    char path[64];

    for (i = 0; i < 4; i++) {
        sprintf(path, "l%d", i);
        mkdir(path, 0755);
    }
    for (i = 0; i < 6; i++) {
        pthread_create(&t[i], NULL, i < 4 ? maker : remover, (void *)(size_t)(i + 1));
    }
    sleep((unsigned)seconds);
    stop = 1;
    for (i = 0; i < 6; i++) {
        pthread_join(t[i], NULL);
    }
    for (i = 0; i < 4; i++) {
        for (n = 0; n < 4; n++) {
            sprintf(path, "l%d/n%d", i, n);
            left += stat(path, &st) == 0 && (st.st_nlink != 1 || st.st_size != 3);
            unlink(path);
        }
        sprintf(path, "l%d", i);
        if (rmdir(path) != 0 && errno != ENOENT) {
            left++;
        }
    }
    printf("tmpf+ %lu files, %lu named\n", made, linked);
    printf("tmpf: load: %lu wrong, %d names wrong at the end\n", wrong, left);
}

int main(int argc, char **argv)
{
    int init = getpid() == 1;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
        mkdir("/proc", 0755);
        mount("none", "/proc", "proc", 0, NULL);
        mount("none", "/tmp", "tmpfs", 0, "");
        chdir("/tmp");
    } else if (argc < 2 || chdir(argv[1]) != 0) {
        return 2;
    }
    answers();
    if (init) {
        mkdir("sys", 0755);
        mount("none", "sys", "debugfs", 0, NULL);
        calls = open("sys/bkl/calls", O_RDWR);
        count("O_TMPFILE and close", once_open);
        count("O_TMPFILE, linkat, close, unlink", once_link);
    }
    load(8);
    printf("tmpf: end\n");
    if (init) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
