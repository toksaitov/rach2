/*
 * load: every file of /proc and /sys that is read without the big lock, read by
 * three processes while what it shows is made and ended by others: processes and
 * threads, terminals, groups, mounts, names, a device's entry, a PCI slot, the
 * keyboard's port. Runs for `seconds`, then says which errors came, and by how
 * much the kernel's heap grew between two rests. On a kernel of hold.py, which
 * makes the changes no program can ask for. Run as init; powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile struct {
    int stop;
    unsigned long reads, lists, links, changes[8];
    unsigned long errs[3][140]; /* by the call: open, read, readlink */
    char odd[3][140][80];       /* a path that gave the error */
} *all;

static long ctl(long cmd, long a, long b, long c) { return syscall(SYS_prctl, 0x52414346L, cmd, a, b, c); }

static void failed(int call, int e, const char *path)
{
    if (e < 0 || e >= 140) {
        e = 139;
    }
    if (__sync_fetch_and_add(&all->errs[call][e], 1) == 0) {
        strncpy((char *)all->odd[call][e], path, 79);
    }
}

static char text[1 << 16];

static void read_file(const char *path)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOCTTY), n, turn;

    if (fd < 0) {
        failed(0, errno, path);
        return;
    }
    for (turn = 0; turn < 2; turn++) { /* the text of the open, then one made again */
        lseek(fd, 0, SEEK_SET);
        while ((n = (int)read(fd, text, sizeof(text))) > 0 && turn == 0) {
        }
        if (n < 0) {
            failed(1, errno, path);
        }
    }
    __sync_fetch_and_add(&all->reads, 1);
    close(fd);
}

/* Files not to read: they wait, change something, or are the log of the kernel */
static int skipped(const char *name)
{
    static const char *const no[] = {"kmsg", "trace_pipe", "kcore", "mem", "pagemap", "config", "rom", "clear_refs", "events", 0};
    int i;

    for (i = 0; no[i] && strcmp(name, no[i]) != 0; i++) {
    }
    return no[i] != 0 || strncmp(name, "resource", 8) == 0;
}

static void tree(const char *path, int depth)
{
    DIR *d = opendir(path);
    struct dirent *e;
    char next[512], to[512];

    if (!d) {
        failed(0, errno, path);
        return;
    }
    __sync_fetch_and_add(&all->lists, 1);
    while (!all->stop && (e = readdir(d)) != 0) {
        if (e->d_name[0] == '.' || skipped(e->d_name)) {
            continue;
        }
        snprintf(next, sizeof(next), "%s/%s", path, e->d_name);
        if (e->d_type == DT_DIR) {
            if (depth > 0) {
                tree(next, depth - 1);
            }
        } else if (e->d_type == DT_LNK) {
            if (readlink(next, to, sizeof(to)) < 0) {
                failed(2, errno, next);
            }
            __sync_fetch_and_add(&all->links, 1);
        } else {
            read_file(next);
        }
    }
    closedir(d);
}

/* ---- the readers ---- */
static void read_proc(void)
{
    while (!all->stop) {
        tree("/proc", 3);
    }
}
static void read_young(void) /* the newest processes, whose ends are near */
{
    DIR *d;
    struct dirent *e;
    char path[64];

    while (!all->stop) {
        d = opendir("/proc");
        while (d && (e = readdir(d)) != 0) {
            if (atoi(e->d_name) > 40) {
                snprintf(path, sizeof(path), "/proc/%s", e->d_name);
                tree(path, 3);
            }
        }
        if (d) {
            closedir(d);
        }
        read_file("/proc/bus/input/devices");
        read_file("/proc/sys/kernel/hostname");
        read_file("/proc/self/mountinfo");
        read_file("/proc/self/mounts");
    }
}
static void read_sys(void)
{
    while (!all->stop) {
        tree("/sys/class/race", 1);
        tree("/sys/bus/pci/devices/0000:00:0a.0", 1);
        tree("/cg", 3);
        tree("/sys/devices", 7);
        tree("/sys/class", 1);
        tree("/sys/module", 3);
    }
}

/* ---- the changes ---- */
static void nap(long us)
{
    struct timespec t = {0, us * 1000};

    nanosleep(&t, NULL);
}
static void *idle_thread(void *arg)
{
    prctl(PR_SET_NAME, "second");
    nap(300);
    return arg;
}
static void short_life(unsigned n)
{
    struct itimerval v = {{0, 0}, {5, 0}};
    unsigned long node = 1;
    pthread_t t[2];
    int pty;
    char *m;

    if (n % 3 == 0) {
        setsid();
        pty = open("/dev/ptmx", O_RDWR);
        ioctl(pty, 0x5431, &(int){0});
        close(open("/dev/pts/0", O_RDWR));
    }
    pthread_create(&t[0], NULL, idle_thread, NULL);
    pthread_create(&t[1], NULL, idle_thread, NULL);
    setitimer(ITIMER_REAL, &v, NULL);
    syscall(SYS_set_mempolicy, 2, &node, 8 * sizeof(node));
    m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    memset(m, 1, 65536);
    nap(200);
    syscall(SYS_set_mempolicy, 0, NULL, 0);
    mprotect(m + 8192, 8192, PROT_READ);
    munmap(m, 32768);
    if (n % 2) {
        pthread_join(t[0], NULL);
        pthread_join(t[1], NULL);
    }
    _exit(0);
}
static void processes(void)
{
    unsigned n = 0;
    int st;

    while (!all->stop) {
        if (fork() == 0) {
            short_life(n);
        }
        if (++n % 4 == 0) {
            while (waitpid(-1, &st, 0) > 0) {
            }
        }
        __sync_fetch_and_add(&all->changes[0], 1);
    }
    while (waitpid(-1, &st, 0) > 0) {
    }
}
static void groups(void)
{
    char n[16];
    pid_t p;
    int fd, st;

    while (!all->stop) {
        mkdir("/cg/one", 0755);
        mkdir("/cg/one/in", 0755);
        p = fork();
        if (p == 0) {
            nap(500);
            _exit(0);
        }
        snprintf(n, sizeof(n), "%d", p);
        fd = open("/cg/one/in/cgroup.procs", O_WRONLY);
        (void)!write(fd, n, strlen(n));
        close(fd);
        rename("/cg/one", "/cg/other");
        waitpid(p, &st, 0);
        while (rmdir("/cg/other/in") != 0 && errno == EBUSY) {
        }
        rmdir("/cg/other");
        __sync_fetch_and_add(&all->changes[1], 1);
    }
}
static void mounts(void)
{
    while (!all->stop) {
        mount("m", "/m", "tmpfs", 0, NULL);
        sethostname("a-longer-name", 13);
        umount("/m");
        sethostname("short", 5);
        __sync_fetch_and_add(&all->changes[2], 1);
        nap(100);
    }
}
static void devices(void)
{
    unsigned n = 0;

    while (!all->stop) {
        ctl(6, 1, 0, 0);
        nap(200);
        ctl(6, 2, 0, 0);
        ctl(6, 3, 10, 0);
        nap(100);
        ctl(6, 4, 10, 0);
        if (++n % 8 == 0) {
            ctl(6, 5, 0, 0);
            ctl(6, 6, 0, 0);
            __sync_fetch_and_add(&all->changes[4], 1);
        }
        __sync_fetch_and_add(&all->changes[3], 1);
    }
}

/* The heap's objects in use, by /proc/slabinfo, and its bytes */
static void heap(unsigned long *objs, unsigned long *kb)
{
    char line[256];
    unsigned long a;
    FILE *f = fopen("/proc/slabinfo", "r");

    *objs = *kb = 0;
    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "%*s %lu", &a) == 1) {
            *objs += a;
        }
    }
    if (f) {
        fclose(f);
    }
    f = fopen("/proc/meminfo", "r");
    while (f && fgets(line, sizeof(line), f)) {
        if (sscanf(line, "Slab: %lu", &a) == 1) {
            *kb = a;
        }
    }
    if (f) {
        fclose(f);
    }
}

static void turn(int seconds)
{
    static void (*const what[])(void) = {read_proc, read_young, read_sys, processes, groups, mounts, devices};
    unsigned i;
    int st;

    all->stop = 0;
    for (i = 0; i < sizeof(what) / sizeof(what[0]); i++) {
        if (fork() == 0) {
            what[i]();
            _exit(0);
        }
    }
    sleep((unsigned)seconds);
    all->stop = 1;
    while (waitpid(-1, &st, 0) > 0) {
        if (!WIFEXITED(st)) {
            printf("load: a process ended by signal %d\n", WTERMSIG(st));
        }
    }
    sleep(2);
}

int main(void)
{
    static const char *const calls[] = {"open", "read", "readlink"};
    unsigned long o0, k0, o1, k1;
    int c, e;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mkdir("/sys", 0755);
    mkdir("/dev", 0755);
    mkdir("/cg", 0755);
    mkdir("/m", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mkdir("/dev/pts", 0755);
    mount("devpts", "/dev/pts", "devpts", 0, NULL);
    mount("cg", "/cg", "cgroup2", 0, NULL);
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    turn(8); /* what is made once is made */
    heap(&o0, &k0);
    turn(16);
    heap(&o1, &k1);
    printf("load: %lu files read, %lu listings, %lu links\n", all->reads, all->lists, all->links);
    printf("load: made and ended: %lu processes, %lu groups, %lu mounts, %lu device entries and PCI slots, %lu keyboard ports\n",
           all->changes[0], all->changes[1], all->changes[2], all->changes[3], all->changes[4]);
    for (c = 0; c < 3; c++) {
        for (e = 0; e < 140; e++) {
            if (all->errs[c][e]) {
                printf("load: %s: %s: %lu, the first of %s\n", calls[c], strerror(e), all->errs[c][e], (char *)all->odd[c][e]);
            }
        }
    }
    printf("load: the heap: %ld objects more, %ld kB more\n", (long)(o1 - o0), (long)(k1 - k0));
    printf("load: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
