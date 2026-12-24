/*
 * proctext.c: microseconds that open(2), the reads to the end and close(2) of
 * files of /proc and /sys take, as /sbin/init of a guest, or as an ordinary
 * program on Linux. The process has threads and regions as a browser has. At
 * its end, the names and modes below /proc/sys as a sum, to compare between
 * kernels.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void *sleeper(void *arg)
{
    pause();
    return arg;
}

static unsigned names, sum = 2166136261u;

/* Add the path and the mode of all below `dir` to the sum. */
static void walk(const char *dir)
{
    DIR *d = opendir(dir);
    struct dirent *e;

    while (d && (e = readdir(d)) != NULL) {
        char path[512], text[600], *c;
        struct stat st;

        if (e->d_name[0] == '.') {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
        if (stat(path, &st) != 0) {
            st.st_mode = 0;
        }
        snprintf(text, sizeof(text), "%s %o\n", path, (unsigned)st.st_mode);
        for (c = text; *c; c++) {
            sum = (sum ^ (unsigned char)*c) * 16777619u;
        }
        names++;
        if (S_ISDIR(st.st_mode)) {
            walk(path);
        }
    }
    if (d) {
        closedir(d);
    }
}

int main(void)
{
    static const char *const files[] = {
        "/proc/self/stat",        "/proc/self/statm",  "/proc/self/status",
        "/proc/self/maps",        "/proc/self/smaps",  "/proc/self/cmdline",
        "/proc/self/cgroup",      "/proc/self/mountinfo", "/proc/self/task/1/stat",
        "/proc/self/oom_score_adj", "/proc/stat",      "/proc/meminfo",
        "/proc/cpuinfo",          "/proc/sys/kernel/osrelease",
        "/proc/sys/net/ipv6/conf/lo/mtu", "/proc/filesystems",
        "/sys/devices/system/cpu/online", "/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq",
        "/proc/uptime",           "/proc/loadavg",     "/proc/version",
    };
    static char b[1 << 20];
    int init = getpid() == 1, i, k, n = 400;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
        mount("proc", "/proc", "proc", 0, NULL);
        mount("sys", "/sys", "sysfs", 0, NULL);
        usleep(700000); /* the kernel's own start holds the big lock meanwhile */
    }
    for (i = 0; i < 40; i++) {
        pthread_attr_t a;
        pthread_t t;

        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 65536);
        pthread_create(&t, &a, sleeper, NULL);
    }
    for (i = 0; i < 300; i++) {
        char *p = mmap(NULL, 65536, i % 2 ? PROT_READ : PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        (void)*(volatile char *)p;
    }
    printf("%-52s %8s %8s %8s %7s\n", "us", "open", "read", "close", "bytes");
    for (k = 0; k < (int)(sizeof(files) / sizeof(files[0])); k++) {
        double o = 0, r = 0, c = 0, a, d, e, f;
        long bytes = 0, got;

        for (i = 0; i < n; i++) {
            int fd;

            a = now();
            fd = open(files[k], O_RDONLY | O_CLOEXEC);
            d = now();
            if (fd < 0) {
                break;
            }
            while ((got = read(fd, b, sizeof(b))) > 0) {
                bytes += got;
            }
            e = now();
            close(fd);
            f = now();
            o += d - a;
            r += e - d;
            c += f - e;
        }
        if (i == n) {
            printf("%-52s %8.2f %8.2f %8.2f %7ld\n", files[k], o / n, r / n, c / n, bytes / n);
        }
    }
    walk("/proc/sys");
    printf("%u names below /proc/sys: %08x\n", names, sum);
    printf("PROCTEXT DONE\n");
    if (init) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return 0;
}
