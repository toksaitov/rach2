/*
 * idrace ROUNDS: the ids, limits and umask while several threads change them.
 *
 * umask, limit: four threads each give a value of their own and take the one
 * before it. At the end the values held and the one set are those of the
 * start: none is lost and none doubled.
 * hard: in a process with no privilege two threads lower a hard limit and two
 * set the one they have just read. A call that succeeds never raised it.
 * creds: a process changes its real and saved ids together, and a reader of
 * its /proc status never sees two records mixed.
 * group: in a PID namespace getpgid of a child that is being reaped gives its
 * group or ESRCH, never 0.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define THREADS 4

static int rounds;
static volatile int stop;
static unsigned held[THREADS];
static volatile int raised, refused, allowed;

static void *swap_umask(void *arg)
{
    unsigned *tok = arg;
    int i;
    for (i = 0; i < rounds; i++) {
        *tok = umask(*tok);
    }
    return NULL;
}

static void *swap_limit(void *arg)
{
    unsigned *tok = arg;
    struct rlimit new, old;
    int i;
    for (i = 0; i < rounds; i++) {
        new.rlim_cur = *tok;
        new.rlim_max = 4096;
        if (prlimit(0, RLIMIT_CORE, &new, &old) != 0) {
            printf("idrace: prlimit: %s\n", strerror(errno));
            break;
        }
        *tok = (unsigned)old.rlim_cur;
    }
    return NULL;
}

/** Run `fn` in four threads with the tokens 1 to 4, 0 being set, and return
 * whether the tokens at the end, `last` among them, are 0 to 4 again. */
static int tokens(void *(*fn)(void *), unsigned (*last)(void))
{
    pthread_t t[THREADS];
    unsigned seen;
    int i;
    for (i = 0; i < THREADS; i++) {
        held[i] = (unsigned)i + 1u;
    }
    for (i = 0; i < THREADS; i++) {
        pthread_create(&t[i], NULL, fn, &held[i]);
    }
    for (i = 0; i < THREADS; i++) {
        pthread_join(t[i], NULL);
    }
    seen = 1u << last();
    for (i = 0; i < THREADS; i++) {
        seen |= 1u << held[i];
    }
    return seen == (1u << (THREADS + 1)) - 1u;
}

static unsigned last_umask(void)
{
    return umask(0);
}

static unsigned last_limit(void)
{
    struct rlimit r;
    getrlimit(RLIMIT_CORE, &r);
    return (unsigned)r.rlim_cur;
}

static void *lower(void *arg)
{
    int i, down = arg != NULL;
    for (i = 0; i < rounds; i++) {
        struct rlimit now, was;
        prlimit(0, RLIMIT_FSIZE, NULL, &now);
        now.rlim_max -= (rlim_t)down;
        now.rlim_cur = 1;
        if (prlimit(0, RLIMIT_FSIZE, &now, &was) != 0) {
            __sync_fetch_and_add(&refused, 1);
        } else {
            __sync_fetch_and_add(&allowed, 1);
            if (was.rlim_max < now.rlim_max) {
                __sync_fetch_and_add(&raised, 1);
            }
        }
    }
    return NULL;
}

static int hard(void)
{
    int st;
    pid_t c = fork();
    if (c == 0) {
        struct rlimit r = {1, 1ul << 30};
        pthread_t t[THREADS];
        long i;
        if (setrlimit(RLIMIT_FSIZE, &r) != 0 || setresgid(65534, 65534, 65534) != 0 ||
            setresuid(65534, 65534, 65534) != 0) {
            _exit(3);
        }
        for (i = 0; i < THREADS; i++) {
            pthread_create(&t[i], NULL, lower, (void *)(i & 1));
        }
        for (i = 0; i < THREADS; i++) {
            pthread_join(t[i], NULL);
        }
        printf("idrace: hard: %d set, %d refused, %d raised\n", allowed, refused, raised);
        fflush(stdout);
        _exit(raised != 0);
    }
    return waitpid(c, &st, 0) == c && st == 0;
}

static int creds(void)
{
    char path[64], buf[2048];
    int i, mixed = 0, two = 0;
    pid_t c = fork();
    if (c == 0) {
        for (;;) {
            if (setresuid(1000, 0, 1000) != 0 || setresuid(2000, 0, 2000) != 0) {
                _exit(3);
            }
        }
    }
    snprintf(path, sizeof(path), "/proc/%d/status", (int)c);
    for (i = 0; i < rounds / 4; i++) {
        unsigned r, e, s;
        int fd = open(path, O_RDONLY);
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        char *line;
        close(fd);
        buf[n > 0 ? n : 0] = 0;
        line = strstr(buf, "Uid:");
        if (!line || sscanf(line, "Uid: %u %u %u", &r, &e, &s) != 3) {
            mixed = -1;
            break;
        }
        mixed += r != s || e != 0;
        two += r == 2000;
    }
    kill(c, SIGKILL);
    waitpid(c, NULL, 0);
    printf("idrace: creds: %d reads, %d of the second record, %d mixed\n", i, two, mixed);
    return mixed == 0;
}

static volatile pid_t child;
static volatile int zero, gone, given, other;

static void *ask_group(void *arg)
{
    (void)arg;
    while (!stop) {
        pid_t p = child, g;
        if (p == 0) {
            continue;
        }
        g = getpgid(p);
        if (g == 0) {
            zero++;
        } else if (g < 0) {
            errno == ESRCH ? gone++ : other++;
        } else {
            given++;
        }
    }
    return NULL;
}

static int group(void)
{
    int st;
    pid_t c;
    if (unshare(CLONE_NEWPID) != 0) {
        printf("idrace: unshare: %s\n", strerror(errno));
        return 0;
    }
    c = fork();
    if (c == 0) {
        pthread_t t;
        int i;
        setsid();
        pthread_create(&t, NULL, ask_group, NULL);
        for (i = 0; i < rounds / 20; i++) {
            pid_t k = fork();
            if (k == 0) {
                setpgid(0, 0);
                _exit(0);
            }
            child = k;
            waitpid(k, NULL, 0);
        }
        stop = 1;
        pthread_join(t, NULL);
        printf("idrace: group: %d given, %d gone, %d zero, %d other\n", given, gone, zero, other);
        fflush(stdout);
        _exit(zero != 0 || other != 0);
    }
    return waitpid(c, &st, 0) == c && st == 0;
}

int main(int argc, char **argv)
{
    struct rlimit r = {0, 4096};
    int bad = 0, ok;

    rounds = argc > 1 ? atoi(argv[1]) : 100000;
    umask(0);
    ok = tokens(swap_umask, last_umask);
    printf("idrace: umask: %s\n", ok ? "all values kept" : "FAIL a value lost");
    bad += !ok;
    setrlimit(RLIMIT_CORE, &r);
    ok = tokens(swap_limit, last_limit);
    printf("idrace: limit: %s\n", ok ? "all values kept" : "FAIL a value lost");
    bad += !ok;
    fflush(stdout);
    bad += !hard();
    bad += !creds();
    fflush(stdout);
    bad += !group();
    return bad != 0;
}
