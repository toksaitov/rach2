/* all.c: the init of a guest in which the programs of call-refused and
 * ring-refused run together, since the calls they make share one wait for
 * memory, beside writers that know what must be on the disk afterwards. The
 * kernel's line sets the rest, beside the words the programs read themselves:
 *
 *   a.how=beside  all the programs at once
 *   a.how=after   one after another, for the loads that take every frame
 *   a.progs=A,B   the programs, call,net,mem,other,ring unless given
 *   a.gap=N       the microseconds between two steps of a writer, 0 unless given
 *
 * Each program is the first process of a PID namespace and has mounts of its
 * own, with /dev/disk0 on /w/big for all of them (beside.c). The writers work on /dev/disk2, an ext4 volume with an ext2 image named
 * small.ext2, and on that image, copied into a file in memory and mounted by a
 * loop device. Each keeps in shared memory what its calls answered for:
 *
 *   log    records appended to one file, by turns through a descriptor with
 *          O_SYNC and by a write and an fsync. A record is there once and whole
 *          if its write said so, and no part of it is there if it did not
 *   names  a file made with O_EXCL, written, synced and renamed over the last
 *          one, and a page of a mapped file with its msync
 *   parts  half a mebibyte written by one call and read back by one, by
 *          turns with a vector, and compared
 *   sends  numbered records through a pipe, a local socket and TCP, to a
 *          process that sees each once, whole and in order
 *
 * A write or a read of a file that moves less than it was asked, though the
 * disk has room and the file the bytes, is counted as short.
 *
 *
 * The volumes are read at the end, and again after they were unmounted. The
 * image goes back to /dev/disk2 as after.ext2, for e2fsck on the host. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <netinet/in.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define STEPS   200000 /* of one writer at most */
#define LONGEST 9000   /* bytes of a record */
#define TURN    (2 << 20) /* the length at which a log begins again */
#define PAGES   64     /* of a mapped file */
#define LARGE   (512 << 10) /* bytes of one call of `write_parts` */

enum { DISK, LOOP, VOLUMES };
enum { PIPE, LOCAL, TCP, WAYS };
static const char *places[VOLUMES] = { "/w/disk", "/w/loop" };
static const char *ways[WAYS] = { "a pipe", "a local socket", "TCP" };

struct head {
    unsigned magic, writer, step, len;
};

/* What a writer's calls answered, which it alone writes. */
struct log {
    volatile unsigned first, step; /* the steps the file holds: from first, below step */
    volatile unsigned char there[STEPS];
    volatile unsigned long failed, shorts;
    volatile int error;
    volatile double worst;
};
struct parts {
    volatile unsigned long steps, failed, wrote, had; /* `wrote` and `had` count the short ones */
    volatile int error;
    volatile double worst;
};
struct names {
    volatile unsigned renamed, wanted; /* the last rename that said 0, and the last tried */
    volatile unsigned page[PAGES];     /* the last msync that said 0 */
    volatile unsigned long steps, failed;
    volatile int error;
    volatile double worst;
};
struct sends {
    volatile unsigned long sent, seen, wrong, failed;
    volatile int error;
    volatile double worst;
};
static struct shared {
    volatile int stop;
    struct log log[VOLUMES];
    struct names names[VOLUMES];
    struct parts parts[VOLUMES];
    struct sends sends[WAYS];
} *all;

static char cmd[4096], record[LONGEST], got[LONGEST], block[1 << 16];
static int gap, faults;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void fault(const char *what, const char *where, unsigned long a, unsigned long b)
{
    printf("ALL FAULT: %s: %s: %lu, %lu\n", where, what, a, b);
    fflush(stdout);
    faults++;
}

static long field(const char *path, const char *name)
{
    char line[256];
    long n = -1;
    FILE *f = fopen(path, "r");

    while (f && fgets(line, sizeof(line), f)) {
        if (!strncmp(line, name, strlen(name)) && strchr(" :", line[strlen(name)])) {
            n = strtol(line + strlen(name) + 1, NULL, 10);
        }
    }
    if (f) {
        fclose(f);
    }
    return n;
}

/* The bytes of `writer`'s record of `step`, and its length. */
static unsigned make(char *out, unsigned writer, unsigned step)
{
    struct head h = { 0x7250a110, writer, step, 0 };
    unsigned i, x = writer * 2654435761u ^ step * 40503u ^ 0x9e3779b9u;

    h.len = sizeof(h) + 84 + x % (LONGEST - sizeof(h) - 84);
    for (i = sizeof(h); i < h.len; i++) {
        x = x * 1103515245u + 12345u;
        out[i] = (char)(x >> 16);
    }
    memcpy(out, &h, sizeof(h));
    return h.len;
}

static void took(double t, volatile double *worst)
{
    t = now() - t;
    *worst = t > *worst ? t : *worst;
}

/* Say where `have` bytes of the file at `at` differ from those they should be,
 * and how many of them are 0. */
static void differs(const char *path, off_t at, const char *have, const char *want, unsigned n)
{
    unsigned i, first = n, last = 0, zeros = 0;

    for (i = 0; i < n; i++) {
        if (have[i] != want[i]) {
            first = i < first ? i : first;
            last = i;
            zeros += have[i] == 0;
        }
    }
    printf("ALL %s: %u bytes read at %ld, wrong from %ld to %ld, %u of them 0\n", path, n, (long)at,
           (long)at + (long)first, (long)at + (long)last, zeros);
}

/* Hold the records of the log on volume `v` against what its writer was told. */
static void read_log(int v, const char *when)
{
    struct log *l = &all->log[v];
    char path[64];
    unsigned i, len, n = 0;
    off_t at = 0;
    ssize_t have, more;
    int fd;

    snprintf(path, sizeof(path), "%s/log", places[v]);
    fd = open(path, O_RDONLY);
    for (i = l->first; i < l->step; i++) {
        if (!l->there[i]) {
            continue;
        }
        len = make(record, (unsigned)v, i);
        have = read(fd, got, len);
        for (more = have; more > 0 && have < (ssize_t)len; have += more) {
            more = read(fd, got + have, len - (unsigned)have); /* 0 at the end, else the read was short */
            more = more > 0 ? more : 0;
            l->shorts += more > 0;
        }
        if (have != (ssize_t)len || memcmp(got, record, len) != 0) {
            fault("a record that was answered for is not there", when, i, (unsigned long)have);
            differs(path, at, got, record, have < 0 ? 0 : (unsigned)have);
            pread(fd, got, len, at);
            printf("ALL once more: %s\n", memcmp(got, record, len) ? "the same" : "it is there now");
            break;
        }
        at += len;
        n++;
    }
    have = read(fd, got, sizeof(got));
    if (i == l->step && have != 0) {
        fault("the log goes on after its last record", when, i, (unsigned long)have);
    }
    close(fd);
    if (when[0] != '-') {
        printf("ALL %s: %s: %u records of %u steps whole\n", when, path, n, l->step - l->first);
    }
}

static void write_log(int v)
{
    struct log *l = &all->log[v];
    char path[64];
    off_t at = 0;
    ssize_t n;
    unsigned len, done;
    int fd[2], k, rc;
    double t;

    snprintf(path, sizeof(path), "%s/log", places[v]);
    fd[0] = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    fd[1] = open(path, O_WRONLY | O_APPEND | O_SYNC);
    while (!all->stop && l->step < STEPS) {
        k = (int)(l->step % 2);
        len = make(record, (unsigned)v, l->step);
        for (done = 0; done < len; done += (unsigned)n) {
            t = now();
            n = write(fd[k], record + done, len - done);
            took(t, &l->worst);
            if (n <= 0) {
                l->failed++;
                l->error = n ? errno : EIO;
                break;
            }
            l->shorts += done + (unsigned)n < len;
        }
        if (done < len && done > 0 && ftruncate(fd[0], at) != 0) {
            fault("a part of a record stays", path, l->step, done);
        }
        at += done == len ? len : 0;
        for (rc = -1; k == 0 && rc != 0 && !all->stop;) {
            t = now();
            rc = fsync(fd[0]);
            took(t, &l->worst);
            if (rc != 0) {
                l->failed++;
                l->error = errno;
            }
        }
        l->there[l->step] = done == len;
        l->step++;
        if (at >= TURN) {
            read_log(v, "-");
            if (ftruncate(fd[0], 0) == 0) {
                at = 0;
                l->first = l->step;
            }
        }
        usleep((useconds_t)gap);
    }
    fflush(stdout);
    _exit(faults != 0);
}

/* The number in the file `name` of volume `v`, whose record must be whole. */
static unsigned read_name(int v, const char *name, const char *when)
{
    char path[64];
    struct head h;
    unsigned len;
    ssize_t n;
    int fd;

    snprintf(path, sizeof(path), "%s/%s", places[v], name);
    fd = open(path, O_RDONLY);
    n = read(fd, got, sizeof(got));
    close(fd);
    if (n < (ssize_t)sizeof(h)) {
        fault("the renamed file has no record", when, (unsigned long)n, (unsigned long)errno);
        return 0;
    }
    memcpy(&h, got, sizeof(h));
    len = make(record, 100u + (unsigned)v, h.step);
    if (n != (ssize_t)len || memcmp(got, record, len) != 0) {
        fault("the renamed file is not whole", when, h.step, (unsigned long)n);
    }
    return h.step;
}

static void write_names(int v)
{
    struct names *s = &all->names[v];
    char made[64], last[64], path[64];
    unsigned step = 0, len;
    int fd, map, bad, *page;
    char *p;
    double t;

    snprintf(made, sizeof(made), "%s/new", places[v]);
    snprintf(last, sizeof(last), "%s/last", places[v]);
    snprintf(path, sizeof(path), "%s/map", places[v]);
    map = open(path, O_RDWR | O_CREAT, 0644);
    if (ftruncate(map, PAGES * 4096) != 0) {
        perror("ALL map");
    }
    p = mmap(NULL, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, map, 0);
    while (!all->stop) {
        step++;
        len = make(record, 100u + (unsigned)v, step);
        t = now();
        bad = 1;
        fd = open(made, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (fd >= 0) {
            bad = write(fd, record, len) != (ssize_t)len || fsync(fd) != 0;
        }
        if (!bad) {
            s->wanted = step;
            bad = rename(made, last) != 0;
        }
        if (bad) {
            s->failed++;
            s->error = errno;
            if (fd >= 0) {
                unlink(made);
            }
        } else {
            s->renamed = step;
        }
        close(fd);
        took(t, &s->worst);
        page = (int *)(p + (size_t)(step % PAGES) * 4096);
        for (len = 0; len < 1024; len++) {
            page[len] = (int)step;
        }
        t = now();
        if (msync(page, 4096, MS_SYNC) == 0) {
            s->page[step % PAGES] = step;
        } else {
            s->failed++;
            s->error = errno;
        }
        took(t, &s->worst);
        s->steps++;
        usleep((useconds_t)gap);
    }
    _exit(0);
}

static void read_names(int v, const char *when)
{
    struct names *s = &all->names[v];
    char path[64];
    int page[1024], fd, i, k, n = 0;
    unsigned step;

    if (s->renamed) {
        step = read_name(v, "last", when);
        if (step != s->renamed && step != s->wanted) {
            fault("the renamed file is an older one", when, step, s->renamed);
        }
    }
    snprintf(path, sizeof(path), "%s/map", places[v]);
    fd = open(path, O_RDONLY);
    for (i = 0; i < PAGES; i++) {
        if (pread(fd, page, sizeof(page), i * 4096) != sizeof(page)) {
            fault("a page of the mapped file cannot be read", when, (unsigned long)i, (unsigned long)errno);
            continue;
        }
        for (k = 1; k < 1024 && page[k] == page[0]; k++) {
        }
        if (k < 1024 || (unsigned)page[0] < s->page[i]) {
            fault("a page of the mapped file is old or mixed", when, (unsigned long)page[0], s->page[i]);
        }
        n++;
    }
    close(fd);
    printf("ALL %s: %s: %lu steps, the last name is %u of %u, %d pages read\n", when, places[v], s->steps,
           s->renamed ? step : 0, s->renamed, n);
}

/* Move LARGE bytes at `p` to or from the file by one call, a vector of three
 * with `vector`, and go on to the end when it is short, which `*shorts` counts:
 * 0, or -1 for an error. */
static int move(int fd, char *p, int out, int vector, volatile unsigned long *shorts)
{
    struct iovec v[3] = { { p, 100000 }, { p + 100000, 7 }, { p + 100007, LARGE - 100007 } };
    size_t done;
    ssize_t n;

    if (vector) {
        n = out ? pwritev(fd, v, 3, 0) : preadv(fd, v, 3, 0);
    } else {
        n = out ? pwrite(fd, p, LARGE, 0) : pread(fd, p, LARGE, 0);
    }
    *shorts += n >= 0 && n < LARGE;
    for (done = n > 0 ? (size_t)n : 0; n > 0 && done < LARGE; done += (size_t)n) {
        n = out ? pwrite(fd, p + done, LARGE - done, (off_t)done) : pread(fd, p + done, LARGE - done, (off_t)done);
        n = n < 0 ? 0 : n;
    }
    return done == LARGE ? 0 : -1;
}

static void write_parts(int v)
{
    struct parts *s = &all->parts[v];
    static int bytes[LARGE / sizeof(int)], back[LARGE / sizeof(int)];
    char path[64];
    int fd, i;
    double t;

    snprintf(path, sizeof(path), "%s/parts", places[v]);
    fd = open(path, O_RDWR | O_CREAT, 0644);
    while (!all->stop) {
        for (i = 0; i < (int)(LARGE / sizeof(int)); i++) {
            bytes[i] = (int)s->steps * 1000003 + i;
        }
        t = now();
        if (move(fd, (char *)bytes, 1, s->steps % 2, &s->wrote) != 0 || fdatasync(fd) != 0) {
            s->failed++;
            s->error = errno;
        } else {
            posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
            if (move(fd, (char *)back, 0, s->steps % 2, &s->had) != 0) {
                s->failed++;
                s->error = errno;
            } else if (memcmp(bytes, back, LARGE) != 0) {
                fault("bytes read back differ", path, s->steps, 0);
            }
        }
        took(t, &s->worst);
        s->steps++;
        usleep((useconds_t)gap);
    }
    _exit(faults != 0);
}

/* The two ends of `way`. */
static int ends(int way, int fd[2])
{
    struct sockaddr_in at = { AF_INET };
    socklen_t n = sizeof(at);
    int s;

    if (way != TCP) {
        return way == PIPE ? pipe(fd) : socketpair(AF_UNIX, SOCK_STREAM, 0, fd);
    }
    at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    s = socket(AF_INET, SOCK_STREAM, 0);
    fd[1] = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(s, (struct sockaddr *)&at, n) != 0 || listen(s, 1) != 0 ||
        getsockname(s, (struct sockaddr *)&at, &n) != 0 || connect(fd[1], (struct sockaddr *)&at, n) != 0) {
        return -1;
    }
    fd[0] = accept(s, NULL, NULL);
    close(s);
    return fd[0] < 0 ? -1 : 0;
}

/* Read what the other end sends until it closes: each record's bytes follow
 * those of the one before it. */
static void see(struct sends *s, int way, int fd)
{
    unsigned len, have, step;
    ssize_t n = 1;

    for (step = 0; n > 0; step++) {
        len = make(record, 200u + (unsigned)way, step);
        for (have = 0; have < len; have += (unsigned)n) {
            n = read(fd, got + have, len - have);
            if (n < 0 && errno == ENOMEM) {
                s->failed++;
                s->error = errno;
                n = 0;
                continue;
            }
            if (n <= 0) {
                break;
            }
        }
        if (n > 0 && memcmp(got, record, len) != 0) {
            s->wrong++;
            break;
        }
        s->seen += n > 0;
    }
    _exit(0);
}

static void write_sends(int way)
{
    struct sends *s = &all->sends[way];
    unsigned len, done, step;
    ssize_t n;
    int fd[2];
    pid_t pid;
    double t;

    if (ends(way, fd) != 0) {
        perror("ALL ends");
        _exit(1);
    }
    pid = fork();
    if (pid == 0) {
        close(fd[1]);
        see(s, way, fd[0]);
    }
    close(fd[0]);
    for (step = 0; !all->stop; step++) {
        len = make(record, 200u + (unsigned)way, step);
        for (done = 0; done < len; done += (unsigned)n) { /* a refused piece is sent again */
            t = now();
            n = write(fd[1], record + done, len - done);
            took(t, &s->worst);
            if (n < 0) {
                s->failed++;
                s->error = errno;
                n = 0;
                if (errno == EPIPE || errno == ECONNRESET) {
                    _exit(1);
                }
            }
        }
        s->sent++;
        usleep((useconds_t)gap);
    }
    close(fd[1]);
    waitpid(pid, NULL, 0);
    _exit(0);
}

/* Start `prog` as the first process of a PID namespace, with its own mounts. */
static pid_t start(const char *prog)
{
    char path[64];
    char *argv[] = { path, NULL }, *env[] = { NULL };
    pid_t pid = fork();
    int st;

    if (pid != 0) {
        return pid;
    }
    snprintf(path, sizeof(path), "/sbin/%s", prog);
    if (unshare(CLONE_NEWNS | CLONE_NEWPID) != 0) {
        perror("ALL unshare");
        _exit(1);
    }
    pid = fork();
    if (pid == 0) {
        umount2("/proc", MNT_DETACH);
        execve(path, argv, env);
        perror(path);
        _exit(1);
    }
    waitpid(pid, &st, 0);
    _exit(WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));
}

/* Print what the kernel's log says at the level of a warning or above. */
static void kernel_says(void)
{
    static char text[8192];
    ssize_t n;
    char *p;
    int fd = open("/dev/kmsg", O_RDONLY);

    mlockall(MCL_CURRENT);
    for (;;) {
        n = read(fd, text, sizeof(text) - 1);
        if (n <= 0) {
            if (n < 0 && errno == EPIPE) {
                printf("KERNEL: records were lost before they were read\n");
                continue;
            }
            usleep(10000);
            continue;
        }
        text[n] = 0;
        p = strchr(text, ';');
        if (p && (atoi(text) & 7) <= 4) {
            p[1 + strcspn(p + 1, "\n")] = 0;
            printf("KERNEL %d: %s\n", atoi(text) & 7, p + 1);
            fflush(stdout);
        }
    }
}

static int copy(const char *from, const char *to)
{
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0644), bad;
    ssize_t n = 0;

    while (in >= 0 && out >= 0 && (n = read(in, block, sizeof(block))) > 0 && write(out, block, (size_t)n) == n) {
    }
    bad = in < 0 || out < 0 || n != 0 || fsync(out) != 0;
    if (bad) {
        printf("ALL copy %s: %s\n", from, strerror(errno));
    }
    close(in);
    close(out);
    return bad;
}

/* Mount the volumes, the second by a loop device. */
static int attach(void)
{
    int fd, img, i;

    if (mount("/dev/disk2", "/w/disk", "ext4", 0, NULL) != 0) {
        perror("ALL mount of the disk");
        return -1;
    }
    if (access("/w/mem/image", F_OK) != 0 && copy("/w/disk/small.ext2", "/w/mem/image") != 0) {
        return -1;
    }
    fd = open("/dev/loop0", O_RDWR);
    img = open("/w/mem/image", O_RDWR);
    if (ioctl(fd, LOOP_SET_FD, img) != 0) {
        perror("ALL loop device");
        return -1;
    }
    close(img);
    i = mount("/dev/loop0", "/w/loop", "ext2", 0, NULL);
    if (i != 0) {
        perror("ALL mount of the loop device");
    }
    close(fd);
    return i;
}

static void detach(void)
{
    int fd, i;

    if (umount("/w/loop") != 0) {
        fault("umount of the loop device", "/w/loop", (unsigned long)errno, 0);
    }
    fd = open("/dev/loop0", O_RDWR);
    for (i = 0; ioctl(fd, LOOP_CLR_FD, 0) != 0 && i < 100; i++) {
        usleep(10000);
    }
    close(fd);
    if (i == 100) {
        fault("the loop device stays", "/dev/loop0", (unsigned long)errno, 0);
    }
}

static void unwritten(const char *who, unsigned long n, unsigned long failed, int error, double worst)
{
    printf("ALL %s: %lu steps, %lu failed%s%s, longest %.2f s\n", who, n, failed, failed ? ", last: " : "",
           failed ? strerror(error) : "", worst);
}

int main(void)
{
    static char list[256];
    char *names[16], *p;
    pid_t pids[16], writers[3 * VOLUMES + WAYS], log, pid;
    int n = 0, w = 0, left, i, st, fd, after, whole;
    double began;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mkdir("/w", 0755);
    mkdir("/w/disk", 0755);
    mkdir("/w/loop", 0755);
    mkdir("/w/mem", 0755);
    mkdir("/w/big", 0755);
    if (access("/proc/cmdline", R_OK) != 0) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    fd = open("/proc/cmdline", O_RDONLY);
    (void)!read(fd, cmd, sizeof(cmd) - 1);
    close(fd);
    p = strstr(cmd, "a.gap=");
    gap = p ? atoi(p + 6) : 0;
    p = strstr(cmd, "a.progs=");
    snprintf(list, sizeof(list), "%s", p ? p + 8 : "call,net,mem,other,ring");
    list[strcspn(list, " \n")] = 0;
    for (p = strtok(list, ","); p && n < 16; p = strtok(NULL, ",")) {
        names[n++] = p;
    }
    after = strstr(cmd, "a.how=after") != NULL;
    all = mmap(NULL, sizeof(*all), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (after) { /* there is no memory to be had, and nobody may be ended */
        fd = open("/proc/self/oom_score_adj", O_WRONLY);
        (void)!write(fd, "-1000", 5);
        close(fd);
    }
    log = fork();
    if (log == 0) {
        kernel_says();
    }
    if (mount("/dev/disk0", "/w/big", "ext2", 0, NULL) != 0 || mount("tmpfs", "/w/mem", "tmpfs", 0, NULL) != 0) {
        perror("ALL mounts");
    }
    whole = attach() == 0;
    printf("ALL memory %ld MiB, volumes %s\n", field("/proc/meminfo", "MemTotal") / 1024,
           whole ? "mounted" : "NOT mounted");
    for (i = 0; i < VOLUMES * whole; i++) {
        writers[w++] = fork();
        if (writers[w - 1] == 0) {
            write_log(i);
        }
        writers[w++] = fork();
        if (writers[w - 1] == 0) {
            write_names(i);
        }
        writers[w++] = fork();
        if (writers[w - 1] == 0) {
            write_parts(i);
        }
    }
    for (i = 0; i < WAYS; i++) {
        writers[w++] = fork();
        if (writers[w - 1] == 0) {
            write_sends(i);
        }
    }
    began = now();
    for (i = 0; i < n; i++) {
        pids[i] = start(names[i]);
        if (after) {
            waitpid(pids[i], &st, 0);
            printf("ALL %s ended with %#x at %.1f s\n", names[i], st, now() - began);
        }
    }
    for (left = after ? 0 : n; left > 0;) { /* writers do not end before they are told */
        pid = wait(&st);
        for (i = 0; i < n && pid != pids[i]; i++) {
        }
        if (i < n) {
            printf("ALL %s ended with %#x at %.1f s\n", names[i], st, now() - began);
            left--;
        }
        for (i = 0; i < w && pid != writers[i]; i++) {
        }
        if (i < w) {
            fault("a writer ended too early", "status", (unsigned long)i, (unsigned long)st);
        }
    }
    all->stop = 1;
    for (i = 0; i < w; i++) {
        if (waitpid(writers[i], &st, 0) > 0 && st != 0) {
            fault("a writer ended", "status", (unsigned long)i, (unsigned long)st);
        }
    }
    for (i = 0; i < VOLUMES * whole; i++) {
        unwritten(i == DISK ? "log on the disk" : "log on the loop device", all->log[i].step, all->log[i].failed,
                  all->log[i].error, all->log[i].worst);
        unwritten(i == DISK ? "names on the disk" : "names on the loop device", all->names[i].steps,
                  all->names[i].failed, all->names[i].error, all->names[i].worst);
        unwritten(i == DISK ? "parts on the disk" : "parts on the loop device", all->parts[i].steps,
                  all->parts[i].failed, all->parts[i].error, all->parts[i].worst);
        read_log(i, "at the end");
        read_names(i, "at the end");
    }
    for (i = 0; i < VOLUMES * whole; i++) {
        printf("ALL %s: %lu short writes and %lu short reads of parts, %lu short of the log\n", places[i],
               all->parts[i].wrote, all->parts[i].had, all->log[i].shorts);
    }
    for (i = 0; i < WAYS; i++) {
        unwritten(ways[i], all->sends[i].sent, all->sends[i].failed, all->sends[i].error, all->sends[i].worst);
        if (all->sends[i].sent != all->sends[i].seen || all->sends[i].wrong) {
            fault("records sent and seen", ways[i], all->sends[i].sent, all->sends[i].seen);
        }
    }
    if (whole) {
        detach();
        if (umount("/w/disk") != 0) {
            fault("umount", "/w/disk", (unsigned long)errno, 0);
        }
        whole = attach() == 0;
        if (!whole) {
            fault("the volumes cannot be mounted again", "/w", 0, 0);
        }
        for (i = 0; i < VOLUMES * whole; i++) {
            read_log(i, "mounted again");
            read_names(i, "mounted again");
        }
        detach();
        copy("/w/mem/image", "/w/disk/after.ext2");
        if (umount("/w/disk") != 0) {
            fault("umount", "/w/disk", (unsigned long)errno, 0);
        }
    }
    st = (int)field("/proc/vmstat", "oom_kill");
    if (st != 0) {
        fault("processes were ended for memory", "oom_kill", (unsigned long)st, 0);
    }
    usleep(200000); /* for the reader of the kernel's log */
    printf("ALL end, %d faults\n", faults);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
