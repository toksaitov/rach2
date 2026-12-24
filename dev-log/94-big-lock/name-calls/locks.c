/* locks: when a close lets go of a file's locks: a record lock with any close
 * of the file by its table, a flock or a description's lock with the last
 * descriptor of its description, by the thread that took it or another, over
 * fork, a shared table and exec; then threads that take and close one file's
 * locks at once, after which none may be left. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FILE_NAME "/lk"
#ifndef F_OFD_SETLK
#define F_OFD_SETLK 37
#endif

static int rec(int fd, int cmd, int type)
{
    struct flock l;

    memset(&l, 0, sizeof(l));
    l.l_type = (short)type;
    return fcntl(fd, cmd, &l) == 0 ? 0 : errno;
}

/* What another process gets when it asks for each kind of lock: '-' for one it
 * got, 'x' for one held. */
static void ask(const char *what)
{
    int p, st;

    fflush(stdout);
    p = fork();
    if (p == 0) {
        int a = open(FILE_NAME, O_RDWR), r = rec(a, F_SETLK, F_WRLCK), f;

        f = flock(a, LOCK_EX | LOCK_NB) == 0 ? 0 : errno;
        printf("locks: %s: record %s, flock %s\n", what, r ? "held" : "free", f ? "held" : "free");
        fflush(stdout);
        _exit(0);
    }
    waitpid(p, &st, 0);
}

static void *closes(void *arg)
{
    close(*(int *)arg);
    return NULL;
}

static void *takes(void *arg)
{
    rec(*(int *)arg, F_SETLK, F_WRLCK);
    return NULL;
}

static void in_thread(void *(*f)(void *), int fd)
{
    pthread_t t;

    pthread_create(&t, NULL, f, &fd);
    pthread_join(t, NULL);
}

static char stack[65536];

static int sharer(void *arg)
{
    rec(*(int *)arg, F_SETLK, F_WRLCK);
    return 0;
}

static volatile int stop;
static long turns[4], held[4];

static void *race(void *arg)
{
    long n = (long)arg;

    while (!stop) {
        int fd = open(FILE_NAME, O_RDWR), d;

        if (n == 0) {
            rec(fd, F_SETLK, F_WRLCK);
        } else if (n == 1) {
            held[n] += flock(fd, LOCK_EX | LOCK_NB) != 0;
        } else if (n == 2) {
            held[n] += rec(fd, F_OFD_SETLK, F_WRLCK) != 0;
        } else {
            rec(fd, F_SETLKW, F_WRLCK);
        }
        d = dup(fd);
        close(fd);
        close(d);
        turns[n]++;
    }
    return NULL;
}

int main(int argc, char **argv)
{
    struct timespec t = {3, 0};
    pthread_t th[4];
    int a, b, c, p, st;
    long i;

    if (argc > 1) { /* the program started again by exec */
        ask(argv[1]);
        return 0;
    }
    mkdir("/dev", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    a = open("/dev/console", O_RDWR);
    dup2(a, 0), dup2(a, 1), dup2(a, 2);
    close(a);
    setvbuf(stdout, NULL, _IOLBF, 0);
    close(open(FILE_NAME, O_CREAT | O_RDWR, 0644));
    ask("no lock");
    a = open(FILE_NAME, O_RDWR);
    b = open(FILE_NAME, O_RDWR);
    printf("locks: take %d\n", rec(a, F_SETLK, F_WRLCK));
    ask("record lock");
    close(b);
    ask("record lock, another descriptor closed");
    b = open(FILE_NAME, O_RDWR);
    in_thread(takes, a);
    ask("record lock of a thread");
    in_thread(closes, b);
    ask("record lock of a thread, closed by another");
    rec(a, F_SETLK, F_RDLCK);
    p = fork();
    if (p == 0) {
        close(a);
        _exit(0);
    }
    waitpid(p, &st, 0);
    ask("record lock, closed by a child");
    rec(a, F_SETLK, F_UNLCK);
    ask("record lock given back");
    p = clone(sharer, stack + sizeof(stack), CLONE_FILES | SIGCHLD, &a);
    waitpid(p, &st, 0);
    ask("record lock of a sharer of the table that ended");
    close(open(FILE_NAME, O_RDONLY));
    ask("the same after a close");
    flock(a, LOCK_EX);
    c = dup(a);
    ask("flock");
    in_thread(closes, a);
    ask("flock, one of two closed");
    in_thread(closes, c);
    ask("flock, both closed");
    a = open(FILE_NAME, O_RDWR);
    printf("locks: take %d\n", rec(a, F_OFD_SETLK, F_WRLCK));
    p = fork();
    if (p == 0) {
        usleep(300000);
        _exit(0);
    }
    close(a);
    ask("description's lock, closed here, open in a child");
    waitpid(p, &st, 0);
    ask("description's lock, the child ended");
    for (i = 0; i < 2; i++) {
        fflush(stdout);
        p = fork();
        if (p == 0) {
            a = open(FILE_NAME, O_RDWR | (i ? O_CLOEXEC : 0));
            rec(a, F_SETLK, F_WRLCK);
            flock(a, LOCK_EX);
            execl("/proc/self/exe", argv[0], i ? "exec, closed by it" : "exec, kept over it", NULL);
            execl("/init", argv[0], i ? "exec, closed by it" : "exec, kept over it", NULL);
            execl(argv[0], argv[0], i ? "exec, closed by it" : "exec, kept over it", NULL);
            printf("locks: exec %s\n", strerror(errno));
            _exit(1);
        }
        waitpid(p, &st, 0);
        ask("after the exec's end");
    }
    for (i = 0; i < 4; i++) {
        pthread_create(&th[i], NULL, race, (void *)i);
    }
    nanosleep(&t, NULL);
    stop = 1;
    for (i = 0; i < 4; i++) {
        pthread_join(th[i], NULL);
    }
    ask("four threads that take and close");
    printf("locks: turns %ld %ld %ld %ld, held by another %ld %ld\n", turns[0], turns[1], turns[2], turns[3],
           held[1], held[2]);
    printf("locks: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
