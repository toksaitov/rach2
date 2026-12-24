/* listrace.c: listings beside removals and size changes on one ext2 volume,
 * as init: each listing must hold every name that was there throughout it once,
 * and none that was gone before it began. "early" on the command line makes the
 * writer call a name gone before it removes it, which must be seen; "soft"
 * gives the size changer a pause; "nolist" and "nosize" leave a part out, and
 * "apart" puts the inodes of the two writers' files into other blocks. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NAMES 400 /* that come and go, of two writers */
#define STAY  200 /* that stay */
enum { GONE, MOVING, THERE };
struct shared {
    unsigned st[NAMES]; /* 4 * changes + one of the above */
    unsigned long lists, judged, missed, gone, stay, twice, removed, cuts, syncs, errors;
    int stop, at[2];
    unsigned long longsync, longfsync, rounds;
};
static int soft, nolist, nosize;
static unsigned long ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000ul + t.tv_nsec / 1000000;
}

static struct shared *s;
static int early;
#define GET(x)    __atomic_load_n(&(x), __ATOMIC_SEQ_CST)
#define SET(x, v) __atomic_store_n(&(x), v, __ATOMIC_SEQ_CST)
#define ADD(x, v) __atomic_add_fetch(&(x), v, __ATOMIC_SEQ_CST)

static void put(const char *p, int len)
{
    static char b[8192];
    int fd = open(p, O_WRONLY | O_CREAT, 0644);
    if (fd < 0 || write(fd, b, len) != len)
        ADD(s->errors, 1);
    close(fd);
}

static void writer(int w)
{
    unsigned long t;
    char p[64];
    int i;
    while (!GET(s->stop)) {
        s->at[w] = 1;
        for (i = w; i < NAMES; i += 2) {
            unsigned c = GET(s->st[i]) & ~3u;
            snprintf(p, sizeof(p), "/mnt/d/t%d", i);
            SET(s->st[i], (c + 4) | MOVING);
            put(p, 100);
            SET(s->st[i], (c + 4) | THERE);
        }
        s->at[w] = 2;
        t = ms();
        sync(); /* the device has the names, so that a removal is kept back */
        t = ms() - t;
        if (t > s->longsync)
            s->longsync = t;
        s->at[w] = 3;
        ADD(s->rounds, 1);
        for (i = w; i < NAMES; i += 2) {
            unsigned c = GET(s->st[i]) & ~3u;
            snprintf(p, sizeof(p), "/mnt/d/t%d", i);
            SET(s->st[i], (c + 4) | (early ? GONE : MOVING));
            if (early)
                usleep(300);
            if (unlink(p) != 0)
                ADD(s->errors, 1);
            SET(s->st[i], (c + 4) | GONE);
            ADD(s->removed, 1);
        }
    }
}

static void sizer(void)
{
    char p[64];
    unsigned i = 0;
    struct stat st;
    while (!GET(s->stop)) {
        off_t to = i % 9000 * 977 % 9000;
        snprintf(p, sizeof(p), "/mnt/d/k%u", i % STAY);
        if (truncate(p, to) != 0 || chmod(p, 0600 + (i & 7)) != 0 || stat(p, &st) != 0 ||
            st.st_size != to)
            ADD(s->errors, 1);
        ADD(s->cuts, 1);
        if (soft)
            usleep(200);
        i++;
    }
}

static void syncer(void)
{
    int fd = open("/mnt/synced", O_RDWR | O_CREAT, 0644);
    while (!GET(s->stop)) {
        unsigned long t = ms();
        if (pwrite(fd, "x", 1, 0) != 1 || fsync(fd) != 0)
            ADD(s->errors, 1);
        t = ms() - t;
        if (t > s->longfsync)
            s->longfsync = t;
        ADD(s->syncs, 1);
        usleep(1000);
    }
}

static void lister(int w)
{
    static unsigned before[NAMES], stay[STAY], seen[NAMES];
    static char buf[32768];
    size_t room = w ? 1024 : sizeof(buf);
    int i;
    while (!GET(s->stop)) {
        int fd = open("/mnt/d", O_RDONLY | O_DIRECTORY);
        long n;
        memset(seen, 0, sizeof(seen));
        memset(stay, 0, sizeof(stay));
        for (i = 0; i < NAMES; i++)
            before[i] = GET(s->st[i]);
        while ((n = syscall(SYS_getdents64, fd, buf, room)) > 0) {
            char *at;
            for (at = buf; at < buf + n; at += ((struct dirent *)at)->d_reclen) {
                char *name = ((struct dirent *)at)->d_name;
                if (name[0] == 't')
                    seen[atoi(name + 1)]++;
                else if (name[0] == 'k')
                    stay[atoi(name + 1)]++;
            }
        }
        if (fd < 0 || n < 0)
            ADD(s->errors, 1);
        for (i = 0; i < NAMES; i++) {
            if (GET(s->st[i]) != before[i] || (before[i] & 3) == MOVING)
                continue;
            ADD(s->judged, 1);
            if ((before[i] & 3) == THERE && seen[i] == 0)
                ADD(s->missed, 1);
            if ((before[i] & 3) == GONE && seen[i] != 0)
                ADD(s->gone, 1);
            if (seen[i] > 1)
                ADD(s->twice, 1);
        }
        for (i = 0; i < STAY; i++)
            if (stay[i] != 1)
                ADD(s->stay, 1);
        close(fd);
        ADD(s->lists, 1);
    }
}

int main(void)
{
    char line[512] = "", p[64];
    int i, fd, k, pid[6];
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, 0);
    mkdir("/mnt", 0755);
    for (i = 0; i < 100 && mount("/dev/disk0", "/mnt", "ext2", 0, 0) != 0; i++)
        usleep(50000);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    early = strstr(line, "early") != 0;
    soft = strstr(line, "soft") != 0;
    nolist = strstr(line, "nolist") != 0;
    nosize = strstr(line, "nosize") != 0;
    s = mmap(0, sizeof(*s), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    mkdir("/mnt/d", 0755);
    for (i = 0; i < STAY; i++) {
        snprintf(p, sizeof(p), "/mnt/d/k%d", i);
        put(p, 5000);
    }
    if (strstr(line, "apart"))
        for (i = 0; i < 64; i++) {
            snprintf(p, sizeof(p), "/mnt/spare%d", i);
            put(p, 1);
        }
    for (i = 0; i < 6; i++)
        if ((pid[i] = fork()) == 0) {
            if (i < 2)
                writer(i);
            else if (i < 4) {
                if (!nolist)
                    lister(i - 2);
            } else if (i == 4) {
                if (!nosize)
                    sizer();
            } else
                syncer();
            _exit(0);
        }
    sleep(5);
    for (k = 0; k < 6; k++) {
        printf("listrace: wchan:");
        for (i = 0; i < 6; i++) {
            char w[64] = "";
            snprintf(p, sizeof(p), "/proc/%d/wchan", pid[i]);
            fd = open(p, O_RDONLY);
            read(fd, w, sizeof(w) - 1);
            close(fd);
            printf(" %s", w);
        }
        printf("\n");
        usleep(300000);
    }
    sleep(3);
    printf("listrace: after 10 s the writers are at %d and %d after %lu rounds, longest sync %lu "
           "ms, fsync %lu ms\n",
           s->at[0], s->at[1], s->rounds, s->longsync, s->longfsync);
    fflush(stdout);
    SET(s->stop, 1);
    while (wait(0) > 0)
        ;
    printf(
        "listrace: %s: %lu listings, %lu names judged: %lu missed, %lu gone but listed, %lu twice, "
        "%lu that stay wrong; %lu removals, %lu size changes, %lu syncs, %lu errors\n",
        strstr(line, "mode=") ? strstr(line, "mode=") : "as it is", s->lists, s->judged, s->missed,
        s->gone, s->twice, s->stay, s->removed, s->cuts, s->syncs, s->errors);
    umount("/mnt");
    printf("cut\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    for (;;)
        pause();
}
