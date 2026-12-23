/* races: a signalfd, an inotify instance and a pidfd without the big lock.
 * Each case is one race, forced by the holds of a test kernel, and says "ok" or
 * what went wrong. As process 1; the lines go to the console. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/signalfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

/* A call on a descriptor in a thread of its own: a read, or a poll. */
struct call {
    int fd, polls, done; /* `done` is an eventfd written when the call returns */
    volatile int tid;
    long rc;
    int err;
    short revents;
    char buf[512] __attribute__((aligned(8)));
    pthread_t thread;
};

static void *call_run(void *arg)
{
    struct call *c = arg;
    struct pollfd p = {c->fd, POLLIN, 0};
    uint64_t one = 1;

    c->tid = syscall(SYS_gettid);
    c->rc = c->polls ? poll(&p, 1, -1) : read(c->fd, c->buf, sizeof(c->buf));
    c->err = c->rc < 0 ? errno : 0;
    c->revents = p.revents;
    (void)!write(c->done, &one, sizeof(one));
    return NULL;
}

/** Start the call `c` on `fd` and come back once it sleeps. */
static void call_start(struct call *c, int fd, int polls)
{
    char path[64], text[256], *at;
    int n, stat;

    memset(c, 0, sizeof(*c));
    c->fd = fd;
    c->polls = polls;
    c->done = eventfd(0, EFD_NONBLOCK);
    pthread_create(&c->thread, NULL, call_run, c);
    while (!c->tid) {
    }
    snprintf(path, sizeof(path), "/proc/self/task/%d/stat", c->tid);
    for (;;) {
        stat = open(path, O_RDONLY);
        if (stat < 0) {
            return; /* it has ended already */
        }
        n = read(stat, text, sizeof(text) - 1);
        close(stat);
        text[n > 0 ? n : 0] = 0;
        at = strrchr(text, ')');
        if (at && at[2] == 'S') {
            return;
        }
        usleep(1000);
    }
}

/** Whether `c` returns within `ms`. */
static int call_ends(struct call *c, int ms)
{
    struct pollfd p = {c->done, POLLIN, 0};

    return poll(&p, 1, ms) == 1;
}

/** Say how the case went, and leave no signal of it to the next. */
static void said(const char *name, const char *fault)
{
    struct timespec none = {0, 0};
    sigset_t s;

    printf("%-46s %s\n", name, fault ? fault : "ok");
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    sigaddset(&s, SIGUSR2);
    while (sigtimedwait(&s, NULL, &none) > 0) {
    }
}

/** What is wrong with a poll whose number was closed while it slept: it is
 * woken by the event and finds the number shut, as on Linux, where do_pollfd
 * looks the number up at each pass (fs/select.c). */
static const char *poll_fault(const struct call *c)
{
    static char text[64];

    if (c->rc == 1 && c->revents == POLLNVAL) {
        return NULL;
    }
    snprintf(text, sizeof(text), "FAULT: poll is %ld, revents 0x%x", c->rc, c->revents);
    return text;
}

static int sigs(int signo, int fd, int flags)
{
    sigset_t s;

    sigemptyset(&s);
    sigaddset(&s, signo);
    return signalfd(fd, &s, flags);
}

static int signo_of(const struct call *c)
{
    return c->rc == sizeof(struct signalfd_siginfo)
               ? (int)((const struct signalfd_siginfo *)c->buf)->ssi_signo : -1;
}

/** A read sleeps for USR1 while USR2 is pending; the mask becomes USR2. */
static void sig_mask(void)
{
    struct call c;
    int fd = sigs(SIGUSR1, -1, 0);

    kill(getpid(), SIGUSR2);
    call_start(&c, fd, 0);
    sigs(SIGUSR2, fd, 0);
    said("signalfd: a new mask ends a sleeping read",
         !call_ends(&c, 500) ? "FAULT: still asleep"
         : signo_of(&c) != SIGUSR2 ? "FAULT: another signal" : NULL);
    close(fd);
}

/** Two reads sleep on one signalfd and one signal comes, then another. */
static void sig_two(void)
{
    struct call a, b;
    int fd = sigs(SIGUSR1, -1, 0);
    const char *fault = NULL;

    call_start(&a, fd, 0);
    call_start(&b, fd, 0);
    kill(getpid(), SIGUSR1);
    usleep(50000);
    if (call_ends(&a, 0) + call_ends(&b, 0) != 1) {
        fault = "FAULT: one signal ended both reads, or none";
    }
    kill(getpid(), SIGUSR1);
    if (!call_ends(&a, 500) || !call_ends(&b, 500)) {
        fault = "FAULT: still asleep";
    } else if (signo_of(&a) != SIGUSR1 || signo_of(&b) != SIGUSR1) {
        fault = "FAULT: a record with no signal";
    }
    said("signalfd: two reads, one signal each", fault);
    close(fd);
}

/** The number is closed under a call that sleeps, then the event comes. */
static void sig_close(int polls)
{
    struct call c;
    int fd = sigs(SIGUSR1, -1, 0);

    call_start(&c, fd, polls);
    close(fd);
    kill(getpid(), SIGUSR1);
    said(polls ? "signalfd: a close beside a poll" : "signalfd: a close beside a read",
         !call_ends(&c, 500) ? "FAULT: still asleep"
         : polls ? poll_fault(&c)
         : signo_of(&c) == SIGUSR1 ? NULL : "FAULT: another answer");
}

static void touch(const char *path)
{
    close(open(path, O_CREAT | O_WRONLY, 0644));
}

static void ino_two(void)
{
    struct call a, b;
    int fd = inotify_init1(0);
    const char *fault = NULL;

    inotify_add_watch(fd, "/tmp/w", IN_CREATE);
    call_start(&a, fd, 0);
    call_start(&b, fd, 0);
    touch("/tmp/w/1");
    usleep(50000);
    if (call_ends(&a, 0) + call_ends(&b, 0) != 1) {
        fault = a.err == EINVAL || b.err == EINVAL ? "FAULT: a read that lost its event was EINVAL"
                                                   : "FAULT: one event ended both reads, or none";
    }
    touch("/tmp/w/2");
    if (!fault && (!call_ends(&a, 500) || !call_ends(&b, 500) || a.rc != 32 || b.rc != 32)) {
        fault = "FAULT: the second event went nowhere";
    }
    said("inotify: two reads, one event each", fault);
    close(fd);
    unlink("/tmp/w/1");
    unlink("/tmp/w/2");
}

static void ino_close(int polls)
{
    struct call c;
    int fd = inotify_init1(0);

    inotify_add_watch(fd, "/tmp/w", IN_CREATE);
    call_start(&c, fd, polls);
    close(fd);
    touch("/tmp/w/3");
    said(polls ? "inotify: the event of a closed poll" : "inotify: the event of a closed read",
         !call_ends(&c, 500) ? "FAULT: still asleep"
         : polls ? poll_fault(&c)
         : c.rc == 32 ? NULL : "FAULT: another answer");
    unlink("/tmp/w/3");
}

static pthread_barrier_t both;

static void *ino_make(void *arg)
{
    pthread_barrier_wait(&both);
    *(int *)arg = inotify_init1(0);
    return NULL;
}

/** Two threads make an instance at once and the user may have one. */
static void ino_limit(void)
{
    pthread_t t;
    int a = -1, b = -1, fd = open("/proc/sys/fs/inotify/max_user_instances", O_WRONLY);

    (void)!write(fd, "1", 1);
    close(fd);
    pthread_barrier_init(&both, NULL, 2);
    pthread_create(&t, NULL, ino_make, &a);
    ino_make(&b);
    pthread_join(t, NULL);
    said("inotify: the last instance goes to one of two",
         (a >= 0) + (b >= 0) == 1 ? NULL : a >= 0 ? "FAULT: both have one" : "FAULT: none has one");
    close(a);
    close(b);
}

/** A child that ends once `go` is written. */
static pid_t child(int go)
{
    pid_t pid = fork();
    struct pollfd p = {go, POLLIN, 0};

    if (pid == 0) {
        poll(&p, 1, -1);
        _exit(0);
    }
    return pid;
}

/** The number is closed under a poll that sleeps, then the child ends. */
static void pid_close(void)
{
    struct call c;
    int go = eventfd(0, 0);
    pid_t pid = child(go);
    int fd = syscall(SYS_pidfd_open, pid, 0);
    uint64_t one = 1;

    call_start(&c, fd, 1);
    close(fd);
    (void)!write(go, &one, sizeof(one));
    said("pidfd: the end told to a closed poll",
         !call_ends(&c, 500) ? "FAULT: still asleep"
         : poll_fault(&c));
    waitpid(pid, NULL, 0);
    close(go);
}

/** What a pidfd calls ended, a wait that does not sleep finds. */
static void pid_wait(void)
{
    int go = eventfd(0, 0);
    pid_t pid = child(go), got;
    struct pollfd p = {syscall(SYS_pidfd_open, pid, 0), POLLIN, 0};
    uint64_t one = 1;

    usleep(20000);
    (void)!write(go, &one, sizeof(one));
    while (poll(&p, 1, 0) == 0) {
    }
    got = waitpid(pid, NULL, WNOHANG);
    said("pidfd: a wait finds the end poll told of", got == pid ? NULL : "FAULT: no child has ended");
    if (got != pid) {
        waitpid(pid, NULL, 0);
    }
    close(p.fd);
    close(go);
}

static volatile sig_atomic_t handled;

static void on_signal(int signo)
{
    handled = signo;
}

/** A signal that is blocked and pending ends a wait whose mask lets it
 * through, its handler runs once, and the old mask is back after. */
static void wait_mask(int sel)
{
    struct sigaction sa = {0}, was;
    struct timespec ts = {1, 0};
    sigset_t none, now;
    int rc, err;

    handled = 0;
    sa.sa_handler = on_signal;
    sigaction(SIGUSR2, &sa, &was);
    sigemptyset(&none);
    kill(getpid(), SIGUSR2);
    rc = sel ? pselect(0, NULL, NULL, NULL, &ts, &none) : ppoll(NULL, 0, &ts, &none);
    err = errno;
    sigprocmask(SIG_BLOCK, NULL, &now);
    said(sel ? "pselect6: its mask lets a signal through" : "ppoll: its mask lets a signal through",
         rc != -1 || err != EINTR ? "FAULT: the wait was not ended"
         : handled != SIGUSR2     ? "FAULT: the handler did not run"
         : !sigismember(&now, SIGUSR2) || !sigismember(&now, SIGUSR1) ? "FAULT: the mask is not back"
                                                                      : NULL);
    ts.tv_sec = 0;
    ts.tv_nsec = 1000000;
    sigaddset(&none, SIGUSR2);
    kill(getpid(), SIGUSR2);
    handled = 0;
    rc = sel ? pselect(0, NULL, NULL, NULL, &ts, &none) : ppoll(NULL, 0, &ts, &none);
    sigprocmask(SIG_BLOCK, NULL, &now);
    said(sel ? "pselect6: its mask keeps a signal" : "ppoll: its mask keeps a signal",
         rc != 0   ? "FAULT: the wait was ended"
         : handled ? "FAULT: the handler ran"
         : !sigismember(&now, SIGUSR2) || !sigismember(&now, SIGUSR1) ? "FAULT: the mask is not back"
                                                                      : NULL);
    sigaction(SIGUSR2, &was, NULL);
}

static void *set_wait(void *arg)
{
    struct epoll_event ev;
    int *a = arg;

    a[1] = epoll_wait(a[0], &ev, 1, 500);
    return NULL;
}

/** Each kind's event ends a wait on a set that watches it, which gives the
 * lock checker the whole chain from the event to the set. */
static void set_all(void)
{
    static const char *const names[] = {"signalfd: an event through a set",
                                        "inotify: an event through a set",
                                        "pidfd: an event through a set"};
    int i;

    for (i = 0; i < 3; i++) {
        struct epoll_event ev = {EPOLLIN, {0}};
        int go = eventfd(0, 0), a[2] = {epoll_create1(0), 0}, fd;
        pid_t pid = i == 2 ? child(go) : 0;
        uint64_t one = 1;
        pthread_t t;

        fd = i == 0 ? sigs(SIGUSR1, -1, 0) : i == 1 ? inotify_init1(0) : syscall(SYS_pidfd_open, pid, 0);
        if (i == 1) {
            inotify_add_watch(fd, "/tmp/w", IN_CREATE);
        }
        epoll_ctl(a[0], EPOLL_CTL_ADD, fd, &ev);
        pthread_create(&t, NULL, set_wait, a);
        usleep(20000);
        if (i == 0) {
            kill(getpid(), SIGUSR1);
        } else if (i == 1) {
            touch("/tmp/w/4");
        } else {
            (void)!write(go, &one, sizeof(one));
        }
        pthread_join(t, NULL);
        said(names[i], a[1] == 1 ? NULL : "FAULT: still asleep");
        if (pid) {
            waitpid(pid, NULL, 0);
        }
        close(fd);
        close(a[0]);
        close(go);
    }
}

/** Print the lock checker's counts, where the kernel has it. */
static void checker(void)
{
    char text[8192], *line;
    int n, fd = open("/proc/lockdep_stats", O_RDONLY);

    if (fd >= 0 && (n = read(fd, text, sizeof(text) - 1)) > 0) {
        text[n] = 0;
        for (line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
            printf("lockdep_stats: %s\n", line);
        }
    }
    close(fd);
}

int main(void)
{
    char text[4096], *line;
    sigset_t s;
    int n, log;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    mkdir("/tmp/w", 0755);
    sigemptyset(&s);
    sigaddset(&s, SIGUSR1);
    sigaddset(&s, SIGUSR2);
    sigprocmask(SIG_BLOCK, &s, NULL);
    printf("races: begin\n");
    sig_mask();
    sig_two();
    sig_close(0);
    sig_close(1);
    ino_two();
    ino_close(0);
    ino_close(1);
    pid_close();
    pid_wait();
    set_all();
    wait_mask(0);
    wait_mask(1);
    ino_limit();
    checker();
    log = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
    while (log >= 0 && (n = read(log, text, sizeof(text) - 1)) > 0) {
        text[n] = 0;
        line = strstr(text, "race: ");
        if (line) {
            printf("kernel: %s", line);
        }
    }
    printf("races: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
