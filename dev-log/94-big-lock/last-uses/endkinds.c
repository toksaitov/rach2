/* endkinds.c: the ways an init that the kernel's own shell runs can end, by the
 * first argument, for endkinds.py (#6960). Each says first whether a process of
 * the one before it is still there. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/syscall.h>
#include <unistd.h>
static char *self;
static const char *kind;
static void *stay(void *a) { for (;;) pause(); return a; }
static void *spin(void *a) { for (;;) __asm__ __volatile__("pause"); return a; }
static void *later(void *a) { usleep(20000); syscall(SYS_exit_group, 3); return a; }
static void *image(void *a) { char *v[3]; v[0] = self; v[1] = "second"; v[2] = 0; execve(self, v, environ); _exit(9); return a; }
static void *fifo(void *a) { struct sched_param p = {10}; sched_setscheduler(0, SCHED_FIFO, &p); return stay(a); }
static void more(void *(*fn)(void *)) { pthread_t t; if (pthread_create(&t, NULL, fn, NULL)) _exit(8); }
/* Another process with a program, which a kernel thread has not. */
static void before(void)
{
    char p[32], b[64];
    int i;
    mount("proc", "/mnt", "proc", 0, 0);
    for (i = 1; i < 400; i++) {
        snprintf(p, sizeof p, "/mnt/%d/exe", i);
        if (i != getpid() && readlink(p, b, sizeof b) > 0) write(1, "ends: left behind\n", 18);
    }
    umount("/mnt");
}
static void child(int threads)
{
    if (fork() != 0) return;
    setsid(); /* or the end of init's session would hang it up */
    if (threads) more(spin);
    for (;;) { usleep(20000); write(1, "ends: a child lives\n", 20); }
}
int main(int argc, char **argv)
{
    int i;
    self = argv[0];
    kind = argc > 1 ? argv[1] : "second";
    write(1, "ends: begun\n", 12);
    before();
    if (!strcmp(kind, "alone")) exit(3);
    if (!strcmp(kind, "second")) { more(stay); exit(3); }
    /* the first thread ends first; musl's lock of the threads is not its to clear */
    if (!strcmp(kind, "first")) { more(later); syscall(SYS_set_tid_address, 0); syscall(SYS_exit, 0); }
    if (!strcmp(kind, "signal")) { child(0); more(stay); usleep(30000); kill(getpid(), SIGKILL); for (;;) pause(); }
    if (!strcmp(kind, "many")) { child(1); child(1); for (i = 0; i < 5; i++) more(spin); more(later); for (;;) pause(); }
    if (!strcmp(kind, "exec")) { more(image); for (;;) pause(); }
    if (!strcmp(kind, "fifo")) { more(fifo); usleep(2000); exit(3); }
    exit(7);
}
