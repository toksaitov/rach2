/*
 * races: a read of /proc, /sys or a cgroup's file beside the end or the change
 * of what it reads, each forced once with its protection off and once with it,
 * on a kernel with the holds of hold.py. Run as init; powers off.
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

enum {
    REMOVAL = 1, UNPLUG = 2, TERMINAL = 4, RECORD = 8, NAMES = 16, LIST = 32, GROUP = 64,
    RENAMES = 128, POLICY = 256, INPUT = 512, REGIONS = 1024, TREE = 2048, TIMERS = 4096,
    PROCESS = 8192, JUDGED = 32768 /* 16384 is net.c's */
};

static char *shared; /* what the processes tell each other, two pages */
#define HELD  (shared + 512) /* the text the held call read */
#define RIVAL (shared + 2048)
#define PIDS  ((volatile int *)(shared + 4096)) /* 1 the process read, 2 the row's bits */
static int faults[2], met, unmet, wrongs;

static long ctl(long cmd, long a, long b, long c)
{
    return syscall(SYS_prctl, 0x52414346L, cmd, a, b, c);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

static long now_ms(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long)(t.tv_sec * 1000 + t.tv_nsec / 1000000);
}

/* The start of the file `path`, at most `cap` bytes, or "error N" */
static void get(const char *path, char *out, int cap)
{
    int fd = open(path, O_RDONLY), n = fd < 0 ? -1 : (int)read(fd, out, (size_t)cap - 1);

    if (n < 0) {
        snprintf(out, (size_t)cap, "error %d", errno);
    } else {
        out[n] = 0;
    }
    close(fd);
}

/* Wait until a record was freed while the held call stands, or 150 ms. */
static void wait_freed(void)
{
    long end = now_ms() + 150;

    while (ctl(5, 0, 0, 0) == 0 && now_ms() < end) {
    }
}

struct row {
    const char *what;
    int off, spot, nth;
    void (*prep)(void);  /* the rival's, before */
    void (*held)(void);  /* the call that stands at the spot */
    void (*rival)(void); /* the change beside it */
    int (*wrong)(void);  /* judges the texts, NULL for the kernel's word alone */
    int alone;           /* the held process makes its rival itself */
};

/* Run the row: 1 when the rival's calls ended before the held call went on, 0
 * when they waited, -1 when the held call never came to the spot, -2 when the
 * two never ended. */
static int meet(const struct row *r, int off)
{
    volatile char *done = shared, *ready = shared + 1, *over = shared + 2;
    pid_t a, b = 0;
    long end;
    int st, early = 0, has_a = 1, has_b;

    memset(shared, 0, 4096);
    ctl(1, off, 0, 0);
    fflush(stdout);
    if (!r->alone) {
        b = fork();
        if (b == 0) {
            if (r->prep) {
                r->prep();
            }
            *ready = 1;
            while (ctl(2, 0, 0, 0) != 1) {
                if (*over) {
                    _exit(0);
                }
            }
            r->rival();
            *done = 1;
            _exit(0);
        }
        while (!*ready) {
            ms(1);
        }
    }
    a = fork();
    if (a == 0) {
        setsid();
        if (!r->alone) {
            ctl(1, off, r->spot, r->nth);
        }
        r->held();
        _exit(0);
    }
    while (ctl(2, 0, 0, 0) != 1) {
        if (waitpid(a, &st, WNOHANG) == a) {
            *over = 1;
            if (b) {
                waitpid(b, &st, 0);
            }
            return ctl(2, 0, 0, 0) > 1 ? 0 : -1;
        }
        __asm__ volatile("pause");
    }
    while (ctl(2, 0, 0, 0) == 1 && !early) {
        early = *done && ctl(2, 0, 0, 0) == 1;
    }
    ctl(3, 0, 0, 0);
    end = now_ms() + 3000;
    for (has_b = b != 0; (has_a || has_b) && now_ms() < end; ms(1)) {
        has_a = has_a && waitpid(a, &st, WNOHANG) != a;
        has_b = has_b && waitpid(b, &st, WNOHANG) != b;
    }
    return has_a || has_b ? -2 : early;
}

static void run(const struct row *r, int on)
{
    int off = on ? 0 : r->off, how = meet(r, off), bad = (int)ctl(4, 0, 0, 0), wrong;

    wrong = how == -2 || bad || (r->wrong && how != -1 && r->wrong());
    ctl(1, 0, 0, 0);
    HELD[strcspn(HELD, "\n")] = 0;
    printf("races: %-34s protection %-3s the change %-7s %s%s\n", r->what, on ? "on" : "off",
           how == -1   ? "-"
           : how == -2 ? "hung"
           : how       ? "went on"
                       : "waited",
           how == -1 ? "UNMET"
           : wrong   ? "WRONG"
                     : "right",
           bad ? ", the reader went on with what was gone" : "");
    if (HELD[0] || RIVAL[0]) {
        printf("races:     read \"%.60s\" \"%.60s\"\n", HELD, RIVAL);
    }
    faults[!on] += wrong;
    unmet += how == -1;
    met++;
}

/* ---- a file of a device's entry beside its removal ---- */
static void read_value(void) { get("/sys/class/race/value", HELD, 60); }
static void remove_value(void) { ctl(6, 2, 0, 0); }
static int is_dead(void) { return strncmp(HELD, "dead", 4) == 0; }

/* ---- a connector's file beside the unplug with the commit lock ---- */
static int card;
static char modes[256];

/* The `modes` of the first connector of card `n`: 1, or 0 without one */
static int connector(int n)
{
    DIR *d = opendir("/sys/class/drm");
    struct dirent *e;
    char want[16];

    modes[0] = 0;
    snprintf(want, sizeof(want), "card%d-", n);
    while (d && (e = readdir(d))) {
        if (strncmp(e->d_name, want, strlen(want)) == 0) {
            snprintf(modes, sizeof(modes), "/sys/class/drm/%s/modes", e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    return modes[0] != 0;
}
static void read_modes(void) { get(modes, HELD, 60); }
static void unplug(void) { ctl(6, 7, card, 0); }

/* ---- /proc/self/stat beside the end of a terminal ---- */
static int master;
static void open_pty(void)
{
    master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
    if (master < 0) {
        printf("races: ptmx: %s\n", strerror(errno));
    }
}
static void read_stat(void) { get("/proc/self/stat", HELD, 30); }
static void close_pty(void)
{
    close(master);
    wait_freed();
}

/* ---- two reads of one open file ---- */
static int both;
static char big[2][65536];
static void read_both(void)
{
    lseek(both, 0, SEEK_SET);
    HELD[0] = read(both, big[0], sizeof(big[0])) > 0 ? 'r' : 'e';
}
static void again_both(void) { (void)!pread(both, big[1], sizeof(big[1]), 0); }

/* ---- a host's name beside its change ---- */
static void set_name(void) { sethostname("bbbbbbbb", 8); }
static void read_name(void)
{
    get("/proc/sys/kernel/hostname", RIVAL, 60);
    RIVAL[strcspn(RIVAL, "\n")] = 0;
}
static int name_torn(void)
{
    return strcmp(RIVAL, "aaaaaaaa") != 0 && strcmp(RIVAL, "bbbbbbbb") != 0;
}

/* ---- a PCI function's identity beside the removal of its slot ---- */
static void read_device(void) { get("/sys/bus/pci/devices/0000:00:0a.0/device", HELD, 60); }
static void slot_off(void) { ctl(6, 3, 10, 0); }

/* ---- the groups of a cgroup file system ---- */
static void look_group(void)
{
    struct stat st;

    snprintf(HELD, 60, "stat %d", stat("/cg/a", &st) == 0 ? 0 : errno);
}
static void rmdir_group(void)
{
    snprintf(RIVAL, 60, "rmdir %d", rmdir("/cg/a") == 0 ? 0 : errno);
    wait_freed();
}
static void rename_group(void)
{
    int rc = PIDS[2] ? rename("/cg/cccccccc", "/cg/dddddddd") : rename("/cg/aaaaaaaa", "/cg/bbbbbbbb");

    snprintf(HELD, 60, "rename %d", rc == 0 ? 0 : errno);
}
static void look_torn(void)
{
    struct stat st;

    snprintf(RIVAL, 60, "torn name %d", stat(PIDS[2] ? "/cg/ddddcccc" : "/cg/bbbbaaaa", &st) == 0 ? 0 : errno);
}
static int torn_found(void) { return strcmp(RIVAL, "torn name 0") == 0; }

/* ---- a file of another process beside its owner's change ---- */
static void bind_policy(void)
{
    unsigned long node = 1;

    PIDS[1] = getpid();
    if (syscall(SYS_set_mempolicy, 2, &node, 8 * sizeof(node)) != 0) {
        printf("races: set_mempolicy: %s\n", strerror(errno));
    }
}
static void drop_policy(void) { syscall(SYS_set_mempolicy, 0, NULL, 0); }
static void read_of(const char *file)
{
    char path[64];

    snprintf(path, sizeof(path), "/proc/%d/%s", PIDS[1], file);
    get(path, HELD, 60);
}
static void read_numa(void) { read_of("numa_maps"); }
static void map_region(void)
{
    PIDS[1] = getpid();
    mmap((void *)0x20000000, 5 * 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
}
static void unmap_region(void) { munmap((void *)0x20000000, 5 * 4096); }
static void read_maps(void)
{
    char path[64];
    int fd;

    snprintf(path, sizeof(path), "/proc/%d/maps", PIDS[1]);
    fd = open(path, O_RDONLY);
    while (read(fd, big[0], sizeof(big[0])) > 0) {
    }
    close(fd);
}
static pid_t child;
static void make_child(void)
{
    child = fork();
    if (child == 0) {
        for (;;) {
            pause();
        }
    }
    PIDS[1] = child;
}
static void end_child(void)
{
    int st;

    kill(child, SIGKILL);
    waitpid(child, &st, 0);
    wait_freed();
}
static void read_status(void) { read_of("status"); }
static void read_fdinfo(void) { read_of("fdinfo/0"); }
static int is_refused(void) { return strcmp(HELD, "error 13") == 0; }

/* ---- the input devices beside the end of the keyboard's port ---- */
static void read_input(void) { get("/proc/bus/input/devices", HELD, 60); }
static void end_port(void) { ctl(6, 5, 0, 0); }

/* ---- a table of mounts beside an unmount ---- */
static void read_mounts(void)
{
    int fd = open("/proc/self/mountinfo", O_RDONLY);

    while (read(fd, big[0], sizeof(big[0])) > 0) {
    }
    close(fd);
}
static void unmount(void)
{
    snprintf(RIVAL, 60, "umount %d", umount("/m") == 0 ? 0 : errno);
}

/* ---- one interval timer set by two threads ---- */
static long left_seen[2];
static long set_timer(int s)
{
    struct itimerval v = {{0, 0}, {0, 0}}, was;

    v.it_value.tv_sec = s;
    setitimer(ITIMER_REAL, &v, &was);
    return (long)was.it_value.tv_sec + (was.it_value.tv_usec != 0);
}
static void *other_timer(void *arg)
{
    (void)arg;
    while (ctl(2, 0, 0, 0) != 1) {
    }
    left_seen[1] = set_timer(200);
    shared[0] = 1;
    return NULL;
}
static void two_timers(void)
{
    pthread_t t;
    int off = PIDS[2];

    pthread_create(&t, NULL, other_timer, NULL);
    ms(20);
    ctl(1, off, 14, 1);
    left_seen[0] = set_timer(100);
    pthread_join(t, NULL);
    snprintf(HELD, 60, "left before: %ld and %ld s", left_seen[0], left_seen[1]);
}
/* One of the two found no timer and the other the first one's. */
static int timers_lost(void) { return strcmp(HELD, "left before: 0 and 100 s") != 0; }

static const struct row rows[] = {
    {"a device's file, its removal", REMOVAL, 1, 1, NULL, read_value, remove_value, is_dead, 0},
    {"/proc/PID/stat, a terminal's end", TERMINAL, 3, 1, open_pty, read_stat, close_pty, NULL, 0},
    {"one open file, two reads", RECORD, 4, 1, NULL, read_both, again_both, NULL, 0},
    {"a host's name, its change", NAMES, 5, 1, NULL, set_name, read_name, name_torn, 0},
    {"a PCI function, its slot's removal", LIST, 6, 1, NULL, read_device, slot_off, NULL, 0},
    {"a cgroup's name, its rmdir", GROUP, 7, 1, NULL, look_group, rmdir_group, NULL, 0},
    {"a cgroup's name, its rename", RENAMES, 8, 1, NULL, rename_group, look_torn, torn_found, 0},
    {"numa_maps, a new memory policy", POLICY, 10, 1, bind_policy, read_numa, drop_policy, NULL, 0},
    {"/proc/bus/input, a port's end", INPUT, 11, 1, NULL, read_input, end_port, NULL, 0},
    {"/proc/PID/maps, an munmap", REGIONS, 12, 1, map_region, read_maps, unmap_region, NULL, 0},
    {"mountinfo, an unmount", TREE, 13, 1, NULL, read_mounts, unmount, NULL, 0},
    {"setitimer, another thread's", TIMERS, 14, 1, NULL, two_timers, NULL, timers_lost, 1},
    {"/proc/PID/status, the process's end", PROCESS, 15, 1, make_child, read_status, end_child, NULL, 0},
    {"/proc/PID/fdinfo, the process's end", JUDGED, 17, 1, make_child, read_fdinfo, end_child, is_refused, 0},
};

/* Make again what a row takes away. */
static void setup(int spot, int off)
{
    switch (spot) {
    case 1:
        if (ctl(6, 1, 0, 0) <= 0) {
            printf("races: the entry of /sys was not made\n");
        }
        break;
    case 5: sethostname("aaaaaaaa", 8); break;
    case 6: ctl(6, 4, 10, 0); break;
    case 7: mkdir("/cg/a", 0755); break;
    case 8: /* other names each time, since a missing one is kept too */
        PIDS[2] = off;
        mkdir(off ? "/cg/cccccccc" : "/cg/aaaaaaaa", 0755);
        break;
    case 11: ctl(6, 6, 0, 0); break;
    case 13:
        if (mount("m", "/m", "tmpfs", 0, NULL) != 0) {
            printf("races: tmpfs: %s\n", strerror(errno));
        }
        break;
    case 14: PIDS[2] = off; break;
    }
}

int main(void)
{
    static struct row drm = {"a connector's file, a hand-over", UNPLUG, 2, 1, NULL, read_modes, unplug, NULL, 0};
    unsigned i;
    int on, n, cards[2], found = 0;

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
    if (mount("cg", "/cg", "cgroup2", 0, NULL) != 0) {
        printf("races: cgroup2: %s\n", strerror(errno));
    }
    shared = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    both = open("/proc/stat", O_RDONLY);
    for (on = 0; on < 2; on++) { /* first off, then on */
        for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
            setup(rows[i].spot, on ? 0 : rows[i].off);
            run(&rows[i], on);
        }
    }
    for (n = 0; n < 4 && found < 2; n++) {
        if (connector(n)) {
            cards[found++] = n;
        }
    }
    for (on = 1; on >= 0 && found > 0; on--) { /* off last, since it hangs */
        card = cards[--found];
        connector(card);
        run(&drm, on);
    }
    printf("races: %d rows, %d not met, %d wrong with the protections, %d without\n", met, unmet,
           faults[0], faults[1]);
    printf("races: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
