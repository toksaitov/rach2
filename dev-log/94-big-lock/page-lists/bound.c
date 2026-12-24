/*
 * bound: whether each processor's thread for the callbacks of RCU, rcuc/N, runs
 * on its processor alone, after four processes, one on each processor, made and
 * closed files without a name. It prints every process it finds.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
int main(void)
{
    char path[300], line[600];
    struct dirent *e;
    DIR *d;
    int c, i, bad = 0, seen = 0;
    for (c = 0; c < 4; c++) {
        if (fork() == 0) {
            cpu_set_t s;
            CPU_ZERO(&s);
            CPU_SET(c, &s);
            sched_setaffinity(0, sizeof(s), &s);
            for (i = 0; i < 200000; i++) {
                int fd = open("/tmp", O_TMPFILE | O_RDWR, 0600);
                if (fd < 0) { perror("open"); _exit(1); }
                close(fd);
            }
            _exit(0);
        }
    }
    while (wait(&i) > 0) bad |= i;
    d = opendir("/proc");
    while ((e = readdir(d))) {
        cpu_set_t s;
        char *p;
        FILE *f;
        int pid = atoi(e->d_name), cpu, n;
        if (!pid) continue;
        sprintf(path, "/proc/%d/stat", pid);
        f = fopen(path, "r");
        if (!f) { printf("bound: %s: no stat\n", e->d_name); continue; }
        if (fgets(line, sizeof(line), f) && printf("bound: %.40s\n", line) && (p = strstr(line, "(rcu"))) {
            char name[20];
            unsigned long ut = 0, st = 0;
            sscanf(p, "(%19[^)])", name);
            p = strrchr(line, ')') + 2;
            for (n = 3; n < 39 && p; n++) {
                if (n == 14) ut = strtoul(p, 0, 10);
                if (n == 15) st = strtoul(p, 0, 10);
                p = strchr(p, ' ');
                if (p) p++;
            }
            cpu = p ? atoi(p) : -1;
            CPU_ZERO(&s);
            sched_getaffinity(pid, sizeof(s), &s);
            printf("bound: %s: last on %d, mask %#lx, %lu ticks\n", name, cpu, s.__bits[0], ut + st);
            if (name[3] == 'c') {
                seen++;
                if (cpu != atoi(name + 5) || CPU_COUNT(&s) != 1 || !CPU_ISSET(cpu, &s)) bad = 1;
            }
        }
        fclose(f);
    }
    printf("bound: %s, %d threads\n", bad || seen != 4 ? "FAILED" : "OK", seen);
    return bad;
}
