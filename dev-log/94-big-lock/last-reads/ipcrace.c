/*
 * ipcrace.c: the init of a guest that has several processes make, use and
 * remove the same System V objects and POSIX message queues at once. A row
 * gives the rounds of a family and what went wrong in them, which the kernel's
 * own answers tell: a count that ought to come out, a message that ought to
 * come once, an error no order of the calls gives. The last row is the
 * kernel's heap and free memory after a grace period, beside the first's.
 * `rounds=N` on the kernel's line changes the length and `only=NAME` runs one
 * family.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/reboot.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PROCS 4
struct shared {
    volatile long go, count, seen[64], bad, plain, at[8];
    volatile unsigned char got[65536];
};
static struct shared *sh;
static int rounds = 300;

static void bad(const char *what, long a, long b)
{
    if (__sync_fetch_and_add(&sh->bad, 1) < 6) {
        char line[160];
        int n = snprintf(line, sizeof(line), "ipcrace: wrong: %s %ld %ld errno %d\n", what, a, b, errno);
        write(1, line, n);
    }
}
static int op(int id, int num, int by, int flag)
{
    struct sembuf b = {(unsigned short)num, (short)by, (short)flag};
    return semop(id, &b, 1);
}
/* Meet the other `n` - 1 processes at round `r`, spinning, so that they go on together. */
static void meet(int n, long r)
{
    __sync_fetch_and_add(&sh->go, 1);
    while (sh->go < (r + 1) * n) {
        __asm__ volatile("pause");
    }
}
static void spin(unsigned n)
{
    while (n--) {
        __asm__ volatile("pause");
    }
}
/* Run `fn` in `n` children, each with its number, and wait for all. */
static void crew(int n, void (*fn)(int))
{
    int i, st;
    sh->go = 0;
    for (i = 0; i < n; i++) {
        if (fork() == 0) {
            fn(i);
            _exit(0);
        }
    }
    while (n > 0 && wait(&st) > 0) {
        n--;
        if (st != 0) {
            bad("a child's status", st, 0);
        }
    }
}

/* A semaphore as a mutex over a plain counter, and one whose ups and downs end at 0. */
static int set;
static void f_sem(int me)
{
    int i;
    for (i = 0; i < rounds * 10; i++) {
        if (op(set, 0, -1, i & 1 ? SEM_UNDO : 0)) bad("down", i, me);
        sh->plain++;
        if (op(set, 0, 1, i & 1 ? SEM_UNDO : 0)) bad("up", i, me);
        op(set, 1, 1, 0);
        op(set, 1, -1, 0);
    }
}
static void r_sem(void)
{
    set = semget(IPC_PRIVATE, 2, 0600);
    semctl(set, 0, SETVAL, 1);
    sh->plain = 0;
    crew(PROCS, f_sem);
    if (sh->plain != (long)rounds * 10 * PROCS) bad("the counter", sh->plain, (long)rounds * 10 * PROCS);
    if (semctl(set, 0, GETVAL) != 1 || semctl(set, 1, GETVAL) != 0) bad("the values", semctl(set, 0, GETVAL), semctl(set, 1, GETVAL));
    if (semctl(set, 0, GETNCNT) != 0) bad("the waiters", semctl(set, 0, GETNCNT), 0);
    semctl(set, 0, IPC_RMID);
}

/* Processes that end, or are killed, with an adjustment, beside others that make theirs. */
static void f_undo(int me)
{
    int i, st;
    for (i = 0; i < rounds; i++) {
        pid_t p = fork();
        if (p == 0) {
            if (op(set, 0, -1, SEM_UNDO)) bad("the child's down", i, me);
            sh->plain++;
            op(set, 1, 1, SEM_UNDO);
            op(set, 1, 2, SEM_UNDO);
            if (i & 1) raise(SIGKILL);
            _exit(0);
        }
        waitpid(p, &st, 0);
    }
}
static void r_undo(void)
{
    set = semget(IPC_PRIVATE, 2, 0600);
    semctl(set, 0, SETVAL, 1);
    sh->plain = 0;
    crew(PROCS, f_undo);
    if (sh->plain != (long)rounds * PROCS) bad("the counter", sh->plain, (long)rounds * PROCS);
    if (semctl(set, 0, GETVAL) != 1 || semctl(set, 1, GETVAL) != 0) bad("the values undone", semctl(set, 0, GETVAL), semctl(set, 1, GETVAL));
    semctl(set, 0, IPC_RMID);
}

/* SETVAL beside the ends of processes with an adjustment: 5 in either order. */
static void f_setval(int me)
{
    int i;
    for (i = 0; i < rounds * 2; i++) {
        if (me == 0) {
            int j, v;
            while (sh->count < PROCS - 1) spin(1);
            sh->count = 0;
            __sync_fetch_and_add(&sh->go, 1);
            spin(i * 37 % 4000);
            semctl(set, 0, SETVAL, 5);
            for (j = 0; j < PROCS - 1; j++) while (!sh->at[j + 1]) spin(1);
            v = semctl(set, 0, GETVAL);
            if (v != 5) bad("SETVAL beside an end", v, 5);
            for (j = 0; j < PROCS - 1; j++) sh->at[j + 1] = 0;
        } else {
            int st;
            pid_t p = fork();
            if (p == 0) {
                op(set, 0, 1, SEM_UNDO);
                __sync_fetch_and_add(&sh->count, 1);
                while (sh->go <= i) spin(1);
                _exit(0);
            }
            waitpid(p, &st, 0);
            sh->at[me] = 1;
            while (sh->at[me]) spin(1);
        }
    }
}
static void r_setval(void)
{
    set = semget(IPC_PRIVATE, 1, 0600);
    sh->count = 0;
    memset((void *)sh->at, 0, sizeof(sh->at));
    crew(PROCS, f_setval);
    semctl(set, 0, IPC_RMID);
}

/* A set removed beside its waiters, its users with an adjustment and their ends. */
static void f_semrm(int me)
{
    int i;
    for (i = 0; i < rounds; i++) {
        if (me == 0) {
            sh->at[0] = semget(IPC_PRIVATE, 3, 0600);
            if (sh->at[0] < 0) bad("a new set", i, 0);
        }
        meet(PROCS, i * 2);
        if (me == 0) {
            spin(i * 53 % 6000);
            if (semctl((int)sh->at[0], 0, IPC_RMID)) bad("the set's removal", i, 0);
        } else {
            int id = (int)sh->at[0], st;
            pid_t p = fork();
            if (p == 0) {
                int k;
                for (k = 0; op(id, 0, k & 1 ? -1 : 1, SEM_UNDO) == 0; k++) {
                    if (op(id, 1, me == 1 ? -1 : 0, me == 2 ? SEM_UNDO | IPC_NOWAIT : 0) && errno != EAGAIN) break;
                }
                if (errno != EIDRM && errno != EINVAL) bad("an answer of a removed set", errno, me);
                _exit(0);
            }
            waitpid(p, &st, 0);
            if (st) bad("the user's status", st, me);
        }
        meet(PROCS, i * 2 + 1);
    }
}
static void r_semrm(void) { crew(PROCS, f_semrm); }

/* Threads of one process that make the process's first adjustment of a set at once. */
static void *t_first(void *arg)
{
    long me = (long)arg;
    int i;
    for (i = 0; i < rounds; i++) {
        meet(PROCS, i * 2);
        if (op((int)sh->at[me & 1], 0, 1, SEM_UNDO)) bad("a thread's up", i, me);
        meet(PROCS, i * 2 + 1);
        if (me == 0) {
            sh->at[2] = sh->at[0];
            sh->at[0] = semget(IPC_PRIVATE, 1, 0600);
            semctl((int)sh->at[2], 0, IPC_RMID);
        }
        if (me == 1) {
            sh->at[3] = sh->at[1];
            sh->at[1] = semget(IPC_PRIVATE, 1, 0600);
            semctl((int)sh->at[3], 0, IPC_RMID);
        }
    }
    return NULL;
}
static void f_threads(int me)
{
    pthread_t t[PROCS];
    long i;
    for (i = 0; i < PROCS; i++) pthread_create(&t[i], NULL, t_first, (void *)i);
    for (i = 0; i < PROCS; i++) pthread_join(t[i], NULL);
    for (i = 0; i < PROCS; i++) op((int)sh->at[i & 1], 0, 1, SEM_UNDO);
}
static void r_threads(void)
{
    int i;
    for (i = 0; i < 4; i++) {
        sh->at[0] = semget(IPC_PRIVATE, 1, 0600);
        sh->at[1] = semget(IPC_PRIVATE, 1, 0600);
        crew(1, f_threads);
        if (semctl((int)sh->at[0], 0, GETVAL) || semctl((int)sh->at[1], 0, GETVAL))
            bad("what threads left", semctl((int)sh->at[0], 0, GETVAL), semctl((int)sh->at[1], 0, GETVAL));
        semctl((int)sh->at[0], 0, IPC_RMID);
        semctl((int)sh->at[1], 0, IPC_RMID);
    }
}

/* Two senders and two receivers of a small queue: each message once, whole. */
struct text { long type; unsigned n, sum[15]; };
static void f_msg(int me)
{
    struct text t;
    int i, j, all = rounds * 20;
    for (i = 0; i < all; i++) {
        if (me < 2) {
            t.type = 1 + (i & 3);
            t.n = (unsigned)(i * 2 + me);
            for (j = 0; j < 15; j++) t.sum[j] = t.n * 7 + j;
            if (msgsnd(set, &t, sizeof(t) - sizeof(long), 0)) bad("msgsnd", i, me);
        } else {
            if (msgrcv(set, &t, sizeof(t) - sizeof(long), i & 1 ? -4 : 0, 0) != sizeof(t) - sizeof(long)) bad("msgrcv", i, me);
            else {
                for (j = 0; j < 15; j++) if (t.sum[j] != t.n * 7 + j) bad("a message's text", t.n, j);
                if (t.n >= sizeof(sh->got) || __sync_fetch_and_add(&sh->got[t.n], 1)) bad("a message twice", t.n, me);
            }
        }
    }
}
static void r_msg(void)
{
    struct msqid_ds ds;
    int i;
    set = msgget(IPC_PRIVATE, 0600);
    msgctl(set, IPC_STAT, &ds);
    ds.msg_qbytes = 1024;
    msgctl(set, IPC_SET, &ds);
    memset((void *)sh->got, 0, sizeof(sh->got));
    crew(PROCS, f_msg);
    for (i = 0; i < rounds * 40; i++) if (sh->got[i] != 1) bad("a message's count", i, sh->got[i]);
    msgctl(set, IPC_STAT, &ds);
    if (ds.msg_qnum || ds.__msg_cbytes) bad("what is left", ds.msg_qnum, ds.__msg_cbytes);
    msgctl(set, IPC_RMID, NULL);
}

/* A queue removed beside its senders and receivers. */
static void f_msgrm(int me)
{
    struct text t = {1};
    struct msqid_ds ds;
    int i;
    for (i = 0; i < rounds * 4; i++) {
        if (me == 0) sh->at[0] = msgget(IPC_PRIVATE, 0600);
        meet(PROCS, i * 2);
        if (me == 0) {
            spin(i * 31 % 5000);
            if (msgctl((int)sh->at[0], IPC_RMID, NULL)) bad("the queue's removal", i, 0);
        } else if (me == 1) {
            while (msgsnd((int)sh->at[0], &t, 60, 0) == 0) {}
        } else {
            while ((me == 2 ? msgrcv((int)sh->at[0], &t, 60, 0, 0) : msgctl((int)sh->at[0], IPC_STAT, &ds)) >= 0) {}
        }
        if (me && errno != EIDRM && errno != EINVAL) bad("an answer of a removed queue", errno, me);
        meet(PROCS, i * 2 + 1);
    }
}
static void r_msgrm(void) { crew(PROCS, f_msgrm); }

/* A segment removed beside attaches: an attach that is let has the memory. */
static void f_shm(int me)
{
    int i;
    for (i = 0; i < rounds * 4; i++) {
        long *p;
        if (me == 0) {
            sh->at[0] = shmget(IPC_PRIVATE, 65536, 0600);
            p = shmat((int)sh->at[0], NULL, 0);
            p[0] = 0x5a5a0000 + i;
            p[8191] = i;
            shmdt(p);
        }
        meet(PROCS, i * 2);
        if (me == 0) {
            spin(i * 41 % 3000);
            if (shmctl((int)sh->at[0], IPC_RMID, NULL)) bad("the segment's removal", i, 0);
        } else if (me == 1) {
            struct shmid_ds ds;
            while (shmctl((int)sh->at[0], IPC_STAT, &ds) == 0) {
                if (ds.shm_segsz != 65536) bad("a segment's size", ds.shm_segsz, i);
            }
        } else {
            while ((p = shmat((int)sh->at[0], NULL, 0)) != (void *)-1) {
                if (p[0] != 0x5a5a0000 + i || p[8191] != i) bad("a segment's memory", p[0], i);
                p[me] = me;
                if (shmdt(p)) bad("shmdt", i, me);
            }
            if (errno != EIDRM && errno != EINVAL) bad("an answer of a removed segment", errno, me);
        }
        meet(PROCS, i * 2 + 1);
    }
}
static void r_shm(void) { crew(PROCS, f_shm); }

/* One key made by all at once: one maker, and the others find its object. */
static void f_key(int me)
{
    int i, k;
    for (i = 0; i < rounds * 6; i++) {
        int id[3], made = 0;
        meet(PROCS, i * 3);
        id[0] = shmget(77, 4096, IPC_CREAT | IPC_EXCL | 0600);
        id[1] = semget(77, 1, IPC_CREAT | IPC_EXCL | 0600);
        id[2] = msgget(77, IPC_CREAT | IPC_EXCL | 0600);
        for (k = 0; k < 3; k++) if (id[k] >= 0) __sync_fetch_and_add(&sh->seen[k], 1);
        meet(PROCS, i * 3 + 1);
        if (me == 0) {
            for (k = 0; k < 3; k++) {
                if (sh->seen[k] != 1) bad("the makers of one key", k, sh->seen[k]);
                sh->seen[k] = 0;
            }
        }
        if (id[0] >= 0) shmctl(id[0], IPC_RMID, NULL);
        if (id[1] >= 0) semctl(id[1], 0, IPC_RMID);
        if (id[2] >= 0) msgctl(id[2], IPC_RMID, NULL);
        meet(PROCS, i * 3 + 2);
    }
}
static void r_key(void) { memset((void *)sh->seen, 0, sizeof(sh->seen)); crew(PROCS, f_key); }

/* A POSIX queue of two senders and two receivers. */
static mqd_t mq;
static void f_mq(int me)
{
    struct text t;
    int i, j, all = rounds * 20;
    for (i = 0; i < all; i++) {
        if (me < 2) {
            t.type = i;
            t.n = (unsigned)(i * 2 + me);
            for (j = 0; j < 15; j++) t.sum[j] = t.n * 7 + j;
            if (mq_send(mq, (char *)&t, sizeof(t), i & 3)) bad("mq_send", i, me);
        } else {
            unsigned prio;
            if (mq_receive(mq, (char *)&t, sizeof(t), &prio) != sizeof(t)) bad("mq_receive", i, me);
            else {
                for (j = 0; j < 15; j++) if (t.sum[j] != t.n * 7 + j) bad("a message's text", t.n, j);
                if (prio != (t.type & 3)) bad("a priority", prio, t.type);
                if (t.n >= sizeof(sh->got) || __sync_fetch_and_add(&sh->got[t.n], 1)) bad("a message twice", t.n, me);
            }
        }
    }
}
static void r_mq(void)
{
    struct mq_attr a = {0};
    int i;
    a.mq_maxmsg = 4;
    a.mq_msgsize = sizeof(struct text);
    mq = mq_open("/race", O_CREAT | O_RDWR, 0600, &a);
    memset((void *)sh->got, 0, sizeof(sh->got));
    crew(PROCS, f_mq);
    for (i = 0; i < rounds * 40; i++) if (sh->got[i] != 1) bad("a message's count", i, sh->got[i]);
    mq_getattr(mq, &a);
    if (a.mq_curmsgs) bad("what is left", a.mq_curmsgs, 0);
    mq_close(mq);
    mq_unlink("/race");
}

/* Names made, opened, listed, read and unlinked at once, with notices beside. */
static void f_names(int me)
{
    struct mq_attr a = {0};
    int i;
    a.mq_maxmsg = 4;
    a.mq_msgsize = 64;
    signal(SIGUSR1, SIG_IGN);
    for (i = 0; i < rounds * 20; i++) {
        char name[16], text[64], line[256];
        mqd_t q;
        snprintf(name, sizeof(name), "/n%d", (i * 7 + me) % 3);
        q = mq_open(name, O_CREAT | O_RDWR | O_NONBLOCK | (i % 5 == 0 ? O_EXCL : 0), 0600, &a);
        if (q == -1) {
            if (errno != EEXIST) bad("mq_open", errno, me);
            continue;
        }
        if (me == 1) {
            struct sigevent ev = {0};
            ev.sigev_notify = SIGEV_SIGNAL;
            ev.sigev_signo = SIGUSR1;
            if (mq_notify(q, &ev) && errno != EBUSY) bad("mq_notify", errno, i);
        }
        if (mq_send(q, name, sizeof(name), (unsigned)i & 7) && errno != EAGAIN) bad("a send to a name", errno, me);
        if (me & 1) {
            struct stat st;
            if (mq_receive(q, text, sizeof(text), NULL) < 0 ? errno != EAGAIN : strcmp(text, name)) bad("a receive from a name", errno, me);
            if (fstat(q, &st)) bad("fstat", errno, me);
        }
        if (me == 2) {
            int fd;
            snprintf(line, sizeof(line), "/dev/mqueue%s", name);
            fd = open(line, O_RDONLY);
            if (fd >= 0) {
                if (read(fd, line, sizeof(line)) < 60 || strncmp(line, "QSIZE:", 6)) bad("a status line", errno, i);
                close(fd);
            } else if (errno != ENOENT) bad("a queue's file", errno, i);
        }
        if (me != 2 && mq_unlink(name) && errno != ENOENT) bad("mq_unlink", errno, me);
        mq_close(q);
    }
}
static void r_names(void)
{
    crew(PROCS, f_names);
    mq_unlink("/n0"); mq_unlink("/n1"); mq_unlink("/n2");
}

/* Queues made, found, listed and unlinked in IPC namespaces of their own. */
static void f_spaces(int me)
{
    struct mq_attr a = {0};
    char name[16], path[32], text[64];
    int i, j;
    a.mq_maxmsg = 1;
    a.mq_msgsize = 64;
    snprintf(path, sizeof(path), "/tmp/m%d", me);
    mkdir(path, 0700);
    if (unshare(CLONE_NEWIPC | CLONE_NEWNS) || mount("mqueue", path, "mqueue", 0, NULL)) bad("a namespace", errno, me);
    for (i = 0; i < rounds * 4; i++) {
        mqd_t q[4];
        struct dirent *d;
        DIR *dir;
        for (j = 0; j < 4; j++) {
            snprintf(name, sizeof(name), "/s%d", j);
            q[j] = mq_open(name, O_CREAT | O_EXCL | O_RDWR | O_NONBLOCK, 0600, &a);
            if (q[j] == -1) bad("a queue of its own", errno, me);
            else if (mq_send(q[j], name, sizeof(name), 0)) bad("a send of its own", errno, me);
        }
        if (i % 16 == 0 && (dir = opendir(path))) {
            for (j = 0; (d = readdir(dir));) j += d->d_name[0] == 's';
            closedir(dir);
            if (j != 4) bad("the names listed", j, 4);
        }
        for (j = 0; j < 4; j++) {
            snprintf(name, sizeof(name), "/s%d", j);
            if (mq_unlink(name)) bad("the name of its own", errno, me);
            if (q[j] != -1 && (mq_receive(q[j], text, sizeof(text), NULL) < 0 || strcmp(text, name))) bad("a message of its own", errno, me);
            mq_close(q[j]);
        }
    }
    umount(path);
}
static void r_spaces(void) { crew(PROCS, f_spaces); }

static unsigned long meminfo(const char *what)
{
    FILE *f = fopen("/proc/meminfo", "r");
    char l[128];
    unsigned long v = 0;
    while (f && fgets(l, sizeof(l), f)) if (!strncmp(l, what, strlen(what))) { sscanf(l + strlen(what), ": %lu", &v); break; }
    if (f) fclose(f);
    return v;
}
static const struct { const char *name; void (*run)(void); } rows[] = {
    {"sem", r_sem}, {"undo", r_undo}, {"setval", r_setval}, {"semrm", r_semrm}, {"threads", r_threads}, {"msg", r_msg},
    {"msgrm", r_msgrm}, {"shm", r_shm}, {"key", r_key}, {"mq", r_mq}, {"names", r_names}, {"spaces", r_spaces},
};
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
    mkdir("/dev/mqueue", 01777);
    mount("mqueue", "/dev/mqueue", "mqueue", 0, NULL);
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
                             (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
        }
        rounds = n;
        for (i = 0; i < 30; i++) { usleep(100000); h1 = meminfo("HeapUsed"); m1 = meminfo("MemFree"); if (pass && h1 <= h0) break; }
        if (!pass) { h0 = h1; m0 = m1; }
    }
    printf("row heap %lu then %lu bytes, free %lu then %lu kB\n", h0, h1, m0, m1);
    printf("ipcrace: %ld wrong in all\n", all);
    fflush(stdout); sync(); reboot(RB_POWER_OFF);
    return 0;
}
