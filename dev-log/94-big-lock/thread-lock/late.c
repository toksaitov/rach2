/* late: a traced parent is told of one child's stop while another child ends,
 * whose wake of the parent comes late (late.py): its tracer asks for its
 * registers at the stop that the parent makes as its wait4 returns. As
 * process 1, on x86-64 alone, whose call number it reads by its name. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 5

static volatile int *stops; /* the round in which the stopping child stops */

static void nap(int us)
{
    struct timespec t = {0, us * 1000};

    nanosleep(&t, NULL);
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** The tracee: in each round one child stops and another ends a millisecond
 * after, while it waits for the first. */
static void tracee(void)
{
    int i;

    ptrace(PTRACE_TRACEME, 0, 0, 0);
    raise(SIGSTOP);
    prctl(PR_SET_NAME, "late", 0, 0, 0);
    for (i = 1; i <= ROUNDS; i++) {
        pid_t ends, halts;
        double at;

        ends = fork();
        if (ends == 0) {
            while (*stops != i) {
            }
            at = now();
            while (now() - at < 0.001) {
            }
            _exit(0);
        }
        halts = fork();
        if (halts == 0) {
            nap(100000);
            *stops = i;
            kill(getpid(), SIGSTOP);
            _exit(0);
        }
        syscall(SYS_wait4, halts, NULL, WUNTRACED, NULL);
        kill(halts, SIGKILL);
        syscall(SYS_wait4, halts, NULL, 0, NULL);
        syscall(SYS_wait4, ends, NULL, 0, NULL);
    }
    _exit(0);
}

int main(void)
{
    struct user_regs_struct regs;
    int st, asked = 0, refused = 0, entry = 0;
    long call = -1;
    pid_t pid;

    setvbuf(stdout, NULL, _IONBF, 0);
    stops = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    pid = fork();
    if (pid == 0) {
        tracee();
    }
    waitpid(pid, &st, __WALL);
    ptrace(PTRACE_SETOPTIONS, pid, 0, PTRACE_O_TRACESYSGOOD);
    ptrace(PTRACE_SYSCALL, pid, 0, 0);
    for (;;) {
        while (waitpid(pid, &st, WNOHANG | __WALL) == 0) {
        }
        if (WIFEXITED(st) || WIFSIGNALED(st)) {
            break;
        }
        if (WSTOPSIG(st) == (SIGTRAP | 0x80)) {
            entry = !entry;
            if (!entry && call == SYS_wait4) {
                nap(8000); /* the late wake comes now */
            }
            asked++;
            if (ptrace(PTRACE_GETREGS, pid, 0, &regs) != 0) {
                refused++;
                printf("late: request %d on a stopped tracee: %s\n", asked, strerror(errno));
                while (ptrace(PTRACE_GETREGS, pid, 0, &regs) != 0) {
                    nap(1000);
                }
            }
            call = regs.orig_rax;
            ptrace(PTRACE_SYSCALL, pid, 0, 0);
        } else {
            ptrace(PTRACE_SYSCALL, pid, 0, WSTOPSIG(st) == SIGSTOP ? 0 : WSTOPSIG(st));
        }
    }
    printf("late: %d rounds, %d requests, %d refused\n", ROUNDS, asked, refused);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
