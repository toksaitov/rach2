/*
 * sigrace MODE ROUNDS [WIDTH]: races of the signals' calls, forced.
 *
 * cont: a child is sent SIGTSTP and, up to WIDTH turns later, SIGCONT. It must
 * run on: a SIGCONT that comes between the take of the stop signal and the
 * stop cancels the stop.
 * mark: a child changes its blocked signals, which computes its mark for
 * signals anew, while it is sent a SIGUSR1. The handler must run although the child makes no
 * other call.
 * reset: two threads are each sent a SIGWINCH whose handler has SA_RESETHAND.
 * It must run once.
 * core: two threads of a child fault at once. The child must end by SIGSEGV
 * with a core, and the file must be whole.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile unsigned *shared; /* 0: turns or rounds asked, 1: seen, 2: again */
static unsigned seed = 12345;

static void spin(unsigned n)
{
    volatile unsigned i;
    for (i = 0; i < n; i++) {
    }
}

static unsigned pick(unsigned n)
{
    seed = seed * 1103515245u + 12345u;
    return n ? (seed >> 8) % n : 0;
}

static long long now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000ll + t.tv_nsec / 1000000;
}

static int moves(volatile unsigned *word, unsigned from, int ms)
{
    long long end = now_ms() + ms;
    while (*word == from) {
        if (now_ms() > end) {
            return 0;
        }
    }
    return 1;
}

static int cont(int rounds, unsigned width)
{
    int i, lost = 0;
    pid_t c = fork();
    if (c == 0) {
        for (;;) {
            shared[0]++;
        }
    }
    moves(&shared[0], 0, 5000);
    for (i = 0; i < rounds; i++) {
        kill(c, SIGTSTP);
        spin(pick(width));
        kill(c, SIGCONT);
        spin(width);
        if (!moves(&shared[0], shared[0], 500)) {
            lost++;
            kill(c, SIGCONT);
            moves(&shared[0], shared[0], 500);
        }
    }
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    printf("sigrace: cont: %d rounds, %d left stopped\n", rounds, lost);
    return lost != 0;
}

static void on_usr1(int s)
{
    (void)s;
    shared[1] = shared[0];
}

static void mark_child(void)
{
    sigset_t set[2];
    unsigned done = 0;
    signal(SIGUSR1, on_usr1);
    sigemptyset(&set[0]);
    sigemptyset(&set[1]);
    sigaddset(&set[1], SIGUSR2);
    shared[1] = 0;
    shared[3] = 1;
    for (;;) {
        while (shared[0] == done) {
        }
        done = shared[0];
        sigprocmask(SIG_SETMASK, &set[done & 1u], NULL);
        while (shared[1] != done && shared[2] != done) {
        }
        if (shared[1] != done) {
            sigprocmask(SIG_SETMASK, &set[~done & 1u], NULL);
            sigprocmask(SIG_SETMASK, &set[done & 1u], NULL);
        }
        while (shared[1] != done) {
        }
    }
}

static int mark(int rounds, unsigned width)
{
    int i, lost = 0;
    pid_t c = fork();
    if (c == 0) {
        mark_child();
    }
    moves(&shared[3], 0, 5000);
    for (i = 1; i <= rounds; i++) {
        shared[0] = (unsigned)i;
        spin(pick(width));
        kill(c, SIGUSR1);
        if (!moves(&shared[1], (unsigned)i - 1u, 300)) {
            lost++;
            shared[2] = (unsigned)i;
            if (!moves(&shared[1], (unsigned)i - 1u, 2000)) {
                printf("sigrace: mark: round %d never came\n", i);
                break;
            }
        }
    }
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    printf("sigrace: mark: %d rounds, %d signals unseen\n", rounds, lost);
    return lost != 0;
}

static volatile unsigned ran, turn, drained[2], ready[2];
static volatile pid_t tids[2];

static void on_winch(int s)
{
    (void)s;
    __sync_fetch_and_add(&ran, 1);
}

static __thread volatile int last;

static void on_last(int s)
{
    (void)s;
    last = 1;
}

static void *reset_thread(void *arg)
{
    int me = arg != NULL;
    unsigned seen = 0;
    tids[me] = (pid_t)syscall(SYS_gettid);
    for (;;) {
        ready[me] = seen + 1;
        while (!last) {
        }
        last = 0;
        seen++;
        drained[me] = seen;
        while (turn != seen) {
        }
    }
    return NULL;
}

static int reset(int rounds)
{
    struct sigaction act;
    sigset_t all;
    pthread_t t[2];
    int i, k, twice = 0, never = 0;

    memset(&act, 0, sizeof(act));
    act.sa_handler = on_last;
    sigaction(SIGRTMIN + 2, &act, NULL);
    pthread_create(&t[0], NULL, reset_thread, NULL);
    pthread_create(&t[1], NULL, reset_thread, (void *)1);
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, NULL);
    for (i = 1; i <= rounds; i++) {
        while (ready[0] != (unsigned)i || ready[1] != (unsigned)i) {
        }
        ran = 0;
        act.sa_handler = on_winch;
        act.sa_flags = SA_RESETHAND;
        sigaction(SIGWINCH, &act, NULL);
        for (k = 0; k < 2; k++) {
            syscall(SYS_tgkill, getpid(), tids[k], SIGWINCH);
        }
        for (k = 0; k < 2; k++) {
            syscall(SYS_tgkill, getpid(), tids[k], SIGRTMIN + 2);
        }
        while (drained[0] != (unsigned)i || drained[1] != (unsigned)i) {
        }
        twice += ran > 1;
        never += ran == 0;
        turn = (unsigned)i;
    }
    printf("sigrace: reset: %d rounds, %d ran the handler twice, %d never\n", rounds, twice, never);
    return twice != 0 || never != 0;
}

static void *fault_thread(void *arg)
{
    unsigned me = arg != NULL;
    __sync_fetch_and_add(&ran, 1);
    while (ran != 2) {
    }
    spin(me ? shared[4] : 0);
    *(volatile int *)0 = 1;
    return NULL;
}

/** Count the core files here and remove them; `*whole` counts those that end
 * where their last program header says. */
static int cores(int *whole)
{
    DIR *d = opendir(".");
    struct dirent *e;
    int n = 0;
    while (d && (e = readdir(d))) {
        unsigned char h[64];
        unsigned long long end = 0, off, size;
        struct stat st;
        int fd, i, num, step, at;
        if (strncmp(e->d_name, "core", 4) != 0) {
            continue;
        }
        n++;
        fd = open(e->d_name, O_RDONLY);
        if (fd >= 0 && fstat(fd, &st) == 0 && pread(fd, h, 64, 0) == 64 &&
            memcmp(h, "\177ELF", 4) == 0) {
            int wide = h[4] == 2;
            num = wide ? h[56] | h[57] << 8 : h[44] | h[45] << 8;
            step = wide ? 56 : 32;
            at = wide ? 64 : 52;
            for (i = 0; i < num; i++) {
                unsigned char p[56];
                if (pread(fd, p, step, at + i * step) != step) {
                    break;
                }
                if (wide) {
                    memcpy(&off, p + 8, 8);
                    memcpy(&size, p + 32, 8);
                } else {
                    unsigned a, b;
                    memcpy(&a, p + 4, 4);
                    memcpy(&b, p + 16, 4);
                    off = a;
                    size = b;
                }
                end = off + size > end ? off + size : end;
            }
            *whole += i == num && num > 0 && (unsigned long long)st.st_size == end;
        }
        close(fd);
        unlink(e->d_name);
    }
    closedir(d);
    return n;
}

static int core(int rounds, unsigned width)
{
    struct rlimit most = {RLIM_INFINITY, RLIM_INFINITY};
    int i, files = 0, whole = 0, bad = 0, hung = 0;

    mkdir("/tmp/cores", 0755);
    if (chdir("/tmp/cores") != 0 || setrlimit(RLIMIT_CORE, &most) != 0) {
        printf("sigrace: core: no directory or limit\n");
        return 1;
    }
    for (i = 0; i < rounds; i++) {
        long long end;
        int st = 0;
        pid_t c;
        shared[4] = pick(width);
        c = fork();
        if (c == 0) {
            pthread_t t[2];
            pthread_create(&t[0], NULL, fault_thread, NULL);
            pthread_create(&t[1], NULL, fault_thread, (void *)1);
            pthread_join(t[0], NULL);
            _exit(7);
        }
        for (end = now_ms() + 5000; waitpid(c, &st, WNOHANG) != c;) {
            struct timespec nap = {0, 200000};
            if (now_ms() > end) {
                hung++;
                break;
            }
            nanosleep(&nap, NULL);
        }
        if (hung) {
            kill(c, SIGKILL);
            break;
        }
        bad += !(WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV && WCOREDUMP(st));
        files += cores(&whole);
    }
    printf("sigrace: core: %d rounds, %d files, %d whole, %d wrong statuses, %d hung\n", i, files,
           whole, bad, hung);
    return bad || hung || files != rounds || whole != rounds;
}

int main(int argc, char **argv)
{
    const char *mode = argc > 1 ? argv[1] : "";
    int rounds = argc > 2 ? atoi(argv[2]) : 1000, rc = 2;
    unsigned width = argc > 3 ? (unsigned)atoi(argv[3]) : 4000;

    shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (strcmp(mode, "cont") == 0) {
        rc = cont(rounds, width);
    } else if (strcmp(mode, "mark") == 0) {
        rc = mark(rounds, width);
    } else if (strcmp(mode, "reset") == 0) {
        rc = reset(rounds);
    } else if (strcmp(mode, "core") == 0) {
        rc = core(rounds, width);
    }
    return rc;
}
