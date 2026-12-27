/* bindpath.c: a bind to a path that finds no memory leaves no file. As the init
 * of a guest it binds on ext4, tmpfs, the KRFFS root, an overlay and FUSE, with
 * and without an inotify watch on the directory, and has each request for
 * memory of the call refused in turn: once, after which the call must succeed,
 * and with every later one for as long as the call waits, after which it may
 * fail, but then no file is there and the same bind of the same socket works.
 * With every file made the event of its name must be there and a connect must
 * find the socket, by a second link and by a new name too. It needs a kernel
 * with bindpath.patch, whose /dev/framefail (rach2.framefail) arms the calling
 * thread's binds: 1000000 + K refuses the request K once, 2000000 + K all from K
 * on, and 9000000 answers one more than the requests of the last bind. */
#define main made_main
#include "made.c"
#undef main
#include <poll.h>
#include <pthread.h>
#include <sys/reboot.h>
#include <time.h>

struct one {
    pthread_t thread;
    const char *dir;
    int mode, from, events;
    int rc, error, asked, left, again, found;
    double took;
};

static long arm(long value)
{
    char text[16];
    int fd = open("/dev/framefail", O_WRONLY);
    long rc;

    snprintf(text, sizeof text, "%ld", value);
    rc = write(fd, text, strlen(text));
    close(fd);
    return rc;
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static void name(struct sockaddr_un *at, const char *dir, const char *leaf)
{
    memset(at, 0, sizeof *at);
    at->sun_family = AF_UNIX;
    snprintf(at->sun_path, sizeof at->sun_path, "%s/%s", dir, leaf);
}

/* Whether a connect to `at` reaches the listening socket `s`. */
static int reaches(int s, const struct sockaddr_un *at)
{
    struct pollfd p = { .fd = s, .events = POLLIN };
    int c = socket(AF_UNIX, SOCK_STREAM, 0), a = -1;

    if (connect(c, (const struct sockaddr *)at, sizeof *at) == 0 && poll(&p, 1, 0) == 1)
        a = accept(s, NULL, NULL);
    close(c);
    close(a);
    return a >= 0;
}

/* One bind with its requests refused as `o` says. */
static void *one(void *arg)
{
    struct one *o = arg;
    struct sockaddr_un at;
    struct stat st;
    char leaf[40];
    double t;
    int s = socket(AF_UNIX, SOCK_STREAM, 0);

    snprintf(leaf, sizeof leaf, "socket-%d-%d-%d", o->mode, o->from, o->events);
    name(&at, o->dir, leaf);
    arm(o->mode * 1000000L + o->from);
    t = now();
    o->rc = bind(s, (struct sockaddr *)&at, sizeof at);
    o->error = o->rc ? errno : 0;
    o->took = now() - t;
    o->asked = arm(9000000) - 1;
    arm(1000000); /* nothing more is refused */
    if (o->rc != 0) {
        o->left = lstat(at.sun_path, &st) == 0;
        o->again = bind(s, (struct sockaddr *)&at, sizeof at) ? errno : 0;
    }
    o->found = listen(s, 4) == 0 && reaches(s, &at);
    unlink(at.sun_path);
    close(s);
    return NULL;
}

/* How many files the watch `told` heard to be made. */
static int heard(int told)
{
    static char ev[65536] __attribute__((aligned(8)));
    int n = 0;
    long len, i;

    while ((len = read(told, ev, sizeof ev)) > 0)
        for (i = 0; i < len; i += sizeof(struct inotify_event) + ((struct inotify_event *)(ev + i))->len)
            n += (((struct inotify_event *)(ev + i))->mask & IN_CREATE) != 0;
    return n;
}

/* A socket is found by each name of its file, and a new file by its own. */
static void names_of(const char *place, const char *dir)
{
    struct sockaddr_un a, b, c;
    int s = socket(AF_UNIX, SOCK_STREAM, 0), t = socket(AF_UNIX, SOCK_STREAM, 0);
    int links, first, second, moved, other, old;

    name(&a, dir, "one");
    name(&b, dir, "two");
    name(&c, dir, "three");
    first = bind(s, (struct sockaddr *)&a, sizeof a) == 0 && listen(s, 4) == 0 && reaches(s, &a);
    links = link(a.sun_path, b.sun_path) == 0;
    second = !links || reaches(s, &b);
    moved = rename(a.sun_path, c.sun_path) == 0 && reaches(s, &c);
    other = bind(t, (struct sockaddr *)&a, sizeof a) == 0 && listen(t, 4) == 0 && reaches(t, &a);
    old = reaches(s, &c) && !reaches(s, &a);
    unlink(a.sun_path);
    unlink(b.sun_path);
    unlink(c.sun_path);
    close(s);
    close(t);
    printf("BIND %s: names: %s%s\n", place, first && second && moved && other && old ? "right" : "WRONG",
           links ? "" : ", no links here");
}

static void place(const char *place, const char *dir)
{
    static struct one all[2][200];
    int watch, mode, k, n, told = -1;
    int full = strcmp(place, "tmpfs") ? ENOMEM : ENOSPC; /* for an inode, as Linux's shmem_mknod */

    names_of(place, dir);
    for (watch = 0; watch < 2; watch++) {
        struct one count = { .dir = dir, .mode = 1, .events = watch };
        int bad = 0, failed = 0, made = 0, left = 0;

        if (watch) {
            told = inotify_init1(IN_NONBLOCK);
            if (inotify_add_watch(told, dir, IN_CREATE) < 0)
                printf("BIND %s: WRONG: no watch: %s\n", place, strerror(errno));
        }
        one(&count);
        n = count.asked + 3 < 200 ? count.asked + 3 : 199; /* a call may ask for more once refused */
        if (count.rc || !count.found || count.asked < 1)
            printf("BIND %s: WRONG: plain bind: %s, %d requests\n", place, strerror(count.error), count.asked);
        if (watch)
            heard(told);
        for (mode = 1; mode <= 2; mode++) {
            for (k = 1; k <= n; k++) {
                struct one *o = &all[mode - 1][k];

                memset(o, 0, sizeof *o);
                o->dir = dir;
                o->mode = mode;
                o->from = k;
                o->events = watch;
                if (mode == 1)
                    one(o);
                else if (pthread_create(&o->thread, NULL, one, o))
                    printf("BIND %s: WRONG: no thread\n", place);
            }
            for (k = 1; k <= n; k++) {
                struct one *o = &all[mode - 1][k];

                if (mode == 2)
                    pthread_join(o->thread, NULL);
                made += o->rc == 0 || o->again == 0;
                failed += o->rc != 0;
                left += o->left;
                if (o->left || o->again || !o->found || (mode == 1 && o->rc) || (o->rc && o->error != ENOMEM && o->error != full)) {
                    bad++;
                    printf("BIND %s: WRONG: watch %d, request %d refused %s: %s after %.1f s%s, again: %s, %s\n", place,
                           watch, k, mode == 1 ? "once" : "to the end", strerror(o->error), o->took,
                           o->left ? ", FILE LEFT" : "", strerror(o->again), o->found ? "found" : "not found");
                }
            }
        }
        k = watch ? heard(told) : made;
        printf("BIND %s: watch %d: %d requests: %d binds, %d failed, %d files left, %d wrong, %d of %d events%s\n", place,
               watch, count.asked, 2 * n, failed, left, bad, k, made, bad || k != made ? ": WRONG" : "");
    }
}

static void fuse_place(void)
{
    char options[100];
    int fd = open("/dev/fuse", O_RDWR);

    mkdir("/tmp/fuse", 0755);
    owed = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    snprintf(options, sizeof options, "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    if (mount("bindpath", "/tmp/fuse", "fuse", 0, options) != 0)
        printf("BIND FUSE: WRONG: mount: %s\n", strerror(errno));
    if (fork() == 0)
        serve(fd); /* once mounted, since a read before it is EPERM */
    close(fd);
    place("FUSE", "/tmp/fuse");
}

int main(void)
{
    static const char *dirs[][2] = { { "ext4", "/tmp/ext4" }, { "tmpfs", "/tmp/plain" }, { "KRFFS", "/krffs" }, { "overlay", "/tmp/ov/m" } };
    pid_t p[5];
    int i, st;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mkdir("/krffs", 0755);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    for (i = 0; i < 2; i++)
        mkdir(dirs[i][1], 0755);
    if (mount("/dev/disk0", "/tmp/ext4", "ext4", 0, NULL) != 0)
        printf("BIND ext4: WRONG: mount: %s\n", strerror(errno));
    mkdir("/tmp/ov", 0755);
    mkdir("/tmp/ov/l", 0755);
    mkdir("/tmp/ov/m", 0755);
    mkdir("/tmp/ext4/u", 0755);
    mkdir("/tmp/ext4/w", 0755);
    if (mount("overlay", "/tmp/ov/m", "overlay", 0, "lowerdir=/tmp/ov/l,upperdir=/tmp/ext4/u,workdir=/tmp/ext4/w") != 0)
        printf("BIND overlay: WRONG: mount: %s\n", strerror(errno));
    for (i = 0; i < 5; i++) {
        p[i] = fork();
        if (p[i] == 0) {
            if (i < 4)
                place(dirs[i][0], dirs[i][1]);
            else
                fuse_place();
            exit(0);
        }
    }
    for (i = 0; i < 5; i++) {
        waitpid(p[i], &st, 0);
        if (st != 0)
            printf("BIND WRONG: place %d ended with %#x\n", i, st);
    }
    printf("BIND end\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
