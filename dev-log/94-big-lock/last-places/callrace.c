/*
 * callrace.c: the init of a guest whose threads make the small calls at once
 * that run without the big lock: those on POSIX timers, modify_ldt,
 * membarrier, rseq, mincore, syslog, kcmp, the first time zone, a process's CPU
 * clock, the host's name, and process_vm_readv beside the end of its process. A
 * row gives the rounds of a family and what went wrong in them. The last row is
 * the kernel's heap and free memory after a grace period, beside the first's.
 * `rounds=N` on the kernel's line changes the length and `only=NAME` runs one
 * family.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define THREADS 4
#define LINES   65536
struct shared {
    volatile long go, bad, at[8];
    volatile unsigned char seen[LINES];
};
static struct shared *sh;
static int rounds = 300;

static void bad(const char *what, long a, long b)
{
    int e = errno;
    if (__sync_fetch_and_add(&sh->bad, 1) < 6) {
        char line[160];
        int n = snprintf(line, sizeof(line), "callrace: wrong: %s %ld %ld errno %d\n", what, a, b, e);
        write(1, line, n);
    }
}
static void spin(unsigned n)
{
    while (n--) __asm__ volatile("pause");
}
static void meet(int n, long r)
{
    __sync_fetch_and_add(&sh->go, 1);
    while (sh->go < (r + 1) * n) spin(1);
}
static void pin(int cpu)
{
    cpu_set_t s;
    CPU_ZERO(&s); CPU_SET(cpu, &s);
    sched_setaffinity(0, sizeof(s), &s);
}
static void *start(void *arg)
{
    void **a = arg;
    ((void (*)(int))a[0])((int)(long)a[1]);
    return NULL;
}
/* Run `fn` in THREADS threads, each with its number, and wait for all. */
static void crew(void (*fn)(int))
{
    pthread_t t[THREADS];
    void *a[THREADS][2];
    int i;
    sh->go = 0;
    for (i = 0; i < THREADS; i++) {
        a[i][0] = (void *)fn; a[i][1] = (void *)(long)i;
        pthread_create(&t[i], NULL, start, a[i]);
    }
    for (i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
}
/* Run `fn` as a process of its own, whose address space is new. */
static void apart(void (*fn)(void), int round)
{
    int st;
    pid_t p = fork();
    if (p == 0) { fn(); _exit(0); }
    if (waitpid(p, &st, 0) != p || st != 0) bad("a process's end", st, round);
}

/* Two threads make timers and delete them, one sets them and one reads them: a
 * reading is of a timer never set or of the one setting. */
#define SECS 777
static timer_t timer_make(void)
{
    struct sigevent ev;
    timer_t t;
    memset(&ev, 0, sizeof(ev));
    ev.sigev_notify = SIGEV_NONE;
    return timer_create(CLOCK_MONOTONIC, &ev, &t) == 0 ? t : (timer_t)-1;
}
static void f_timer(int me)
{
    unsigned i, n = rounds * 20;
    struct itimerspec want = {{SECS, 0}, {SECS, 0}}, got;
    for (i = 0; i < n; i++) {
        timer_t id = (timer_t)(intptr_t)(i % 3);
        if (me < 2) {
            timer_t t = timer_make();
            if (t == (timer_t)-1) { bad("timer_create", i, me); return; }
            spin(i * 7 % 600);
            if (timer_delete(t) != 0) bad("timer_delete", (long)(intptr_t)t, me);
        } else if (me == 2) {
            if (timer_settime(id, 0, &want, NULL) != 0 && errno != EINVAL) bad("timer_settime", i, 0);
        } else {
            memset(&got, 0, sizeof(got));
            if (timer_gettime(id, &got) != 0) { if (errno != EINVAL) bad("timer_gettime", i, 0); }
            else if ((got.it_interval.tv_sec != 0 && got.it_interval.tv_sec != SECS) || got.it_interval.tv_nsec != 0 || got.it_value.tv_sec > SECS)
                bad("a timer's setting", (long)got.it_interval.tv_sec, (long)got.it_value.tv_sec);
            if (timer_getoverrun(id) > 0) bad("a timer's overrun", timer_getoverrun(id), i);
        }
    }
}
static void r_timer(void) { crew(f_timer); }

/* Four threads delete one timer: one of them does, and the next in the list stays. */
static timer_t victim, neighbour;
static void f_twice(int me)
{
    int i;
    for (i = 0; i < rounds; i++) {
        if (me == 0) { sh->at[0] = 0; victim = timer_make(); neighbour = timer_make(); }
        meet(THREADS, 3 * i);
        if (timer_delete(victim) == 0) __sync_fetch_and_add(&sh->at[0], 1);
        meet(THREADS, 3 * i + 1);
        if (me == 0) {
            if (sh->at[0] != 1) bad("deletions of one timer", sh->at[0], i);
            if (timer_delete(neighbour) != 0) bad("the next timer", i, 0);
        }
        meet(THREADS, 3 * i + 2);
    }
}
static void r_twice(void) { crew(f_twice); }

/* The first writes of an LDT by four threads: every entry is there. */
struct desc { unsigned entry, base, limit, flags; };
static void f_ldt(int me)
{
    struct desc d = {me * 3, 0x1000 * (me + 1), 0xfff, 0x51};
    meet(THREADS, 0);
    if (syscall(SYS_modify_ldt, 0x11, &d, sizeof(d)) != 0) bad("modify_ldt", me, 0);
}
static void p_ldt(void)
{
    static uint64_t table[16];
    int i;
    long n;
    crew(f_ldt);
    n = syscall(SYS_modify_ldt, 0, table, sizeof(table));
    if ((int)n != sizeof(table)) bad("the LDT's size", n, 0);
    for (i = 0; i < THREADS; i++) if (table[i * 3] == 0) bad("an LDT entry lost", i, n);
}
static void r_ldt(void)
{
    int i;
    if ((int)syscall(SYS_modify_ldt, 0, NULL, 0) != 0) { printf("callrace: no modify_ldt here\n"); return; }
    for (i = 0; i < rounds; i++) apart(p_ldt, i);
}

/* Four threads each register the address space for another barrier: all four stay. */
#define MB(cmd, flags, cpu) syscall(SYS_membarrier, cmd, flags, cpu)
static void f_member(int me)
{
    static const int cmds[THREADS] = {4, 16, 64, 256};
    meet(THREADS, 0);
    if (MB(cmds[me], 0, 0) != 0) bad("a registration", cmds[me], 0);
    if (MB(cmds[me] == 4 ? 2 : cmds[me] / 2, 0, 0) != 0) bad("a barrier registered for", cmds[me], 0);
}
static void p_member(void)
{
    long n;
    crew(f_member);
    if ((n = MB(512, 0, 0)) != (4 | 16 | 64 | 256)) bad("the registrations", n, 0);
}
static void r_member(void)
{
    int i;
    for (i = 0; i < rounds; i++) apart(p_member, i);
}

/* One thread adds to a cell of each of two pairs in one restartable section
 * after another; two others each turn it to the other cell of their pair, pass
 * the barrier that aborts the section, and see the old cell stand still. */
struct area { uint32_t start, cpu; uint64_t cs; uint32_t flags, node, mmcid, pad; } __attribute__((aligned(32)));
volatile long rs_cells[64];
volatile long rs_which[2];
#if defined(__x86_64__)
#define SECTION(a, n) __asm__ volatile( \
    ".pushsection .data\n .balign 32\n 9: .long 0, 0\n .quad 1f, 2f - 1f, 4f\n .popsection\n" \
    "leaq 9b(%%rip), %%rax\n movq %%rax, 8(%1)\n" \
    "1: movq rs_which(%%rip), %%rcx\n movq rs_which+8(%%rip), %%rdx\n" \
    "3: addq $1, rs_cells(,%%rcx,8)\n addq $1, rs_cells(,%%rdx,8)\n pause\n subq $1, %0\n jnz 3b\n" \
    "2: jmp 5f\n .long 0x53053053\n 4:\n 5:\n" : "+r"(n) : "r"(a) : "rax", "rcx", "rdx", "memory", "cc")
#else
#define SECTION(a, n) __asm__ volatile( \
    ".pushsection .data\n .balign 32\n 9: .long 0, 0\n .long 1f, 0, 2f - 1f, 0, 4f, 0\n .popsection\n" \
    "movl $0, 12(%1)\n movl $9b, 8(%1)\n" \
    "1: movl rs_which, %%ecx\n movl rs_which+4, %%edx\n" \
    "3: addl $1, rs_cells(,%%ecx,4)\n addl $1, rs_cells(,%%edx,4)\n pause\n subl $1, %0\n jnz 3b\n" \
    "2: jmp 5f\n .long 0x53053053\n 4:\n 5:\n" : "+r"(n) : "r"(a) : "ecx", "edx", "memory", "cc")
#endif
static void f_rseq(int me)
{
    int i, b = 0, n = rounds * 10;
    if (me == 0) {
        static __thread struct area area;
        area.cpu = -1;
        pin(1);
        if (syscall(SYS_rseq, &area, 32, 0, 0x53053053) != 0) { bad("rseq", 0, 0); return; }
        meet(3, 0);
        while (sh->at[0] < 2) { long left = 3000; SECTION(&area, left); sh->at[1]++; }
        syscall(SYS_rseq, &area, 32, 1, 0x53053053);
        return;
    }
    if (me == 3) return;
    pin(me + 1);
    MB(256, 0, 0);
    meet(3, 0);
    for (i = 0; i < n; i++) {
        long old = (me - 1) * 32 + b * 16, v;
        b = !b;
        rs_which[me - 1] = (me - 1) * 32 + b * 16;
        if (MB(128, 1, 1) != 0) { bad("the barrier", i, me); break; }
        v = rs_cells[old];
        spin(400);
        if (rs_cells[old] != v) bad("a section went on after the barrier", rs_cells[old] - v, i);
        spin(i * 13 % 900);
    }
    __sync_fetch_and_add(&sh->at[0], 1);
}
static void r_rseq(void)
{
    sh->at[0] = sh->at[1] = 0;
    rs_which[0] = 0; rs_which[1] = 32;
    crew(f_rseq);
}

/* One thread maps and unmaps a region with one page used of each 2 MiB, one
 * takes the freed frames and fills them, and two ask which pages there are. */
#define SPAN  (32u << 20)
#define STEP  (2u << 20)
static char *const field = (char *)0x50000000;
static void f_core(int me)
{
    int i;
    unsigned j;
    if (me == 0) {
        for (i = 0; i < rounds; i++) {
            if (mmap(field, SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != field) { bad("mmap", i, 0); break; }
            madvise(field, SPAN, MADV_NOHUGEPAGE);
            for (j = 0; j < SPAN; j += STEP) field[j] = 1;
            munmap(field, SPAN);
        }
        sh->at[0] = 1;
        return;
    }
    while (!sh->at[0]) {
        if (me == 1) {
            char *p = mmap(NULL, 1 << 18, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            memset(p, 0xff, 1 << 18);
            munmap(p, 1 << 18);
        } else {
            unsigned char in[64];
            for (j = 0; j < SPAN; j += STEP) {
                memset(in, 7, sizeof(in));
                if (mincore(field + j + 64 * 4096, 64 * 4096, in) != 0) { if (errno != ENOMEM) bad("mincore", j, 0); continue; }
                for (i = 0; i < 64; i++) if (in[i] != 0) { bad("a page never used", in[i], j + i); break; }
            }
        }
    }
}
static void r_core(void) { sh->at[0] = 0; crew(f_core); }

/* One thread writes numbered records to the log and three read them with
 * syslog's one place: each goes whole to one of them. */
static void f_log(int me)
{
    int i, n = rounds * 8 > LINES ? LINES : rounds * 8, fd;
    char line[64], *buf, *w;
    if (me == 0) {
        fd = open("/dev/kmsg", O_WRONLY);
        for (i = 0; i < n; i++) {
            while (klogctl(9, NULL, 0) > 60000) usleep(1000);
            write(fd, line, sprintf(line, "<7>callrace-seq %d.\n", i));
        }
        sh->at[0] = 1;
        while (sh->at[1] < 3) { write(fd, "<7>callrace-end\n", 16); usleep(20000); }
        close(fd);
        return;
    }
    buf = malloc(8193);
    for (;;) {
        int got = klogctl(2, buf, 8192);
        if (got <= 0) { bad("syslog's read", got, 0); break; }
        buf[got] = 0;
        if (buf[0] != '<' || buf[got - 1] != '\n') bad("a part of a record", (unsigned char)buf[0], got);
        for (w = buf; (w = strstr(w, "callrace-seq ")); w++) {
            i = atoi(w + 13);
            if (!strchr(w, '.') || i < 0 || i >= n) bad("a record's number", i, got);
            else __sync_fetch_and_add(&sh->seen[i], 1);
        }
        if (sh->at[0] && klogctl(9, NULL, 0) < 100) break;
    }
    __sync_fetch_and_add(&sh->at[1], 1);
    free(buf);
}
static void r_log(void)
{
    int i, n = rounds * 8 > LINES ? LINES : rounds * 8, many = 0, none = 0;
    static char drop[8192];
    while (klogctl(9, NULL, 0) > 0) klogctl(2, drop, sizeof(drop));
    memset((void *)sh->seen, 0, sizeof(sh->seen));
    sh->at[0] = sh->at[1] = 0;
    crew(f_log);
    for (i = 0; i < n; i++) { many += sh->seen[i] > 1; none += sh->seen[i] == 0; }
    if (many || none) bad("records read twice, never", many, none);
}

/* The first kcmp of the machine, by four threads: the order of two address
 * spaces is one, whoever asks and when. */
#define KIDS 7
static pid_t kids[KIDS];
static volatile int answers[KIDS][KIDS];
static void f_order(int me)
{
    int i, a, b;
    meet(THREADS, 0);
    for (i = 0; i < 40; i++)
        for (a = 0; a < KIDS; a++)
            for (b = 0; b < KIDS; b++) {
                int r = syscall(SYS_kcmp, kids[a], kids[b], 1, 0, 0), was;
                if (r < 0 || (a == b) != (r == 0)) bad("kcmp", r, a * 10 + b);
                was = __sync_val_compare_and_swap(&answers[a][b], 0, r + 1);
                if (was != 0 && was != r + 1) bad("an order that changed", was - 1, r);
            }
}
static void r_order(void)
{
    int i;
    memset((void *)answers, 0, sizeof(answers));
    for (i = 0; i < KIDS; i++) if ((kids[i] = fork()) == 0) { pause(); _exit(0); }
    crew(f_order);
    for (i = 0; i < KIDS; i++) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); }
}

/* The first time zone of the machine, by four threads: the clock moves by its
 * minutes once. */
static long offset(void)
{
    struct timespec r, m;
    clock_gettime(CLOCK_REALTIME, &r);
    clock_gettime(CLOCK_MONOTONIC, &m);
    return (long)(r.tv_sec - m.tv_sec);
}
static void f_zone(int me)
{
    struct { int west, dst; } tz = {60, 0};
    meet(THREADS, 0);
#ifdef SYS_settimeofday_time32
    if (syscall(SYS_settimeofday_time32, NULL, &tz) != 0) bad("settimeofday", me, 0);
#else
    if (syscall(SYS_settimeofday, NULL, &tz) != 0) bad("settimeofday", me, 0);
#endif
}
static void r_zone(void)
{
    static int done;
    long was = offset(), now;
    if (done) return;
    done = 1;
    crew(f_zone);
    now = offset() - was;
    if (now < 3599 || now > 3601) bad("the clock moved by", now, 0);
}

/* A process whose threads work and end, and three readers of its CPU clock: no
 * reading is less than the one before. */
static void *burn(void *arg)
{
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    do { spin(200); clock_gettime(CLOCK_MONOTONIC, &b); } while ((b.tv_sec - a.tv_sec) * 1000000000L + b.tv_nsec - a.tv_nsec < 2500000);
    return NULL;
}
static void p_burn(void)
{
    pthread_t t[2];
    int i;
    for (i = 0; i < 2; i++) pthread_create(&t[i], NULL, burn, NULL);
    for (i = 0; i < 2; i++) pthread_join(t[i], NULL);
}
static void f_clock(int me)
{
    int i, n = rounds / 2;
    if (me == 0) {
        for (i = 0; i < n; i++) {
            pid_t p = fork();
            if (p == 0) { p_burn(); _exit(0); }
            sh->at[0] = p;
            waitpid(p, NULL, 0);
        }
        sh->at[0] = -1;
        return;
    }
    while (sh->at[0] >= 0) {
        long p = sh->at[0];
        struct timespec was = {0, 0}, now;
        if (p == 0) continue;
        while (clock_gettime((clockid_t)(~(unsigned)p << 3 | 2), &now) == 0) {
            if (now.tv_sec < was.tv_sec || (now.tv_sec == was.tv_sec && now.tv_nsec < was.tv_nsec))
                bad("a CPU clock went back by", (long)(was.tv_nsec - now.tv_nsec), p);
            was = now;
        }
        if (errno != EINVAL) bad("a process's clock", errno, p);
    }
}
static void r_clock(void) { sh->at[0] = 0; crew(f_clock); }

/* Two threads set the host's name to one letter 64 times and two read it. */
static void f_name(int me)
{
    int i, k;
    char name[64];
    struct utsname u;
    memset(name, 'a' + me, sizeof(name));
    for (i = 0; i < rounds * 20; i++) {
        if (me < 2) { if (sethostname(name, 64) != 0) bad("sethostname", i, me); continue; }
        uname(&u);
        for (k = 1; k < 64; k++) if (u.nodename[k] != u.nodename[0]) { bad("a name of two letters", k, i); break; }
    }
}
static void r_name(void) { sethostname("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 64); crew(f_name); }

/* Three threads copy the memory of a process that a fourth kills. */
#define PAGES 48
static char paper[PAGES * 4096] __attribute__((aligned(4096)));
static void f_reach(int me)
{
    int i;
    char *to = me ? malloc(sizeof(paper)) : NULL;
    if (me == 0) {
        for (i = 0; i < rounds; i++) {
            pid_t p = fork();
            if (p == 0) { memset(paper, 0x5a, sizeof(paper)); *(volatile long *)&sh->at[1] = getpid(); for (;;) pause(); }
            while (sh->at[1] != p) sched_yield();
            sh->at[0] = p;
            usleep(i * 37 % 400);
            kill(p, SIGKILL);
            waitpid(p, NULL, 0);
        }
        sh->at[0] = -1;
        return;
    }
    while (sh->at[0] >= 0) {
        struct iovec l = {to, sizeof(paper)}, r = {paper, sizeof(paper)};
        long p = sh->at[0], n, k;
        if (p <= 0) continue;
        while ((n = process_vm_readv(p, &l, 1, &r, 1, 0)) > 0)
            for (k = 0; k < n; k += 512) if (to[k] != 0x5a) { bad("another's memory", to[k], k); break; }
        if (n < 0 && errno != ESRCH && errno != EFAULT) bad("process_vm_readv", errno, p);
    }
    free(to);
}
static void r_reach(void) { sh->at[0] = sh->at[1] = 0; crew(f_reach); }

static const struct { const char *name; void (*run)(void); } rows[] = {
    {"order", r_order}, {"zone", r_zone}, {"timer", r_timer}, {"twice", r_twice}, {"ldt", r_ldt},
    {"member", r_member}, {"rseq", r_rseq}, {"core", r_core}, {"log", r_log}, {"clock", r_clock},
    {"name", r_name}, {"reach", r_reach},
};
static unsigned long meminfo(const char *key)
{
    char b[4096], *w;
    int fd = open("/proc/meminfo", O_RDONLY), n = read(fd, b, sizeof(b) - 1);
    close(fd);
    b[n > 0 ? n : 0] = 0;
    return (w = strstr(b, key)) ? strtoul(strchr(w, ':') + 1, NULL, 10) : 0;
}

int main(void)
{
    char cmd[512] = "", *w;
    unsigned i, pass;
    unsigned long h0 = 0, h1 = 0, m0 = 0, m1 = 0;
    long all = 0;
    int fd;
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755); mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("tmp", "/tmp", "tmpfs", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, cmd, sizeof(cmd) - 1); close(fd);
    if ((w = strstr(cmd, "rounds="))) rounds = atoi(w + 7);
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (pass = 0; pass < 2; pass++) {
        int n = rounds;
        if (pass == 0) rounds = n / 10;
        for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
            struct timespec a, b;
            if ((w = strstr(cmd, "only=")) && strncmp(w + 5, rows[i].name, strlen(rows[i].name))) continue;
            sh->bad = 0;
            printf("begun %s %u\n", rows[i].name, pass);
            clock_gettime(CLOCK_MONOTONIC, &a);
            rows[i].run();
            clock_gettime(CLOCK_MONOTONIC, &b);
            all += sh->bad;
            if (pass) printf("row %s: %d rounds, %ld wrong, %ld ms\n", rows[i].name, rounds, sh->bad,
                             (long)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000));
        }
        rounds = n;
        for (i = 0; i < 30; i++) { usleep(100000); h1 = meminfo("HeapUsed"); m1 = meminfo("MemFree"); if (pass && h1 <= h0) break; }
        if (!pass) { h0 = h1; m0 = m1; }
    }
    printf("row heap %lu then %lu, free %lu then %lu kB\n", h0, h1, m0, m1);
    printf("callrace: %ld wrong in all\n", all);
    fflush(stdout); sync(); reboot(RB_POWER_OFF);
    return 0;
}
