/* Measure cached path walks with one or four threads in a disposable guest. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOOPS 20000
#define THREADS 4

static char path[1024];
static int operation;
static atomic_int ready, go;

/** End the guest on a failed operation, retaining the diagnostic. */
static void fail(const char *message)
{
    perror(message);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Make a directory if it does not exist. */
static void directory(const char *name)
{
    struct stat st;

    if (mkdir(name, 0755) && (stat(name, &st) || !S_ISDIR(st.st_mode)))
        fail(name);
}

/** Make a ten-component path with one regular file. */
static void tree(const char *root)
{
    int i, fd;

    strcpy(path, root);
    for (i = 0; i < 9; i++) {
        strcat(path, "/directory");
        directory(path);
    }
    strcat(path, "/file");
    fd = open(path, O_CREAT | O_RDWR, 0644);
    if (fd < 0 || close(fd))
        fail(path);
}

/** Do one of the measured operations. */
static void walk(void)
{
    struct stat st;
    int fd;

    switch (operation) {
    case 0:
        fd = openat(AT_FDCWD, path, O_RDONLY);
        if (fd < 0 || close(fd))
            fail("openat");
        break;
    case 1:
        if (stat(path, &st))
            fail("stat");
        break;
    default:
        if (access(path, R_OK))
            fail("access");
        break;
    }
}

/** Wait for all the threads to be ready and walk the same path. */
static void *worker(void *arg)
{
    int i;

    (void)arg;
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go))
        ;
    for (i = 0; i < LOOPS; i++)
        walk();
    return NULL;
}

/** Print the counters relevant to one row. */
static void counts(const char *boundary)
{
    const char *files[] = {"/proc/stat", "/sys/kernel/debug/bkl/calls", "/proc/lock_stat"};
    char line[1024];
    unsigned int i;
    FILE *f;

    printf("%s\n", boundary);
    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        f = fopen(files[i], "r");
        if (!f) {
            printf("unavailable %s\n", files[i]);
            continue;
        }
        printf("%s\n", files[i]);
        while (fgets(line, sizeof(line), f)) {
            if ((i == 0 && !strncmp(line, "openwait ", 9)) ||
                (i == 1 && !strncmp(line, "syscall ", 8)) || i == 2)
                fputs(line, stdout);
        }
        fclose(f);
    }
}

/** Run one row after warming its path and print the elapsed nanoseconds. */
static void row(const char *fs, int threads)
{
    pthread_t ids[THREADS];
    struct timespec a, b;
    int i;

    for (i = 0; i < 1000; i++)
        walk();
    printf("ROW %s %d %d %d\n", fs, operation, threads, LOOPS);
    counts("BEFORE");
    atomic_store(&ready, 0);
    atomic_store(&go, 0);
    for (i = 0; i < threads; i++) {
        if (pthread_create(&ids[i], NULL, worker, NULL))
            fail("pthread_create");
    }
    while (atomic_load(&ready) != threads)
        ;
    clock_gettime(CLOCK_MONOTONIC, &a);
    atomic_store(&go, 1);
    for (i = 0; i < threads; i++) {
        if (pthread_join(ids[i], NULL))
            fail("pthread_join");
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("TIME %lld\n", (long long)(b.tv_sec - a.tv_sec) * 1000000000LL + b.tv_nsec - a.tv_nsec);
    counts("AFTER");
    puts("END ROW");
}

/** Run all rows as init and power off the disposable guest. */
int main(void)
{
    FILE *f;
    int fs;

    setvbuf(stdout, NULL, _IONBF, 0);
    directory("/proc");
    directory("/sys");
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    directory("/sys/kernel/debug");
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    f = fopen("/proc/sys/kernel/lock_stat", "w");
    if (f) {
        fputs("1\n", f);
        fclose(f);
    }
    directory("/ext");
    directory("/mem");
    if (mount("tmpfs", "/mem", "tmpfs", 0, NULL))
        fail("mount tmpfs");
    for (fs = 0; fs < 2; fs++) {
        tree(fs ? "/mem" : "/ext");
        for (operation = 0; operation < 3; operation++) {
            row(fs ? "tmpfs" : "ext2", 1);
            row(fs ? "tmpfs" : "ext2", 4);
        }
    }
    puts("MEASURE DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
