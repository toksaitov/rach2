/*
 * making: overlays and FUSE file systems made and unmounted on four processors
 * at once, beside readers of the list of FUSE's connections and of the mounts.
 * Each overlay must give the lower file and keep the bytes written, of two
 * mounts from one descriptor of /dev/fuse exactly one may succeed, and at the
 * end the list is empty.
 *
 * Run as init by run.sh with ROOT=ext2. Powers off.
 */
#define _GNU_SOURCE
#include "fuse.h"

#include <dirent.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/wait.h>

#define SECONDS 4

struct seen {
    volatile long rounds[8], wrong, stop, won[2];
};
static struct seen *seen;

/* Count and name a wrong answer. */
static void wrong(const char *text, long got)
{
    __sync_fetch_and_add(&seen->wrong, 1);
    printf("making: WRONG: %s: %ld, errno %d\n", text, got, errno);
}

/* Overlays of an upper layer of its own over the shared lower one. */
static void overlays(int me)
{
    char opts[120], at[20], file[30], b[8];
    long n = 0;
    int fd;

    snprintf(opts, sizeof(opts), "lowerdir=/t/low,upperdir=/t/up%d,workdir=/t/work%d", me, me);
    snprintf(at, sizeof(at), "/m%d", me);
    snprintf(file, sizeof(file), "/m%d/f", me);
    while (!seen->stop) {
        if (mount("o", at, "overlay", 0, opts) != 0) {
            wrong("mount of an overlay", -1);
            break;
        }
        memset(b, 0, sizeof(b));
        fd = open(file, O_RDWR);
        if (fd < 0 || pread(fd, b, 5, 0) != 5 || memcmp(b, "lower", 5) != 0) {
            wrong("read of the lower file", fd);
        }
        if (pwrite(fd, "upper", 5, 0) != 5 || pread(fd, b, 5, 0) != 5 || memcmp(b, "upper", 5) != 0) {
            wrong("write to an overlay", fd);
        }
        close(fd);
        if (unlink(file) != 0 || access(file, F_OK) == 0) {
            wrong("unlink on an overlay", 0);
        }
        if (umount(at) != 0) {
            wrong("umount of an overlay", -1);
            break;
        }
        snprintf(file, sizeof(file), "/t/up%d/f", me); /* the whiteout */
        unlink(file);
        snprintf(file, sizeof(file), "/m%d/f", me);
        n++;
    }
    seen->rounds[me] = n;
}

/* A FUSE with no server at `at`, from `fd`. */
static int fuse_at(const char *at, int fd)
{
    char opts[100];

    snprintf(opts, sizeof(opts), "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    return mount("w", at, "fuse", 0, opts);
}

static void fuses(int me)
{
    char at[20];
    long n = 0;
    int fd;

    snprintf(at, sizeof(at), "/m%d", me);
    while (!seen->stop) {
        fd = open("/dev/fuse", O_RDWR);
        if (fd < 0 || fuse_at(at, fd) != 0) {
            wrong("mount of a FUSE", fd);
            break;
        }
        if (n & 1) {
            close(fd);
        }
        if (umount(at) != 0) {
            wrong("umount of a FUSE", -1);
            break;
        }
        if (!(n & 1)) {
            close(fd);
        }
        n++;
    }
    seen->rounds[me] = n;
}

static pthread_barrier_t both;
static int pair_fd;
static long pair_rc[2];

static void *half(void *arg)
{
    int i = (int)(long)arg;

    pthread_barrier_wait(&both);
    pair_rc[i] = fuse_at(i ? "/m5" : "/m4", pair_fd);
    return NULL;
}

/* Two mounts at once from one descriptor. */
static void pairs(void)
{
    pthread_t t;
    long n = 0;

    pthread_barrier_init(&both, NULL, 2);
    while (!seen->stop) {
        pair_fd = open("/dev/fuse", O_RDWR);
        pthread_create(&t, NULL, half, (void *)1);
        half((void *)0);
        pthread_join(t, NULL);
        if ((pair_rc[0] == 0) + (pair_rc[1] == 0) != 1) {
            wrong("two mounts from one descriptor, that succeeded",
                  (pair_rc[0] == 0) + (pair_rc[1] == 0));
        }
        seen->won[pair_rc[1] == 0]++;
        if (pair_rc[0] == 0) {
            umount("/m4");
        }
        if (pair_rc[1] == 0) {
            umount("/m5");
        }
        close(pair_fd);
        n++;
    }
    seen->rounds[4] = n;
}

/* The names in fusectl's root; each found again by stat, or gone. */
static long listed(int look)
{
    char path[40];
    struct dirent *e;
    struct stat st;
    long n = 0, last = 0, id;
    DIR *d = opendir("/c");

    while (d && (e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') {
            continue;
        }
        id = atol(e->d_name);
        if (last && id >= last) {
            wrong("a connection listed out of order", id);
        }
        last = id;
        n++;
        snprintf(path, sizeof(path), "/c/%.20s/waiting", e->d_name);
        if (look && stat(path, &st) != 0 && errno != ENOENT) {
            wrong("stat of a connection", id);
        }
    }
    closedir(d);
    return n;
}

static void reader(void)
{
    static char text[1 << 16];
    long n = 0;
    int fd;

    while (!seen->stop) {
        listed(1);
        fd = open("/proc/self/mountinfo", O_RDONLY);
        while (read(fd, text, sizeof(text)) > 0) {
        }
        close(fd);
        n++;
    }
    seen->rounds[5] = n;
}

int main(void)
{
    char name[30];
    pid_t p[6];
    long left;
    int i, fd;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/t", 0755);
    mkdir("/c", 0755);
    mount("proc", "/proc", "proc", 0, "");
    mount("t", "/t", "tmpfs", 0, "");
    mount("c", "/c", "fusectl", 0, "");
    mkdir("/t/low", 0755);
    fd = open("/t/low/f", O_CREAT | O_WRONLY, 0644);
    if (write(fd, "lower", 5) != 5) {
        printf("making: WRONG: start\n");
    }
    close(fd);
    for (i = 0; i < 6; i++) {
        snprintf(name, sizeof(name), "/m%d", i);
        mkdir(name, 0755);
        snprintf(name, sizeof(name), "/t/up%d", i);
        mkdir(name, 0755);
        snprintf(name, sizeof(name), "/t/work%d", i);
        mkdir(name, 0755);
    }
    seen = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (i = 0; i < 6; i++) {
        p[i] = fork();
        if (p[i] == 0) {
            if (i < 2) {
                overlays(i);
            } else if (i < 4) {
                fuses(i);
            } else if (i == 4) {
                pairs();
            } else {
                reader();
            }
            _exit(0);
        }
    }
    sleep(SECONDS);
    seen->stop = 1;
    for (i = 0; i < 6; i++) {
        waitpid(p[i], NULL, 0);
    }
    left = listed(0);
    if (left) {
        wrong("connections left in the list", left);
    }
    printf("making: end: overlays %ld and %ld, FUSE %ld and %ld, pairs %ld (won %ld and %ld), lists %ld, %ld wrong\n",
           seen->rounds[0], seen->rounds[1], seen->rounds[2], seen->rounds[3], seen->rounds[4],
           seen->won[0], seen->won[1], seen->rounds[5], seen->wrong);
    reboot(RB_POWER_OFF);
    return 0;
}
