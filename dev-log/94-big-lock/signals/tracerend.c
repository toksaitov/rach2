/*
 * tracerend ROUNDS: what a tracee meets when its tracer is killed.
 *
 * mode 0: a child makes system calls with random pauses; its tracer follows
 * them with PTRACE_O_TRACESYSGOOD, as strace does, and is killed. The child
 * must live on. mode 1: the same with PTRACE_O_EXITKILL: it must die.
 * mode 2: the child is stopped for a SIGUSR1 when the tracer is killed: its
 * handler must run, as on Linux.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define OPT_SYSGOOD  1
#define OPT_EXITKILL 0x100000

static volatile unsigned *shared; /* 0: calls, 1: handler runs, 2: tracer ready */

static void on_usr1(int s)
{
    (void)s;
    shared[1]++;
}

static void spin(unsigned n)
{
    volatile unsigned i;
    for (i = 0; i < n; i++) {
    }
}

static void nap_us(long us)
{
    struct timespec ts = {us / 1000000, us % 1000000 * 1000};
    nanosleep(&ts, NULL);
}

static void tracee(int mode)
{
    unsigned r = (unsigned)getpid() * 7919u;
    signal(SIGUSR1, on_usr1);
    for (;;) {
        r = r * 1103515245u + 12345u;
        if (mode != 2) {
            syscall(SYS_getppid);
        }
        shared[0]++;
        spin((r >> 16) % 20000u);
    }
}

static void tracer(pid_t c, int mode)
{
    int st;
    long opts = OPT_SYSGOOD | (mode == 1 ? OPT_EXITKILL : 0);
    if (ptrace(PTRACE_SEIZE, c, 0, opts) != 0 || ptrace(PTRACE_INTERRUPT, c, 0, 0) != 0) {
        _exit(3);
    }
    while (waitpid(c, &st, __WALL) == c && WIFSTOPPED(st)) {
        if (mode == 2) {
            if (WSTOPSIG(st) == SIGUSR1) {
                shared[2] = 2;
                for (;;) {
                    pause();
                }
            }
            shared[2] = 1;
        }
        ptrace(PTRACE_SYSCALL, c, 0, 0);
        shared[2] = shared[2] ? shared[2] : 1;
    }
    _exit(0);
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 300, mode, i;
    unsigned r = 12345;

    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (mode = 0; mode < 3; mode++) {
        int died = 0, trapped = 0, lived = 0, ran = 0, other = 0;
        for (i = 0; i < rounds; i++) {
            pid_t c, t;
            int st = 0, n;
            shared[0] = shared[1] = shared[2] = 0;
            c = fork();
            if (c == 0) {
                tracee(mode);
            }
            while (shared[0] == 0) {
                nap_us(20);
            }
            t = fork();
            if (t == 0) {
                tracer(c, mode);
            }
            for (n = 0; n < 5000 && shared[2] == 0; n++) {
                nap_us(20);
            }
            if (mode == 2) {
                kill(c, SIGUSR1);
                for (n = 0; n < 5000 && shared[2] != 2; n++) {
                    nap_us(20);
                }
            }
            r = r * 1103515245u + 12345u;
            nap_us(100 + (r >> 16) % 300);
            kill(t, SIGKILL);
            waitpid(t, &st, 0);
            nap_us(mode == 1 ? 3000 : 1000);
            st = 0;
            if (waitpid(c, &st, WNOHANG) == c) {
                died++;
                trapped += WIFSIGNALED(st) && WTERMSIG(st) == SIGTRAP;
                other += !(WIFSIGNALED(st) && (WTERMSIG(st) == SIGTRAP || WTERMSIG(st) == SIGKILL));
            } else {
                unsigned before = shared[0];
                nap_us(500);
                lived += shared[0] != before;
                ran += shared[1] == 1;
                kill(c, SIGKILL);
                waitpid(c, &st, 0);
            }
        }
        printf("tracerend: mode %d: %d rounds, %d died (%d by SIGTRAP, %d otherwise), %d ran on, %d "
               "ran the handler\n",
               mode, rounds, died, trapped, other, lived, ran);
        fflush(stdout);
    }
    return 0;
}
