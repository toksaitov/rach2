/* Check what an inotify watch hears of opens, reads, writes and closes: by
 * a name, through a symbolic link, after a watch's mask changes, for a file
 * opened before the watch of its directory, and with four threads at work
 * beside another that adds and removes watches. The events are printed, so
 * that a run on Linux is the reference. As process 1 of a guest it ends by
 * powering off. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define THREADS 4
#define NAMES   3000

static char top[256];
static int bad;

static const char *at(const char *name)
{
    static char p[8][400];
    static int n;

    n = (n + 1) % 8;
    snprintf(p[n], sizeof(p[n]), "%s/%s", top, name);
    return p[n];
}

static void must(int ok, const char *what)
{
    if (!ok) {
        printf("FAIL %s: %s\n", what, strerror(errno));
        bad = 1;
    }
}

/** Print the queue of `in` on one line that begins with `what`. */
static void show(int in, const char *what)
{
    char buf[8192] __attribute__((aligned(8))), *p;
    ssize_t n;

    printf("%s:", what);
    while ((n = read(in, buf, sizeof(buf))) > 0)
        for (p = buf; p < buf + n;) {
            struct inotify_event *e = (struct inotify_event *)p;

            printf(" %d/%x%s%s", e->wd, e->mask, e->len ? "/" : "", e->len ? e->name : "");
            p += sizeof(*e) + e->len;
        }
    printf("\n");
}

static void touch(const char *path, int flags)
{
    int fd = open(path, flags, 0644);
    char c = 'x';

    must(fd >= 0, path);
    if ((flags & O_ACCMODE) == O_RDONLY)
        must((flags & O_DIRECTORY) || read(fd, &c, 1) == 1, "read");
    else
        must(write(fd, &c, 1) == 1, "write");
    close(fd);
}

static void rows(void)
{
    int in = inotify_init1(IN_NONBLOCK), d, f, held, held2;
    char c;

    mkdir(at("d"), 0755);
    mkdir(at("other"), 0755);
    touch(at("d/a"), O_CREAT | O_WRONLY);
    touch(at("d/b"), O_CREAT | O_WRONLY);
    touch(at("other/x"), O_CREAT | O_WRONLY);
    mkdir(at("d/sub"), 0755);
    must(symlink("../d/a", at("other/link")) == 0, "symlink");
    must(symlink("d", at("dlink")) == 0, "symlink");
    inotify_add_watch(in, at("other"), IN_CREATE);
    held = open(at("d/b"), O_RDWR);
    d = inotify_add_watch(in, at("d"), IN_OPEN | IN_ACCESS | IN_CLOSE);
    must(d == 2, "watch of d");
    touch(at("d/a"), O_RDONLY);
    show(in, "by name");
    touch(at("dlink/a"), O_RDONLY);
    show(in, "by a linked directory");
    touch(at("other/link"), O_RDONLY);
    show(in, "by a link to the file");
    touch(at("other/x"), O_RDONLY);
    show(in, "in another directory");
    touch(at("d/sub"), O_RDONLY | O_DIRECTORY);
    show(in, "a directory");
    touch(at("d/a"), O_WRONLY);
    show(in, "a write not asked for");
    must(read(held, &c, 1) == 1, "read of the held");
    show(in, "a file opened before the watch");
    inotify_add_watch(in, at("d"), IN_MODIFY);
    touch(at("d/a"), O_RDONLY);
    touch(at("d/a"), O_WRONLY);
    show(in, "after the mask became IN_MODIFY");
    inotify_add_watch(in, at("d"), IN_CLOSE_NOWRITE | IN_MASK_ADD);
    touch(at("d/a"), O_RDONLY);
    touch(at("d/a"), O_WRONLY);
    show(in, "after IN_CLOSE_NOWRITE was added");
    held2 = open(at("d/a"), O_RDONLY);
    must(rename(at("d/a"), at("other/a")) == 0, "rename");
    inotify_rm_watch(in, d);
    show(in, "the watch removed");
    touch(at("d/b"), O_RDONLY);
    show(in, "with no watch of the directory");
    f = inotify_add_watch(in, at("d/b"), IN_ALL_EVENTS);
    must(f == 3, "watch of a file");
    must(pread(held, &c, 1, 0) == 1 && pwrite(held, &c, 1, 0) == 1 && ftruncate(held, 5) == 0,
         "held");
    close(held);
    close(held2);
    show(in, "the file's own watch");
    inotify_add_watch(in, at("d"), IN_OPEN | IN_ONESHOT);
    touch(at("d/b"), O_RDONLY);
    touch(at("d/b"), O_RDONLY);
    show(in, "a one-shot watch beside it");
    close(in);
}

static void *opener(void *arg)
{
    int t = (int)(long)arg, i;
    char p[400], c;

    for (i = 0; i < NAMES; i++) {
        int fd;

        snprintf(p, sizeof(p), "%s/many/t%d-%d", top, t, i % 500);
        fd = open(p, O_RDONLY);
        if (fd < 0 || read(fd, &c, 1) != 1 || close(fd))
            must(0, p);
    }
    return NULL;
}

static volatile int stop;

/** Add and remove watches of the files and of the directory until told. */
static void *changer(void *arg)
{
    int in = inotify_init1(IN_NONBLOCK), n = 0;
    char p[400];

    (void)arg;
    while (!stop) {
        int w, v;

        snprintf(p, sizeof(p), "%s/many/t%d-%d", top, n % THREADS, n % 500);
        w = inotify_add_watch(in, p, IN_ACCESS | IN_CLOSE);
        snprintf(p, sizeof(p), "%s/many", top);
        v = inotify_add_watch(in, p, n % 2 ? IN_ALL_EVENTS : IN_CREATE);
        inotify_rm_watch(in, w);
        inotify_rm_watch(in, v);
        if (++n % 64 == 0) {
            close(in);
            in = inotify_init1(IN_NONBLOCK);
        }
    }
    close(in);
    return NULL;
}

/** Every open of every thread must reach a watch that stands for it. */
static void race(void)
{
    pthread_t th[THREADS], ch;
    char p[400], buf[65536] __attribute__((aligned(8)));
    int in = inotify_init1(IN_NONBLOCK), t, i, round, wd;
    long opens = 0, lost = 0;

    snprintf(p, sizeof(p), "%s/many", top);
    mkdir(p, 0755);
    for (t = 0; t < THREADS; t++)
        for (i = 0; i < 500; i++) {
            snprintf(p, sizeof(p), "%s/many/t%d-%d", top, t, i);
            touch(p, O_CREAT | O_WRONLY);
        }
    snprintf(p, sizeof(p), "%s/many", top);
    pthread_create(&ch, NULL, changer, NULL);
    for (round = 0; round < 4; round++) {
        wd = inotify_add_watch(in, p, IN_OPEN);
        for (t = 0; t < THREADS; t++)
            pthread_create(&th[t], NULL, opener, (void *)(long)t);
        for (t = 0; t < THREADS; t++)
            pthread_join(th[t], NULL);
        for (;;) {
            ssize_t n = read(in, buf, sizeof(buf));
            char *q;

            if (n <= 0)
                break;
            for (q = buf; q < buf + n;
                 q += sizeof(struct inotify_event) + ((struct inotify_event *)q)->len) {
                opens += (((struct inotify_event *)q)->mask & IN_OPEN) != 0;
                lost += (((struct inotify_event *)q)->mask & IN_Q_OVERFLOW) != 0;
            }
        }
        inotify_rm_watch(in, wd);
        while (read(in, buf, sizeof(buf)) > 0)
            ;
    }
    stop = 1;
    pthread_join(ch, NULL);
    printf("race: %ld opens heard of %d, %ld overflows\n", opens, 4 * THREADS * NAMES, lost);
}

int main(int argc, char **argv)
{
    int init = getpid() == 1;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
        mount("proc", "/proc", "proc", 0, NULL);
        mkdir("/w", 0755);
        strcpy(top, "/w");
    } else {
        strcpy(top, argc > 1 ? argv[1] : ".");
    }
    rows();
    race();
    if (init) {
        printf("EXT2 DONE %d\n", bad);
        mkdir("/t", 0755);
        must(mount("tmpfs", "/t", "tmpfs", 0, NULL) == 0, "tmpfs");
        strcpy(top, "/t");
        stop = 0;
        rows();
        race();
    }
    printf("WATCHES %s\n", bad ? "FAIL" : "OK");
    if (init) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return bad;
}
