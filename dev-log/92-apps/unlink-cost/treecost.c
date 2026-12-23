/*
 * treecost.c: a root's init that times making and removing a tree like the one
 * Steam's container program copies at each start, on Rach2 or on Linux.
 *
 * It mounts the first disk at /mnt, on Linux with the ext4 driver and after the
 * modules that /mods/list names, makes a source tree of 6,602 files, 1,252
 * directories and 1,528 symbolic links below a path as deep as Steam's, and
 * then runs the cases below, each a number of rounds. One thread makes every
 * call. The words of the kernel's line choose the work:
 *
 *   tc.rounds=N    rounds of each case, 5 unless given
 *   tc.cases=ABC   the cases, `sud` unless given:
 *                  s  copy with hard links, sync, remove
 *                  u  copy with hard links, remove one library, remove the rest
 *                  d  make the files anew, sync, remove, each its last name
 *   tc.profile=1   sample the kernel while the calls run, and print where the
 *                  samples fell
 *   tc.tmpfs=1     work in a tmpfs
 *
 * For each round it prints a line per kind of call: the case, the kind, the
 * calls, their time in microseconds, the longest, and for each stage its wall
 * time and the disk's writes and flushes. The machine powers off at the end.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/perf_event.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define BASE    "/mnt/home/user/.local/share/Steam/steamrt64/pv-runtime/steam-runtime-steamrt"
#define PROFILE "/sys/kernel/debug/bkl/profile"
#define ENTRIES 16384
#define FRAMES  8

/* The tree: every entry's path below its top, a directory before its names. */
static struct entry {
    char type; /* 'd', 'f' or 'l' */
    char path[95];
} tree[ENTRIES];
static int entries;

enum { MKDIR, LINK, SYMLINK, CREATE, UNLINK, RMDIR, LIST, KINDS };
static const char *const kind_names[KINDS] = {"mkdir",  "link",  "symlink", "create",
                                              "unlink", "rmdir", "list"};
static struct {
    long n;
    double us, max;
} kinds[KINDS];

static int on_linux, profiling;

/** The monotonic clock in microseconds. */
static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

/** Print what failed, and power off. */
static void die(const char *what)
{
    printf("treecost: %s: %s\n", what, strerror(errno));
    fflush(stdout);
    sleep(1);
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Charge one call of `kind` that began at `from`, and end the program when it
 * returned an error. */
static void charge(int kind, double from, int rc)
{
    double us = now() - from;

    if (rc < 0) {
        die(kind_names[kind]);
    }
    kinds[kind].n++;
    kinds[kind].us += us;
    if (us > kinds[kind].max) {
        kinds[kind].max = us;
    }
}

/** Add an entry of `type` to the tree. */
static void add(char type, const char *format, int a, int b)
{
    struct entry *e = &tree[entries++];

    e->type = type;
    snprintf(e->path, sizeof(e->path), format, a, b);
}

/** Lay the tree out: two directories of libraries with most of the names, one
 * of programs, and many small ones. */
static void lay_out(void)
{
    int i, k;

    add('d', "usr", 0, 0);
    add('d', "usr/lib", 0, 0);
    add('d', "usr/bin", 0, 0);
    add('d', "usr/share", 0, 0);
    for (k = 0; k < 2; k++) {
        add('d', k ? "usr/lib/i386-linux-gnu" : "usr/lib/x86_64-linux-gnu", 0, 0);
        for (i = 0; i < 1700; i++) {
            add('f', k ? "usr/lib/i386-linux-gnu/libsample-%04d.so.%d.1.0"
                       : "usr/lib/x86_64-linux-gnu/libsample-%04d.so.%d.1.0",
                i, i % 10);
            if (i % 5 < 2) {
                add('l', k ? "usr/lib/i386-linux-gnu/libsample-%04d.so.%d"
                           : "usr/lib/x86_64-linux-gnu/libsample-%04d.so.%d",
                    i, i % 10);
            }
        }
    }
    for (i = 0; i < 500; i++) {
        add('f', "usr/bin/program-%03d", i, 0);
    }
    for (i = 0; i < 1246; i++) {
        add('d', i % 4 ? "usr/share/package-%03d/part-%d" : "usr/share/package-%03d", i / 4, i % 4);
        for (k = 0; k < (i < 1216 ? 2 : 9); k++) {
            add('f', "usr/share/package-%03d/part-%d", i / 4, i % 4);
            snprintf(tree[entries - 1].path, sizeof(tree[0].path),
                     i % 4 ? "usr/share/package-%03d/part-%d/file-%d.txt"
                           : "usr/share/package-%03d/file-%d-%d.txt",
                     i / 4, i % 4, k);
        }
        if (i < 168) {
            add('l', i % 4 ? "usr/share/package-%03d/part-%d/current" : "usr/share/package-%03d/current",
                i / 4, i % 4);
        }
    }
}

/** Make the tree below `top`: with the files of `from` linked there, or, for
 * NULL, new ones of 100 bytes. */
static void make(const char *top, const char *from)
{
    static const char text[100];
    char path[512], source[512];
    double t;
    int i, fd, rc;

    t = now();
    charge(MKDIR, t, mkdir(top, 0755));
    for (i = 0; i < entries; i++) {
        snprintf(path, sizeof(path), "%s/%s", top, tree[i].path);
        if (tree[i].type == 'd') {
            t = now();
            charge(MKDIR, t, mkdir(path, 0755));
        } else if (tree[i].type == 'l') {
            t = now();
            charge(SYMLINK, t, symlink("libsample.so.1.0", path));
        } else if (from) {
            snprintf(source, sizeof(source), "%s/%s", from, tree[i].path);
            t = now();
            charge(LINK, t, link(source, path));
        } else {
            t = now();
            fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0644);
            charge(CREATE, t, fd);
            rc = write(fd, text, sizeof(text)) == sizeof(text) ? close(fd) : -1;
            if (rc != 0) {
                die("write");
            }
        }
    }
}

/** Remove the directory `name` of `at` with all below it, names in the order
 * the directory lists them. */
static void clear(int at, const char *name)
{
    int fd = openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    DIR *d = fd < 0 ? NULL : fdopendir(fd);
    struct dirent *e;
    double t;

    if (!d) {
        die(name);
    }
    for (;;) {
        t = now();
        e = readdir(d);
        charge(LIST, t, 0);
        if (!e) {
            break;
        }
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        if (e->d_type == DT_DIR) {
            clear(fd, e->d_name);
        } else {
            t = now();
            charge(UNLINK, t, unlinkat(fd, e->d_name, 0));
        }
    }
    closedir(d);
    t = now();
    charge(RMDIR, t, unlinkat(at, name, AT_REMOVEDIR));
}

/** The first disk's writes and flushes so far, on Rach2 the flushes of every
 * disk, which /proc/disk counts and diskstats does not. */
static void disk_counts(unsigned long *writes, unsigned long *flushes)
{
    char line[512], name[64];
    unsigned long f[17];
    FILE *in = fopen("/proc/diskstats", "r");

    *writes = *flushes = 0;
    while (in && fgets(line, sizeof(line), in)) {
        memset(f, 0, sizeof(f));
        if (sscanf(line,
                   "%*u %*u %63s %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu",
                   name, &f[0], &f[1], &f[2], &f[3], &f[4], &f[5], &f[6], &f[7], &f[8], &f[9], &f[10],
                   &f[11], &f[12], &f[13], &f[14], &f[15], &f[16]) > 5 &&
            (strcmp(name, "vda") == 0 || strcmp(name, "sda") == 0 || strcmp(name, "disk0") == 0)) {
            *writes = f[4];
            *flushes = f[15];
        }
    }
    if (in) {
        fclose(in);
    }
    in = on_linux ? NULL : fopen("/proc/disk", "r");
    while (in && fgets(line, sizeof(line), in)) {
        sscanf(line, "disk-flushes %lu", flushes);
    }
    if (in) {
        fclose(in);
    }
}

/* Linux's samples: a ring of the thread's own kernel time, by perf_event. */
#define RING 1024
static struct perf_event_mmap_page *ring;
static int ring_fd = -1;
static struct sample {
    unsigned long pc[FRAMES];
    long n;
} samples[65536];
static int nsamples;
static struct symbol {
    unsigned long at;
    char name[48];
} *symbols;
static size_t nsymbols;

/** Order two symbols by address, for qsort. */
static int by_address(const void *a, const void *b)
{
    unsigned long x = ((const struct symbol *)a)->at, y = ((const struct symbol *)b)->at;

    return x < y ? -1 : x > y;
}

/** Order two samples by falling count, for qsort. */
static int by_count(const void *a, const void *b)
{
    long x = ((const struct sample *)a)->n, y = ((const struct sample *)b)->n;

    return x > y ? -1 : x < y;
}

/** The name of the function around `pc`. */
static const char *name_of(unsigned long pc)
{
    size_t low = 0, high = nsymbols;

    while (low < high) {
        size_t mid = (low + high) / 2;

        if (symbols[mid].at <= pc) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low ? symbols[low - 1].name : "?";
}

/** Move the ring's samples to the table. */
static void ring_drain(void)
{
    size_t page = 4096, size = RING * page, i;
    const char *data = (const char *)ring + page;
    uint64_t head, tail, rec[128];

    if (!ring) {
        return;
    }
    head = __atomic_load_n(&ring->data_head, __ATOMIC_ACQUIRE);
    for (tail = ring->data_tail; tail < head;) {
        struct perf_event_header h;
        struct sample s = {{0}, 1};
        int depth = 0, k;

        memcpy(&h, data + tail % size, sizeof(h));
        for (i = 0; i < h.size && i < sizeof(rec); i += 8) {
            memcpy((char *)rec + i, data + (tail + i) % size, 8);
        }
        tail += h.size;
        if (h.type != PERF_RECORD_SAMPLE) {
            continue;
        }
        for (i = 0; i < rec[1] && depth < FRAMES; i++) {
            if (rec[2 + i] < PERF_CONTEXT_MAX) {
                s.pc[depth++] = (unsigned long)rec[2 + i];
            }
        }
        for (k = 0; k < nsamples && memcmp(samples[k].pc, s.pc, sizeof(s.pc)) != 0; k++) {
        }
        if (k < nsamples) {
            samples[k].n++;
        } else if (nsamples < 65536) {
            samples[nsamples++] = s;
        }
    }
    __atomic_store_n(&ring->data_tail, tail, __ATOMIC_RELEASE);
}

/** Start the samples. */
static void profile_start(void)
{
    struct perf_event_attr a;
    char word[32];
    int fd;

    if (!profiling) {
        return;
    }
    if (!on_linux) {
        fd = open(PROFILE, O_WRONLY);
        snprintf(word, sizeof(word), "kernel %d", (int)getpid());
        if (fd < 0 || write(fd, word, strlen(word)) < 0) {
            die(PROFILE);
        }
        close(fd);
        return;
    }
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.type = PERF_TYPE_SOFTWARE;
    a.config = PERF_COUNT_SW_CPU_CLOCK;
    a.sample_period = 100000;
    a.sample_type = PERF_SAMPLE_CALLCHAIN;
    a.exclude_user = 1;
    a.exclude_callchain_user = 1;
    ring_fd = (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
    ring = ring_fd < 0 ? MAP_FAILED
                       : mmap(NULL, (RING + 1) * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd, 0);
    if (ring == MAP_FAILED) {
        die("perf_event_open");
    }
}

/** Print the samples: on Rach2 the kernel's own table, whose addresses the host
 * resolves, and on Linux each chain with its functions' names. */
static void profile_print(void)
{
    static char buf[1 << 16];
    char line[256], type;
    size_t room = 1 << 18;
    unsigned long at;
    FILE *in;
    ssize_t got;
    int fd, i, k;

    if (!profiling) {
        return;
    }
    puts("profile: begin");
    fflush(stdout);
    if (!on_linux) {
        fd = open(PROFILE, O_RDONLY);
        while (fd >= 0 && (got = read(fd, buf, sizeof(buf))) > 0) {
            fwrite(buf, 1, (size_t)got, stdout);
        }
    } else {
        symbols = malloc(room * sizeof(*symbols));
        in = fopen("/proc/kallsyms", "r");
        while (in && symbols && nsymbols < room && fgets(line, sizeof(line), in)) {
            if (sscanf(line, "%lx %c %47s", &at, &type, symbols[nsymbols].name) == 3) {
                symbols[nsymbols++].at = at;
            }
        }
        qsort(symbols, nsymbols, sizeof(*symbols), by_address);
        qsort(samples, (size_t)nsamples, sizeof(samples[0]), by_count);
        for (i = 0; i < nsamples; i++) {
            printf("chain %ld", samples[i].n);
            for (k = 0; k < FRAMES && samples[i].pc[k]; k++) {
                printf(" %s", name_of(samples[i].pc[k]));
            }
            putchar('\n');
        }
    }
    puts("profile: end");
}

static struct {
    double wall;
    unsigned long writes, flushes;
    struct rusage use;
} stage;

/** Begin a stage. */
static void stage_begin(void)
{
    memset(kinds, 0, sizeof(kinds));
    disk_counts(&stage.writes, &stage.flushes);
    getrusage(RUSAGE_SELF, &stage.use);
    stage.wall = now();
}

/** End the stage `name` of round `round` in case `c`, and print its counts. */
static void stage_end(char c, int round, const char *name)
{
    double wall = now() - stage.wall;
    unsigned long writes, flushes;
    struct rusage use;
    int k;

    getrusage(RUSAGE_SELF, &use);
    disk_counts(&writes, &flushes);
    ring_drain();
    printf("stage %c %d %s wall %.0f system %.0f writes %lu flushes %lu\n", c, round, name, wall,
           (use.ru_stime.tv_sec - stage.use.ru_stime.tv_sec) * 1e6 +
               (double)(use.ru_stime.tv_usec - stage.use.ru_stime.tv_usec),
           writes - stage.writes, flushes - stage.flushes);
    for (k = 0; k < KINDS; k++) {
        if (kinds[k].n) {
            printf("calls %c %d %s %s n %ld us %.0f each %.2f max %.0f\n", c, round, name,
                   kind_names[k], kinds[k].n, kinds[k].us, kinds[k].us / kinds[k].n, kinds[k].max);
        }
    }
    fflush(stdout);
}

/** Run round `round` of case `c`. */
static void run(char c, int round)
{
    double t;

    sync();
    stage_begin();
    make(BASE "/var/tmp-A1B2C3", c == 'd' ? NULL : BASE "/source");
    stage_end(c, round, "make");
    if (c == 'u') {
        stage_begin();
        t = now();
        charge(UNLINK, t,
               unlink(BASE "/var/tmp-A1B2C3/usr/lib/x86_64-linux-gnu/libsample-0850.so.0.1.0"));
        stage_end(c, round, "first");
    } else {
        stage_begin();
        sync();
        stage_end(c, round, "sync");
    }
    stage_begin();
    clear(AT_FDCWD, BASE "/var/tmp-A1B2C3");
    stage_end(c, round, "remove");
}

/** Make every directory of BASE. */
static void make_base(void)
{
    char path[] = BASE;
    char *p;

    for (p = path + 5; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(path, 0755);
            *p = '/';
        }
    }
    if ((mkdir(BASE, 0755) != 0 && errno != EEXIST) || mkdir(BASE "/var", 0755) != 0) {
        die(BASE);
    }
}

/** Load the modules that /mods/list names, in its order. */
static void load_modules(void)
{
    char name[128], path[160];
    FILE *in = fopen("/mods/list", "r");
    int fd;

    while (in && fscanf(in, "%127s", name) == 1) {
        snprintf(path, sizeof(path), "/mods/%s", name);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0 || (syscall(SYS_finit_module, fd, "", 0) != 0 && errno != EEXIST)) {
            die(path);
        }
        close(fd);
    }
}

int main(void)
{
    static const char *const disks[] = {"/dev/disk0", "/dev/vda", "/dev/sda"};
    char line[1024] = "", cases[16] = "sud", *p;
    int rounds = 5, in_memory = 0, i, k, fd;
    ssize_t got;

    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    mkdir("/proc", 0555);
    if (access("/proc/cmdline", R_OK) != 0) {
        on_linux = 1;
        mkdir("/sys", 0555);
        mkdir("/dev", 0755);
        mount("proc", "/proc", "proc", 0, NULL);
        mount("sysfs", "/sys", "sysfs", 0, NULL);
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        fd = open("/dev/console", O_WRONLY);
        dup2(fd, 1);
        load_modules();
        for (i = 0; i < 100 && access("/dev/vda", F_OK) != 0 && access("/dev/sda", F_OK) != 0; i++) {
            usleep(50000);
        }
    }
    fd = open("/proc/cmdline", O_RDONLY);
    got = read(fd, line, sizeof(line) - 1);
    close(fd);
    line[got > 0 ? got : 0] = 0;
    for (p = strtok(line, " \n"); p; p = strtok(NULL, " \n")) {
        sscanf(p, "tc.rounds=%d", &rounds);
        sscanf(p, "tc.cases=%15s", cases);
        sscanf(p, "tc.profile=%d", &profiling);
        sscanf(p, "tc.tmpfs=%d", &in_memory);
    }
    mkdir("/mnt", 0755);
    if (in_memory) {
        if (mount("tmpfs", "/mnt", "tmpfs", 0, NULL) != 0) {
            die("tmpfs");
        }
    } else {
        for (i = 0; i < 3 && access(disks[i], F_OK) != 0; i++) {
        }
        if (i == 3 || mount(disks[i], "/mnt", on_linux ? "ext4" : "ext2", MS_RELATIME, NULL) != 0) {
            die("mount /mnt");
        }
    }
    lay_out();
    make_base();
    make(BASE "/source", NULL);
    sync();
    printf("treecost: %s: %d entries, %d rounds\n", on_linux ? "linux" : "rach2", entries, rounds);
    profile_start();
    for (k = 0; cases[k]; k++) {
        for (i = 0; i < rounds; i++) {
            run(cases[k], i);
        }
    }
    profile_print();
    puts("treecost: done");
    fflush(stdout);
    sync();
    umount("/mnt");
    reboot(RB_POWER_OFF);
    return 0;
}
