/* m3r: the four commits of later/name-changes under load. A directory removed
 * while it is a root, a working directory or a bind's root, beside lookups in
 * it; the count of writers through binds beside remounts; the listing of
 * /proc beside processes that end and threads that exec; and a file of /proc
 * whose process ends between the open and the first read. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define LIVE 60

static const char *type;
static volatile int stop;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int rc(long r)
{
    return r >= 0 ? 0 : errno;
}

static void link_of(const char *what, int pid)
{
    char n[64], b[256];
    long k;

    sprintf(n, "/proc/%d/%s", pid, what);
    k = readlink(n, b, sizeof(b) - 1);
    b[k > 0 ? k : 0] = 0;
    printf("m3r: %s: %s of the process: %s\n", type, what, k < 0 ? strerror(errno) : b);
}

/* A child that has its root and working directory in /b/r and tells of them. */
static void removed(void)
{
    int to[2], from[2], p, st;
    char c;
    struct stat s;

    mkdir("/b/r", 0755);
    mkdir("/b/w", 0755);
    mkdir("/b/m", 0755);
    pipe(to);
    pipe(from);
    p = fork();
    if (p == 0) {
        char b[256];

        close(to[1]);
        if (chdir("/b/w") || chroot("/b/r")) {
            _exit(9);
        }
        write(from[1], "r", 1);
        read(to[0], &c, 1);
        printf("m3r: %s: getcwd %s\n", type, getcwd(b, sizeof(b)) ? b : strerror(errno));
        printf("m3r: %s: stat / %d, make /x %d, make x %d, look up /y %d\n", type, rc(stat("/", &s)),
               rc(open("/x", O_CREAT | O_RDWR, 0644)), rc(mkdir("x", 0755)), rc(access("/y", F_OK)));
        printf("m3r: %s: links of the root %d, of the working directory %d\n", type,
               stat("/", &s) ? -1 : (int)s.st_nlink, stat(".", &s) ? -1 : (int)s.st_nlink);
        fflush(stdout);
        write(from[1], "d", 1);
        read(to[0], &c, 1);
        _exit(0);
    }
    read(from[0], &c, 1);
    link_of("root", p);
    link_of("cwd", p);
    printf("m3r: %s: bind of m %d\n", type, rc(mount("/b/m", "/x", NULL, MS_BIND, NULL)));
    printf("m3r: %s: rmdir of the root %d, of the working directory %d, of the bind's root %d\n", type,
           rc(rmdir("/b/r")), rc(rmdir("/b/w")), rc(rmdir("/b/m")));
    link_of("root", p);
    link_of("cwd", p);
    {
        FILE *f = fopen("/proc/self/mountinfo", "r");
        char l[512];

        while (f && fgets(l, sizeof(l), f)) {
            char at[256], root[256];

            if (sscanf(l, "%*s %*s %*s %255s %255s", root, at) == 2 && !strcmp(at, "/x")) {
                printf("m3r: %s: the bind's root %s\n", type, root);
            }
        }
        if (f) {
            fclose(f);
        }
    }
    printf("m3r: %s: a new r %d\n", type, rc(mkdir("/b/r", 0755)));
    write(to[1], "g", 1);
    read(from[0], &c, 1);
    write(to[1], "g", 1);
    waitpid(p, &st, 0);
    printf("m3r: %s: the child %d, the bind's end %d, rmdir of the new r %d\n", type, st, rc(umount2("/x", 0)),
           rc(rmdir("/b/r")));
    close(to[0]);
    close(to[1]);
    close(from[0]);
    close(from[1]);
}

static long looked[4];

/* Look names up in the directory that comes and goes, from a hold on it. */
static void *looker(void *arg)
{
    int me = (int)(long)arg, d, i, n = 0;
    char b[32];

    while (!stop) {
        d = open("/b/go", O_PATH | O_DIRECTORY);
        if (d < 0) {
            continue;
        }
        for (i = 0; i < 40; i++) {
            sprintf(b, "n%d.%d", me, n++);
            looked[me] += faccessat(d, b, F_OK, 0) == 0;
        }
        close(d);
    }
    return NULL;
}

/* rmdir beside the lookups: every inode comes back though names were asked
 * for in the removed directories. */
static void beside(void)
{
    struct statfs a, b;
    pthread_t t[3];
    long made = 0, bad = 0;
    double end;
    int i;

    sync();
    statfs("/b", &a);
    stop = 0;
    memset(looked, 0, sizeof(looked));
    for (i = 0; i < 3; i++) {
        pthread_create(&t[i], NULL, looker, (void *)(long)i);
    }
    for (end = now() + 1.5; now() < end; made++) {
        bad += rc(mkdir("/b/go", 0755)) != 0;
        for (i = 0; i < 200; i++) {
            __asm__ volatile("pause");
        }
        bad += rc(rmdir("/b/go")) != 0;
    }
    stop = 1;
    for (i = 0; i < 3; i++) {
        pthread_join(t[i], NULL);
    }
    sync();
    statfs("/b", &b);
    printf("m3r: %s: rmdir beside lookups: failed %ld, names found %ld, inodes kept %ld\n", type, bad,
           looked[0] + looked[1] + looked[2], (long)a.f_ffree - (long)b.f_ffree);
    printf("m3r: turns: %s: %ld directories\n", type, made);
}

static volatile long wrote[3], ro[3], wrong;
static volatile int readonly;

/* Open for writing through the volume or a bind of it, and write. A write that
 * goes through a descriptor taken before a remount can only be one the remount
 * was refused for. */
static void *writer(void *arg)
{
    int me = (int)(long)arg, fd;
    char n[32];

    sprintf(n, me & 1 ? "/x/w%d" : "/b/w%d", me);
    while (!stop) {
        fd = open(n, O_RDWR | O_CREAT, 0644);
        if (fd < 0) {
            ro[me] += errno == EROFS;
            wrong += errno != EROFS;
            continue;
        }
        wrong += readonly;
        wrong += write(fd, "x", 1) != 1;
        wrong += readonly;
        close(fd);
        wrote[me]++;
    }
    return NULL;
}

static void writers(void)
{
    pthread_t t[3];
    long went = 0, busy = 0, other = 0;
    int i, r, fd;
    double end;

    printf("m3r: %s: bind %d\n", type, rc(mount("/b", "/x", NULL, MS_BIND, NULL)));
    fd = open("/x/a", O_RDWR | O_CREAT, 0644);
    printf("m3r: %s: read-only with a writer through the bind %d", type,
           rc(mount(NULL, "/b", NULL, MS_REMOUNT | MS_RDONLY, NULL)));
    umount2("/x", MNT_DETACH);
    printf(", through a bind that has left %d", rc(mount(NULL, "/b", NULL, MS_REMOUNT | MS_RDONLY, NULL)));
    close(fd);
    printf(", without it %d", rc(mount(NULL, "/b", NULL, MS_REMOUNT | MS_RDONLY, NULL)));
    printf(", back %d\n", rc(mount(NULL, "/b", NULL, MS_REMOUNT, NULL)));
    mount("/b", "/x", NULL, MS_BIND, NULL);
    stop = 0;
    wrong = 0;
    for (i = 0; i < 3; i++) {
        wrote[i] = ro[i] = 0;
        pthread_create(&t[i], NULL, writer, (void *)(long)i);
    }
    for (end = now() + 1.5; now() < end;) {
        r = rc(mount(NULL, "/b", NULL, MS_REMOUNT | MS_RDONLY, NULL));
        if (r == 0) {
            went++;
            readonly = 1;
            usleep(100);
            readonly = 0;
            other += rc(mount(NULL, "/b", NULL, MS_REMOUNT, NULL)) != 0;
        } else {
            busy += r == EBUSY;
            other += r != EBUSY;
        }
    }
    stop = 1;
    for (i = 0; i < 3; i++) {
        pthread_join(t[i], NULL);
    }
    r = rc(mount(NULL, "/b", NULL, MS_REMOUNT | MS_RDONLY, NULL));
    printf("m3r: %s: remounts beside writers: writes while read-only %ld, other errors %ld, at the end %d, back %d\n", type,
           wrong, other, r, rc(mount(NULL, "/b", NULL, MS_REMOUNT, NULL)));
    printf("m3r: turns: %s: went %ld, busy %ld, wrote %ld, refused %ld\n", type, went, busy,
           wrote[0] + wrote[1] + wrote[2], ro[0] + ro[1] + ro[2]);
    umount2("/x", 0);
}

static void *sleeper(void *arg)
{
    (void)arg;
    for (;;) {
        pause();
    }
    return NULL;
}

static void *execer(void *arg)
{
    char *v[] = {"m3r", "quick", NULL};

    (void)arg;
    execv("/proc/self/exe", v);
    _exit(3);
}

/* Processes that fork and end, some by an exec from a thread that is not the
 * leader, which exchanges the ids of two records. */
static void churn(void)
{
    pthread_t t;
    int i;

    for (i = 0; !stop; i++) {
        int p = fork();

        if (p == 0) {
            if (i % 3 == 0) {
                pthread_create(&t, NULL, sleeper, NULL);
                pthread_create(&t, NULL, execer, NULL);
                sleeper(NULL);
            }
            _exit(0);
        }
        if (p > 0) {
            waitpid(p, NULL, 0);
        }
    }
}

/* List /proc for a while: each of the living in each listing, every number
 * above the one before it. */
static void list(const char *where, int *live, int n)
{
    long lists = 0, missing = 0, order = 0, entries = 0;
    double end = now() + 1.5;

    while (now() < end) {
        DIR *d = opendir("/proc");
        struct dirent *e;
        int last = 0, seen = 0, i;

        while (d && (e = readdir(d))) {
            int p = atoi(e->d_name);

            if (p <= 0) {
                continue;
            }
            entries++;
            order += p <= last;
            last = p;
            for (i = 0; i < n; i++) {
                seen += live[i] == p;
            }
        }
        if (d) {
            closedir(d);
        }
        missing += n - seen;
        lists++;
    }
    printf("m3r: listing in %s: living ones missed %ld, out of order %ld\n", where, missing, order);
    printf("m3r: turns: %ld listings, %ld entries\n", lists, entries);
}

static int listing(void *arg)
{
    const char *where = arg;
    int live[LIVE], ch[3], i;

    if (arg) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    for (i = 0; i < LIVE; i++) {
        live[i] = fork();
        if (live[i] == 0) {
            sleeper(NULL);
        }
        if (fork() == 0) {
            _exit(0);
        }
    }
    for (i = 0; i < 3; i++) {
        ch[i] = fork();
        if (ch[i] == 0) {
            churn();
            _exit(0);
        }
    }
    list(where ? where : "the first namespace", live, LIVE);
    for (i = 0; i < 3; i++) {
        kill(ch[i], SIGKILL);
    }
    for (i = 0; i < LIVE; i++) {
        kill(live[i], SIGKILL);
    }
    while (waitpid(-1, NULL, 0) > 0) {
    }
    {
        DIR *d = opendir("/proc");
        struct dirent *e;
        int left = 0;

        while (d && (e = readdir(d))) {
            left += atoi(e->d_name) > 1;
        }
        printf("m3r: %s: processes left but the first %s\n", where ? where : "the first namespace",
               where ? left ? "some" : "none" : "not asked");
        closedir(d);
    }
    fflush(stdout);
    if (where && !strcmp(where, "a namespace")) {
        static char st[65536];
        int p = clone(listing, st + sizeof(st), CLONE_NEWPID | CLONE_NEWNS | SIGCHLD, "one below it");

        waitpid(p, NULL, 0);
    }
    fflush(stdout);
    return 0;
}

static void first_read(void)
{
    static const char *const f[] = {"stat", "status", "comm", "limits", "mountinfo", "oom_score", "cgroup",
                                    "cmdline", "environ", "statm", "maps", "wchan", "io"};
    char n[64], b[4096];
    int fd[13], i, p = fork();

    if (p == 0) {
        sleeper(NULL);
    }
    usleep(20000);
    for (i = 0; i < 13; i++) {
        sprintf(n, "/proc/%d/%s", p, f[i]);
        fd[i] = open(n, O_RDONLY);
    }
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
    for (i = 0; i < 13; i++) {
        long k = fd[i] < 0 ? -1 : read(fd[i], b, sizeof(b));

        printf("m3r: first read of %s of an ended process: %s\n", f[i],
               fd[i] < 0 ? "no open" : k < 0 ? strerror(errno) : k ? "text" : "nothing");
        close(fd[i]);
    }
}

int main(int argc, char **argv)
{
    static char st[65536];
    const char *dev;
    int k, p;

    if (argc > 1 && !strcmp(argv[1], "quick")) {
        return 0;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/b", 0755);
    mkdir("/x", 0755);
    mkdir("/proc", 0755);
    mkdir("/dev", 0755);
    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    for (k = 0; k < 2; k++) {
        type = k ? "ext2" : "tmpfs";
        dev = !k ? "tmpfs" : access("/dev/disk0", F_OK) == 0 ? "/dev/disk0" : access("/dev/disk1", F_OK) == 0 ? "/dev/disk1" : "/dev/vda";
        if (mount(dev, "/b", type, 0, NULL)) {
            printf("m3r: %s: mount: %s\n", type, strerror(errno));
            continue;
        }
        removed();
        beside();
        writers();
        printf("m3r: %s: the volume's unmount %d\n", type, rc(umount2("/b", 0)));
    }
    stop = 0;
    first_read();
    listing(NULL);
    fflush(stdout);
    p = clone(listing, st + sizeof(st), CLONE_NEWPID | CLONE_NEWNS | SIGCHLD, "a namespace");
    waitpid(p, NULL, 0);
    printf("m3r: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
