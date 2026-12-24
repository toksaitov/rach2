/* Check that no inotify event is lost or doubled while watches come and go.
 * Each of four threads opens, writes, renames and closes files of one
 * directory. A watch of the directory that stands throughout must hear each
 * of the thread's steps exactly once, under the name the file had at its
 * open or got by the rename. Each thread also adds a watch of its own to its
 * file, which must hear every step after it was added and none after it was
 * removed, and a fifth thread adds and removes watches of the directory and
 * of the files all the while. In a guest it is the init and runs on ext2 and
 * on a tmpfs; on Linux it takes a directory. */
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
#include <unistd.h>

#define THREADS 4
#define TURNS   4000
#define STEPS   5

static const unsigned step_mask[STEPS] = {IN_OPEN, IN_MODIFY, IN_MOVED_FROM, IN_MOVED_TO,
                                          IN_CLOSE_WRITE};
static const char *const step_name[STEPS] = {"open", "modify", "moved from", "moved to", "close"};
static char dir[200];
static unsigned char heard[THREADS][TURNS][STEPS];
static long other, overflow, own_wrong, own_after;
static volatile int stop, bad;
static int steady;

static void fail(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    bad = 1;
}

/** Read what is queued on `in`; the masks into `got`, at most `max`. */
static int drain(int in, unsigned *got, int max)
{
    char buf[4096] __attribute__((aligned(8))), *p;
    int n = 0;
    ssize_t r;

    while ((r = read(in, buf, sizeof(buf))) > 0)
        for (p = buf; p < buf + r;) {
            struct inotify_event *e = (struct inotify_event *)p;

            if (n < max)
                got[n] = e->mask;
            n++;
            p += sizeof(*e) + e->len;
        }
    return n;
}

static void *worker(void *arg)
{
    int t = (int)(long)arg, i, in = inotify_init1(IN_NONBLOCK);
    char a[300], b[300];

    for (i = 0; i < TURNS; i++) {
        unsigned got[16];
        int fd, w, n;

        snprintf(a, sizeof(a), "%s/a-%d-%d", dir, t, i);
        snprintf(b, sizeof(b), "%s/b-%d-%d", dir, t, i);
        w = inotify_add_watch(in, a, IN_OPEN | IN_MODIFY | IN_CLOSE);
        fd = open(a, O_WRONLY);
        if (w < 0 || fd < 0 || write(fd, "x", 1) != 1 || rename(a, b) || close(fd))
            fail("a step");
        n = drain(in, got, 16);
        if (n != 3 || got[0] != IN_OPEN || got[1] != IN_MODIFY || got[2] != IN_CLOSE_WRITE)
            if (__sync_fetch_and_add(&own_wrong, 1) < 12)
                printf("  own watch, thread %d turn %d: %d events %x %x %x %x\n", t, i, n,
                       n > 0 ? got[0] : 0, n > 1 ? got[1] : 0, n > 2 ? got[2] : 0,
                       n > 3 ? got[3] : 0);
        inotify_rm_watch(in, w);
        drain(in, got, 16);
        fd = open(b, O_RDONLY);
        close(fd);
        if (drain(in, got, 16) != 0)
            __sync_fetch_and_add(&own_after, 1);
        unlink(b);
    }
    close(in);
    return NULL;
}

static void *changer(void *arg)
{
    int in = inotify_init1(IN_NONBLOCK), n = 0;
    unsigned got[1];
    char p[300];

    (void)arg;
    while (!stop) {
        int d = inotify_add_watch(in, dir, n % 3 ? IN_ALL_EVENTS : IN_CREATE), f;

        snprintf(p, sizeof(p), "%s/a-%d-%d", dir, n % THREADS, n % TURNS);
        f = inotify_add_watch(in, p, IN_ACCESS | IN_CLOSE);
        if (f >= 0)
            inotify_rm_watch(in, f);
        if (n % 5)
            inotify_rm_watch(in, d);
        if (++n % 64 == 0) {
            close(in);
            in = inotify_init1(IN_NONBLOCK);
        }
        drain(in, got, 1);
    }
    printf("  the fifth thread's turns: %d\n", n);
    close(in);
    return NULL;
}

/** Take the steady watch's events until `stop` and the queue is empty. */
static void *listener(void *arg)
{
    char buf[65536] __attribute__((aligned(8))), *p;

    (void)arg;
    for (;;) {
        int last = stop;
        ssize_t r = read(steady, buf, sizeof(buf));

        if (r <= 0) {
            if (last)
                return NULL;
            usleep(200);
            continue;
        }
        for (p = buf; p < buf + r;) {
            struct inotify_event *e = (struct inotify_event *)p;
            int t, i, k;
            char c;

            p += sizeof(*e) + e->len;
            if (e->mask & IN_Q_OVERFLOW) {
                overflow++;
                continue;
            }
            for (k = 0; k < STEPS && !(e->mask & step_mask[k]); k++)
                ;
            if (k == STEPS || !e->len || sscanf(e->name, "%c-%d-%d", &c, &t, &i) != 3) {
                other++;
                continue;
            }
            /* The reading open of the renamed file is not one of the steps. */
            if (k == 0 && c == 'b')
                continue;
            if ((k == 3) != (c == 'b') && k != 4)
                other++;
            heard[t][i][k]++;
        }
    }
}

static void round_of(const char *where)
{
    pthread_t th[THREADS], ch, li;
    char p[300];
    long lost[STEPS] = {0}, twice[STEPS] = {0};
    int t, i, k;

    snprintf(dir, sizeof(dir), "%s/many", where);
    mkdir(dir, 0755);
    for (t = 0; t < THREADS; t++)
        for (i = 0; i < TURNS; i++) {
            snprintf(p, sizeof(p), "%s/a-%d-%d", dir, t, i);
            close(open(p, O_CREAT | O_WRONLY, 0644));
        }
    memset(heard, 0, sizeof(heard));
    other = overflow = own_wrong = own_after = 0;
    stop = 0;
    steady = inotify_init1(IN_NONBLOCK);
    if (inotify_add_watch(steady, dir, IN_OPEN | IN_MODIFY | IN_MOVE | IN_CLOSE_WRITE) < 0)
        fail("the steady watch");
    pthread_create(&li, NULL, listener, NULL);
    pthread_create(&ch, NULL, changer, NULL);
    for (t = 0; t < THREADS; t++)
        pthread_create(&th[t], NULL, worker, (void *)(long)t);
    for (t = 0; t < THREADS; t++)
        pthread_join(th[t], NULL);
    stop = 1;
    pthread_join(ch, NULL);
    pthread_join(li, NULL);
    close(steady);
    for (t = 0; t < THREADS; t++)
        for (i = 0; i < TURNS; i++)
            for (k = 0; k < STEPS; k++) {
                lost[k] += heard[t][i][k] == 0;
                twice[k] += heard[t][i][k] > 1;
            }
    printf(
        "%s: %d turns, overflows %ld, others %ld, own watch wrong %ld, heard after its end %ld\n",
        where, THREADS * TURNS, overflow, other, own_wrong, own_after);
    for (k = 0; k < STEPS; k++) {
        printf("  %s: lost %ld, twice %ld\n", step_name[k], lost[k], twice[k]);
        if (lost[k] || twice[k])
            bad = 1;
    }
    if (overflow || other || own_wrong || own_after)
        bad = 1;
}

int main(int argc, char **argv)
{
    int init = getpid() == 1;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
        mkdir("/w", 0755);
        mkdir("/t", 0755);
        mount("tmpfs", "/t", "tmpfs", 0, NULL);
        round_of("/w");
        round_of("/t");
    } else {
        round_of(argc > 1 ? argv[1] : ".");
    }
    printf("RACES %s\n", bad ? "FAIL" : "OK");
    if (init) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return bad;
}
