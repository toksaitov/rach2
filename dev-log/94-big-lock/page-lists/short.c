/*
 * short: a program without privilege that takes all of memory on processor 0,
 * once processors 1 to 3 have filled their lists of free frames and are idle.
 * On a kernel of look.py the log then says what the lists still had when the
 * victim was chosen.
 */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGE 4096

static void on(int cpu)
{
    cpu_set_t s;

    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    sched_setaffinity(0, sizeof(s), &s);
}

static char *take(size_t pages)
{
    char *p = mmap(NULL, pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    return p == MAP_FAILED ? NULL : p;
}

int main(void)
{
    int c, i, st;

    for (c = 1; c < 4; c++) {
        if (fork() == 0) {
            on(c);
            for (i = 0; i < 4; i++) {
                size_t n = 1500, k;
                char *p = take(n);

                for (k = 0; p && k < n; k++) {
                    p[k * PAGE] = 1;
                }
                munmap(p, n * PAGE);
            }
            _exit(0);
        }
        wait(&st);
    }
    if (fork() == 0) {
        on(0);
        if (setuid(1000) != 0) {
            _exit(1);
        }
        for (;;) {
            char *p = take(16);

            for (i = 0; p && i < 16; i++) {
                p[i * PAGE] = 1;
            }
        }
    }
    wait(&st);
    printf("short: ended by signal %d\n", WIFSIGNALED(st) ? WTERMSIG(st) : 0);
    return 0;
}
