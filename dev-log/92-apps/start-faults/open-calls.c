/* Measure openat and close by a deep path, for a missing name asked again and
 * for names never asked before, through a symbolic link and from a
 * directory's descriptor, on an empty directory; or
 * the open, read and close of three files the kernel makes the text of. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define BATCH   128 /* opens before their closes */
#define ROUNDS  200 /* batches of one repeat */
#define REPEATS 5   /* repeats of a row, whose median is printed */
#define OTHERS  3
#define TEXTS   51   /* opens of a kernel's text, whose median is printed */
#define MAPS    1000 /* mappings added before /proc/self/maps is read */
#define DEEP    "a/b/c/d/e/f/g"

enum load { ALONE, CALLS, OPENS, LOADS };

static const char *const load_names[LOADS] = {"alone", "calls", "opens"};
static const char *const kinds[] = {"deep", "missing", "fresh", "link", "at"};

static atomic_int stop;
static atomic_int ready;
static enum load load;

/** Report a failed operation and end the measurement. */
static void fail(const char *what)
{
    perror(what);
    exit(1);
}

/** Make an empty file at `path`. */
static void make_file(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);

    if (fd < 0 || close(fd) != 0)
        fail(path);
}

/** Make the directories and files of the paths, in the working directory. */
static void make_tree(void)
{
    char path[] = DEEP;
    char name[sizeof(path) + 8];
    size_t i;

    for (i = 1; i <= strlen(DEEP); i++) {
        if (DEEP[i] == '/' || DEEP[i] == '\0') {
            path[i] = '\0';
            if (mkdir(path, 0755) != 0)
                fail(path);
            path[i] = DEEP[i];
        }
    }
    make_file(DEEP "/file");
    if (symlink("file", DEEP "/link") != 0 || mkdir("watched", 0755) != 0)
        fail("tree");
    for (i = 0; i < OTHERS; i++) {
        snprintf(name, sizeof(name), DEEP "/other%zu", i);
        make_file(name);
    }
}

/** Keep one other processor making the calls of `load`: getsockname of its
 * own socket and getpid, or opens and closes of its own file, `arg`'s. */
static void *other(void *arg)
{
    struct sockaddr_in addr;
    socklen_t len;
    char name[64];
    int sock = socket(AF_INET, SOCK_STREAM, 0);
    int fd;

    if (sock < 0)
        fail("socket");
    snprintf(name, sizeof(name), DEEP "/other%d", (int)(long)arg);
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&stop)) {
        if (load == CALLS) {
            len = sizeof(addr);
            if (getsockname(sock, (struct sockaddr *)&addr, &len) != 0)
                fail("getsockname");
            syscall(SYS_getpid);
        } else {
            fd = openat(AT_FDCWD, name, O_RDONLY | O_CLOEXEC);
            if (fd < 0 || close(fd) != 0)
                fail(name);
        }
    }
    close(sock);
    return NULL;
}

/** The nanoseconds from `a` to `b`. */
static double between(const struct timespec *a, const struct timespec *b)
{
    return (b->tv_sec - a->tv_sec) * 1e9 + (b->tv_nsec - a->tv_nsec);
}

/** Order two figures for the median. */
static int order(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return (x > y) - (x < y);
}

/** Time one repeat of openat of `path` from `dir`, each of which must fail
 * when `missing` is set, and has a number of its own after the name when
 * `fresh` is: the nanoseconds of an open into `*opens` and of a close into
 * `*closes`, 0 for a missing name. */
static void repeat(int dir, const char *path, int missing, int fresh, double *opens, double *closes)
{
    static char names[BATCH][4096 + 16];
    static int asked;
    struct timespec first, middle, last;
    int fds[BATCH];
    int i, k;

    *opens = *closes = 0;
    for (k = 0; k < ROUNDS; k++) {
        for (i = 0; i < BATCH && (fresh || k == 0); i++)
            snprintf(names[i], sizeof(names[i]), fresh ? "%s%d" : "%s", path, asked++);
        clock_gettime(CLOCK_MONOTONIC, &first);
        for (i = 0; i < BATCH; i++)
            fds[i] = openat(dir, names[i], O_RDONLY | O_CLOEXEC);
        clock_gettime(CLOCK_MONOTONIC, &middle);
        for (i = 0; i < BATCH; i++) {
            if ((fds[i] < 0) != missing)
                fail(path);
            if (!missing)
                close(fds[i]);
        }
        clock_gettime(CLOCK_MONOTONIC, &last);
        *opens += between(&first, &middle);
        if (!missing)
            *closes += between(&middle, &last);
    }
    *opens /= (double)ROUNDS * BATCH;
    *closes /= (double)ROUNDS * BATCH;
}

/** Measure the row of `kind` under the present load, and print it. */
static void row(const char *root, int kind, int watch, int deep)
{
    static const char *const leaves[] = {"file", "absent", "new", "link", "file"};
    double opens[REPEATS], closes[REPEATS];
    char path[4096];
    int at = strcmp(kinds[kind], "at") == 0;
    int fresh = strcmp(kinds[kind], "fresh") == 0;
    int i;

    snprintf(path, sizeof(path), at ? "%.0s%s" : "%s/" DEEP "/%s", root, leaves[kind]);
    for (i = 0; i < REPEATS; i++)
        repeat(at ? deep : AT_FDCWD, path, fresh || strcmp(kinds[kind], "missing") == 0, fresh,
               &opens[i], &closes[i]);
    qsort(opens, REPEATS, sizeof(opens[0]), order);
    qsort(closes, REPEATS, sizeof(closes[0]), order);
    printf("row %s watch %d %s open %.0f close %.0f least %.0f most %.0f\n", load_names[load],
           watch, kinds[kind], opens[REPEATS / 2], closes[REPEATS / 2], opens[0],
           opens[REPEATS - 1]);
    fflush(stdout);
}

/** Time the open, the whole read and the close of `path`, and print the
 * median of each with the bytes read. */
static void text(const char *path)
{
    double opens[TEXTS], reads[TEXTS], closes[TEXTS];
    struct timespec t[4];
    char buf[4096];
    long bytes = 0;
    ssize_t n;
    int fd, i;

    for (i = 0; i < TEXTS; i++) {
        bytes = 0;
        clock_gettime(CLOCK_MONOTONIC, &t[0]);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        clock_gettime(CLOCK_MONOTONIC, &t[1]);
        while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0)
            bytes += n;
        clock_gettime(CLOCK_MONOTONIC, &t[2]);
        if (fd < 0 || n != 0 || close(fd) != 0)
            fail(path);
        clock_gettime(CLOCK_MONOTONIC, &t[3]);
        opens[i] = between(&t[0], &t[1]);
        reads[i] = between(&t[1], &t[2]);
        closes[i] = between(&t[2], &t[3]);
    }
    qsort(opens, TEXTS, sizeof(opens[0]), order);
    qsort(reads, TEXTS, sizeof(reads[0]), order);
    qsort(closes, TEXTS, sizeof(closes[0]), order);
    printf("text %s open %.0f read %.0f close %.0f bytes %ld\n", path, opens[TEXTS / 2],
           reads[TEXTS / 2], closes[TEXTS / 2], bytes);
}

/** Measure /proc/self/maps with MAPS more mappings of this program, which
 * their protections keep apart, /proc/self/mountinfo, and the `vendor` of
 * the last PCI device. */
static void texts(void)
{
    char last[NAME_MAX + 1] = "", link[PATH_MAX], path[PATH_MAX + 8];
    int fd = open("/proc/self/exe", O_RDONLY | O_CLOEXEC);
    int i, devices = 0;
    struct dirent *e;
    DIR *d;

    for (i = 0; i < MAPS; i++)
        if (mmap(NULL, 4096, i % 2 ? PROT_READ : PROT_READ | PROT_EXEC, MAP_PRIVATE, fd, 0) ==
            MAP_FAILED)
            fail("mmap");
    text("/proc/self/maps");
    text("/proc/self/mountinfo");
    d = opendir("/sys/bus/pci/devices");
    if (!d)
        fail("/sys/bus/pci/devices");
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] != '.')
            devices++;
        if (e->d_name[0] != '.' && strcmp(e->d_name, last) > 0)
            snprintf(last, sizeof(last), "%s", e->d_name);
    }
    closedir(d);
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s", last);
    if (!realpath(path, link))
        fail(path);
    snprintf(path, sizeof(path), "%s/vendor", link);
    printf("devices %d\n", devices);
    text(path);
}

/** Measure every row in the directory named, which must be empty and is an
 * absolute path, or with `texts` the kernel's three texts. */
int main(int argc, char **argv)
{
    pthread_t threads[OTHERS];
    int watch, deep, in;
    size_t kind;
    long i;

    if (argc == 2 && strcmp(argv[1], "texts") == 0) {
        texts();
        return 0;
    }
    if (argc != 2 || argv[1][0] != '/') {
        fprintf(stderr, "usage: open-calls /DIRECTORY | texts\n");
        return 2;
    }
    if (chdir(argv[1]) != 0)
        fail(argv[1]);
    make_tree();
    deep = open(DEEP, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    in = inotify_init1(IN_CLOEXEC);
    if (deep < 0 || in < 0)
        fail("open-calls");
    for (watch = 0; watch < 2; watch++) {
        if (watch && inotify_add_watch(in, "watched", IN_CREATE) < 0)
            fail("inotify_add_watch");
        for (load = ALONE; load < LOADS; load++) {
            atomic_store(&stop, 0);
            atomic_store(&ready, 0);
            for (i = 0; load != ALONE && i < OTHERS; i++)
                if (pthread_create(&threads[i], NULL, other, (void *)i) != 0)
                    fail("pthread_create");
            while (load != ALONE && atomic_load(&ready) != OTHERS)
                usleep(1000);
            for (kind = 0; kind < sizeof(kinds) / sizeof(kinds[0]); kind++)
                row(argv[1], (int)kind, watch, deep);
            atomic_store(&stop, 1);
            for (i = 0; load != ALONE && i < OTHERS; i++)
                pthread_join(threads[i], NULL);
        }
    }
    puts("open-calls: done");
    return 0;
}
