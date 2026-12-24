/*
 * socks: the names of Unix sockets in a file system in memory: what a bind, a
 * connect and a send by a path answer and what a watch hears of them and of
 * the open of a directory, one line each; then how often they take the big lock; and
 * then binds, connects, renames and removals of the same names side by side.
 *
 * Run as init of a guest it mounts what it needs and powers off at the end.
 * Under another pid it works in the directory of its argument, an empty tmpfs,
 * and leaves out what only Rach2 counts.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int row, watch = -1, calls = -1;

static int named(int type, const char *path, int (*call)(int, const struct sockaddr *, socklen_t),
                 int *keep)
{
    struct sockaddr_un a;
    int s = socket(AF_UNIX, type, 0), rc, e;

    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, path, sizeof(a.sun_path));
    rc = call(s, (struct sockaddr *)&a, sizeof(a));
    e = errno;
    if (keep && rc == 0) {
        *keep = s;
    } else {
        close(s);
    }
    errno = e;
    return rc;
}

static void say(const char *what, const char *path, long rc)
{
    printf("socks: %3d %-9s %-34.40s %s\n", ++row, what, path, rc < 0 ? strerror(errno) : "0");
}

static int do_bind(int type, const char *path)
{
    int s = -1, rc = named(type, path, bind, &s);

    say("bind", path, rc);
    if (s >= 0 && type == SOCK_STREAM) {
        listen(s, 64);
    }
    return s;
}

static void do_connect(int type, const char *path)
{
    say("connect", path, named(type, path, connect, NULL));
}

static void do_send(const char *path)
{
    struct sockaddr_un a;
    int s = socket(AF_UNIX, SOCK_DGRAM, 0);

    memset(&a, 0, sizeof(a));
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, path);
    say("sendto", path, sendto(s, "x", 1, MSG_DONTWAIT, (struct sockaddr *)&a, sizeof(a)));
    close(s);
}

static void state(const char *path)
{
    struct stat st;
    char text[64];

    if (lstat(path, &st) != 0) {
        say("stat", path, -1);
        return;
    }
    sprintf(text, "mode %o links %d uid %d", st.st_mode, (int)st.st_nlink, (int)st.st_uid);
    printf("socks: %3d stat      %-34s %s\n", ++row, path, text);
}

static void heard(const char *after)
{
    char buf[4096], *p;
    ssize_t n = read(watch, buf, sizeof(buf));

    for (p = buf; n > 0 && p < buf + n;) {
        struct inotify_event *e = (struct inotify_event *)p;

        printf("socks: %3d after %-15s watch %d mask %x name %s\n", ++row, after, e->wd,
               (unsigned)e->mask, e->len ? e->name : "-");
        p += sizeof(*e) + e->len;
    }
    if (n <= 0) {
        printf("socks: %3d after %-15s nothing\n", ++row, after);
    }
}

static void open_dir(const char *path)
{
    int fd = open(path, O_RDONLY | O_DIRECTORY);

    say("open", path, fd);
    heard("the open");
    close(fd);
    heard("the close");
}

static void as_user(void)
{
    if (fork() == 0) {
        if (setgid(1000) || setuid(1000)) {
            printf("socks: setuid: %s\n", strerror(errno));
        }
        do_connect(SOCK_STREAM, "a/open");
        do_connect(SOCK_STREAM, "a/shut");
        do_connect(SOCK_STREAM, "locked/s");
        do_connect(SOCK_STREAM, "a/file");
        do_send("a/shutd");
        do_bind(SOCK_STREAM, "a/new");
        do_bind(SOCK_STREAM, "a/shut");
        do_bind(SOCK_STREAM, "locked/new");
        do_bind(SOCK_STREAM, "free/new");
        state("free/new");
        fflush(stdout);
        _exit(0);
    }
    fflush(stdout);
    wait(NULL);
    row += 10;
}

static void answers(void)
{
    static const char full[] =
        "a/////////////////////////////////////////////////////////////////////////////////////"
        "/////////////////abcde";
    char cwd[256], whole[300];
    int s, d, fd;

    umask(022);
    mkdir("a", 0755);
    mkdir("a/sub", 0755);
    mkdir("locked", 0700);
    mkdir("free", 0777);
    chmod("free", 0777);
    close(open("a/file", O_CREAT | O_WRONLY, 0666));
    chmod("a/file", 0666);
    symlink("open", "a/link");
    symlink("nowhere", "a/dangling");
    symlink("sub", "a/dirlink");
    s = do_bind(SOCK_STREAM, "a/open");
    state("a/open");
    chmod("a/open", 0666);
    do_bind(SOCK_STREAM, "a/shut");
    do_bind(SOCK_STREAM, "locked/s");
    d = do_bind(SOCK_DGRAM, "a/shutd");
    do_bind(SOCK_STREAM, "a/open");
    do_bind(SOCK_STREAM, "a/file");
    do_bind(SOCK_STREAM, "a/sub");
    do_bind(SOCK_STREAM, "a/dangling");
    do_bind(SOCK_STREAM, "a/link");
    do_bind(SOCK_STREAM, "a/none/s");
    do_bind(SOCK_STREAM, "a/file/s");
    do_bind(SOCK_STREAM, "a/new/");
    do_bind(SOCK_STREAM, "a/open/");
    do_bind(SOCK_STREAM, "a/.");
    do_bind(SOCK_STREAM, "a/..");
    do_bind(SOCK_STREAM, "/");
    do_bind(SOCK_STREAM, "a/dirlink/in");
    state("a/sub/in");
    do_bind(SOCK_STREAM, "a/sub/../up");
    state("a/up");
    do_bind(SOCK_STREAM, full);
    state("a/abcde");
    do_bind(SOCK_STREAM, "../../../../../../nowhere/x");
    getcwd(cwd, sizeof(cwd));
    snprintf(whole, sizeof(whole), "%s/a/abs", cwd);
    say("bind", "WD/a/abs", named(SOCK_STREAM, whole, bind, NULL));
    state("a/abs");
    say("connect", "WD/a/abs, closed", named(SOCK_STREAM, whole, connect, NULL));
    snprintf(whole, sizeof(whole), "%s/a/open", cwd);
    say("connect", "WD/a/open", named(SOCK_STREAM, whole, connect, NULL));
    do_connect(SOCK_STREAM, "a/open");
    do_connect(SOCK_STREAM, "a/link");
    do_connect(SOCK_STREAM, "a/sub/../open");
    do_connect(SOCK_STREAM, "./a//open");
    do_connect(SOCK_STREAM, "a/open/");
    do_connect(SOCK_STREAM, "a/open/.");
    do_connect(SOCK_STREAM, "a/dangling");
    do_connect(SOCK_STREAM, "a/none");
    do_connect(SOCK_STREAM, "a/none/x");
    do_connect(SOCK_STREAM, "a/file");
    do_connect(SOCK_STREAM, "a/file/x");
    do_connect(SOCK_STREAM, "a/sub");
    do_connect(SOCK_STREAM, "a/shutd");
    do_connect(SOCK_DGRAM, "a/open");
    do_connect(SOCK_DGRAM, "a/shutd");
    do_connect(SOCK_SEQPACKET, "a/open");
    do_connect(SOCK_STREAM, "/");
    do_send("a/shutd");
    do_send("a/open");
    do_send("a/none");
    as_user();
    rename("a/open", "a/moved");
    do_connect(SOCK_STREAM, "a/open");
    do_connect(SOCK_STREAM, "a/moved");
    say("link", "a/moved", link("a/moved", "a/second"));
    do_connect(SOCK_STREAM, "a/second");
    unlink("a/moved");
    do_connect(SOCK_STREAM, "a/moved");
    do_connect(SOCK_STREAM, "a/second");
    close(s);
    do_connect(SOCK_STREAM, "a/second");
    close(d);
    do_send("a/shutd");
    chdir("a/sub");
    s = do_bind(SOCK_STREAM, "below");
    do_connect(SOCK_STREAM, "below");
    do_connect(SOCK_STREAM, "../second");
    do_connect(SOCK_STREAM, "../sub/below");
    close(s);
    unlink("below");
    unlink("in");
    rmdir("../sub");
    do_bind(SOCK_STREAM, "gone");
    do_connect(SOCK_STREAM, "gone");
    chdir("../..");
    chdir(cwd);

    /* a mount of its own: read only, and in use by a socket */
    mkdir("m", 0755);
    say("mount", "m", mount("none", "m", "tmpfs", 0, "size=64k"));
    s = do_bind(SOCK_STREAM, "m/s");
    say("umount", "m", umount("m"));
    say("remount", "m ro", mount(NULL, "m", NULL, MS_REMOUNT | MS_RDONLY, NULL));
    do_bind(SOCK_STREAM, "m/new");
    do_bind(SOCK_STREAM, "m/s");
    do_bind(SOCK_STREAM, "m");
    do_connect(SOCK_STREAM, "m/s");
    close(s);
    do_connect(SOCK_STREAM, "m/s");
    say("umount", "m", umount("m"));
    do_connect(SOCK_STREAM, "m/s");

    /* what a watch of the directory hears */
    watch = inotify_init1(IN_NONBLOCK);
    mkdir("w", 0755);
    mkdir("w/dir", 0755);
    inotify_add_watch(watch, "w", IN_ALL_EVENTS);
    s = do_bind(SOCK_STREAM, "w/s");
    heard("the bind");
    do_connect(SOCK_STREAM, "w/s");
    heard("the connect");
    close(s);
    unlink("w/s");
    heard("the unlink");
    open_dir("w/dir");
    open_dir("w");
    fd = open("w/dir", O_RDONLY);
    heard("the open");
    rename("w/dir", "w/other");
    heard("the rename");
    open_dir("w/other");
    fchmod(fd, 0700);
    heard("the fchmod");
    rmdir("w/other");
    heard("the rmdir");
    close(fd);
    heard("the close");
    mkdir("w/m", 0755);
    say("mount", "w/m", mount("none", "w/m", "tmpfs", 0, "size=64k"));
    heard("the mount");
    open_dir("w/m");
    umount("w/m");
    mkdir("w/b", 0755);
    say("mount", "a on w/b", mount("a", "w/b", NULL, MS_BIND, NULL));
    heard("the bind mount");
    open_dir("w/b");
    umount("w/b");
    close(watch);
}

static void count(const char *name, void (*call)(void))
{
    static char text[1 << 18];
    unsigned n, c, wall, holds, us, all = 0, held = 0;
    char kind[16], line[64], *at;
    ssize_t got;
    int i;

    snprintf(line, sizeof(line), "thread %d", (int)syscall(SYS_gettid));
    if (write(calls, line, strlen(line)) < 0) {
        printf("holds: bkl/calls: %s\n", strerror(errno));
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
    printf("socks+ %-28s %5u calls %4u holds\n", name, all, held);
}

static void once_bind(void)
{
    named(SOCK_STREAM, "a/count", bind, NULL);
    unlink("a/count");
}

static void once_connect(void)
{
    named(SOCK_DGRAM, "a/listens", connect, NULL);
}

static void once_dir(void)
{
    close(open("a", O_RDONLY | O_DIRECTORY));
}

/* The load: names n0..n7 in two directories. */
static volatile int stop;
static unsigned long binds, meets, tries, moves, wrong;
static const char *const dirs[2] = {"a", "free"};

static void *binder(void *arg)
{
    unsigned seed = (unsigned)(size_t)arg;
    char path[64];
    int s;

    while (!stop) {
        struct stat st;

        sprintf(path, "%s/n%d", dirs[rand_r(&seed) & 1], rand_r(&seed) & 7);
        s = -1;
        if (named(SOCK_STREAM, path, bind, &s) == 0) {
            struct sockaddr_un a;
            socklen_t len = sizeof(a);

            __sync_fetch_and_add(&binds, 1);
            if (getsockname(s, (struct sockaddr *)&a, &len) != 0 || strcmp(a.sun_path, path) != 0) {
                __sync_fetch_and_add(&wrong, 1);
            }
            listen(s, 8);
            if (stat(path, &st) == 0 && !S_ISSOCK(st.st_mode) && !S_ISDIR(st.st_mode)) {
                __sync_fetch_and_add(&wrong, 1);
            }
            unlink(path);
            close(s);
        } else if (errno != EADDRINUSE) {
            printf("socks+ bind: %s\n", strerror(errno));
            __sync_fetch_and_add(&wrong, 1);
        }
    }
    return NULL;
}

static void *meeter(void *arg)
{
    unsigned seed = (unsigned)(size_t)arg;
    char path[64];

    while (!stop) {
        sprintf(path, "%s/n%d", dirs[rand_r(&seed) & 1], rand_r(&seed) & 7);
        if (named(SOCK_STREAM, path, connect, NULL) == 0) {
            __sync_fetch_and_add(&meets, 1);
        } else if (errno != ENOENT && errno != ECONNREFUSED && errno != EAGAIN) {
            printf("socks+ connect: %s\n", strerror(errno));
            __sync_fetch_and_add(&wrong, 1);
        }
        close(open(dirs[rand_r(&seed) & 1], O_RDONLY | O_DIRECTORY));
        __sync_fetch_and_add(&tries, 1);
    }
    return NULL;
}

static void *mover(void *arg)
{
    unsigned seed = (unsigned)(size_t)arg;
    char from[64], to[64];

    while (!stop) {
        sprintf(from, "%s/n%d", dirs[rand_r(&seed) & 1], rand_r(&seed) & 7);
        sprintf(to, "%s/n%d", dirs[rand_r(&seed) & 1], rand_r(&seed) & 7);
        if (rand_r(&seed) & 1) {
            __sync_fetch_and_add(&moves, rename(from, to) == 0);
        } else {
            unlink(from);
        }
    }
    return NULL;
}

static void load(int seconds)
{
    pthread_t t[6];
    int i, left = 0;
    char path[64];

    watch = inotify_init1(IN_NONBLOCK);
    inotify_add_watch(watch, "a", IN_ALL_EVENTS);
    for (i = 0; i < 6; i++) {
        pthread_create(&t[i], NULL, i < 2 ? binder : i < 5 ? meeter : mover, (void *)(size_t)(i + 1));
    }
    sleep((unsigned)seconds);
    stop = 1;
    for (i = 0; i < 6; i++) {
        pthread_join(t[i], NULL);
    }
    for (i = 0; i < 16; i++) {
        sprintf(path, "%s/n%d", dirs[i & 1], i >> 1);
        left += named(SOCK_STREAM, path, connect, NULL) == 0;
        unlink(path);
    }
    close(watch);
    printf("socks+ %lu binds, %lu meetings of %lu connects, %lu moves\n", binds, meets, tries, moves);
    printf("socks: load: %lu wrong, %d of a closed socket\n", wrong, left);
}

int main(int argc, char **argv)
{
    int init = getpid() == 1;
    int d;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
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
        d = -1;
        named(SOCK_DGRAM, "a/listens", bind, &d);
        count("bind, close and unlink", once_bind);
        count("connect and close", once_connect);
        watch = inotify_init1(IN_NONBLOCK);
        inotify_add_watch(watch, "free", IN_ALL_EVENTS);
        count("open of a directory, watched", once_dir);
        close(watch);
        close(d);
    }
    load(8);
    printf("socks: end\n");
    if (init) {
        reboot(RB_POWER_OFF);
    }
    return 0;
}
