/*
 * reads.c: task 6875's reader, which faults in pages of many programs' files
 * as an IDE does, so that the disk has reads while memory runs short.
 *
 *   reads RATE SECONDS < NAMES
 *
 * NAMES are the files, one a line, of 256 KiB or more. Four threads together
 * map a file by chance, touch one page of it by chance and unmap it, RATE times
 * a second, by a generator with a fixed seed. At its end it prints how many it
 * made and the median, the 99th percentile and the longest in microseconds.
 */

#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PARTS 4
#define FILES 20000
#define TIMES 200000

static char *names[FILES];
static int files, seconds;
static double rate;
static unsigned times[PARTS][TIMES], made[PARTS];

static uint64_t micros(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000u + (uint64_t)t.tv_nsec / 1000u;
}

static void *part(void *arg)
{
    unsigned i = (unsigned)(uintptr_t)arg, step = (unsigned)(PARTS * 1e6 / rate);
    uint64_t s = 88172645463325252ull + i, end = micros() + (uint64_t)seconds * 1000000u, t, next;
    volatile unsigned char *p;
    struct stat st;
    int fd;

    for (next = micros(); next < end && made[i] < TIMES; next += step) {
        t = micros();
        if (t < next) {
            usleep((useconds_t)(next - t));
        } else {
            next = t; /* late: the reads missed are not made up */
        }
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        fd = open(names[s % (unsigned)files], O_RDONLY);
        if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < 4096) {
            close(fd);
            continue;
        }
        p = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        close(fd);
        if (p == MAP_FAILED) {
            continue;
        }
        t = micros();
        (void)p[(s >> 20) % (uint64_t)st.st_size];
        times[i][made[i]++] = (unsigned)(micros() - t);
        munmap((void *)p, (size_t)st.st_size);
    }
    return NULL;
}

static int by_size(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;

    return (x > y) - (x < y);
}

int main(int argc, char **argv)
{
    static unsigned all[PARTS * TIMES];
    static char line[4096];
    pthread_t t[PARTS];
    size_t n = 0;
    unsigned i;

    if (argc != 3 || (rate = atof(argv[1])) <= 0) {
        fprintf(stderr, "usage: reads RATE SECONDS < NAMES\n");
        return 2;
    }
    seconds = atoi(argv[2]);
    while (files < FILES && fgets(line, sizeof(line), stdin)) {
        line[strcspn(line, "\n")] = '\0';
        names[files++] = strdup(line);
    }
    for (i = 0; files && i < PARTS; i++) {
        pthread_create(&t[i], NULL, part, (void *)(uintptr_t)i);
    }
    for (i = 0; files && i < PARTS; i++) {
        pthread_join(t[i], NULL);
        memcpy(all + n, times[i], made[i] * sizeof(all[0]));
        n += made[i];
    }
    qsort(all, n, sizeof(all[0]), by_size);
    printf("reads: %zu, median %u, 99%% %u, longest %u us\n", n, n ? all[n / 2] : 0, n ? all[n * 99 / 100] : 0,
           n ? all[n - 1] : 0);
    return 0;
}
