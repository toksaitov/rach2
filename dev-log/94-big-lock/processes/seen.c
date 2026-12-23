/*
 * seen.c: the numbers of processes in a PID namespace while the kernel's
 * index of processes moves. As process 1 of a guest whose kernel has the
 * holds of seen-hold.py: three parents in a namespace reap children while a
 * process outside makes threads until the index has grown several times; then
 * a parent waits for the continue report of a child whose second thread runs
 * a new program at that moment, which exchanges the numbers of two threads.
 * Each child of the first part ends with a robust futex locked. It says how
 * many waits returned 0 or another number, and how many futexes were left
 * locked by a thread that had ended.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PARENTS 3
#define ROUNDS  20
#define THREADS 4200

#define OWNER_DIED 0x40000000u

struct robust {
    struct robust *next;
};
struct head {
    struct robust list;
    long offset;
    struct robust *pending;
};
struct lock {
    struct robust entry;
    volatile unsigned word;
};

struct board {
    volatile int stop;
    volatile unsigned waits[PARENTS], zero[PARENTS], other[PARENTS], left[PARENTS];
    volatile unsigned conts, cont_zero, cont_other;
    struct lock lock[PARENTS];
};

static struct board *b;

static void nap(long us)
{
    struct timespec t;

    t.tv_sec = us / 1000000;
    t.tv_nsec = us % 1000000 * 1000;
    nanosleep(&t, NULL);
}

/* A child of the namespace: take the lock of its slot and end with it. */
static void child(int slot)
{
    struct head h;

    h.list.next = &b->lock[slot].entry;
    h.offset = (char *)&b->lock[slot].word - (char *)&b->lock[slot].entry;
    h.pending = NULL;
    b->lock[slot].entry.next = &h.list;
    b->lock[slot].word = (unsigned)syscall(SYS_gettid);
    syscall(SYS_set_robust_list, &h, sizeof(h));
    _exit(0);
}

static void parent(int slot)
{
    while (!b->stop) {
        pid_t got, pid = fork();
        int st;

        if (pid == 0) {
            child(slot);
        }
        if (pid < 0) {
            nap(1000);
            continue;
        }
        got = wait4(pid, &st, 0, NULL);
        b->waits[slot]++;
        if (got == 0) {
            b->zero[slot]++;
        } else if (got != pid) {
            b->other[slot]++;
        }
        if (b->lock[slot].word != OWNER_DIED) {
            b->left[slot]++;
        }
    }
    _exit(0);
}

/* The second thread: stop the process, and when it goes on, run the program
 * again with one round less. */
static char left_arg[16];

static void *second(void *arg)
{
    char *argv[4];
    char *env[1];

    (void)arg;
    argv[0] = "/sbin/init";
    argv[1] = "exec";
    argv[2] = left_arg;
    argv[3] = NULL;
    env[0] = NULL;
    kill(getpid(), SIGSTOP);
    execve("/sbin/init", argv, env);
    _exit(9);
}

static int execs(int left)
{
    pthread_t t;

    if (left == 0) {
        return 0;
    }
    snprintf(left_arg, sizeof(left_arg), "%d", left - 1);
    if (pthread_create(&t, NULL, second, NULL) != 0) {
        return 8;
    }
    for (;;) {
        pause();
    }
}

static void judge(pid_t got, pid_t pid)
{
    if (got == 0) {
        b->cont_zero++;
    } else if (got != pid) {
        b->cont_other++;
    }
}

static void continued(void)
{
    char arg[16];
    char *argv[4];
    char *env[1];
    pid_t pid = fork();
    int i, st;

    if (pid == 0) {
        snprintf(arg, sizeof(arg), "%d", ROUNDS);
        argv[0] = "/sbin/init";
        argv[1] = "exec";
        argv[2] = arg;
        argv[3] = NULL;
        env[0] = NULL;
        execve("/sbin/init", argv, env);
        _exit(7);
    }
    for (i = 0; i < ROUNDS; i++) {
        judge(waitpid(pid, &st, WUNTRACED), pid);
        kill(pid, SIGCONT);
        judge(waitpid(pid, &st, WCONTINUED), pid);
        b->conts++;
        if (i % 5 == 0) {
            printf("seen: round %d of the exchange\n", i);
        }
    }
    judge(waitpid(pid, &st, 0), pid);
    printf("seen: the last program ended with status %x\n", st);
}

/* Process 1 of the namespace. */
static void inside(void)
{
    int i, st;

    for (i = 0; i < PARENTS; i++) {
        if (fork() == 0) {
            parent(i);
        }
    }
    while (wait(&st) >= 0 || errno == EINTR) {
    }
    printf("seen: the parents have ended\n");
    continued();
    fflush(stdout);
    _exit(0);
}

static void *stay(void *arg)
{
    (void)arg;
    for (;;) {
        pause();
    }
    return NULL;
}

static int grow(void)
{
    pthread_attr_t a;
    pthread_t t;
    int i;

    pthread_attr_init(&a);
    pthread_attr_setstacksize(&a, 8192);
    pthread_attr_setguardsize(&a, 0);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    for (i = 0; i < THREADS; i++) {
        if (pthread_create(&t, &a, stay, NULL) != 0) {
            break;
        }
    }
    return i;
}

/* Print the lines of the file `path` that begin with one of `keys`, or the
 * whole when `keys` is NULL. */
static void show(const char *path, const char *keys)
{
    char line[256], key[32];
    FILE *f = fopen(path, "r");

    if (f == NULL) {
        return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        size_t n = strcspn(line, ":\n");

        line[strcspn(line, "\n")] = '\0';
        if (keys == NULL) {
            printf(" [%s]", line);
            break;
        }
        if (n < sizeof(key) - 2) {
            memcpy(key, line, n);
            key[n] = ' ';
            key[n + 1] = '\0';
            if (strstr(keys, key) != NULL) {
                printf(" %s", line);
            }
        }
    }
    fclose(f);
}

/* What each thread of each process waits for. */
static void threads(void)
{
    char path[128];
    DIR *d = opendir("/proc"), *t;
    struct dirent *e, *k;

    while (d != NULL && (e = readdir(d)) != NULL) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9' || (atoi(e->d_name) < 23 && atoi(e->d_name) != 1)) {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/%s/task", e->d_name);
        t = opendir(path);
        while (t != NULL && (k = readdir(t)) != NULL) {
            if (k->d_name[0] == '.') {
                continue;
            }
            printf("seen: %s/%s", e->d_name, k->d_name);
            snprintf(path, sizeof(path), "/proc/%s/task/%s/status", e->d_name, k->d_name);
            show(path, "State PPid SigPnd ShdPnd ");
            snprintf(path, sizeof(path), "/proc/%s/task/%s/wchan", e->d_name, k->d_name);
            show(path, NULL);
            snprintf(path, sizeof(path), "/proc/%s/task/%s/syscall", e->d_name, k->d_name);
            show(path, NULL);
            printf("\n");
        }
        if (t != NULL) {
            closedir(t);
        }
    }
    if (d != NULL) {
        closedir(d);
    }
}

int main(int argc, char **argv)
{
    unsigned waits = 0, zero = 0, other = 0, left = 0;
    pid_t in, out;
    int i, st;

    if (argc == 3 && strcmp(argv[1], "exec") == 0) {
        return execs(atoi(argv[2]));
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    b = mmap(NULL, sizeof(*b), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (unshare(CLONE_NEWPID) != 0) {
        printf("seen: unshare: %s\n", strerror(errno));
    }
    in = fork();
    if (in == 0) {
        inside();
    }
    nap(50000);
    /* The threads that stay are of a process outside the namespace's
     * parents: a second child is in the namespace too, which changes
     * nothing, since the index is the kernel's. */
    out = fork();
    if (out == 0) {
        printf("seen: %d threads made\n", grow());
        fflush(stdout);
        nap(100000);
        _exit(0);
    }
    waitpid(out, &st, 0);
    printf("seen: the process with the threads has ended\n");
    nap(50000);
    b->stop = 1;
    for (i = 0; i < 800 && waitpid(in, &st, WNOHANG) == 0; i++) {
        nap(10000);
    }
    if (i == 800) {
        printf("seen: STANDS after round %u\n", b->conts);
        threads();
        printf("seen: a second look\n");
        threads();
    } else {
        printf("seen: the namespace has ended\n");
    }
    for (i = 0; i < PARENTS; i++) {
        waits += b->waits[i];
        zero += b->zero[i];
        other += b->other[i];
        left += b->left[i];
    }
    printf("seen: growth: %u waits, %u returned 0, %u another number, %u futexes left locked\n",
           waits, zero, other, left);
    printf("seen: exchange: %u rounds, %u waits returned 0, %u another number\n", b->conts,
           b->cont_zero, b->cont_other);
    printf("seen: end\n");
    fflush(stdout);
    nap(200000);
    reboot(RB_POWER_OFF);
    return 0;
}
