/*
 * callholds: how often each signal, id and limit call takes the big lock.
 *
 * Chooses itself for debugfs's bkl/calls (mounted on /mnt), makes each call
 * 100 times, handlers and faults among them, and prints each call that took
 * the lock and what else of this thread did.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define TIMES 100

struct call {
    const char *name;
    int nr;
};
#define C(x) {#x, SYS_##x}
static const struct call calls[] = {
    C(kill), C(tkill), C(tgkill), C(rt_sigqueueinfo), C(rt_tgsigqueueinfo), C(pidfd_send_signal),
    C(rt_sigaction), C(rt_sigprocmask), C(rt_sigpending), C(rt_sigsuspend), C(pause),
    C(rt_sigtimedwait), C(sigaltstack), C(rt_sigreturn), C(getpid), C(gettid), C(getppid),
    C(getpgid), C(getsid), C(setsid), C(setpgid), C(getuid), C(setuid), C(setgid), C(setreuid),
    C(setregid), C(setresuid), C(setresgid), C(setfsuid), C(setfsgid), C(setgroups), C(getgroups),
    C(capget), C(capset), C(umask), C(personality), C(getrlimit), C(setrlimit), C(prlimit64),
#ifdef __i386__
    C(signal), C(sigaction), C(sigprocmask), C(sigpending), C(sigsuspend), C(sigreturn),
    C(sgetmask), C(ssetmask), C(ugetrlimit), C(setuid32), C(setgid32), C(setreuid32),
    C(setregid32), C(setresuid32), C(setresgid32), C(setfsuid32), C(setfsgid32), C(setgroups32),
    {"rt_sigtimedwait_time64", 421},
#endif
};
#define NCALLS ((int)(sizeof(calls) / sizeof(calls[0])))

static sigjmp_buf back;
static void none(int s)
{
    (void)s;
}

static void info(int s, siginfo_t *i, void *u)
{
    (void)s;
    (void)i;
    (void)u;
}

static void fault(int s)
{
    (void)s;
    siglongjmp(back, 1);
}

static void work(pid_t child, int pidfd)
{
    struct sigaction act;
    struct rlimit lim;
    unsigned long set[2] = {0, 0}, usr1[2] = {1ul << (SIGUSR1 - 1), 0};
    unsigned cap[2] = {0x20080522u, 0}, data[6];
    unsigned char si[128];
    long now[2] = {0, 0};
    long long now64[2] = {0, 0};
    stack_t ss;
    pid_t me = getpid();
    int i;

    memset(&act, 0, sizeof(act));
    for (i = 0; i < TIMES; i++) {
        act.sa_flags = i & 1 ? SA_SIGINFO : 0;
        act.sa_sigaction = i & 1 ? info : (void (*)(int, siginfo_t *, void *))none;
        sigaction(SIGUSR1, &act, NULL);
        kill(me, SIGUSR1);
        syscall(SYS_tkill, me, SIGUSR1);
        syscall(SYS_tgkill, me, me, SIGUSR1);
        memset(si, 0, sizeof(si));
        ((int *)si)[0] = SIGUSR1;
        ((int *)si)[2] = -1;
        syscall(SYS_rt_sigqueueinfo, me, SIGUSR1, si);
        syscall(SYS_rt_tgsigqueueinfo, me, me, SIGUSR1, si);
        syscall(SYS_pidfd_send_signal, pidfd, SIGUSR1, NULL, 0);
        syscall(SYS_rt_sigprocmask, SIG_BLOCK, usr1, NULL, 8);
        kill(me, SIGUSR1);
        syscall(SYS_rt_sigpending, data, 8);
        syscall(SYS_rt_sigsuspend, set, 8);
        kill(me, SIGUSR1);
        syscall(SYS_rt_sigtimedwait, usr1, NULL, now, 8);
        syscall(SYS_rt_sigtimedwait, usr1, NULL, now, 8);
        syscall(SYS_rt_sigprocmask, SIG_SETMASK, set, NULL, 8);
        memset(&ss, 0, sizeof(ss));
        ss.ss_flags = SS_DISABLE;
        syscall(SYS_sigaltstack, &ss, NULL);
        getppid();
        syscall(SYS_getpid);
        syscall(SYS_gettid);
        getpgid(child);
        getsid(child);
        setsid();
        setpgid(child, child);
        syscall(SYS_getuid);
        syscall(SYS_setuid, 0);
        syscall(SYS_setgid, 0);
        syscall(SYS_setreuid, 0, 0);
        syscall(SYS_setregid, 0, 0);
        syscall(SYS_setresuid, 0, 0, 0);
        syscall(SYS_setresgid, 0, 0, 0);
        syscall(SYS_setfsuid, 0);
        syscall(SYS_setfsgid, 0);
        syscall(SYS_getgroups, 0, NULL);
        syscall(SYS_setgroups, 0, NULL);
        syscall(SYS_capget, cap, data);
        syscall(SYS_capset, cap, data);
        syscall(SYS_umask, 022);
        syscall(SYS_personality, 0xffffffffu);
        syscall(SYS_getrlimit, RLIMIT_CORE, &lim);
        syscall(SYS_setrlimit, RLIMIT_CORE, &lim);
        prlimit(0, RLIMIT_CORE, NULL, &lim);
        prlimit(0, RLIMIT_CORE, &lim, NULL);
#ifdef __i386__
        syscall(SYS_signal, SIGUSR2, SIG_IGN);
        syscall(SYS_sigaction, SIGUSR2, NULL, data);
        syscall(SYS_sigprocmask, SIG_BLOCK, usr1, data);
        kill(me, SIGUSR1);
        syscall(SYS_sigpending, data);
        syscall(SYS_sigsuspend, 0, 0, 0);
        syscall(SYS_ssetmask, 0);
        syscall(SYS_sgetmask);
        syscall(SYS_ugetrlimit, RLIMIT_CORE, &lim);
        syscall(SYS_setuid32, 0);
        syscall(SYS_setgid32, 0);
        syscall(SYS_setreuid32, 0, 0);
        syscall(SYS_setregid32, 0, 0);
        syscall(SYS_setresuid32, 0, 0, 0);
        syscall(SYS_setresgid32, 0, 0, 0);
        syscall(SYS_setfsuid32, 0);
        syscall(SYS_setfsgid32, 0);
        syscall(SYS_setgroups32, 0, NULL);
        syscall(421, usr1, NULL, now64, 8);
        /* i686's own table has no ssetmask or sigsuspend. */
        syscall(SYS_rt_sigprocmask, SIG_SETMASK, set, NULL, 8);
#endif
        if (sigsetjmp(back, 1) == 0) {
            *(volatile int *)0 = 1;
        }
    }
    for (i = 0; i < TIMES; i++) {
        pause();
    }
}

int main(void)
{
    static char text[1 << 18];
    char line[64];
    int fd, k, pidfd, held = 0, made = 0;
    ssize_t n;
    pid_t me = getpid(), c, p;
    char *at;

    signal(SIGSEGV, fault);
    signal(SIGUSR1, none);
    c = fork();
    if (c == 0) {
        for (;;) {
            pause();
        }
    }
    p = fork();
    if (p == 0) {
        sleep(1);
        for (;;) {
            usleep(200);
            kill(me, SIGUSR1);
        }
    }
    pidfd = syscall(SYS_pidfd_open, me, 0);
    fd = open("/mnt/bkl/calls", O_RDWR);
    snprintf(line, sizeof(line), "thread %d", (int)me);
    if (fd < 0 || write(fd, line, strlen(line)) < 0) {
        printf("callholds: bkl/calls: %s\n", strerror(errno));
        return 1;
    }
    work(c, pidfd);
    n = pread(fd, text, sizeof(text) - 1, 0);
    kill(c, SIGKILL);
    kill(p, SIGKILL);
    if (n <= 0) {
        printf("callholds: read: %s\n", strerror(errno));
        return 1;
    }
    text[n] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n")) {
        unsigned nr, count, wall, holds, us;
        char kind[16];
        const char *name = NULL;
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &nr, &count, &wall, &holds, &us) != 6) {
            continue;
        }
        for (k = 0; strcmp(kind, "syscall") == 0 && k < NCALLS; k++) {
            if (calls[k].nr == (int)nr) {
                name = calls[k].name;
            }
        }
        if (name) {
            made++;
            held += holds != 0;
        }
        if (name && holds) {
            printf("callholds: %s: %u calls, %u holds\n", name, count, holds);
        } else if (holds) {
            printf("callholds: other: %s\n", at);
        }
    }
    printf("callholds: %d of %d calls seen, %d took the big lock\n", made, NCALLS, held);
    return held != 0;
}
