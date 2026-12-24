/*
 * wakes: how often each processor's thread for the callbacks of RCU, rcuc/N,
 * slept and was woken while one process on processor 0 made and closed files
 * without a name for two seconds. The callbacks are all processor 0's.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/** The voluntary switches of each rcuc/N, into `n`. */
static void switches(long n[4])
{
    char path[300], line[200];
    struct dirent *e;
    DIR *d = opendir("/proc");

    while ((e = readdir(d))) {
        int cpu = -1;
        FILE *f;

        if (!atoi(e->d_name)) {
            continue;
        }
        sprintf(path, "/proc/%s/status", e->d_name);
        f = fopen(path, "r");
        while (f && fgets(line, sizeof(line), f)) {
            if (strncmp(line, "Name:", 5) == 0 && sscanf(line + 5, " rcuc/%d", &cpu) != 1) {
                break;
            }
            if (cpu >= 0 && cpu < 4 && strncmp(line, "voluntary_ctxt_switches:", 24) == 0) {
                n[cpu] = atol(line + 24);
            }
        }
        if (f) {
            fclose(f);
        }
    }
    closedir(d);
}

int main(void)
{
    long a[4] = {-1, -1, -1, -1}, b[4] = {-1, -1, -1, -1}, files = 0;
    struct timespec t, u;
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(0, &s);
    sched_setaffinity(0, sizeof(s), &s);
    sleep(1);
    switches(a);
    clock_gettime(CLOCK_MONOTONIC, &t);
    do {
        int fd = open("/tmp", O_TMPFILE | O_RDWR, 0600);

        close(fd);
        files++;
        usleep(500);
        clock_gettime(CLOCK_MONOTONIC, &u);
    } while (u.tv_sec - t.tv_sec < 2);
    switches(b);
    printf("wakes: %ld files; rcuc/0 %ld, rcuc/1 %ld, rcuc/2 %ld, rcuc/3 %ld\n", files, b[0] - a[0],
           b[1] - a[1], b[2] - a[2], b[3] - a[3]);
    return 0;
}
