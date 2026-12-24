/*
 * statlog.c: task 6865's sampler: once a second, for SECONDS, it prints the
 * uptime, the tasks ready to run and the counts of /proc/stat and
 * /proc/vmstat that grew since the second before, one line a second of
 * `NAME DELTA` pairs, `cpu.user` to `cpu.steal` in hundredths of a second.
 *
 *   statlog SECONDS
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MOST 1024

static struct count {
    char name[48];
    unsigned long long was, is;
} counts[MOST];
static int n;

static void set(const char *name, unsigned long long value)
{
    int i;

    for (i = 0; i < n && strcmp(counts[i].name, name) != 0; i++) {
    }
    if (i == n) {
        if (n == MOST) {
            return;
        }
        n++;
        snprintf(counts[i].name, sizeof(counts[i].name), "%.47s", name);
        counts[i].was = value;
    }
    counts[i].is = value;
}

static void read_counts(const char *path)
{
    static const char *const cpu[] = { "user", "nice", "system", "idle", "iowait", "irq", "softirq", "steal" };
    FILE *f = fopen(path, "r");
    static char line[65536];
    unsigned long long v[8];
    char name[48], full[64];
    int i, got;

    if (!f) {
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        got = sscanf(line, "%47s %llu %llu %llu %llu %llu %llu %llu %llu", name, &v[0], &v[1], &v[2],
                     &v[3], &v[4], &v[5], &v[6], &v[7]);
        if (got == 9 && strcmp(name, "cpu") == 0) {
            for (i = 0; i < 8; i++) {
                snprintf(full, sizeof(full), "cpu.%s", cpu[i]);
                set(full, v[i]);
            }
        } else if (got >= 2 && strncmp(name, "cpu", 3) != 0 && strcmp(name, "btime") != 0) {
            set(name, v[0]);
        }
    }
    fclose(f);
}

int main(int argc, char **argv)
{
    struct timespec t;
    int left = argc == 2 ? atoi(argv[1]) : 0, i, ready = 0;
    double up = 0, load;
    FILE *f;

    clock_gettime(CLOCK_MONOTONIC, &t);
    for (; left > 0; left--) {
        if ((f = fopen("/proc/uptime", "r"))) {
            if (fscanf(f, "%lf", &up) != 1) {
                up = 0;
            }
            fclose(f);
        }
        if ((f = fopen("/proc/loadavg", "r"))) {
            if (fscanf(f, "%lf %lf %lf %d", &load, &load, &load, &ready) != 4) {
                ready = 0;
            }
            fclose(f);
        }
        read_counts("/proc/stat");
        read_counts("/proc/vmstat");
        printf("up %.2f ready %d", up, ready);
        for (i = 0; i < n; i++) {
            if (counts[i].is != counts[i].was) {
                printf(" %s %lld", counts[i].name, (long long)(counts[i].is - counts[i].was));
            }
            counts[i].was = counts[i].is;
        }
        printf("\n");
        fflush(stdout);
        t.tv_sec++;
        clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, NULL);
    }
    return 0;
}
