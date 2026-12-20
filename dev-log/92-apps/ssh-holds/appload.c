/* appload: a stand-in for one of case 1's programs in QEMU, a probe that
 * times a call taking the big lock every 10 ms, and the disk loads that
 * bring back the SSH probe's wait for a request slot (ssh-holds.md). */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#define PAGE 4096ul
#define MIB  1048576ul

/* One program's memory, which its threads share. */
static unsigned char *ro;   /* the file mapped shared and read-only */
static unsigned char *db;   /* the file mapped shared and written */
static unsigned char *heap; /* anonymous memory */
static unsigned long ro_pages, db_pages, heap_pages;
static volatile unsigned long touches;
static volatile int stop;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned long calls; /* a system call every `calls` touches, or none */
static int ro_fd = -1;

/** Say what failed, with errno's text, and exit 1. */
static void die(const char *what)
{
    fprintf(stderr, "appload: %s: %s\n", what, strerror(errno));
    exit(1);
}

/** Milliseconds of CLOCK_MONOTONIC. */
static double now_ms(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/** One step of xorshift64*. */
static uint64_t next(uint64_t *x)
{
    *x ^= *x >> 12;
    *x ^= *x << 25;
    *x ^= *x >> 27;
    return *x * 0x2545f4914f6cdd1dull;
}

/** Make `path` a file of `mib` MiB of bytes that compress poorly, unless it
 * has that size already, and map it shared, writable when `rw`. */
static unsigned char *map_file(const char *path, unsigned long mib, int rw)
{
    struct stat st;
    unsigned char *p;
    int fd = open(path, O_RDWR | O_CREAT, 0644);

    if (fd < 0 || fstat(fd, &st) != 0) {
        die(path);
    }
    if ((unsigned long)st.st_size != mib * MIB) {
        static uint64_t buf[MIB / 8];
        uint64_t x = (uint64_t)mib * 2654435761u + 1;
        unsigned long i, j;

        if (ftruncate(fd, 0) != 0) {
            die("ftruncate");
        }
        for (i = 0; i < mib; i++) {
            for (j = 0; j < MIB / 8; j++) {
                buf[j] = next(&x);
            }
            if (write(fd, buf, MIB) != (ssize_t)MIB) {
                die("write");
            }
        }
        fsync(fd);
    }
    p = mmap(NULL, mib * MIB, rw ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
        die("mmap");
    }
    close(fd);
    return p;
}

/**
 * One of the system calls a managed runtime's threads make, by turns: a read
 * of a part of a page of the file, a mapping of 64 KiB made, touched and
 * unmapped, as an allocator's, a page of the heap made read-only and
 * writable again, as a JIT's, and a yield. Returns a byte read, for the sum.
 */
static unsigned long call(uint64_t *x)
{
    uint64_t r = next(x);
    unsigned char b[512], *p;

    switch (r & 3) {
    case 0:
        if (pread(ro_fd, b, sizeof(b), (off_t)((r >> 8) % ro_pages * PAGE)) > 0) {
            return b[0];
        }
        return 0;
    case 1:
        p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p != MAP_FAILED) {
            p[0] = 1;
            p[32768] = 2;
            munmap(p, 65536);
        }
        return 0;
    case 2:
        p = heap + (r >> 8) % heap_pages * PAGE;
        mprotect(p, PAGE, PROT_READ);
        mprotect(p, PAGE, PROT_READ | PROT_WRITE);
        return 0;
    default:
        sched_yield();
        return 0;
    }
}

/**
 * A thread of the program: touch pages until `stop`, by turns a page among
 * the first fifth of the file (its hot part), any page of the file, a page
 * of the heap, read and written, and one in eight times a page of the
 * written file; between touches, a hash of a word and a take of the shared
 * lock, as a program's threads compute and meet.
 */
static void *worker(void *arg)
{
    uint64_t x = (uint64_t)(uintptr_t)arg * 0x9e3779b97f4a7c15ull + 7;
    unsigned long n = 0, sum = 0;

    while (!stop) {
        uint64_t r = next(&x);
        unsigned long i;
        int k;

        switch (r & 3) {
        case 0:
            sum += ro[(r >> 8) % (ro_pages / 5 + 1) * PAGE];
            break;
        case 1:
            sum += ro[(r >> 8) % ro_pages * PAGE];
            break;
        default:
            i = (r >> 8) % heap_pages * PAGE;
            heap[i] += 1;
            break;
        }
        if ((r & 0x70) == 0 && db_pages) {
            db[(r >> 20) % db_pages * PAGE + (r & 0xff8)] = (unsigned char)r;
        }
        for (k = 0; k < 200; k++) {
            sum = sum * 31 + (unsigned long)next(&x);
        }
        if (calls && n % calls == 0) {
            sum += call(&x);
        }
        if ((++n & 63) == 0) {
            pthread_mutex_lock(&lock);
            touches += 64;
            pthread_mutex_unlock(&lock);
        }
    }
    return (void *)sum;
}

/** Note the end of the program's time. */
static void on_alarm(int sig)
{
    (void)sig;
    stop = 1;
}

/**
 * app NAME DIR FILE DB HEAP THREADS SECONDS [segv] [calls=N]: map
 * DIR/NAME.ro, FILE MiB, read-only and DIR/NAME.db, DB MiB, writable, fill
 * HEAP MiB of anonymous memory, run THREADS threads for SECONDS, a system
 * call every N touches with `calls=N` (`call`), and exit, by SIGSEGV with
 * `segv`, as a program that crashes on its way out.
 */
static int cmd_app(int argc, char **argv)
{
    char path[512];
    pthread_t t[256];
    unsigned long i, threads;
    double t0;

    if (argc < 9) {
        return 2;
    }
    threads = strtoul(argv[7], NULL, 10);
    if (threads == 0 || threads > 256) {
        return 2;
    }
    snprintf(path, sizeof(path), "%s/%s.ro", argv[3], argv[2]);
    ro_pages = strtoul(argv[4], NULL, 10) * (MIB / PAGE);
    ro = map_file(path, ro_pages / (MIB / PAGE), 0);
    ro_fd = open(path, O_RDONLY);
    for (i = 9; i < (unsigned long)argc; i++) {
        if (strncmp(argv[i], "calls=", 6) == 0) {
            calls = strtoul(argv[i] + 6, NULL, 10);
        }
    }
    snprintf(path, sizeof(path), "%s/%s.db", argv[3], argv[2]);
    db_pages = strtoul(argv[5], NULL, 10) * (MIB / PAGE);
    if (db_pages) {
        db = map_file(path, db_pages / (MIB / PAGE), 1);
    }
    heap_pages = strtoul(argv[6], NULL, 10) * (MIB / PAGE);
    heap = mmap(NULL, heap_pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (heap == MAP_FAILED) {
        die("heap");
    }
    t0 = now_ms();
    for (i = 0; i < heap_pages; i++) {
        heap[i * PAGE] = (unsigned char)i;
        heap[i * PAGE + 2048] = (unsigned char)(i >> 8);
    }
    printf("appload: %s: ready in %.0f ms\n", argv[2], now_ms() - t0);
    fflush(stdout);
    signal(SIGALRM, on_alarm);
    alarm((unsigned)strtoul(argv[8], NULL, 10));
    for (i = 0; i < threads; i++) {
        if (pthread_create(&t[i], NULL, worker, (void *)(uintptr_t)(i + 1)) != 0) {
            die("pthread_create");
        }
    }
    while (!stop) {
        pause();
    }
    printf("appload: %s: %lu touches; exiting\n", argv[2], touches);
    fflush(stdout);
    for (i = 9; i < (unsigned long)argc; i++) {
        if (strcmp(argv[i], "segv") != 0) {
            continue;
        }
        signal(SIGSEGV, SIG_DFL);
        raise(SIGSEGV);
    }
    _exit(0);
}

/* What the readers of `herd` share: the files, one or one for each name in
 * a directory, and their sizes in pages. */
#define HERD_FILES 1024
static int herd_fd[HERD_FILES];
static unsigned long herd_pages[HERD_FILES];
static unsigned long herd_files;
static volatile unsigned long herd_reads;

/** A reader of `herd`: read a random page of its file until `stop`. Reader
 * N reads file N modulo the files' count. */
static void *reader(void *arg)
{
    uintptr_t id = (uintptr_t)arg;
    uint64_t x = (uint64_t)id * 0x9e3779b97f4a7c15ull + 11;
    unsigned long f = id % herd_files, n = 0;
    unsigned char b[PAGE];

    while (!stop) {
        uint64_t r = next(&x);

        if (pread(herd_fd[f], b, PAGE, (off_t)((r >> 8) % herd_pages[f] * PAGE)) == (ssize_t)PAGE) {
            n++;
        }
        if ((n & 15) == 0) {
            pthread_mutex_lock(&lock);
            herd_reads += 16;
            pthread_mutex_unlock(&lock);
        }
    }
    return NULL;
}

/** Drop the cached pages of each file of `paths`, `n` of them. */
static void drop(char **paths, int n)
{
    int i, fd;

    for (i = 0; i < n; i++) {
        fd = open(paths[i], O_RDONLY);
        if (fd >= 0) {
            posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
            close(fd);
        }
    }
}

/** Open `path` as the next of the herd's files. */
static void herd_open(const char *path)
{
    struct stat st;
    int fd = open(path, O_RDONLY);

    if (fd < 0 || fstat(fd, &st) != 0) {
        die(path);
    }
    if (!S_ISREG(st.st_mode) || st.st_size < (off_t)PAGE || herd_files == HERD_FILES) {
        close(fd);
        return;
    }
    herd_fd[herd_files] = fd;
    herd_pages[herd_files++] = (unsigned long)st.st_size / PAGE;
}

/**
 * herd PATH THREADS SECONDS [DROP...]: THREADS threads each read a random
 * page of a file, one page at a time, for SECONDS, the cached pages of the
 * files and of each DROP dropped every second (POSIX_FADV_DONTNEED), so
 * that nearly every read waits for the disk, as the threads of programs
 * whose pages reclaim took do, and a program run from a DROP is read from
 * the disk again, as the probe's programs were on the LENOVO. PATH is a
 * file, which every thread reads, or a directory, whose files the threads
 * read by turns. A file's readers take turns at the disk, since ext2 holds
 * the file's node across a read's transfer, so many files are many
 * programs' readers, as the threads of the programs were on the LENOVO.
 */
static int cmd_herd(int argc, char **argv)
{
    pthread_t t[1024];
    unsigned long i, threads, secs;
    struct dirent *e;
    struct stat st;
    char path[512];
    DIR *d;

    if (argc < 5) {
        return 2;
    }
    if (stat(argv[2], &st) != 0) {
        die(argv[2]);
    }
    if (S_ISDIR(st.st_mode)) {
        if (!(d = opendir(argv[2]))) {
            die(argv[2]);
        }
        while ((e = readdir(d))) {
            if (e->d_name[0] != '.') {
                snprintf(path, sizeof(path), "%s/%s", argv[2], e->d_name);
                herd_open(path);
            }
        }
        closedir(d);
    } else {
        herd_open(argv[2]);
    }
    threads = strtoul(argv[3], NULL, 10);
    secs = strtoul(argv[4], NULL, 10);
    if (threads == 0 || threads > 1024 || herd_files == 0) {
        return 2;
    }
    printf("herd: %lu readers of %lu files\n", threads, herd_files);
    fflush(stdout);
    for (i = 0; i < threads; i++) {
        if (pthread_create(&t[i], NULL, reader, (void *)(uintptr_t)(i + 1)) != 0) {
            die("pthread_create");
        }
    }
    for (i = 0; i < secs; i++) {
        unsigned long f;

        for (f = 0; f < herd_files; f++) {
            posix_fadvise(herd_fd[f], 0, 0, POSIX_FADV_DONTNEED);
        }
        drop(argv + 5, argc - 5);
        sleep(1);
        printf("herd: %lu s: %lu reads\n", i + 1, herd_reads);
        fflush(stdout);
    }
    stop = 1;
    for (i = 0; i < threads; i++) {
        pthread_join(t[i], NULL);
    }
    return 0;
}

/**
 * tick: call uname every 10 ms until killed, and print each wait from one
 * call's start to the next call's end that passed 50 ms, as `gap START LEN`
 * in milliseconds of CLOCK_MONOTONIC, and every 10 s the longest so far.
 */
static int cmd_tick(void)
{
    struct utsname u;
    double last = now_ms(), most = 0, said = last;
    struct timespec ten = {0, 10000000};

    while (!stop) {
        double t;

        nanosleep(&ten, NULL);
        uname(&u);
        t = now_ms();
        if (t - last - 10 > 50) {
            printf("gap %.0f %.0f\n", last, t - last - 10);
            fflush(stdout);
        }
        if (t - last - 10 > most) {
            most = t - last - 10;
        }
        if (t - said >= 10000) {
            printf("most %.0f %.0f\n", t, most);
            fflush(stdout);
            said = t;
        }
        last = t;
    }
    return 0;
}

/**
 * probe FILE MS SECONDS: every MS ms for SECONDS, drop a random page of FILE
 * from the cache and read it, timing the read, as a program whose page
 * reclaim took faults it back. Prints each read of 100 ms or more, and at
 * the end the count, the mean and the longest, in ms.
 */
static int cmd_probe(int argc, char **argv)
{
    unsigned char b[PAGE];
    uint64_t x = 0x5bd1e995u;
    unsigned long pages, n = 0, slow = 0, ms, secs;
    double t0, t, sum = 0, most = 0;
    struct timespec gap;
    struct stat st;
    int fd;

    if (argc != 5) {
        return 2;
    }
    fd = open(argv[2], O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0) {
        die(argv[2]);
    }
    pages = (unsigned long)st.st_size / PAGE;
    ms = strtoul(argv[3], NULL, 10);
    secs = strtoul(argv[4], NULL, 10);
    if (pages == 0 || ms == 0) {
        return 2;
    }
    gap.tv_sec = (time_t)(ms / 1000);
    gap.tv_nsec = (long)(ms % 1000) * 1000000;
    t0 = now_ms();
    while (now_ms() - t0 < secs * 1e3) {
        off_t at = (off_t)(next(&x) % pages * PAGE);
        double w;

        posix_fadvise(fd, at, PAGE, POSIX_FADV_DONTNEED);
        t = now_ms();
        if (pread(fd, b, PAGE, at) != (ssize_t)PAGE) {
            die("pread");
        }
        w = now_ms() - t;
        n++;
        sum += w;
        if (w > most) {
            most = w;
        }
        if (w >= 100) {
            slow++;
            printf("probe: %.0f ms: a read waited %.0f ms\n", t - t0, w);
            fflush(stdout);
        }
        nanosleep(&gap, NULL);
    }
    printf("probe: %lu reads, %lu of 100 ms or more, mean %.1f ms, longest %.0f ms\n", n, slow,
           n ? sum / n : 0, most);
    return 0;
}

/**
 * load FILE PAGES MS SECONDS: every MS ms for SECONDS, drop FILE from the
 * cache, map it and touch PAGES pages spread over it, timing the whole, as a
 * program started again after reclaim took its pages faults in its code.
 * Prints each load of 500 ms or more, and at the end the count, the mean and
 * the longest, in ms.
 */
static int cmd_load(int argc, char **argv)
{
    unsigned long pages, touch, i, n = 0, slow = 0, ms, secs, sum = 0;
    double t0, t, total = 0, most = 0;
    struct timespec gap;
    struct stat st;
    unsigned char *p;
    int fd;

    if (argc != 6) {
        return 2;
    }
    fd = open(argv[2], O_RDONLY);
    if (fd < 0 || fstat(fd, &st) != 0) {
        die(argv[2]);
    }
    pages = (unsigned long)st.st_size / PAGE;
    touch = strtoul(argv[3], NULL, 10);
    ms = strtoul(argv[4], NULL, 10);
    secs = strtoul(argv[5], NULL, 10);
    if (pages == 0 || touch == 0 || touch > pages || ms == 0) {
        return 2;
    }
    gap.tv_sec = (time_t)(ms / 1000);
    gap.tv_nsec = (long)(ms % 1000) * 1000000;
    t0 = now_ms();
    while (now_ms() - t0 < secs * 1e3) {
        double w;

        posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
        t = now_ms();
        p = mmap(NULL, pages * PAGE, PROT_READ, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            die("mmap");
        }
        for (i = 0; i < touch; i++) {
            sum += p[i * (pages / touch) * PAGE];
        }
        munmap(p, pages * PAGE);
        w = now_ms() - t;
        n++;
        total += w;
        if (w > most) {
            most = w;
        }
        if (w >= 500) {
            slow++;
            printf("load: %.0f ms: a load took %.0f ms\n", t - t0, w);
            fflush(stdout);
        }
        nanosleep(&gap, NULL);
    }
    printf("load: %lu loads of %lu pages, %lu of 500 ms or more, mean %.1f ms, longest %.0f ms (%lu)\n",
           n, touch, slow, n ? total / n : 0, most, sum & 1);
    return 0;
}

/** Run `fn` with `argv` in a child, and return the child's PID. */
static pid_t spawn(int (*fn)(int, char **), int argc, char **argv)
{
    pid_t pid = fork();

    if (pid == 0) {
        _exit(fn(argc, argv));
    }
    if (pid < 0) {
        die("fork");
    }
    return pid;
}

/**
 * boot DEV THREADS SECONDS: the whole run in a guest with no init, for the
 * kernel's debug shell to `exec`: mount the ext2 volume DEV at /data, which
 * holds `herd`, a file or a directory of them, `probe` and `load`, run
 * `herd` with THREADS readers, a
 * `probe` every 100 ms and a `load` of 64 pages every 500 ms beside it from
 * 2 s after its start to 2 s before its end, then print /proc/disk and power
 * the machine off. SECONDS is more than 4.
 */
static int cmd_boot(int argc, char **argv)
{
    char secs[16], less[16], *herd[] = {"appload", "herd", "/data/herd", argv[3], secs};
    char *probe[] = {"appload", "probe", "/data/probe", "100", less};
    char *load[] = {"appload", "load", "/data/load", "64", "500", less};
    char b[4096];
    pid_t a, c, d;
    ssize_t n;
    int fd;

    if (argc != 5) {
        return 2;
    }
    snprintf(secs, sizeof(secs), "%s", argv[4]);
    snprintf(less, sizeof(less), "%lu", strtoul(argv[4], NULL, 10) - 4);
    mkdir("/data", 0755);
    if (mount(argv[2], "/data", "ext2", 0, NULL) != 0) {
        die("mount");
    }
    printf("boot: herd of %s readers for %s s\n", argv[3], secs);
    fflush(stdout);
    a = spawn(cmd_herd, 5, herd);
    sleep(2);
    c = spawn(cmd_probe, 5, probe);
    d = spawn(cmd_load, 6, load);
    waitpid(c, NULL, 0);
    waitpid(d, NULL, 0);
    waitpid(a, NULL, 0);
    fd = open("/proc/disk", O_RDONLY);
    while (fd >= 0 && (n = read(fd, b, sizeof(b))) > 0) {
        fwrite(b, 1, (size_t)n, stdout);
    }
    printf("boot: done\n");
    fflush(stdout);
    umount("/data");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}

/* What the readers of a dead device (`cmd_dead`) found. */
static volatile unsigned long dead_eio, dead_other;
static volatile double dead_most;
static const char *dead_path;

/** A reader of a dead device: one read of a page at its own offset, timed;
 * the result goes to the counts. */
static void *dead_reader(void *arg)
{
    unsigned char b[PAGE];
    double t = now_ms(), w;
    ssize_t n;
    int fd = open(dead_path, O_RDONLY);

    if (fd < 0) {
        die(dead_path);
    }
    n = pread(fd, b, PAGE, (off_t)((uintptr_t)arg * 64 * PAGE));
    w = now_ms() - t;
    pthread_mutex_lock(&lock);
    if (n < 0 && errno == EIO) {
        dead_eio++;
    } else {
        dead_other++;
    }
    if (w > dead_most) {
        dead_most = w;
    }
    pthread_mutex_unlock(&lock);
    close(fd);
    return NULL;
}

/**
 * dead DEV GOOD THREADS SECONDS: mount the ext2 volume GOOD at /data and run
 * `herd` on its `herd` with 100 readers for SECONDS; 2 s in, start THREADS
 * readers of one page each of DEV, a partition on a device that never
 * answers (`rach2.blockdead=P`), and print, as they return, how many got
 * EIO and the longest wait; then power the machine off. Every reader must
 * return with EIO once the device's requests pass their deadlines, while
 * the herd goes on.
 */
static int cmd_dead(int argc, char **argv)
{
    char *herd[] = {"appload", "herd", "/data/herd", "100", argv[5]};
    pthread_t t[1024];
    unsigned long i, threads;
    pid_t a;

    if (argc != 6) {
        return 2;
    }
    dead_path = argv[2];
    threads = strtoul(argv[4], NULL, 10);
    if (threads == 0 || threads > 1024) {
        return 2;
    }
    mkdir("/data", 0755);
    if (mount(argv[3], "/data", "ext2", 0, NULL) != 0) {
        die("mount");
    }
    a = spawn(cmd_herd, 5, herd);
    sleep(2);
    for (i = 0; i < threads; i++) {
        if (pthread_create(&t[i], NULL, dead_reader, (void *)(uintptr_t)i) != 0) {
            die("pthread_create");
        }
    }
    for (i = 0; i < threads; i++) {
        pthread_join(t[i], NULL);
    }
    printf("dead: %lu readers: %lu EIO, %lu other, longest %.0f ms\n", threads, dead_eio,
           dead_other, dead_most);
    fflush(stdout);
    waitpid(a, NULL, 0);
    printf("boot: done\n");
    fflush(stdout);
    umount("/data");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && strcmp(argv[1], "app") == 0) {
        return cmd_app(argc, argv);
    }
    if (argc == 2 && strcmp(argv[1], "tick") == 0) {
        return cmd_tick();
    }
    if (argc >= 2 && strcmp(argv[1], "herd") == 0) {
        return cmd_herd(argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "probe") == 0) {
        return cmd_probe(argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "load") == 0) {
        return cmd_load(argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "boot") == 0) {
        return cmd_boot(argc, argv);
    }
    if (argc >= 2 && strcmp(argv[1], "dead") == 0) {
        return cmd_dead(argc, argv);
    }
    fprintf(stderr, "usage: appload app NAME DIR FILE DB HEAP THREADS SECONDS [segv] [calls=N]\n"
                    "       appload herd PATH THREADS SECONDS [DROP...]\n"
                    "       appload probe FILE MS SECONDS\n"
                    "       appload load FILE PAGES MS SECONDS\n"
                    "       appload boot DEV THREADS SECONDS\n"
                    "       appload dead DEV GOOD THREADS SECONDS\n"
                    "       appload tick\n");
    return 2;
}
