/*
 * gcstorm: what a managed runtime such as Unity's editor asks of the kernel
 * under memory pressure, with every answer checked. x86-64 only.
 *
 * WORKERS threads each load the vector registers, eight general registers
 * and MXCSR with values of their own, take a fault on a guard page that a
 * SIGSEGV handler on the alternate stack answers by moving RIP past the load
 * and setting RBX, as Mono answers a null reference in managed code, spin,
 * and check that every value came back. A collector thread stops them all
 * every few milliseconds as Boehm's collector does: SIGPWR, whose handler
 * acknowledges and waits in sigsuspend for SIGXCPU. Every handler overwrites
 * the vector registers and MXCSR before it returns, so that a return that
 * did not restore the frame's state shows. Each worker also keeps
 * ANON_MIB / WORKERS of anonymous memory, a known word in each page, which
 * pressure sends to swap, and maps and unmaps a megabyte now and then. Two
 * readers check random pages of a FILE_MIB file in DIR, through a shared
 * mapping and through pread, whose pages reclaim drops and reads back. A
 * writer keeps a 64 MiB database file as LMDB keeps Unity's asset database:
 * it writes pages with pwrite and syncs them with fdatasync, and checks
 * through a shared mapping of the file that each write shows there at once
 * and that every page holds its last write.
 *
 *   gcstorm DIR SECONDS [WORKERS [ANON_MIB [FILE_MIB]]]
 *
 * Defaults: 24 workers, 512 MiB, 512 MiB. A line `gcstorm: progress: ...`
 * goes to standard output every 10 s, `gcstorm: wrong: ...` to standard
 * error for each of the first 20 wrong values, and `gcstorm: result: ...` at
 * the end. The status is 0 when nothing was wrong, 1 when something was, 2
 * for a wrong usage or a setup that failed, and 3 when a SIGSEGV hit an
 * address other than the guard page, after a line that names it.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdarg.h>
#include <stddef.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define PAGE 4096
#define MAXW 256
#define MARK 0x5eb5eb5eb5eb5eb5ull
#define SPINS 100000
#define USER_MXCSR 0x7f80u /* the default 0x1f80 with rounding toward zero */
#define TRASH_MXCSR 0x3f80u

struct worker {
    pthread_t tid;
    int id;
    unsigned char *anon;
    size_t pages;
    uint64_t gen;
    uint64_t seed;
    volatile unsigned long rounds, anon_checks;
    unsigned char *alt;
};

static struct worker workers[MAXW];
static int nworkers = 24;
static unsigned char *guard;
static volatile int stopping;
static volatile unsigned long stops, faults, file_checks, db_checks, wrongs;
static volatile uint64_t stop_gen, restart_gen;
static sem_t acks;
static sigset_t wait_mask;
static unsigned char *file_map;
static size_t file_pages;
static int file_fd;
static int db_fd;
static unsigned char *db_map;

#define DB_PAGES 16384

static void say_wrong(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** Count a wrong value and describe the first 20 on standard error. */
static void say_wrong(const char *fmt, ...)
{
    va_list ap;
    unsigned long n = __atomic_add_fetch(&wrongs, 1, __ATOMIC_RELAXED);

    if (n > 20) {
        return;
    }
    va_start(ap, fmt);
    fputs("gcstorm: wrong: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static uint64_t mix(uint64_t x)
{
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdull;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ull;
    x ^= x >> 33;
    return x;
}

/** Overwrite the vector registers and MXCSR, as a handler's own work would. */
static void trash(void)
{
    unsigned int m = TRASH_MXCSR;

    __asm__ __volatile__("vpcmpeqd %%ymm0, %%ymm0, %%ymm0\n\t"
                         "vmovdqa %%ymm0, %%ymm1\n\t"
                         "vmovdqa %%ymm0, %%ymm2\n\t"
                         "vmovdqa %%ymm0, %%ymm3\n\t"
                         "vmovdqa %%ymm0, %%ymm4\n\t"
                         "vmovdqa %%ymm0, %%ymm5\n\t"
                         "vmovdqa %%ymm0, %%ymm6\n\t"
                         "vmovdqa %%ymm0, %%ymm7\n\t"
                         "vmovdqa %%ymm0, %%ymm8\n\t"
                         "vmovdqa %%ymm0, %%ymm9\n\t"
                         "vmovdqa %%ymm0, %%ymm10\n\t"
                         "vmovdqa %%ymm0, %%ymm11\n\t"
                         "vmovdqa %%ymm0, %%ymm12\n\t"
                         "vmovdqa %%ymm0, %%ymm13\n\t"
                         "vmovdqa %%ymm0, %%ymm14\n\t"
                         "vmovdqa %%ymm0, %%ymm15\n\t"
                         "ldmxcsr %0"
                         :
                         : "m"(m)
                         : "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8",
                           "xmm9", "xmm10", "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
}

/**
 * The guard page's fault: move past the three-byte load `movq (%rax), %rbx`
 * and give RBX the mark. A fault anywhere else is a crash: name it and die
 * of SIGSEGV, as a runtime's handler does for native code.
 */
static void on_segv(int sig, siginfo_t *si, void *ucv)
{
    ucontext_t *uc = ucv;
    unsigned char *rip = (unsigned char *)uc->uc_mcontext.gregs[REG_RIP];
    char line[200];
    int n;

    if ((unsigned char *)si->si_addr == guard && rip[0] == 0x48 && rip[1] == 0x8b &&
        rip[2] == 0x18) {
        uc->uc_mcontext.gregs[REG_RIP] += 3;
        uc->uc_mcontext.gregs[REG_RBX] = (greg_t)MARK;
        __atomic_add_fetch(&faults, 1, __ATOMIC_RELAXED);
        trash();
        return;
    }
    n = snprintf(line, sizeof(line),
                 "gcstorm: crash: SIGSEGV code %d at %p, rip %p, rsp %p, err 0x%llx, trap %llu\n",
                 si->si_code, si->si_addr, (void *)rip, (void *)uc->uc_mcontext.gregs[REG_RSP],
                 (unsigned long long)uc->uc_mcontext.gregs[REG_ERR],
                 (unsigned long long)uc->uc_mcontext.gregs[REG_TRAPNO]);
    if (n > 0 && write(2, line, (size_t)n) < 0) {
        n = 0;
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

/** The collector's stop: acknowledge, then wait for this stop's restart. */
static void on_suspend(int sig)
{
    uint64_t gen = __atomic_load_n(&stop_gen, __ATOMIC_ACQUIRE);

    (void)sig;
    trash();
    sem_post(&acks);
    while (__atomic_load_n(&restart_gen, __ATOMIC_ACQUIRE) < gen) {
        sigsuspend(&wait_mask);
    }
    trash();
}

static void on_restart(int sig)
{
    (void)sig;
    trash();
}

/* What one round loads and stores, at the offsets `round_regs` names. */
struct regs {
    unsigned char in[512];  /* 0: ymm0-15 to load */
    unsigned char out[512]; /* 512: ymm0-15 as stored */
    uint64_t gin[8];        /* 1024: r8-r15 to load */
    uint64_t gout[8];       /* 1088: r8-r15 as stored */
    uint64_t got;           /* 1152: RBX after the fault */
    uint32_t mx;            /* 1160: MXCSR as stored */
    uint32_t m;             /* 1164: MXCSR to load */
    unsigned char *bad;     /* 1168: the guard page */
} __attribute__((aligned(32)));

typedef char regs_layout[offsetof(struct regs, gout) == 1088 && offsetof(struct regs, got) == 1152 &&
                                 offsetof(struct regs, mx) == 1160 &&
                                 offsetof(struct regs, bad) == 1168
                             ? 1
                             : -1];

#define LOADY(n, off) "vmovdqu " #off "(%%rdi), %%ymm" #n "\n\t"
#define STOREY(n, off) "vmovdqu %%ymm" #n ", 512+" #off "(%%rdi)\n\t"
#define LOADR(n, off) "mov 1024+" #off "(%%rdi), %%r" #n "\n\t"
#define STORER(n, off) "mov %%r" #n ", 1088+" #off "(%%rdi)\n\t"

/**
 * One round on `r`, whose address stays in RDI throughout: load ymm0-15,
 * r8-r15 and MXCSR, take the guard page's fault, spin, and store them all
 * and RBX, which the handler set.
 */
static void round_regs(struct regs *r)
{
    __asm__ __volatile__(
        "ldmxcsr 1164(%%rdi)\n\t"
        LOADY(0, 0) LOADY(1, 32) LOADY(2, 64) LOADY(3, 96) LOADY(4, 128) LOADY(5, 160)
        LOADY(6, 192) LOADY(7, 224) LOADY(8, 256) LOADY(9, 288) LOADY(10, 320) LOADY(11, 352)
        LOADY(12, 384) LOADY(13, 416) LOADY(14, 448) LOADY(15, 480)
        LOADR(8, 0) LOADR(9, 8) LOADR(10, 16) LOADR(11, 24) LOADR(12, 32) LOADR(13, 40)
        LOADR(14, 48) LOADR(15, 56)
        "mov 1168(%%rdi), %%rax\n\t"
        "xor %%ebx, %%ebx\n\t"
        ".byte 0x48, 0x8b, 0x18\n\t" /* movq (%rax), %rbx */
        "mov %[spins], %%ecx\n\t"
        "1: dec %%rcx\n\t"
        "jnz 1b\n\t"
        "mov %%rbx, 1152(%%rdi)\n\t"
        STORER(8, 0) STORER(9, 8) STORER(10, 16) STORER(11, 24) STORER(12, 32) STORER(13, 40)
        STORER(14, 48) STORER(15, 56)
        STOREY(0, 0) STOREY(1, 32) STOREY(2, 64) STOREY(3, 96) STOREY(4, 128) STOREY(5, 160)
        STOREY(6, 192) STOREY(7, 224) STOREY(8, 256) STOREY(9, 288) STOREY(10, 320)
        STOREY(11, 352) STOREY(12, 384) STOREY(13, 416) STOREY(14, 448) STOREY(15, 480)
        "stmxcsr 1160(%%rdi)\n\t"
        "vzeroupper"
        :
        : "D"(r), [spins] "i"(SPINS)
        : "rax", "rbx", "rcx", "r8", "r9", "r10", "r11", "r12", "r13", "r14", "r15", "memory",
          "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7", "xmm8", "xmm9", "xmm10",
          "xmm11", "xmm12", "xmm13", "xmm14", "xmm15");
}

static uint64_t anon_word(const struct worker *w, size_t page, uint64_t gen)
{
    return mix(w->seed ^ (page << 20) ^ gen) | 1u;
}

/** Check one random page of the worker's memory and write its next value. */
static void anon_round(struct worker *w)
{
    size_t page = (size_t)(mix(w->seed + w->rounds) % w->pages);
    uint64_t *p = (uint64_t *)(w->anon + page * PAGE);
    uint64_t gen = p[1];
    uint64_t want = gen ? anon_word(w, page, gen) : 0;
    uint64_t tail = gen ? want ^ page : 0;

    if (p[0] != want || p[511] != tail) {
        say_wrong("worker %d anon page %zu: %016llx %016llx, gen %llu, wanted %016llx %016llx",
                  w->id, page, (unsigned long long)p[0], (unsigned long long)p[511],
                  (unsigned long long)gen, (unsigned long long)want, (unsigned long long)tail);
    }
    gen = ++w->gen;
    p[1] = gen;
    p[0] = anon_word(w, page, gen);
    p[511] = p[0] ^ page;
    w->anon_checks++;
}

static void *work(void *arg)
{
    struct worker *w = arg;
    static __thread struct regs r;
    stack_t ss;
    sigset_t open;
    int i;

    ss.ss_sp = w->alt;
    ss.ss_size = 65536;
    ss.ss_flags = 0;
    if (sigaltstack(&ss, NULL) != 0) {
        perror("gcstorm: sigaltstack");
        exit(2);
    }
    sigemptyset(&open);
    sigaddset(&open, SIGPWR);
    sigaddset(&open, SIGXCPU);
    pthread_sigmask(SIG_UNBLOCK, &open, NULL);
    while (!stopping) {
        uint64_t s = mix(((uint64_t)w->id << 40) ^ w->rounds);

        for (i = 0; i < 64; i++) {
            ((uint64_t *)r.in)[i] = mix(s + (uint64_t)i);
        }
        for (i = 0; i < 8; i++) {
            r.gin[i] = mix(s ^ (0x100u + (uint64_t)i));
        }
        memset(r.out, 0, sizeof(r.out));
        memset(r.gout, 0, sizeof(r.gout));
        r.got = 0;
        r.mx = 0;
        r.m = USER_MXCSR;
        r.bad = guard;
        round_regs(&r);
        if (memcmp(r.in, r.out, sizeof(r.in)) != 0) {
            for (i = 0; i < 16 && memcmp(r.in + 32 * i, r.out + 32 * i, 32) == 0; i++) {
            }
            say_wrong("worker %d round %lu: ymm%d %016llx.. wanted %016llx..", w->id, w->rounds, i,
                      (unsigned long long)((uint64_t *)r.out)[4 * i],
                      (unsigned long long)((uint64_t *)r.in)[4 * i]);
        }
        if (memcmp(r.gin, r.gout, sizeof(r.gin)) != 0) {
            for (i = 0; i < 8 && r.gin[i] == r.gout[i]; i++) {
            }
            say_wrong("worker %d round %lu: r%d %016llx wanted %016llx", w->id, w->rounds, 8 + i,
                      (unsigned long long)r.gout[i], (unsigned long long)r.gin[i]);
        }
        if (r.got != MARK) {
            say_wrong("worker %d round %lu: rbx %016llx after the fault", w->id, w->rounds,
                      (unsigned long long)r.got);
        }
        if (r.mx != USER_MXCSR) {
            say_wrong("worker %d round %lu: mxcsr 0x%x", w->id, w->rounds, r.mx);
        }
        anon_round(w);
        if ((w->rounds & 63) == 0) {
            unsigned char *m =
                mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

            if (m != MAP_FAILED) {
                for (i = 0; i < 256; i++) {
                    m[i * PAGE] = (unsigned char)i;
                }
                munmap(m, 1 << 20);
            }
        }
        w->rounds++;
    }
    return NULL;
}

static uint64_t file_word(size_t off)
{
    return mix(0xf11e000000000000ull ^ (uint64_t)off);
}

static void *read_file(void *arg)
{
    uint64_t seed = (uint64_t)(uintptr_t)arg, n = 0;
    uint64_t buf[512];
    int i;

    while (!stopping) {
        size_t page = (size_t)(mix(seed + n++) % file_pages);
        const uint64_t *p = (const uint64_t *)(file_map + page * PAGE);

        for (i = 0; i < 512; i += 37) {
            if (p[i] != file_word(page * PAGE + (size_t)i * 8)) {
                say_wrong("file page %zu word %d by its mapping: %016llx wanted %016llx", page, i,
                          (unsigned long long)p[i],
                          (unsigned long long)file_word(page * PAGE + (size_t)i * 8));
                break;
            }
        }
        page = (size_t)(mix(seed ^ n) % file_pages);
        if (pread(file_fd, buf, PAGE, (off_t)page * PAGE) == PAGE) {
            for (i = 0; i < 512; i += 29) {
                if (buf[i] != file_word(page * PAGE + (size_t)i * 8)) {
                    say_wrong("file page %zu word %d by pread: %016llx wanted %016llx", page, i,
                              (unsigned long long)buf[i],
                              (unsigned long long)file_word(page * PAGE + (size_t)i * 8));
                    break;
                }
            }
        }
        __atomic_add_fetch(&file_checks, 2, __ATOMIC_RELAXED);
    }
    return NULL;
}

static uint64_t db_word(size_t page, uint64_t gen, int i)
{
    return i == 0 ? gen : i == 1 ? (uint64_t)page : mix(((uint64_t)page << 32) ^ gen ^ (uint64_t)i);
}

/** Check that the mapping's page `page` holds write `gen`, or zeros for none,
 * at the words LMDB's header and a sample of its body would be read from. */
static void db_check(const char *how, const uint64_t *p, size_t page, uint64_t gen)
{
    int i;

    for (i = 0; i < 512; i += i < 2 ? 1 : 61) {
        uint64_t want = gen ? db_word(page, gen, i) : 0;

        if (p[i] != want) {
            say_wrong("db page %zu word %d %s: %016llx wanted %016llx, write %llu", page, i, how,
                      (unsigned long long)p[i], (unsigned long long)want,
                      (unsigned long long)gen);
            return;
        }
    }
}

static void *db(void *arg)
{
    static uint64_t gens[DB_PAGES];
    uint64_t buf[512], back[512], n = 0;
    int i;

    (void)arg;
    while (!stopping) {
        size_t page = (size_t)(mix(0xdbull + n) % DB_PAGES);
        uint64_t gen = ++gens[page];

        for (i = 0; i < 512; i++) {
            buf[i] = db_word(page, gen, i);
        }
        if (pwrite(db_fd, buf, PAGE, (off_t)page * PAGE) != PAGE) {
            say_wrong("db page %zu: pwrite failed", page);
            continue;
        }
        db_check("by the mapping after its write", (const uint64_t *)(db_map + page * PAGE), page,
                 gen);
        page = (size_t)(mix(0xdb0000ull ^ n) % DB_PAGES);
        db_check("by the mapping", (const uint64_t *)(db_map + page * PAGE), page, gens[page]);
        if (pread(db_fd, back, PAGE, (off_t)page * PAGE) == PAGE) {
            db_check("by pread", back, page, gens[page]);
        }
        if ((++n & 255) == 0) {
            fdatasync(db_fd);
        }
        __atomic_add_fetch(&db_checks, 3, __ATOMIC_RELAXED);
    }
    return NULL;
}

/** Stop every worker and start them again, as a stop-the-world collection
 * does; a worker that takes over 60 s to stop is named and the run ends. */
static void *collect(void *arg)
{
    struct timespec t;
    int i;

    (void)arg;
    while (!stopping) {
        uint64_t gen = __atomic_add_fetch(&stop_gen, 1, __ATOMIC_ACQ_REL);

        for (i = 0; i < nworkers; i++) {
            pthread_kill(workers[i].tid, SIGPWR);
        }
        for (i = 0; i < nworkers; i++) {
            clock_gettime(CLOCK_REALTIME, &t);
            t.tv_sec += 60;
            while (sem_timedwait(&acks, &t) != 0) {
                if (errno != EINTR) {
                    say_wrong("collection %llu: %d of %d workers stopped within 60 s",
                              (unsigned long long)gen, i, nworkers);
                    stopping = 1;
                    break;
                }
            }
            if (stopping) {
                break;
            }
        }
        usleep(500);
        __atomic_store_n(&restart_gen, gen, __ATOMIC_RELEASE);
        for (i = 0; i < nworkers; i++) {
            pthread_kill(workers[i].tid, SIGXCPU);
        }
        stops++;
        usleep(3000);
    }
    return NULL;
}

/** Write the file of FILE_MIB whose words `file_word` gives, and map it. */
static int make_file(const char *dir, size_t mib)
{
    char path[4096];
    uint64_t buf[512];
    size_t page, i;

    snprintf(path, sizeof(path), "%s/gcstorm.file", dir);
    file_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (file_fd < 0) {
        perror("gcstorm: file");
        return -1;
    }
    unlink(path);
    file_pages = mib * 256;
    for (page = 0; page < file_pages; page++) {
        for (i = 0; i < 512; i++) {
            buf[i] = file_word(page * PAGE + i * 8);
        }
        if (write(file_fd, buf, PAGE) != PAGE) {
            perror("gcstorm: file write");
            return -1;
        }
    }
    fsync(file_fd);
    file_map = mmap(NULL, file_pages * PAGE, PROT_READ, MAP_SHARED, file_fd, 0);
    snprintf(path, sizeof(path), "%s/gcstorm.db", dir);
    db_fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (db_fd < 0 || ftruncate(db_fd, (off_t)DB_PAGES * PAGE) != 0) {
        perror("gcstorm: database");
        return -1;
    }
    unlink(path);
    db_map = mmap(NULL, (size_t)DB_PAGES * PAGE, PROT_READ, MAP_SHARED, db_fd, 0);
    return file_map == MAP_FAILED || db_map == MAP_FAILED ? -1 : 0;
}

static int avx_on(void)
{
    unsigned int a, b, c, d, lo, hi;

    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 27)) || !(c & (1u << 28))) {
        return 0;
    }
    __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (lo & 6u) == 6u;
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    sigset_t block;
    pthread_t gc, rd[2], dbw;
    size_t anon_mib = 512, file_mib = 512;
    long seconds, t;
    int i;

    if (argc < 3) {
        fputs("usage: gcstorm DIR SECONDS [WORKERS [ANON_MIB [FILE_MIB]]]\n", stderr);
        return 2;
    }
    seconds = atol(argv[2]);
    if (argc > 3) {
        nworkers = atoi(argv[3]);
    }
    if (argc > 4) {
        anon_mib = (size_t)atol(argv[4]);
    }
    if (argc > 5) {
        file_mib = (size_t)atol(argv[5]);
    }
    if (nworkers < 1 || nworkers > MAXW || seconds < 1 || file_mib < 1) {
        fputs("gcstorm: a count is out of range\n", stderr);
        return 2;
    }
    if (!avx_on()) {
        fputs("gcstorm: no AVX, or the kernel does not keep its state\n", stderr);
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    guard = mmap(NULL, PAGE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (guard == MAP_FAILED || sem_init(&acks, 0, 0) != 0 || make_file(argv[1], file_mib) != 0) {
        fputs("gcstorm: setup failed\n", stderr);
        return 2;
    }

    /* SIGPWR and SIGXCPU reach the workers alone; the suspend handler blocks
     * SIGXCPU, which only its sigsuspend lets in. */
    sigemptyset(&block);
    sigaddset(&block, SIGPWR);
    sigaddset(&block, SIGXCPU);
    pthread_sigmask(SIG_BLOCK, &block, NULL);
    sigemptyset(&wait_mask);
    sigaddset(&wait_mask, SIGPWR);
    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_suspend;
    sa.sa_flags = SA_RESTART;
    sigaddset(&sa.sa_mask, SIGXCPU);
    sigaction(SIGPWR, &sa, NULL);
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_restart;
    sa.sa_flags = SA_RESTART;
    sigaction(SIGXCPU, &sa, NULL);

    for (i = 0; i < nworkers; i++) {
        struct worker *w = &workers[i];

        w->id = i;
        w->seed = mix(0x5eedull + (uint64_t)i);
        w->pages = anon_mib * 256 / (size_t)nworkers;
        if (w->pages == 0) {
            w->pages = 1;
        }
        w->anon = mmap(NULL, w->pages * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
                       -1, 0);
        w->alt = malloc(65536);
        if (w->anon == MAP_FAILED || !w->alt) {
            fputs("gcstorm: no memory for a worker\n", stderr);
            return 2;
        }
        if (pthread_create(&w->tid, NULL, work, w) != 0) {
            fputs("gcstorm: no thread\n", stderr);
            return 2;
        }
    }
    pthread_create(&rd[0], NULL, read_file, (void *)1);
    pthread_create(&rd[1], NULL, read_file, (void *)2);
    pthread_create(&dbw, NULL, db, NULL);
    pthread_create(&gc, NULL, collect, NULL);
    printf("gcstorm: begin: %d workers, %zu MiB anonymous, %zu MiB file, %ld s\n", nworkers,
           anon_mib, file_mib, seconds);

    for (t = 0; t < seconds && !stopping; t++) {
        sleep(1);
        if ((t + 1) % 10 == 0) {
            unsigned long rounds = 0, anon = 0;

            for (i = 0; i < nworkers; i++) {
                rounds += workers[i].rounds;
                anon += workers[i].anon_checks;
            }
            printf("gcstorm: progress: %ld s, collections %lu, faults %lu, rounds %lu, anon %lu, "
                   "file %lu, db %lu, wrong %lu\n",
                   t + 1, stops, faults, rounds, anon, file_checks, db_checks, wrongs);
        }
    }
    stopping = 1;
    pthread_join(gc, NULL);
    /* A worker may wait in its suspend handler for a restart that the ended
     * collector will not send. */
    __atomic_store_n(&restart_gen, stop_gen, __ATOMIC_RELEASE);
    for (i = 0; i < nworkers; i++) {
        pthread_kill(workers[i].tid, SIGXCPU);
        pthread_join(workers[i].tid, NULL);
    }
    pthread_join(rd[0], NULL);
    pthread_join(rd[1], NULL);
    pthread_join(dbw, NULL);
    {
        unsigned long rounds = 0, anon = 0;

        for (i = 0; i < nworkers; i++) {
            rounds += workers[i].rounds;
            anon += workers[i].anon_checks;
        }
        printf("gcstorm: result: %s: collections %lu, faults %lu, rounds %lu, anon %lu, file %lu, "
               "db %lu, wrong %lu\n",
               wrongs ? "wrong" : "ok", stops, faults, rounds, anon, file_checks, db_checks, wrongs);
    }
    return wrongs ? 1 : 0;
}
