/* mnts: whether a mount's references, counted on each processor, come out
 * right: a bind of a volume is busy while a file under it is open, leaves once
 * the last descriptor closes on whichever processor, and not before. The
 * volume below is unmounted after each part, which fails with EBUSY when a
 * bind was left behind. Two last closes at once, opens beside an unmount that
 * finds the bind busy, and files read after a lazy unmount. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define N 4
#define FILES 8

static const char *type, *dev;
static pthread_barrier_t bar;
static volatile int stop, lazy, rounds;
static long opened[N], refused[N], bad[N], none[N];

static void cpu(int c)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(c, &s);
    sched_setaffinity(0, sizeof(s), &s);
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int rc(int r)
{
    return r == 0 ? 0 : errno;
}

static void base(void)
{
    char n[32], b[32];
    int i, fd, r = rc(mount(dev, "/b", type, 0, NULL));

    if (r) {
        printf("mnts: %s: mount %d\n", type, r);
    }
    for (i = 0; i < FILES; i++) {
        sprintf(n, "/b/f%d", i);
        sprintf(b, "text of %d", i);
        fd = open(n, O_RDWR | O_CREAT, 0644);
        if (fd < 0 || write(fd, b, strlen(b)) < 0) {
            printf("mnts: make %s: %s\n", n, strerror(errno));
        }
        close(fd);
    }
    r = mkdir("/b/d", 0755);
    (void)r;
}

/* The volume must have nothing left on it. */
static void gone(const char *what)
{
    printf("mnts: %s: %s: the volume's unmount %d\n", type, what, rc(umount2("/b", 0)));
    fflush(stdout);
}

static int text(int fd, int i)
{
    char want[32], got[32] = {0};

    sprintf(want, "text of %d", i);
    return pread(fd, got, sizeof(got) - 1, 0) == (ssize_t)strlen(want) && !strcmp(want, got);
}

/* A thread that opens a file of the bind, meets the others, and closes it on
 * the next processor at once with them, after the unmount of the round. */
static void *closer(void *arg)
{
    int me = (int)(long)arg, i, fd, seen;
    char n[32];

    for (i = 0; i < rounds; i++) {
        cpu(me);
        sprintf(n, "/x/f%d", (i + me) % FILES);
        pthread_barrier_wait(&bar); /* the bind is there */
        fd = open(n, O_RDONLY);
        seen = fd >= 0;
        pthread_barrier_wait(&bar); /* opened */
        pthread_barrier_wait(&bar); /* unmounted */
        bad[me] += !seen || !text(fd, (i + me) % FILES);
        cpu((me + 1) % N);
        pthread_barrier_wait(&bar);
        close(fd);
        pthread_barrier_wait(&bar); /* closed */
    }
    return NULL;
}

/* A thread that opens and closes files of the bind while it comes and goes;
 * one it finds must have its text. */
static void *opener(void *arg)
{
    int me = (int)(long)arg, k = me, fd, i, held[3] = {-1, -1, -1}, of[3] = {0};
    char n[32];

    cpu(me);
    while (!stop) {
        k = (k * 1103515245 + 12345) & 0x7fffffff;
        i = (k >> 8) % FILES;
        sprintf(n, "/x/f%d", i);
        fd = open(n, O_RDONLY);
        if (fd < 0) {
            none[me]++;
        } else {
            opened[me]++;
            bad[me] += !text(fd, i);
        }
        k = (k * 1103515245 + 12345) & 0x7fffffff;
        i = (k >> 8) % 3;
        if (held[i] >= 0) {
            bad[me] += !text(held[i], of[i]);
            close(held[i]);
        }
        held[i] = fd;
        of[i] = (int)(n[4] - '0');
    }
    for (i = 0; i < 3; i++) {
        if (held[i] >= 0) {
            close(held[i]);
        }
    }
    return NULL;
}

static void rows(void)
{
    int fd, two, p, st;

    base();
    printf("mnts: %s: bind %d\n", type, rc(mount("/b", "/x", NULL, MS_BIND, NULL)));
    cpu(1);
    fd = open("/x/f1", O_RDONLY);
    cpu(2);
    printf("mnts: %s: with a file open %d, the volume %d\n", type, rc(umount2("/x", 0)), rc(umount2("/b", 0)));
    two = dup(fd);
    close(fd);
    printf("mnts: %s: with its copy open %d\n", type, rc(umount2("/x", 0)));
    p = fork();
    if (p == 0) {
        cpu(3);
        usleep(20000);
        _exit(text(two, 1) ? 0 : 1);
    }
    close(two);
    printf("mnts: %s: open in a child %d\n", type, rc(umount2("/x", 0)));
    waitpid(p, &st, 0);
    printf("mnts: %s: the child read %s, then %d, again %d\n", type, st ? "nothing" : "it", rc(umount2("/x", 0)),
           rc(umount2("/x", 0)));
    printf("mnts: %s: bind %d\n", type, rc(mount("/b", "/x", NULL, MS_BIND, NULL)));
    fd = open("/x/d", O_RDONLY | O_DIRECTORY);
    cpu(0);
    printf("mnts: %s: lazy %d, the volume while a directory is open %d\n", type, rc(umount2("/x", MNT_DETACH)),
           rc(umount2("/b", 0)));
    two = openat(fd, "../f2", O_RDONLY);
    printf("mnts: %s: a file below it %s\n", type, two >= 0 && text(two, 2) ? "reads" : "does not read");
    close(fd);
    printf("mnts: %s: that file alone: the volume %d\n", type, rc(umount2("/b", 0)));
    cpu(3);
    close(two);
    gone("rows");
}

static void at_once(int how)
{
    pthread_t t[N];
    int i, r = 0, busy = 0;

    base();
    lazy = how;
    memset(bad, 0, sizeof(bad));
    pthread_barrier_init(&bar, NULL, N + 1);
    for (i = 0; i < N; i++) {
        pthread_create(&t[i], NULL, closer, (void *)(long)i);
    }
    for (i = 0; i < rounds; i++) {
        r += rc(mount("/b", "/x", NULL, MS_BIND, NULL)) != 0;
        pthread_barrier_wait(&bar);
        pthread_barrier_wait(&bar);
        if (lazy) {
            r += rc(umount2("/x", MNT_DETACH)) != 0;
        } else {
            busy += rc(umount2("/x", 0)) == EBUSY;
        }
        pthread_barrier_wait(&bar);
        pthread_barrier_wait(&bar);
        pthread_barrier_wait(&bar);
        if (!lazy) {
            r += rc(umount2("/x", 0)) != 0;
        }
    }
    for (i = 0; i < N; i++) {
        pthread_join(t[i], NULL);
    }
    printf("mnts: %s: %d rounds of %d closes at once, %s: failed %d, busy %d, wrong text %ld\n", type, rounds, N,
           lazy ? "after a lazy unmount" : "then an unmount", r, busy, bad[0] + bad[1] + bad[2] + bad[3]);
    gone("closes at once");
}

static void beside(int how)
{
    pthread_t t[N];
    long went = 0, busy = 0, other = 0;
    double end;
    int i, r;

    base();
    stop = 0;
    memset(bad, 0, sizeof(bad));
    memset(opened, 0, sizeof(opened));
    memset(none, 0, sizeof(none));
    for (i = 1; i < N; i++) {
        pthread_create(&t[i], NULL, opener, (void *)(long)i);
    }
    cpu(0);
    end = now() + 1.5;
    while (now() < end) {
        r = rc(mount("/b", "/x", NULL, MS_BIND, NULL));
        other += r != 0;
        do {
            usleep(50);
            r = rc(umount2("/x", how));
            busy += r == EBUSY;
        } while (r == EBUSY && now() < end + 1);
        went += r == 0;
        other += r != 0 && r != EBUSY;
    }
    stop = 1;
    for (i = 1; i < N; i++) {
        pthread_join(t[i], NULL);
    }
    r = rc(umount2("/x", 0));
    printf("mnts: %s: %s beside opens: other errors %ld, wrong text %ld, left at the end %s\n", type,
           how ? "lazy unmounts" : "unmounts", other, bad[1] + bad[2] + bad[3], r == EINVAL ? "none" : r ? "busy" : "one");
    printf("mnts: turns: %s %s: went %ld, busy %ld, opened %ld, not there %ld\n", type, how ? "lazy" : "plain", went, busy,
           opened[1] + opened[2] + opened[3], none[1] + none[2] + none[3]);
    gone("beside opens");
}

int main(void)
{
    int k;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/b", 0755);
    mkdir("/x", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    for (k = 0; k < 2; k++) {
        type = k ? "ext2" : "tmpfs";
        dev = !k ? "tmpfs" : access("/dev/disk0", F_OK) == 0 ? "/dev/disk0" : "/dev/disk1";
        if (k && access(dev, F_OK) != 0) {
            printf("mnts: no disk\n");
            break;
        }
        rows();
        rounds = k ? 150 : 1000;
        at_once(0);
        at_once(1);
        beside(0);
        beside(MNT_DETACH);
    }
    printf("mnts: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
