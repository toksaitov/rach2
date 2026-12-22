/*
 * forker.c: a process of a given size that starts a child once a second.
 *
 * Usage: forker fork|vfork ANON_MB FILE COUNT
 *
 * It touches ANON_MB of private memory and every page of FILE, mapped shared
 * and read-only, or no file for `-`, and prints how long each fork took.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(int argc, char **argv)
{
    if (argc != 5) return 2;
    size_t n = strtoul(argv[2], NULL, 10) << 20;
    int count = atoi(argv[4]);
    double sum = 0, most = 0;
    if (n) { char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        madvise(p, n, MADV_NOHUGEPAGE); memset(p, 1, n); }
    if (strcmp(argv[3], "-")) {
        struct stat s; int fd = open(argv[3], O_RDONLY); volatile char c;
        if (fd < 0 || fstat(fd, &s)) return 1;
        char *p = mmap(NULL, s.st_size, PROT_READ, MAP_SHARED, fd, 0);
        for (off_t i = 0; i < s.st_size; i += 4096) c = p[i];
        (void)c;
    }
    for (int i = 0; i < count; i++) {
        usleep(1000000);
        double a = now();
        pid_t c = argv[1][0] == 'v' ? vfork() : fork();
        if (c == 0) _exit(0);
        double b = now() - a;
        sum += b; if (b > most) most = b;
        waitpid(c, NULL, 0);
    }
    printf("%s, %s MB private, file %s: mean %.2f ms, longest %.2f ms\n", argv[1], argv[2], argv[3], 1e3 * sum / count, 1e3 * most);
    return 0;
}
