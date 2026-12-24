/*
 * rows.c: the time of the calls of this step for one, two and four processes at
 * once, each on a processor of its own. The init of a guest of guest.sh. Each
 * row is a turn of one kind, in ns: the middle and the least of ROUNDS rounds,
 * a round being the mean over its processes. `only=NAME` runs one kind. With
 * `count` it prints in place of the times how often TURNS turns of each kind took
 * the big lock, by debugfs's bkl/calls, but for the counting's own calls.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include "rach2/sys/io/uring/abi.h"

#define ROUNDS 25
#define TURNS  100
#define MOST   4
static struct shared {
    volatile long at, bad;
    double took[ROUNDS][MOST];
} *sh;
static int me, id, fd, one_set;
static mqd_t mq;
static char buf[1024];
static struct uring_params up;
static volatile uint32_t *sq_tail, *cq_head, *cq_tail, *array;
static struct uring_sqe *sqes;
static uint32_t mask;

static void check(long rc)
{
    if (rc < 0 && __sync_fetch_and_add(&sh->bad, 1) == 0) printf("rows: an errno of %d\n", errno);
}
static void b_sem(void) { check(id = semget(IPC_PRIVATE, 1, 0600)); }
static void t_sem(void)
{
    struct sembuf up1 = {0, 1, 0}, down = {0, -1, 0};

    check(semop(id, &up1, 1));
    check(semop(id, &down, 1));
}
static void e_sem(void) { semctl(id, 0, IPC_RMID); }
static void b_set(void) { id = one_set; }
static void t_set(void)
{
    struct sembuf up1 = {me, 1, 0}, down = {me, -1, 0};

    check(semop(id, &up1, 1));
    check(semop(id, &down, 1));
}
static void b_shm(void) { check(id = shmget(IPC_PRIVATE, 65536, 0600)); }
static void t_shm(void)
{
    void *p = shmat(id, NULL, 0);

    if (p == (void *)-1) check(-1);
    check(shmdt(p));
}
static void e_shm(void) { shmctl(id, IPC_RMID, NULL); }
static void b_msg(void) { check(id = msgget(IPC_PRIVATE, 0600)); }
static void t_msg(void)
{
    struct { long type; char text[64]; } m = {1, "a"};

    check(msgsnd(id, &m, 64, 0));
    check(msgrcv(id, &m, 64, 0, 0));
}
static void e_msg(void) { msgctl(id, IPC_RMID, NULL); }
static void b_mq(void)
{
    struct mq_attr a = {0, 8, 64};
    char name[16];

    snprintf(name, sizeof(name), "/q%d", me);
    check(mq = mq_open(name, O_CREAT | O_RDWR, 0600, &a));
}
static void t_mq(void)
{
    check(mq_send(mq, buf, 64, 1));
    check(mq_receive(mq, buf, 64, NULL));
}
static void t_policy(void)
{
    struct sched_param p = {0};

    check(syscall(SYS_sched_setscheduler, 0, SCHED_BATCH, &p));
    check(syscall(SYS_sched_setscheduler, 0, SCHED_OTHER, &p));
}
static void t_nice(void) { check(setpriority(PRIO_PROCESS, 0, 0)); }
static void b_uring(void)
{
    char *q;

    memset(&up, 0, sizeof(up));
    check(fd = syscall(SYS_io_uring_setup, 32, &up));
    q = mmap(NULL, up.sq.extra + 4 * up.sq_entries, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_POPULATE, fd, 0);
    sqes = mmap(NULL, 64 * up.sq_entries, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, 0x10000000);
    sq_tail = (void *)(q + up.sq.tail), array = (void *)(q + up.sq.extra);
    cq_head = (void *)(q + up.cq.head), cq_tail = (void *)(q + up.cq.tail);
    mask = up.sq_entries - 1;
}
static void turn_uring(int op, int file, int n)
{
    uint32_t tail = *sq_tail, i;

    for (i = 0; i < (uint32_t)n; i++) {
        struct uring_sqe *s = &sqes[(tail + i) & mask];

        memset(s, 0, sizeof(*s));
        s->opcode = op, s->fd = file, s->addr = (uintptr_t)buf, s->len = op ? 512 : 0;
        array[(tail + i) & mask] = (tail + i) & mask;
    }
    __sync_synchronize();
    *sq_tail = tail + n;
    check(syscall(SYS_io_uring_enter, fd, n, n, 1, NULL, 0));
    if (*cq_tail - *cq_head != (uint32_t)n) check(-1);
    *cq_head = *cq_tail;
}
static void t_nop(void) { turn_uring(0, -1, 8); }
static int file;
static void b_uread(void) { b_uring(); check(file = open("/tmp/f", O_RDONLY)); }
static void t_uread(void) { turn_uring(22, file, 8); }
static void b_vec(void) { check(fd = open("/tmp/f", O_RDONLY)); }
static void t_vec(void)
{
    struct iovec v[4] = {{buf, 100}, {buf + 100, 100}, {buf + 200, 300}, {buf + 500, 500}};

    check(preadv(fd, v, 4, 0));
}
static void b_proc(void) { check(fd = open("/proc/self/status", O_RDONLY)); }
static void t_seek(void) { check(lseek(fd, 0, SEEK_SET)); }
static void t_tty(void) { struct termios t; if (ioctl(fd, TCGETS, &t) == 0) check(-1); }
static void b_dir(void) { check(fd = open("/mnt", O_RDONLY | O_DIRECTORY)); }
static void t_statx(void)
{
    struct statx sx;

    check(syscall(SYS_statx, fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &sx));
}
static void b_kmsg(void) { check(fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK)); }
static void t_kmsg(void)
{
    int i;

    lseek(fd, 0, SEEK_SET);
    for (i = 0; i < 16; i++) check(read(fd, buf, sizeof(buf)));
}

static const struct kind {
    const char *name;
    void (*begin)(void), (*turn)(void), (*end)(void);
    int turns;
} kinds[] = {
    {"semop up and down, a set each", b_sem, t_sem, e_sem, 1500},
    {"semop up and down, one set", b_set, t_set, NULL, 1500},
    {"shmat and shmdt", b_shm, t_shm, e_shm, 400},
    {"msgsnd and msgrcv", b_msg, t_msg, e_msg, 1000},
    {"mq_send and mq_receive", b_mq, t_mq, NULL, 1000},
    {"sched_setscheduler twice", NULL, t_policy, NULL, 1500},
    {"setpriority", NULL, t_nice, NULL, 2000},
    {"io_uring, 8 no-ops", b_uring, t_nop, NULL, 500},
    {"io_uring, 8 reads", b_uread, t_uread, NULL, 300},
    {"preadv of 4 pieces, tmpfs", b_vec, t_vec, NULL, 1500},
    {"lseek in /proc", b_proc, t_seek, NULL, 3000},
    {"statx of an open bind", b_dir, t_statx, NULL, 1500},
    {"ioctl TCGETS on /proc", b_proc, t_tty, NULL, 3000},
    {"16 records of /dev/kmsg", b_kmsg, t_kmsg, NULL, 60}};
#define KINDS (sizeof(kinds) / sizeof(kinds[0]))

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e9 + t.tv_nsec;
}
static void meet(long n, long round)
{
    __sync_fetch_and_add(&sh->at, 1);
    while (sh->at < n * (round + 1)) __asm__ volatile("pause");
}
static void one(const struct kind *k, int n)
{
    cpu_set_t set;
    int r, i;

    CPU_ZERO(&set);
    CPU_SET(me, &set);
    sched_setaffinity(0, sizeof(set), &set);
    if (k->begin) k->begin();
    for (r = 0; r < ROUNDS; r++) {
        double t;

        meet(n, 2 * r);
        t = now();
        for (i = 0; i < k->turns; i++) k->turn();
        sh->took[r][me] = (now() - t) / k->turns;
        meet(n, 2 * r + 1);
    }
    if (k->end) k->end();
    _exit(0);
}
/* The holds of this thread since the last call, and a fresh start. */
static long holds(int control)
{
    static char text[65536];
    int in = open("/sys/kernel/debug/bkl/calls", O_RDONLY), got = 0, n;
    long sum = 0;
    char *l;

    while ((n = read(in, text + got, sizeof(text) - 1 - got)) > 0) got += n;
    close(in);
    text[got] = 0;
    for (l = strtok(text, "\n"); l; l = strtok(NULL, "\n")) {
        long nr, calls, wall, held, us;

        if (sscanf(l, "syscall %ld %ld %ld %ld %ld", &nr, &calls, &wall, &held, &us) == 5) sum += held;
    }
    n = snprintf(text, sizeof(text), "thread %d", (int)getpid());
    if (write(control, text, n) != n) printf("rows: bkl/calls: errno %d\n", errno);
    return sum;
}
static void count(void)
{
    int control = open("/sys/kernel/debug/bkl/calls", O_WRONLY);
    unsigned k;

    for (k = 0; k < KINDS; k++) {
        long own, all;
        int i;

        if (kinds[k].begin) kinds[k].begin();
        holds(control);
        own = holds(control);
        for (i = 0; i < TURNS; i++) kinds[k].turn();
        all = holds(control);
        printf("row %s: %d turns, %ld holds\n", kinds[k].name, TURNS, all - own);
    }
}
static int order(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}
int main(void)
{
    char line[512] = "", *only;
    unsigned k;
    int n, i, r;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/proc", 0755); mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    if (access("/dev/kmsg", F_OK)) mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("tmp", "/tmp", "tmpfs", 0, NULL);
    mkdir("/tmp/m", 0755);
    mount("/proc/sys", "/mnt", NULL, MS_BIND, NULL);
    i = open("/tmp/f", O_CREAT | O_RDWR, 0644);
    ftruncate(i, 65536);
    pwrite(i, line, sizeof(line), 0);
    close(i);
    i = open("/proc/cmdline", O_RDONLY);
    read(i, line, sizeof(line) - 1);
    close(i);
    line[strcspn(line, "\n")] = 0;
    only = strstr(line, "only=");
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    one_set = semget(IPC_PRIVATE, MOST * 16, 0600);
    if (strstr(line, "count")) {
        mkdir("/sys", 0755);
        mount("sysfs", "/sys", "sysfs", 0, NULL);
        mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
        count();
    }
    for (k = 0; k < KINDS && !strstr(line, "count"); k++) {
        if (only && !strstr(kinds[k].name, only + 5)) continue;
        printf("row %s:", kinds[k].name);
        for (n = 1; n <= MOST; n *= 2) {
            double mean[ROUNDS];

            sh->at = sh->bad = 0;
            for (me = 0; me < n; me++) if (fork() == 0) one(&kinds[k], n);
            while (wait(NULL) > 0) {
            }
            for (r = 0; r < ROUNDS; r++) {
                mean[r] = 0;
                for (i = 0; i < n; i++) mean[r] += sh->took[r][i] / n;
            }
            qsort(mean, ROUNDS, sizeof(mean[0]), order);
            printf(" %d: %.0f (%.0f)%s", n, mean[ROUNDS / 2], mean[0], sh->bad ? " BAD" : "");
        }
        printf("\n");
    }
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
