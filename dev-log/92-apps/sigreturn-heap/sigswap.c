/*
 * sigswap: sigreturns whose floating-point state the kernel must page in.
 *
 * A first signal's handler copies the frame's state as a template. Each page
 * of a pool of POOL pages gets the template, with a marker of its own in
 * xmm0 and random bytes wherever the load allows, so that zswap refuses the
 * page and memory pressure sends it to the swap disk. Then, round after
 * round, a signal's handler points the frame's state at the next pool page,
 * and the code after the return reads xmm0, which must be that page's
 * marker. The rounds in which the process took a fault across the return,
 * and a major one, are counted.
 *
 *   sigswap OUT    writes "ROUNDS FAULTED MAJOR WRONG" to OUT every 256
 *                  rounds; exits 1 at the first wrong xmm0
 */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define POOL 8192
#define PAGE 4096

/* The bytes of the frame's state before its fxsave or XSAVE image: the
 * i386 frame's x87 part, status word and magic word. */
#if defined __x86_64__
#define PREFIX 0
#else
#define PREFIX 112
#endif

static unsigned char tmpl[PAGE];
static unsigned long tsize;
static volatile int capture = 1;
static unsigned char *volatile target;

/* The process's minor faults and major faults, as faults_now read them. */
static unsigned long minflt, majflt;

/**
 * Take the first frame's state as the template, of the size its software
 * bytes give, and point every later frame's state at `target`.
 */
static void handler(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;
    unsigned char *fp = (unsigned char *)uc->uc_mcontext.fpregs;
    unsigned int magic, size;

    (void)sig;
    (void)si;
    if (capture) {
        memcpy(&magic, fp + PREFIX + 464, 4);
        memcpy(&size, fp + PREFIX + 468, 4);
        tsize = magic == 0x46505853u ? size : (PREFIX ? 624 : 512);
        if (tsize <= PAGE) {
            memcpy(tmpl, fp, tsize);
        }
        capture = 0;
        return;
    }
    uc->uc_mcontext.fpregs = (void *)target;
}

/** The process's faults, minor and major, from fields 10 and 12 of its
 * stat, which are left in `minflt` and `majflt`. */
static unsigned long faults_now(void)
{
    char buf[512], *p;
    int fd = open("/proc/self/stat", O_RDONLY), n, field = 2;

    if (fd < 0) {
        return 0;
    }
    n = (int)read(fd, buf, sizeof(buf) - 1);
    close(fd);
    buf[n > 0 ? n : 0] = 0;
    for (p = strrchr(buf, ')'); p && *p; p++) {
        if (*p == ' ' && (++field == 10 || field == 12)) {
            unsigned long v = 0;

            for (p++; *p >= '0' && *p <= '9'; p++) {
                v = v * 10 + (unsigned long)(*p - '0');
            }
            p--;
            if (field == 10) {
                minflt = v;
            } else {
                majflt = v;
                return minflt + majflt;
            }
        }
    }
    return 0;
}

/** Clear xmm0, send SIGUSR1 to `pid` by the system call, and store xmm0 at
 * `out` as the return from the handler left it. */
static void kill_read(int pid, unsigned char *out)
{
#if defined __x86_64__
    long rax = 62;
    __asm__ __volatile__("pxor %%xmm0, %%xmm0\n\tsyscall\n\tmovdqu %%xmm0, (%3)"
                         : "+a"(rax)
                         : "D"((long)pid), "S"((long)SIGUSR1), "r"(out)
                         : "rcx", "r11", "memory", "xmm0");
#else
    long eax = 37;
    __asm__ __volatile__("pxor %%xmm0, %%xmm0\n\tint $0x80\n\tmovdqu %%xmm0, (%3)"
                         : "+a"(eax)
                         : "b"((long)pid), "c"((long)SIGUSR1), "r"(out)
                         : "memory", "xmm0");
#endif
}

/** Fill the pool, then return through each of its pages in turn, every
 * 10 ms, for ever. */
int main(int argc, char **argv)
{
    struct sigaction sa;
    struct timespec pause = {0, 10000000};
    unsigned char *pool, got[16], want[16];
    unsigned long round, faulted = 0, majors = 0, wrong = 0, before, beforemaj, i, j;
    unsigned long x = 2463534242ul;
    char line[96];
    int pid = getpid(), fd;

    if (argc != 2) {
        return 2;
    }
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = handler;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGUSR1, &sa, 0);
    kill(pid, SIGUSR1);
    if (tsize == 0 || tsize > PAGE - 16) {
        fprintf(stderr, "sigswap: frame state of %lu bytes\n", tsize);
        return 2;
    }
    pool = mmap(0, (size_t)POOL * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (pool == MAP_FAILED) {
        return 2;
    }
    for (i = 0; i < POOL; i++) {
        unsigned char *p = pool + i * PAGE;

        /* Random bytes but for the x87 environment and MXCSR, xmm0, the
         * software bytes, the header and FP_XSTATE_MAGIC2. */
        for (j = 0; j < PAGE; j++) {
            x ^= x << 13, x ^= x >> 7, x ^= x << 17;
            p[j] = (unsigned char)x;
        }
        memcpy(p, tmpl, PREFIX + 32);
        memcpy(p + PREFIX + 416, tmpl + PREFIX + 416, 576 - 416);
        memcpy(p + tsize - 4, tmpl + tsize - 4, 4);
        memcpy(p + PREFIX + 160, &i, sizeof(i));
        memset(p + PREFIX + 160 + sizeof(i), 0x5a, 16 - sizeof(i));
    }
    printf("sigswap: frame state %lu bytes, pool %d pages\n", tsize, POOL);
    fflush(stdout);
    for (round = 1;; round++) {
        i = round % POOL;
        target = pool + i * PAGE;
        memcpy(want, &i, sizeof(i));
        memset(want + sizeof(i), 0x5a, 16 - sizeof(i));
        before = faults_now();
        beforemaj = majflt;
        kill_read(pid, got);
        if (faults_now() != before) {
            faulted++;
        }
        if (majflt != beforemaj) {
            majors++;
        }
        if (memcmp(got, want, 16) != 0) {
            wrong++;
        }
        if (round % 256 == 0 || wrong) {
            fd = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd >= 0) {
                write(fd, line,
                      (size_t)snprintf(line, sizeof(line), "%lu %lu %lu %lu\n", round, faulted,
                                       majors, wrong));
                close(fd);
            }
            if (wrong) {
                return 1;
            }
        }
        nanosleep(&pause, 0);
    }
}
