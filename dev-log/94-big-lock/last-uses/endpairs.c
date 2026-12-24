/* endpairs.c: init of a guest whose processes end beside each other, for the
 * wait for a thread's last switch away (#6960): pair, two processes with threads
 * that end at one moment; exec, an execve beside an exit_group of its process;
 * group, a kill of a group of processes with threads; turns, threads that wake
 * each other while they switch away, in a process that is killed. secs=N on the
 * kernel's line. Prints how many of each ended, and any status it did not expect. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define CREWS 8
static struct { atomic_long done[4], ran, bad; atomic_int go[CREWS], ready[CREWS]; } *sh;
static const char *name[4] = {"pair", "exec", "group", "turns"};
static int crew;
static sem_t ball[2];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void more(void *(*fn)(void *), void *a) { pthread_t t; if (pthread_create(&t, NULL, fn, a)) _exit(8); }
static void *spin(void *a) { for (;;) __asm__ __volatile__("pause"); return a; }
static void *stay(void *a) { for (;;) pause(); return a; }
static void *turn(void *a) { long i = (long)a; for (;;) { sem_wait(&ball[i]); sem_post(&ball[!i]); } return a; }
static void *quit(void *a) { while (!sh->go[crew]) ; usleep((unsigned)(long)a); syscall(SYS_exit_group, 4); return a; }
static void meet(void) { sh->ready[crew]++; while (!sh->go[crew]) ; }
static void start(int n) { double end = now() + 5; while (sh->ready[crew] < n && now() < end) usleep(50); sh->go[crew] = 1; }
static void bad(const char *what, int st) { sh->bad++; dprintf(1, "endpairs: wrong: %s: status %x, %s\n", what, st, strerror(errno)); }
static void one(int k, unsigned r)
{
    pid_t p[3] = {0, 0, 0};
    int i, n = k == 0 ? 2 : k == 2 ? 3 : 1, st;
    sh->go[crew] = sh->ready[crew] = 0;
    for (i = 0; i < n; i++) {
        if ((p[i] = fork()) != 0) { if (k == 2) setpgid(p[i], p[0]); continue; }
        if (k == 2) setpgid(0, p[0]);
        if (k == 0) { more(stay, 0); more(spin, 0); more(stay, 0); meet(); syscall(SYS_exit_group, 5); }
        if (k == 1) { char *v[] = {"/sbin/init", "x", 0}; more(stay, 0); more(quit, (void *)(long)(r % 60)); meet(); usleep(r / 60 % 60); execv(v[0], v); _exit(9); }
        if (k == 2) { more(spin, 0); more(stay, 0); sh->ready[crew]++; for (;;) pause(); }
        sem_init(&ball[0], 0, 1); sem_init(&ball[1], 0, 1);
        for (i = 0; i < 4; i++) more(turn, (void *)(long)(i & 1));
        sh->ready[crew]++; for (;;) pause();
    }
    start(n);
    if (k == 2) { usleep(r % 200); if (kill(-p[0], SIGKILL)) bad("kill", 0); }
    if (k == 3) { usleep(500 + r % 500); kill(p[0], SIGKILL); }
    for (i = 0; i < n; i++) {
        if (waitpid(p[i], &st, 0) != p[i]) { bad("wait", 0); continue; }
        if (k == 0 ? st != 5 << 8 : k == 1 ? st != 4 << 8 && st != 7 << 8 : st != SIGKILL) bad(name[k], st);
        if (k == 1 && st == 7 << 8) sh->ran++;
    }
    sh->done[k]++;
}
int main(int argc, char **argv)
{
    int secs = 8, i, k; char line[512] = "", *w; double end; pid_t p[CREWS];
    if (argc > 1 && !strcmp(argv[1], "x")) return 7;
    mount("proc", "/proc", "proc", 0, 0);
    if ((i = open("/proc/cmdline", O_RDONLY)) >= 0) { read(i, line, sizeof line - 1); if ((w = strstr(line, "secs="))) secs = atoi(w + 5); }
    sh = mmap(0, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    end = now() + secs;
    for (i = 0; i < CREWS; i++) if ((p[i] = fork()) == 0) { unsigned r = 77u * (unsigned)i + 1; crew = i; while (now() < end) { r = r * 1103515245u + 12345u; one(i & 3, r >> 8); } _exit(0); }
    for (i = 0; i < CREWS; i++) waitpid(p[i], &k, 0);
    printf("endpairs: ended: %ld pairs, %ld execs beside an exit, %ld of which ran, %ld groups, %ld by turns; %ld wrong\n", sh->done[0], sh->done[1], sh->ran, sh->done[2], sh->done[3], sh->bad);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) pause();
}
