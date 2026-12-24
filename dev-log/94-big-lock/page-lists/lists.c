/* lists.c: what a turn of map, touch and unmap takes one, two and four processes at once; memory alone, no file of a disk. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define PAGE 4096ul
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static int shm;
static void turn(int kind)
{
    size_t n = kind == 1 ? 256 : 16, i; char *m; int st;
    if (kind == 3) { pid_t p = fork(); if (p == 0) _exit(0); waitpid(p, &st, 0); return; }
    if (kind == 4) { m = sbrk(16 * PAGE); for (i = 0; i < 16; i++) m[i * PAGE] = 1; sbrk(-(long)(16 * PAGE)); return; }
    m = mmap(NULL, n * PAGE, PROT_READ | PROT_WRITE, kind == 2 ? MAP_SHARED : MAP_PRIVATE | MAP_ANONYMOUS, kind == 2 ? shm : -1, 0);
    if (m == MAP_FAILED) _exit(9);
    for (i = 0; i < n; i++) m[i * PAGE] = 1;
    munmap(m, n * PAGE);
}
int main(int argc, char **argv)
{
    static const char *name[] = {"16 anonymous pages", "256 anonymous pages", "16 pages of a memfd", "fork, exit, wait", "brk of 16 pages"};
    int kind, k, i; double *out = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    volatile int *go = (int *)(out + 64);
    printf("%-22s %10s %10s %10s  us a turn, best of 3 runs of 0.7 s\n", "", "one", "two", "four");
    for (kind = argc > 1 && argv[1][0] ? atoi(argv[1]) : 0; kind < (argc > 1 && argv[1][0] ? atoi(argv[1]) + 1 : 5); kind++) {
        double best[3] = {1e9, 1e9, 1e9}; int r;
        for (r = 0; r < 3; r++) for (k = 0; k < 3; k++) {
            int procs = 1 << k; double sum = 0; *go = 0;
            for (i = 0; i < procs; i++) if (fork() == 0) {
                cpu_set_t c; long n = 0; double t; CPU_ZERO(&c); CPU_SET(i, &c); sched_setaffinity(0, sizeof(c), &c);
                shm = memfd_create("l", 0); ftruncate(shm, 16 * PAGE);
                while (!*go) sched_yield();
                t = now(); while (now() - t < 0.7) { int j; for (j = 0; j < 20; j++) turn(kind); n += 20; }
                out[i] = (now() - t) * 1e6 / n; _exit(0);
            }
            usleep(50000); *go = 1; while (wait(NULL) > 0) { }
            for (i = 0; i < procs; i++) sum += out[i];
            if (sum / procs < best[k]) best[k] = sum / procs;
        }
        printf("%-22s %10.2f %10.2f %10.2f\n", name[kind], best[0], best[1], best[2]); fflush(stdout);
    }
    return 0;
}
