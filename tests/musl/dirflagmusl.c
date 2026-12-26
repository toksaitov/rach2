/**
 * dirflagmusl: enter the kernel with the processor's direction flag set.
 *
 * `std` makes the string instructions run downwards, as musl's memmove has it
 * for a copy that overlaps. Compiled code takes the flag as clear, so the
 * kernel clears it at each way in and gives the program its own back at the
 * return. A kernel that leaves it set copies downwards over its own memory,
 * and stops soon after rather than fail a check here.
 *
 * With the flag set the program makes calls that copy a few bytes each way and
 * a name of 390 bytes, and sends itself a signal (`call`); writes a new mapping
 * from its end down, a page fault for each page, and a page it may not write,
 * whose SIGSEGV handler lets it (`page-fault`); and waits for ticks of a timer
 * (`interrupt`). Last it moves a block up into new pages with memmove
 * (`memmove`). After each the flag must still be set and the bytes right, and
 * each handler must begin with the flag clear. The signals are what finds a
 * kernel that leaves the flag set, since the frame of each has copies of 10
 * bytes; many other ways through the kernel clear the flag by chance.
 *
 * It prints "DIRFLAGMUSL OK" and exits 0, or "DIRFLAGMUSL FAIL (detail)" and
 * exits 1 at the first failure. etude's report (probe_report.h) has an
 * assertion for each of the four, in that order. An argument names the one
 * check to run, for a run by hand.
 */

#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "../probe_report.h"

/* The direction flag in EFLAGS and RFLAGS. */
#define FLAG_DF 0x400UL

/* The page, the pages the two mappings have, and the ticks waited for. */
#define PAGE  4096
#define PAGES 256
#define TICKS 20

/* The signals taken, and those whose handler began with the flag set. */
static volatile int signals;
static volatile int signals_down;

/* The page that on_signal makes writable for a SIGSEGV. */
static unsigned char *closed_page;

/** Return the flags' register. */
static unsigned long flags(void)
{
    unsigned long f;

    __asm__ __volatile__("pushf; pop %0" : "=r"(f));
    return f;
}

/** Report one failed check and return 1, the probe's failure status. */
static int fail(const char *what)
{
    printf("DIRFLAGMUSL FAIL (%s)\n", what);
    report_stop(what);
    return 1;
}

/**
 * Make the call `nr` with the direction flag set, and clear it after. Returns
 * what the call returned, and stores the flags it came back with in *after.
 */
static long call_down(long nr, long a, long b, long c, unsigned long *after)
{
    long ret = nr;

#if defined(__x86_64__)
    __asm__ __volatile__("std; syscall; pushf; pop %1; cld"
                         : "+a"(ret), "=&r"(*after)
                         : "D"(a), "S"(b), "d"(c)
                         : "rcx", "r11", "memory", "cc");
#else
    __asm__ __volatile__("std; int $0x80; pushf; pop %1; cld"
                         : "+a"(ret), "=&S"(*after)
                         : "b"(a), "c"(b), "d"(c)
                         : "memory", "cc");
#endif
    return ret;
}

/** Count a signal, and one that began with the direction flag set. */
static void on_signal(int sig)
{
    if (flags() & FLAG_DF) {
        __asm__ __volatile__("cld" : : : "cc");
        signals_down++;
    }
    if (sig == SIGSEGV) {
        mprotect(closed_page, PAGE, PROT_READ | PROT_WRITE);
    }
    signals++;
}

/** Have on_signal take `sig`. Returns sigaction's result. */
static int take(int sig)
{
    struct sigaction sa;

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    signals = 0;
    return sigaction(sig, &sa, NULL);
}

/** Calls that copy 1 to 9 bytes into the kernel and out, uname, and kill. */
static int call_rows(void)
{
    static const char text[] = "direction";
    struct utsname plain, down;
    unsigned long wrote, got;
    char back[32];
    int fd[2];
    long n;

    if (pipe(fd) != 0) {
        return fail("pipe");
    }
    for (n = 1; n <= 9; n++) {
        memset(back, '.', sizeof(back));
        if (call_down(SYS_write, fd[1], (long)text, n, &wrote) != n ||
            call_down(SYS_read, fd[0], (long)(back + 8), n, &got) != n) {
            return fail("a call with the direction flag set did not move its bytes");
        }
        if (memcmp(back + 8, text, (size_t)n) != 0 || back[7] != '.' || back[8 + n] != '.') {
            return fail("a call with the direction flag set moved other bytes");
        }
        if (!(wrote & got & FLAG_DF)) {
            return fail("a call returned with the direction flag clear");
        }
    }
    close(fd[0]);
    close(fd[1]);

    memset(&plain, 0, sizeof(plain));
    memset(&down, 0, sizeof(down));
    if (uname(&plain) != 0 || call_down(SYS_uname, (long)&down, 0, 0, &got) != 0 ||
        memcmp(&plain, &down, sizeof(plain)) != 0) {
        return fail("uname with the direction flag set gave another name");
    }
    if (take(SIGUSR1) != 0 || call_down(SYS_kill, getpid(), SIGUSR1, 0, &got) != 0 ||
        signals != 1) {
        return fail("kill with the direction flag set did not run the handler");
    }
    if (!(got & FLAG_DF) || signals_down != 0) {
        return fail("the direction flag is wrong in a handler or after it");
    }
    report_held();
    return 0;
}

/** Return a new private mapping of `PAGES` pages, or NULL. */
static unsigned char *new_pages(void)
{
    void *p = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    return p == MAP_FAILED ? NULL : p;
}

/** Fill a new mapping from its last byte to its first with `stosb`, its first
 * page through a SIGSEGV. */
static int fault_row(void)
{
    unsigned char *map = new_pages();
    unsigned char *at;
    size_t left = PAGES * PAGE, i;
    unsigned long after;

    if (map == NULL) {
        return fail("mmap");
    }
    closed_page = map;
    if (mprotect(map, PAGE, PROT_READ) != 0 || take(SIGSEGV) != 0) {
        return fail("mprotect");
    }
    at = map + left - 1;
    __asm__ __volatile__("std; rep stosb; pushf; pop %2; cld"
                         : "+D"(at), "+c"(left), "=&r"(after)
                         : "a"(0x5A)
                         : "memory", "cc");
    if (!(after & FLAG_DF)) {
        return fail("a page fault returned with the direction flag clear");
    }
    if (signals != 1 || signals_down != 0) {
        return fail("the handler of a fault did not run once with the direction flag clear");
    }
    for (i = 0; i < PAGES * PAGE; i++) {
        if (map[i] != 0x5A) {
            return fail("a page written downwards has another byte");
        }
    }
    munmap(map, PAGES * PAGE);
    report_held();
    return 0;
}

/** Spin with the direction flag set until TICKS ticks have come. */
static int interrupt_row(void)
{
    struct itimerval every, none;
    unsigned long after;

    memset(&none, 0, sizeof(none));
    every.it_interval.tv_sec = 0;
    every.it_interval.tv_usec = 5000;
    every.it_value = every.it_interval;
    if (take(SIGALRM) != 0 || setitimer(ITIMER_REAL, &every, NULL) != 0) {
        return fail("setitimer");
    }
    __asm__ __volatile__("std; 1: pause; cmpl %2, %1; jl 1b; pushf; pop %0; cld"
                         : "=r"(after)
                         : "m"(signals), "i"(TICKS)
                         : "memory", "cc");
    setitimer(ITIMER_REAL, &none, NULL);
    if (!(after & FLAG_DF)) {
        return fail("an interrupt returned with the direction flag clear");
    }
    if (signals_down != 0) {
        return fail("a signal's handler began with the direction flag set");
    }
    report_held();
    return 0;
}

/** Move a block up by less than its size, so that memmove copies it from its
 * end. */
static int memmove_row(void)
{
    unsigned char *map = new_pages();
    size_t half = PAGES / 2 * PAGE, i;

    if (map == NULL) {
        return fail("mmap");
    }
    for (i = 0; i < half; i++) {
        map[i] = (unsigned char)(i * 7 + i / PAGE);
    }
    memmove(map + half - PAGE, map, half);
    for (i = 0; i < half; i++) {
        if (map[half - PAGE + i] != (unsigned char)(i * 7 + i / PAGE)) {
            return fail("memmove of an overlapping block gave another byte");
        }
    }
    munmap(map, PAGES * PAGE);
    report_held();
    return 0;
}

int main(int argc, char **argv)
{
    static const struct {
        const char *id;
        int (*run)(void);
    } rows[] = {{"call", call_rows},
                {"page-fault", fault_row},
                {"interrupt", interrupt_row},
                {"memmove", memmove_row}};
    const size_t count = sizeof(rows) / sizeof(rows[0]);
    size_t i;

    report_begin(report_case(environ, "guest.default.dirflagmusl"));
    for (i = 0; i < count; i++) {
        if (argc < 2 || strcmp(argv[1], rows[i].id) == 0) {
            report_plan(rows[i].id);
        }
    }
    for (i = 0; i < count; i++) {
        if (argc < 2 || strcmp(argv[1], rows[i].id) == 0) {
            printf("dirflagmusl: %s\n", rows[i].id);
            fflush(stdout);
            if (rows[i].run() != 0) {
                return 1;
            }
        }
    }
    printf("DIRFLAGMUSL OK\n");
    report_end();
    return 0;
}
