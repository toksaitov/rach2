/* Measure a thousand process lifetimes under a tmpfs root. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LOOPS 1000

/** Express an interval in nanoseconds. */
static double ns(struct timespec a, struct timespec b)
{
    return (b.tv_sec - a.tv_sec) * 1e9 + b.tv_nsec - a.tv_nsec;
}

/** Read the kernel call account, if present. */
static void account(void)
{
    char line[256];
    FILE *f = fopen("/sys/kernel/debug/bkl/calls", "r");

    if (!f)
        return;
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, "syscall ", 8) || !strncmp(line, "vector 14 ", 10))
            fputs(line, stdout);
    fclose(f);
}

#define TRACE "/sys/kernel/tracing/"

/** Enable the Linux function profiler for the available stage functions. */
static int trace_setup(void)
{
    static const char *names[] = {
        "__x64_sys_fork", "__x64_sys_vfork", "__x64_sys_clone",
        "kernel_clone", "copy_process",
        "__x64_sys_execve", "__x64_sys_openat", "__x64_sys_mmap",
        "__x64_sys_mprotect", "do_exit", "__x64_sys_wait4",
        "exit_mm", "exit_files", "exit_notify", "release_task", "do_wait",
        "do_user_addr_fault", "filemap_map_pages", "do_anonymous_page",
        "do_wp_page", "do_cow_fault", "do_read_fault"
    };
    char line[256], name[128];
    FILE *available;
    int fd, i, selected = 0;

    if (mount("tracefs", "/sys/kernel/tracing", "tracefs", 0, NULL))
        return 0;
    available = fopen(TRACE "available_filter_functions", "r");
    fd = open(TRACE "set_ftrace_filter", O_WRONLY | O_TRUNC);
    if (!available || fd < 0) {
        if (available)
            fclose(available);
        if (fd >= 0)
            close(fd);
        return 0;
    }
    while (fgets(line, sizeof(line), available)) {
        if (sscanf(line, "%127s", name) != 1)
            continue;
        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            if (!strcmp(name, names[i])) {
                if (write(fd, name, strlen(name)) != (ssize_t)strlen(name) ||
                    write(fd, "\n", 1) != 1)
                    break;
                printf("TRACE SELECT %s\n", name);
                selected++;
            }
        }
    }
    fclose(available);
    close(fd);
    return selected != 0 && access(TRACE "function_profile_enabled", W_OK) == 0;
}

/** Start or stop the function profiler for one measured row. */
static int trace_enable(int on)
{
    int fd = open(TRACE "function_profile_enabled", O_WRONLY);
    int ok;

    if (fd < 0)
        return -1;
    ok = write(fd, on ? "1" : "0", 1) == 1;
    close(fd);
    return ok ? 0 : -1;
}

/** Print the aggregate Linux function times of every processor. */
static void trace_report(void)
{
    char path[128], line[256];
    FILE *f;
    int cpu;

    for (cpu = 0; cpu < 64; cpu++) {
        snprintf(path, sizeof(path), TRACE "trace_stat/function%d", cpu);
        f = fopen(path, "r");
        if (!f)
            break;
        printf("TRACE CPU %d\n", cpu);
        while (fgets(line, sizeof(line), f))
            fputs(line, stdout);
        fclose(f);
    }
}

/** Run a child repeatedly, collecting its CPU times and faults on reap. */
static int measure(const char *path, int shared, int loops)
{
    struct timespec start, made, ready, end;
    struct rusage usage;
    double elapsed = 0, clone = 0, until_main = 0, after_main = 0;
    long user = 0, system = 0, minor = 0, major = 0;
    char *const env[] = { NULL };
    char *const args[] = { (char *)path, NULL };
    int i, status, p[2];
    pid_t pid;

    for (i = 0; i < loops; i++) {
        if (pipe(p))
            return -1;
        if (p[0] != 3 || p[1] != 4)
            return -1;
        clock_gettime(CLOCK_MONOTONIC, &start);
        pid = shared ? vfork() : fork();
        if (pid == 0) {
            execve(path, args, env);
            _exit(127);
        }
        clock_gettime(CLOCK_MONOTONIC, &made);
        close(4);
        if (pid < 0 || read(3, &ready, sizeof(ready)) != sizeof(ready)) {
            close(3);
            if (pid > 0)
                waitpid(pid, &status, 0);
            return -1;
        }
        close(3);
        if (wait4(pid, &status, 0, &usage) != pid || status != 0)
            return -1;
        clock_gettime(CLOCK_MONOTONIC, &end);
        elapsed += ns(start, end);
        clone += ns(start, made);
        until_main += ns(start, ready);
        after_main += ns(ready, end);
        user += usage.ru_utime.tv_sec * 1000000 + usage.ru_utime.tv_usec;
        system += usage.ru_stime.tv_sec * 1000000 + usage.ru_stime.tv_usec;
        minor += usage.ru_minflt;
        major += usage.ru_majflt;
    }
    printf("LIFE %s %s %d total %.3f create %.3f main %.3f end %.3f user %ld system %ld minor %ld major %ld\n",
           path, shared ? "vfork" : "fork", loops, elapsed / loops / 1000,
           clone / loops / 1000, until_main / loops / 1000, after_main / loops / 1000,
           user, system, minor, major);
    return 0;
}

/** Time the first access to file pages, their private copies, and zero pages. */
static int faults(void)
{
    enum { PAGES = 64, PAGE = 4096, SIZE = PAGES * PAGE };
    const char *names[] = { "file-read", "file-copy", "zero-write" };
    struct timespec begin, end;
    struct rusage before, after;
    long counts[3] = { 0, 0, 0 }, major[3] = { 0, 0, 0 };
    double elapsed[3] = { 0, 0, 0 };
    volatile unsigned char *p;
    unsigned char bytes[PAGE];
    int fd, i, j, kind;
    unsigned int sum = 0;

    fd = open("/disk/pages", O_RDONLY);
    if (fd < 0)
        return -1;
    for (j = 0; j < PAGES; j++)
        if (read(fd, bytes, PAGE) != PAGE)
            return -1;
    for (i = 0; i < LOOPS; i++) {
        p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        if (p == MAP_FAILED)
            return -1;
        for (kind = 0; kind < 3; kind++) {
            if (kind == 2) {
                if (munmap((void *)p, SIZE))
                    return -1;
                p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
                if (p == MAP_FAILED)
                    return -1;
            }
            getrusage(RUSAGE_SELF, &before);
            clock_gettime(CLOCK_MONOTONIC, &begin);
            for (j = 0; j < PAGES; j++) {
                if (kind == 0)
                    sum += p[j * PAGE];
                else
                    p[j * PAGE] = 1;
            }
            clock_gettime(CLOCK_MONOTONIC, &end);
            getrusage(RUSAGE_SELF, &after);
            elapsed[kind] += ns(begin, end);
            counts[kind] += after.ru_minflt - before.ru_minflt;
            major[kind] += after.ru_majflt - before.ru_majflt;
        }
        if (munmap((void *)p, SIZE))
            return -1;
    }
    close(fd);
    for (kind = 0; kind < 3; kind++)
        printf("FAULT %s pages %d minor %ld major %ld ns/page %.3f sum %u\n",
               names[kind], LOOPS * PAGES, counts[kind], major[kind],
               elapsed[kind] / LOOPS / PAGES, sum);
    return 0;
}

/** Mount the same root on both guests, run the four rows and power off. */
int main(void)
{
    const char *paths[] = { "/disk/static", "/disk/dynamic" };
    int i, shared, trace;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (mkdir("/scratch", 0755) || mount("tmpfs", "/scratch", "tmpfs", 0, NULL) ||
        mkdir("/scratch/disk", 0755) || mount("/files", "/scratch/disk", NULL, MS_BIND, NULL) ||
        mkdir("/scratch/sys", 0755) || mount("sysfs", "/scratch/sys", "sysfs", 0, NULL) ||
        chroot("/scratch") || chdir("/"))
        goto fail;
    mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL);
    trace = access("/disk/profile", F_OK) == 0 && trace_setup();
    if (access("/disk/profile", F_OK) == 0)
        printf("TRACE AVAILABLE %d\n", trace);
    for (i = 0; i < 2; i++) {
        for (shared = 0; shared < 2; shared++) {
            if (measure(paths[i], shared, 10))
                goto fail;
            puts("ACCOUNT BEFORE");
            account();
            if (trace && trace_enable(1))
                goto fail;
            if (measure(paths[i], shared, LOOPS))
                goto fail;
            if (trace) {
                if (trace_enable(0))
                    goto fail;
                trace_report();
            }
            puts("ACCOUNT AFTER");
            account();
        }
    }
    if (faults())
        goto fail;
    puts("LIFE DONE");
    reboot(RB_POWER_OFF);
    return 0;
fail:
    perror("life");
    puts("LIFE FAILED");
    reboot(RB_POWER_OFF);
    return 1;
}
