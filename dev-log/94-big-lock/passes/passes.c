/*
 * passes.c: the questions that the kernel answered by a pass over all processes
 * or all open files, asked of Rach2 and of Linux as the init of a guest.
 *
 * The words ps.cases=LETTERS and ps.seconds=N on the kernel's line choose the
 * parts, in their order, and the length of each race:
 *
 *   a  what becomes of a process whose root or working directory is removed,
 *      and of a bind whose source is, on ext2 and on tmpfs
 *   r  directories made, removed, renamed, entered as a root and mounted on by
 *      four processes in the same two directories; the inodes and blocks in use
 *      after it are those before it
 *   w  a bind and a whole file system made read-only beside three writers, of
 *      whom none may hold a file open for writing then
 *   l  /proc and a process's task directory listed beside processes and threads
 *      that come and go; whoever lives through a listing is in it once
 *   p  the listings of /proc, a seek in one, those of nested PID namespaces, a
 *      thread's exec, and a /proc mounted with hidepid or subset=pid
 *   o  what an open descriptor of each /proc file says after what the file is
 *      of has changed or gone
 *   t  shared descriptors of /proc files read, sought and opened by six
 *      threads while processes end and a tmpfs comes and goes
 *   c  the time of each question beside more and more sleeping processes and
 *      open files
 *   d  the disk's writes, sectors and flushes of a fixed set of names made,
 *      renamed and removed
 *
 * A line that begins with A is an answer to compare between two kernels.
 * sides.sh boots it; "pause" as its argument makes it the sleeping process.
 */
#define _GNU_SOURCE
#include <dirent.h>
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
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MS_RELATIME
#define MS_RELATIME (1 << 21)
#endif

static int on_linux, seconds = 4, faults;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void power_off(void)
{
    fflush(stdout);
    sync();
    usleep(200000);
    reboot(RB_POWER_OFF);
    _exit(1);
}

static void die(const char *what)
{
    printf("passes: FAIL: %s: %s\n", what, strerror(errno));
    power_off();
}

static void fault(const char *what, long a, long b)
{
    printf("passes: FAULT: %s: %ld %ld\n", what, a, b);
    fflush(stdout);
    faults++;
}

/** The name of the error of a call that returned `rc`, or "0". */
static const char *said(int rc)
{
    static char n[16];

    if (rc >= 0) {
        return "0";
    }
    switch (errno) {
    case ENOENT: return "ENOENT";
    case EBUSY: return "EBUSY";
    case ENOTEMPTY: return "ENOTEMPTY";
    case EINVAL: return "EINVAL";
    case EROFS: return "EROFS";
    case ENOTDIR: return "ENOTDIR";
    case EPERM: return "EPERM";
    case ESTALE: return "ESTALE";
    case EEXIST: return "EEXIST";
    default: snprintf(n, sizeof(n), "%d", errno); return n;
    }
}

/* Part a. */

/** The number of names in the directory `path`, or -1. */
static int names_in(const char *path)
{
    char buf[1024];
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    long n, at;
    int count = 0, e;

    if (fd < 0) {
        return -1;
    }
    while ((n = syscall(SYS_getdents64, fd, buf, sizeof(buf))) > 0) {
        for (at = 0; at < n; at += *(unsigned short *)(void *)(buf + at + 16)) {
            count++;
        }
    }
    e = errno;
    close(fd);
    errno = e;
    return n < 0 ? -1 : count;
}

/** What a process says of the directory `at`, its root or its working
 * directory, removed. */
static void say_removed(const char *fs, const char *kind, const char *at)
{
    struct stat st, up;
    char path[64], buf[4096];
    int fd, rc;

    rc = stat(at, &st);
    printf("A %s %s: stat %s, links %ld\n", fs, kind, said(rc), rc == 0 ? (long)st.st_nlink : -1L);
    printf("A %s %s: list %s\n", fs, kind, said(names_in(at)));
    snprintf(path, sizeof(path), "%s/x", at);
    printf("A %s %s: mkdir %s\n", fs, kind, said(mkdir(path, 0755)));
    fd = open(path, O_CREAT | O_WRONLY, 0644);
    printf("A %s %s: create %s\n", fs, kind, said(fd));
    snprintf(path, sizeof(path), "%s/gone", at);
    printf("A %s %s: open of an old name %s\n", fs, kind, said(open(path, O_RDONLY)));
    snprintf(path, sizeof(path), "%s/..", at);
    rc = stat(path, &up);
    printf("A %s %s: .. %s, the same directory %d\n", fs, kind, said(rc),
           rc == 0 && up.st_ino == st.st_ino && up.st_dev == st.st_dev);
    printf("A %s %s: chdir %s\n", fs, kind, said(chdir(at)));
    printf("A %s %s: getcwd %s\n", fs, kind, said(syscall(SYS_getcwd, buf, sizeof(buf)) < 0 ? -1 : 0));
    printf("A %s %s: chroot %s\n", fs, kind, said(chroot(at)));
    rc = fchmodat(AT_FDCWD, at, 0711, 0);
    printf("A %s %s: chmod %s\n", fs, kind, said(rc));
}

/** The link /proc/PID/NAME. */
static void say_link(const char *fs, const char *kind, int pid, const char *name)
{
    char path[64], text[256];
    ssize_t n;

    snprintf(path, sizeof(path), "/proc/%d/%s", pid, name);
    n = readlink(path, text, sizeof(text) - 1);
    text[n > 0 ? n : 0] = 0;
    printf("A %s %s: /proc/PID/%s is %s\n", fs, kind, name, n < 0 ? said(-1) : text);
}

/** The first line of mountinfo whose place is `at`, its root alone. */
static void say_mountinfo(const char *fs, const char *kind, const char *at)
{
    char line[1024], root[256], place[256];
    FILE *in = fopen("/proc/self/mountinfo", "r");

    while (in && fgets(line, sizeof(line), in)) {
        if (sscanf(line, "%*s %*s %*s %255s %255s", root, place) == 2 && strcmp(place, at) == 0) {
            printf("A %s %s: mountinfo's root is %s\n", fs, kind, root);
        }
    }
    if (in) {
        fclose(in);
    }
}

static void answers(const char *fs, const char *top)
{
    char dir[128], other[128], sub[160];
    int ready[2], go[2], pid, k, rc, st;
    char c = 0;

    for (k = 0; k < 2; k++) {
        const char *kind = k ? "working directory" : "root";

        snprintf(dir, sizeof(dir), "%s/d%d", top, k);
        if (mkdir(dir, 0755) != 0 || pipe(ready) != 0 || pipe(go) != 0) {
            die(dir);
        }
        fflush(stdout);
        pid = fork();
        if (pid == 0) {
            if ((k ? chdir(dir) : chroot(dir)) != 0 || write(ready[1], &c, 1) != 1 ||
                read(go[0], &c, 1) != 1) {
                _exit(2);
            }
            say_removed(fs, kind, k ? "." : "/");
            fflush(stdout);
            _exit(0);
        }
        if (read(ready[0], &c, 1) != 1) {
            die("the child");
        }
        printf("A %s %s: rmdir %s\n", fs, kind, said(rmdir(dir)));
        printf("A %s %s: the name after it %s\n", fs, kind, said(access(dir, F_OK)));
        say_link(fs, kind, pid, k ? "cwd" : "root");
        rc = mkdir(dir, 0755);
        printf("A %s %s: a new one of the name %s\n", fs, kind, said(rc));
        snprintf(sub, sizeof(sub), "%s/gone", dir);
        rc = open(sub, O_CREAT | O_WRONLY, 0644);
        close(rc);
        fflush(stdout);
        (void)!write(go[1], &c, 1);
        waitpid(pid, &st, 0);
        if (st != 0) {
            fault("the child's end", st, k);
        }
        unlink(sub);
        printf("A %s %s: rmdir of the new one %s\n", fs, kind, said(rmdir(dir)));
        close(ready[0]), close(ready[1]), close(go[0]), close(go[1]);
    }
    snprintf(dir, sizeof(dir), "%s/src", top);
    snprintf(other, sizeof(other), "%s/place", top);
    if (mkdir(dir, 0755) != 0 || mkdir(other, 0755) != 0 || mount(dir, other, NULL, MS_BIND, NULL) != 0) {
        die("the bind");
    }
    printf("A %s bind: rmdir of its place %s\n", fs, said(rmdir(other)));
    printf("A %s bind: rmdir of its source %s\n", fs, said(rmdir(dir)));
    printf("A %s bind: list %s\n", fs, said(names_in(other)));
    snprintf(sub, sizeof(sub), "%s/x", other);
    printf("A %s bind: mkdir in it %s\n", fs, said(mkdir(sub, 0755)));
    say_mountinfo(fs, "bind", other);
    printf("A %s bind: umount %s\n", fs, said(umount(other)));
    printf("A %s bind: rmdir of its place after it %s\n", fs, said(rmdir(other)));
    rmdir(dir);
}

/* Part r. */

struct shared {
    volatile int stop, ro, held, opens, refused, turned, busy;
    volatile long done[8], removed_roots, busy_mounts, mounts;
};
static struct shared *sh;

#define NAMES 6

/** Try to make `place` read-only, say what came of it, and make it writable
 * again. */
static void say_readonly(const char *fs, const char *what, const char *place, unsigned long flags)
{
    int rc = mount(NULL, place, NULL, MS_REMOUNT | MS_RDONLY | flags, NULL);

    printf("A %s: %s: %s read-only: %s\n", fs, what, flags ? "the mount" : "the file system", said(rc));
    if (rc == 0) {
        mount(NULL, place, NULL, MS_REMOUNT | flags, NULL);
    }
}

/** Print whether the file system at `top` and a bind of it may become
 * read-only while each kind of holder of a file writes, and after it. */
static void writer_answers(const char *fs, const char *top)
{
    char bind[64], file[64], bound[64];
    int fd, pair[2], status;
    void *at;
    pid_t pid;

    snprintf(bind, sizeof(bind), "/ro-%s", fs);
    snprintf(file, sizeof(file), "%s/w", top);
    snprintf(bound, sizeof(bound), "%s/w", bind);
    mkdir(bind, 0755);
    if (mount(top, bind, NULL, MS_BIND, NULL) != 0) {
        die("bind for the writers");
    }
    close(open(file, O_CREAT | O_RDWR, 0644));
    truncate(file, 4096);
    say_readonly(fs, "nobody writes", top, 0);
    say_readonly(fs, "nobody writes", bind, MS_BIND);

    fd = open(bound, O_RDWR);
    say_readonly(fs, "a writer through the bind", top, 0);
    say_readonly(fs, "a writer through the bind", top, MS_BIND);
    say_readonly(fs, "a writer through the bind", bind, MS_BIND);
    at = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    say_readonly(fs, "its mapping alone", top, 0);
    say_readonly(fs, "its mapping alone", bind, MS_BIND);
    munmap(at, 4096);
    say_readonly(fs, "its mapping gone", top, 0);
    say_readonly(fs, "its mapping gone", bind, MS_BIND);

    fd = open(file, O_RDWR);
    say_readonly(fs, "a writer through itself", bind, MS_BIND);
    say_readonly(fs, "a writer through itself", top, MS_BIND);
    say_readonly(fs, "a writer through itself", top, 0);
    pid = fork();
    if (pid == 0) {
        pause();
        _exit(0);
    }
    close(fd);
    say_readonly(fs, "a child has the descriptor", top, 0);
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
    say_readonly(fs, "the child has ended", top, 0);

    socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    fd = open(bound, O_WRONLY);
    {
        char byte = 0, room[CMSG_SPACE(sizeof(int))] = {0};
        struct iovec iov = {&byte, 1};
        struct msghdr msg = {0};
        struct cmsghdr *c;

        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        msg.msg_control = room;
        msg.msg_controllen = sizeof(room);
        c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(c), &fd, sizeof(int));
        sendmsg(pair[0], &msg, 0);
    }
    close(fd);
    say_readonly(fs, "the descriptor under way in a socket", top, 0);
    close(pair[0]);
    close(pair[1]);
    say_readonly(fs, "the socket closed", top, 0);

    fd = open(bound, O_RDONLY);
    say_readonly(fs, "a reader through the bind", top, 0);
    close(fd);
    fd = open(bound, O_PATH | O_RDWR);
    say_readonly(fs, "an O_PATH descriptor", top, 0);
    close(fd);

    fd = open(bound, O_RDWR);
    umount2(bind, MNT_DETACH);
    say_readonly(fs, "a writer through a bind that left the tree", top, 0);
    say_readonly(fs, "a writer through a bind that left the tree", top, MS_BIND);
    close(fd);
    say_readonly(fs, "that writer gone", top, 0);
    unlink(file);
    rmdir(bind);
}

static void racer(const char *top, int me)
{
    char a[160], b[160], place[200], inside[220];
    unsigned seed = 7919u * (unsigned)(me + 1);
    int base = open("/", O_RDONLY | O_DIRECTORY);
    struct stat was, st;
    int rc;

    char own[160];

    snprintf(place, sizeof(place), "%s/src%d", top, me);
    while (!sh->stop) {
        snprintf(a, sizeof(a), "%s/d%d/n%d", top, rand_r(&seed) % 2, rand_r(&seed) % NAMES);
        snprintf(b, sizeof(b), "%s/d%d/n%d", top, rand_r(&seed) % 2, rand_r(&seed) % NAMES);
        if (rand_r(&seed) % 4 == 0) { /* another's mount point, for all but a rename and a mount */
            snprintf(a, sizeof(a), "%s/d%d/m%d", top, rand_r(&seed) % 2, rand_r(&seed) % 4);
        }
        sh->done[me]++;
        switch (rand_r(&seed) % 8) {
        case 0:
        case 1:
            mkdir(a, 0755);
            break;
        case 2:
        case 3:
            rmdir(a);
            break;
        case 4:
            if (!strstr(a, "/m")) {
                rename(a, b);
            }
            break;
        case 5: /* its root there, for a while */
            if (chroot(a) != 0) {
                break;
            }
            if (stat("/", &was) != 0) {
                fault("stat of the root", errno, me);
            }
            for (rc = rand_r(&seed) % 200; rc > 0; rc--) {
                sched_yield();
            }
            if (rand_r(&seed) % 2) {
                usleep(rand_r(&seed) % 4000);
            }
            if (stat("/", &st) != 0 || st.st_ino != was.st_ino || !S_ISDIR(st.st_mode)) {
                fault("the root is another directory", (long)was.st_ino, (long)st.st_ino);
            }
            if (st.st_nlink == 0) {
                __sync_fetch_and_add(&sh->removed_roots, 1);
                if (mkdir("/x", 0755) == 0 || errno != ENOENT) {
                    fault("mkdir in a removed root", errno, me);
                }
            } else {
                (void)!access("/nothing", F_OK);
            }
            if (fchdir(base) != 0 || chroot(".") != 0) {
                fault("the way back", errno, me);
                _exit(1);
            }
            break;
        case 6: /* a mount there, which nobody may remove */
            snprintf(own, sizeof(own), "%s/d%d/m%d", top, rand_r(&seed) % 2, me);
            mkdir(own, 0755);
            if (mount(place, own, NULL, MS_BIND, NULL) != 0) {
                break;
            }
            __sync_fetch_and_add(&sh->mounts, 1);
            if (rmdir(own) == 0) {
                fault("rmdir of a mount point", me, 0);
            } else if (errno == EBUSY) {
                __sync_fetch_and_add(&sh->busy_mounts, 1);
            }
            if (umount2(own, MNT_DETACH) != 0) {
                fault("umount", errno, me);
            }
            break;
        default:
            snprintf(inside, sizeof(inside), "%s/../n%d/.", a, rand_r(&seed) % NAMES);
            stat(inside, &st);
            names_in(a);
        }
    }
    _exit(0);
}

/** Say what is left in the directory `path`. */
static void say_left(const char *path)
{
    DIR *d = opendir(path);
    struct dirent *e;

    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            printf("R left in %s: %s\n", path, e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
}

static void race(const char *fs, const char *top)
{
    struct statvfs before, after;
    char path[160];
    int i, k, st, pid[4];

    memset(sh, 0, sizeof(*sh));
    for (i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/d%d", top, i);
        mkdir(path, 0755);
    }
    for (i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "%s/src%d", top, i);
        mkdir(path, 0755);
    }
    sync();
    statvfs(top, &before);
    fflush(stdout);
    for (i = 0; i < 4; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            racer(top, i);
        }
    }
    sleep((unsigned)seconds);
    sh->stop = 1;
    for (i = 0; i < 4; i++) {
        waitpid(pid[i], &st, 0);
        if (st != 0) {
            fault("a racer's end", st, i);
        }
    }
    for (i = 0; i < 2; i++) {
        for (k = 0; k < NAMES + 4; k++) {
            snprintf(path, sizeof(path), "%s/d%d/%c%d", top, i, k < NAMES ? 'n' : 'm', k < NAMES ? k : k - NAMES);
            if (rmdir(path) != 0 && errno != ENOENT) {
                fault("a name that stays", errno, k);
            }
        }
    }
    sync();
    statvfs(top, &after);
    if (after.f_ffree != before.f_ffree) {
        fault("inodes in use", (long)before.f_ffree, (long)after.f_ffree);
    }
    if (after.f_bfree != before.f_bfree) {
        printf("R %s: free blocks %ld before, %ld after\n", fs, (long)before.f_bfree, (long)after.f_bfree);
    }
    for (i = 0; i < 2; i++) {
        snprintf(path, sizeof(path), "%s/d%d", top, i);
        if (rmdir(path) != 0) {
            fault("the directory itself", errno, i);
            say_left(path);
        }
    }
    for (i = 0; i < 4; i++) {
        snprintf(path, sizeof(path), "%s/src%d", top, i);
        if (rmdir(path) != 0) {
            fault("the bind's source after its mounts", errno, i);
        }
    }
    printf("R %s: %ld rounds, %ld roots removed under their process, %ld mounts, %ld EBUSY for one\n", fs,
           sh->done[0] + sh->done[1] + sh->done[2] + sh->done[3], sh->removed_roots, sh->mounts,
           sh->busy_mounts);
    fflush(stdout);
}

/* Part w. */

static void writer(const char *file, int me)
{
    unsigned seed = 104729u * (unsigned)(me + 1);
    int fd, two, before, how;
    char *map;

    while (!sh->stop) {
        before = sh->ro;
        fd = open(file, O_RDWR);
        if (fd < 0) {
            if (errno != EROFS) {
                fault("open for writing", errno, me);
            }
            __sync_fetch_and_add(&sh->refused, 1);
            sched_yield();
            continue;
        }
        __sync_fetch_and_add(&sh->held, 1);
        if (before > 0 && sh->ro == before) {
            fault("a writer came in while read-only", me, before);
        }
        __sync_fetch_and_add(&sh->opens, 1);
        how = rand_r(&seed) % 4;
        if (write(fd, &me, sizeof(me)) != sizeof(me)) {
            fault("write", errno, me);
        }
        if (how == 1) { /* a second descriptor keeps the file */
            two = dup(fd);
            close(fd);
            fd = two;
        } else if (how == 2) { /* a mapping does */
            map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            close(fd);
            fd = -1;
            if (map != MAP_FAILED) {
                map[8] = 1;
                __sync_fetch_and_add(&sh->held, -1);
                munmap(map, 4096);
                continue;
            }
        }
        __sync_fetch_and_add(&sh->held, -1);
        close(fd);
        if (rand_r(&seed) % 4 == 0) {
            usleep(rand_r(&seed) % 100);
        }
    }
    _exit(0);
}

/** Make `place` read-only and writable again beside three writers of `file`;
 * `flags` is MS_BIND for the bind alone, 0 for the file system. */
static void turns(const char *what, const char *place, const char *file, unsigned long flags)
{
    int i, st, pid[3], turn = 0, rc;
    double end;

    memset(sh, 0, sizeof(*sh));
    fflush(stdout);
    for (i = 0; i < 3; i++) {
        pid[i] = fork();
        if (pid[i] == 0) {
            writer(file, i);
        }
    }
    end = now() + seconds * 1e6;
    while (now() < end) {
        if (mount(NULL, place, NULL, MS_REMOUNT | MS_RDONLY | flags, NULL) != 0) {
            if (errno != EBUSY) {
                fault("the remount read-only", errno, 0);
            }
            sh->busy++;
            continue;
        }
        sh->ro = ++turn;
        if (sh->held > 0) {
            usleep(1000); /* a writer between its open's refusal and its count is none */
        }
        if (sh->held != 0) {
            fault("read-only beside a writer", sh->held, turn);
        }
        usleep(50);
        sh->ro = -turn;
        if (mount(NULL, place, NULL, MS_REMOUNT | flags, NULL) != 0) {
            fault("the remount writable", errno, 0);
        }
        sh->turned++;
        if (turn % 8 == 0) {
            usleep(300);
        }
    }
    for (i = 0; i < 3; i++) { /* two end in the middle of their work */
        if (i < 2) {
            kill(pid[i], SIGKILL);
        }
    }
    sh->stop = 1;
    for (i = 0; i < 3; i++) {
        waitpid(pid[i], &st, 0);
    }
    rc = mount(NULL, place, NULL, MS_REMOUNT | MS_RDONLY | flags, NULL);
    if (rc != 0) {
        fault("read-only once all writers ended", errno, 0);
    }
    if (open(file, O_RDWR) >= 0 || errno != EROFS) {
        fault("a writer at the end", errno, 0);
    }
    mount(NULL, place, NULL, MS_REMOUNT | flags, NULL);
    printf("W %s: %d opens for writing, %d refused, %d times read-only, %d EBUSY\n", what, sh->opens,
           sh->refused, sh->turned, sh->busy);
    fflush(stdout);
}

static void writers(void)
{
    int fd;

    mkdir("/ro", 0755);
    mkdir("/bind", 0755);
    if (mount("tmpfs", "/ro", "tmpfs", 0, NULL) != 0 || mkdir("/ro/d", 0755) != 0) {
        die("/ro");
    }
    fd = open("/ro/d/f", O_CREAT | O_RDWR, 0644);
    if (fd < 0 || ftruncate(fd, 8192) != 0 || close(fd) != 0 || mount("/ro/d", "/bind", NULL, MS_BIND, NULL) != 0) {
        die("/bind");
    }
    turns("bind", "/bind", "/bind/f", MS_BIND);
    turns("file system, through itself", "/ro", "/ro/d/f", 0);
    turns("file system, through a bind", "/ro", "/bind/f", 0);
    fd = open("/bind/f", O_RDWR);
    if (mount(NULL, "/ro", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) != 0) {
        fault("the mount alone beside a writer through its bind", errno, 0);
    }
    if (mount(NULL, "/bind", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) == 0) {
        fault("the bind beside its writer", 0, 0);
    }
    mount(NULL, "/ro", NULL, MS_REMOUNT | MS_BIND, NULL);
    if (umount2("/bind", MNT_DETACH) != 0) {
        fault("umount of the bind", errno, 0);
    }
    if (mount(NULL, "/ro", NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0) {
        fault("the file system beside a writer through a bind that is gone", 0, 0);
    }
    close(fd);
    if (mount(NULL, "/ro", NULL, MS_REMOUNT | MS_RDONLY, NULL) != 0) {
        fault("the file system after that writer", errno, 0);
    }
    if (umount("/ro") != 0) {
        fault("umount of /ro", errno, 0);
    }
}

/* Part l. */

#define STEADY 150

static void *steady_thread(void *arg)
{
    *(int *)arg = (int)syscall(SYS_gettid);
    for (;;) {
        pause();
    }
    return NULL;
}

static void *short_thread(void *arg)
{
    usleep((unsigned)(uintptr_t)arg);
    return NULL;
}

static void *churn_threads(void *arg)
{
    unsigned seed = 31;

    (void)arg;
    while (!sh->stop) {
        pthread_t t;

        if (pthread_create(&t, NULL, short_thread, (void *)(uintptr_t)(rand_r(&seed) % 300)) == 0) {
            pthread_detach(t);
        }
        usleep(rand_r(&seed) % 100);
    }
    return NULL;
}

/** List `path` with a buffer of `room` bytes, and count the ids of `ids` that
 * are not in it once. */
static void check_list(const char *path, int room, const int *ids, int n, long *missed, long *twice,
                       long *calls, long *unsorted)
{
    static unsigned char seen[1 << 22];
    char buf[4096];
    int fd = open(path, O_RDONLY | O_DIRECTORY), i, last = 0;
    long got, at;

    if (fd < 0) {
        die(path);
    }
    while ((got = syscall(SYS_getdents64, fd, buf, room)) > 0) {
        ++*calls;
        for (at = 0; at < got; at += *(unsigned short *)(void *)(buf + at + 16)) {
            int id = atoi(buf + at + 19);

            if (id > 0 && id < (1 << 22)) {
                seen[id]++;
                *unsorted += id <= last;
                last = id;
            }
        }
    }
    if (got < 0) {
        fault("getdents", errno, 0);
    }
    lseek(fd, 0, SEEK_SET);
    for (i = 0; i < n; i++) {
        *missed += seen[ids[i]] == 0;
        *twice += seen[ids[i]] > 1;
    }
    close(fd);
    memset(seen, 0, sizeof(seen));
}

static void listings(void)
{
    static int ids[STEADY], tids[STEADY];
    long missed = 0, twice = 0, calls = 0, unsorted = 0, lists = 0;
    int i, churn[3];
    pthread_t t;
    pthread_attr_t small;
    double end;

    memset(sh, 0, sizeof(*sh));
    fflush(stdout);
    for (i = 0; i < 3; i++) { /* so that their children lie before the steady ones too */
        churn[i] = fork();
        if (churn[i] == 0) {
            unsigned seed = 17u * (unsigned)(i + 1);
            int alive = 0;

            while (!sh->stop) {
                int pid = fork();

                if (pid == 0) {
                    usleep(rand_r(&seed) % 3000);
                    _exit(0);
                }
                alive += pid > 0;
                while (alive > 40 || (alive > 0 && rand_r(&seed) % 2)) {
                    alive -= wait(NULL) > 0;
                }
            }
            while (wait(NULL) > 0) {
            }
            _exit(0);
        }
    }
    for (i = 0; i < STEADY; i++) {
        usleep(300);
        ids[i] = fork();
        if (ids[i] == 0) {
            for (;;) {
                pause();
            }
        }
    }
    end = now() + seconds * 1e6;
    while (now() < end) {
        check_list("/proc", 512, ids, STEADY, &missed, &twice, &calls, &unsorted);
        lists++;
    }
    printf("L /proc: %ld listings, %ld calls, %ld missed, %ld twice, %ld out of order\n", lists, calls,
           missed, twice, unsorted);
    if (missed || twice) {
        fault("a process that lived through a listing", missed, twice);
    }
    sh->stop = 1;
    for (i = 0; i < 3; i++) {
        waitpid(churn[i], NULL, 0);
    }
    for (i = 0; i < STEADY; i++) {
        kill(ids[i], SIGKILL);
        waitpid(ids[i], NULL, 0);
    }
    sh->stop = 0;
    missed = twice = calls = unsorted = lists = 0;
    pthread_attr_init(&small);
    pthread_attr_setstacksize(&small, 65536);
    pthread_create(&t, NULL, churn_threads, NULL);
    for (i = 0; i < STEADY; i++) {
        usleep(100);
        if (pthread_create(&t, &small, steady_thread, &tids[i]) != 0) {
            die("a thread");
        }
    }
    for (i = 0; i < STEADY; i++) {
        while (*(volatile int *)&tids[i] == 0) {
            usleep(100);
        }
    }
    end = now() + seconds * 1e6;
    while (now() < end) {
        check_list("/proc/self/task", 512, tids, STEADY, &missed, &twice, &calls, &unsorted);
        lists++;
    }
    sh->stop = 1;
    printf("L task: %ld listings, %ld calls, %ld missed, %ld twice, %ld out of order\n", lists, calls,
           missed, twice, unsorted);
    if (missed || twice) {
        fault("a thread that lived through a listing", missed, twice);
    }
    fflush(stdout);
}

/* Part p. */

/** The names of the listing of `path` that are numbers, in `out`, separated
 * by spaces, the ids `known` as a letter each; or its errno. */
static const char *numbers(const char *path, const int *known, int n)
{
    static char out[4096];
    DIR *d = opendir(path);
    struct dirent *e;
    int i, at = 0;

    if (d == NULL) {
        return strerror(errno);
    }
    out[0] = '\0';
    while ((e = readdir(d)) != NULL && at < 4000) {
        int id = atoi(e->d_name);

        for (i = 0; i < n && known[i] != id; i++) {
        }
        if (id > 0 && i < n) {
            at += sprintf(out + at, " %c", 'a' + i);
        } else if (id > 0 && n == 0) {
            at += sprintf(out + at, " %d", id);
        }
    }
    closedir(d);
    return out;
}

static int sleeper(void)
{
    int pid = fork();

    if (pid == 0) {
        for (;;) {
            pause();
        }
    }
    return pid;
}

static void gone(int pid)
{
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
}

static int told_tid;

static void *exec_thread(void *arg)
{
    char *argv[] = {"passes", "pause", NULL};
    int *shared = arg;

    *shared = (int)syscall(SYS_gettid);
    usleep(1000);
    execv("/sbin/init", argv);
    execv("/init", argv);
    _exit(1);
}

/** A process whose second thread executes a program: its id, and the ended
 * thread's in `*tid`. */
static int thread_exec(int *tid)
{
    int *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int pid = fork();

    if (pid == 0) {
        pthread_t t;

        pthread_create(&t, NULL, exec_thread, shared);
        for (;;) {
            pause();
        }
    }
    usleep(200000);
    *tid = *shared;
    munmap(shared, 4096);
    return pid;
}

static const char *exists(const char *top, int id)
{
    char path[64];

    snprintf(path, sizeof(path), "%s/%d/stat", top, id);
    return said(access(path, F_OK));
}

/** The first process of a PID namespace: what it and the outer see. */
static int inside(void *arg)
{
    int *told = arg, tid = 0, id[3], depth = told[0], i;
    char at[32];

    snprintf(at, sizeof(at), "/pp%d", depth);
    mkdir(at, 0755);
    if (mount("proc", at, "proc", 0, NULL) != 0) {
        printf("A p depth %d: mount: %s\n", depth, strerror(errno));
    }
    for (i = 0; i < 3; i++) {
        id[i] = sleeper();
    }
    printf("A p depth %d: %d%s\n", depth, (int)getpid(), numbers(at, NULL, 0));
    gone(id[1]);
    printf("A p depth %d: one ended:%s\n", depth, numbers(at, NULL, 0));
    i = thread_exec(&tid);
    printf("A p depth %d: a thread's exec: process %d, thread %d:%s\n", depth, i, tid, numbers(at, NULL, 0));
    printf("A p depth %d: the process %s, the thread %s\n", depth, exists(at, i), exists(at, tid));
    snprintf(at, sizeof(at), "/pp%d/%d/task", depth, i);
    printf("A p depth %d: its threads:%s\n", depth, numbers(at, NULL, 0));
    fflush(stdout);
    told[1 + depth] = 1;
    if (depth == 0) {
        static char stack[65536];

        told[0] = 1;
        clone(inside, stack + sizeof(stack), CLONE_NEWPID | SIGCHLD, arg);
        while (told[2] == 0) {
            usleep(1000);
        }
        printf("A p depth 0: with the namespace below:%s\n", numbers("/pp0", NULL, 0));
        printf("A p depth 0: the one below from here:%s\n", numbers("/pp1", NULL, 0));
        printf("A p depth 0: its 1 %s, its 9 %s\n", exists("/pp1", 1), exists("/pp1", 9));
        fflush(stdout);
        told[3] = 1;
    }
    for (;;) {
        pause();
    }
    return 0;
}

static void list_answers(void)
{
    static char stack[65536];
    int id[5], i, fd, tid = 0, pid;
    long got, at, seen = 0;
    char buf[64], big[65536];
    DIR *d;
    struct dirent *e;
    int *told = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);

    for (i = 0; i < 5; i++) {
        id[i] = sleeper();
    }
    printf("A p list:%s\n", numbers("/proc", id, 5));
    d = opendir("/proc");
    at = -1;
    while ((e = readdir(d)) != NULL) {
        if (atoi(e->d_name) == id[1]) {
            at = telldir(d);
        }
    }
    seekdir(d, at);
    e = readdir(d);
    printf("A p list: after a seek past b: %c\n", e && atoi(e->d_name) == id[2] ? 'c' : '?');
    closedir(d);
    fd = open("/proc", O_RDONLY | O_DIRECTORY);
    while ((got = syscall(SYS_getdents64, fd, buf, 40)) > 0 || (got < 0 && errno == EINVAL)) {
        if (got > 0 && atoi(buf + 19) == id[2]) {
            break;
        }
        if (got < 0) {
            printf("A p list: %s\n", strerror(errno));
            break;
        }
    }
    gone(id[0]);
    gone(id[2]);
    gone(id[3]);
    while ((got = syscall(SYS_getdents64, fd, big, sizeof(big))) > 0) {
        for (at = 0; at < got; at += *(unsigned short *)(void *)(big + at + 16)) {
            seen += atoi(big + at + 19) == id[4];
        }
    }
    close(fd);
    printf("A p list: a, c and d ended after c was read: e is seen %ld times\n", seen);
    pid = thread_exec(&tid);
    id[0] = pid;
    id[2] = tid;
    printf("A p list: a's thread c executed:%s, a %s, c %s\n", numbers("/proc", id, 3), exists("/proc", pid),
           exists("/proc", tid));
    gone(pid);
    mkdir("/hh", 0755);
    mkdir("/ss", 0755);
    printf("A p hidepid=2: mount %s\n", said(mount("proc", "/hh", "proc", 0, "hidepid=2")));
    printf("A p subset=pid: mount %s\n", said(mount("proc", "/ss", "proc", 0, "subset=pid")));
    fflush(stdout);
    if (fork() == 0) {
        int mine[2];

        if (setgid(1000) != 0 || setuid(1000) != 0) {
            _exit(1);
        }
        mine[0] = getpid();
        mine[1] = id[1];
        printf("A p hidepid=2: a user's:%s, b %s\n", numbers("/hh", mine, 2), exists("/hh", id[1]));
        numbers("/hh", NULL, 0);
        printf("A p hidepid=2: %s\n", strchr(numbers("/hh", NULL, 0) + 1, ' ') ? "more than one" : "one alone");
        fflush(stdout);
        _exit(0);
    }
    wait(NULL);
    d = opendir("/ss");
    at = 0;
    i = 0;
    while (d && (e = readdir(d)) != NULL) {
        i += strcmp(e->d_name, "meminfo") == 0;
        at += atoi(e->d_name) == id[1] || atoi(e->d_name) == id[4];
    }
    printf("A p subset=pid: meminfo %d, b and e %ld\n", i, at);
    if (d) {
        closedir(d);
    }
    umount("/hh");
    umount("/ss");
    fflush(stdout);
    pid = clone(inside, stack + sizeof(stack), CLONE_NEWPID | SIGCHLD, told);
    for (i = 0; i < 5000 && told[3] == 0; i++) {
        usleep(1000);
    }
    printf("A p outer: depth 0:%s\n", numbers("/pp0", NULL, 0));
    printf("A p outer: depth 1:%s\n", numbers("/pp1", NULL, 0));
    fd = open("/pp0", O_RDONLY | O_DIRECTORY);
    gone(pid);
    printf("A p outer: ended: depth 0:%s\n", numbers("/pp0", NULL, 0));
    printf("A p outer: ended: depth 1:%s, its 1 %s\n", numbers("/pp1", NULL, 0), exists("/pp1", 1));
    close(fd);
    umount("/pp1");
    umount("/pp0");
    gone(id[1]);
    gone(id[4]);
    munmap(told, 4096);
    (void)told_tid;
}

/* Part o. */

static const char *got(ssize_t n)
{
    return n > 0 ? "a text" : n == 0 ? "nothing" : strerror(errno);
}

/** What a descriptor of /proc opened before a change says after it. */
static void open_answers(void)
{
    static const char *const files[] = {"stat",  "status",    "statm",   "comm",  "limits",  "cmdline",
                                        "maps",  "mountinfo", "mounts",  "sched", "environ", "schedstat",
                                        "wchan", "cgroup",    "uid_map", "auxv",  "smaps",   "autogroup"};
    char path[64], buf[16384], again[16384];
    int fds[18], i, pid = sleeper(), fd, other;
    ssize_t n, m;
    struct stat st;

    for (i = 0; i < 18; i++) {
        snprintf(path, sizeof(path), "/proc/%d/%s", pid, files[i]);
        fds[i] = open(path, O_RDONLY);
    }
    gone(pid);
    for (i = 0; i < 18; i++) {
        errno = 0;
        n = read(fds[i], buf, sizeof(buf));
        printf("A o %s of an ended process: open %s, read %s\n", files[i], fds[i] < 0 ? "fails" : "0", got(n));
        close(fds[i]);
    }
    pid = sleeper();
    for (i = 0; i < 18; i++) {
        snprintf(path, sizeof(path), "/proc/%d/%s", pid, files[i]);
        fds[i] = open(path, O_RDONLY);
        n = read(fds[i], buf, 4);
    }
    gone(pid);
    for (i = 0; i < 18; i++) {
        n = read(fds[i], buf, 4);
        printf("A o %s, four bytes read before: read %s", files[i], got(n));
        n = pread(fds[i], buf, 4, 0);
        printf(", at 0 %s\n", got(n));
        close(fds[i]);
    }
    fflush(stdout);
    pid = sleeper();
    other = fork();
    if (other == 0) {
        for (i = 0; i < 18; i++) {
            snprintf(path, sizeof(path), "/proc/%d/%s", pid, files[i]);
            fds[i] = open(path, O_RDONLY);
        }
        if (setgid(1000) != 0 || setuid(1000) != 0) {
            _exit(1);
        }
        for (i = 0; i < 18; i++) {
            n = read(fds[i], buf, sizeof(buf));
            printf("A o %s opened by root, read by a user: %s\n", files[i], got(n));
            snprintf(path, sizeof(path), "/proc/%d/%s", pid, files[i]);
            fd = open(path, O_RDONLY);
            printf("A o %s opened by a user: %s", files[i], fd < 0 ? strerror(errno) : "0");
            printf(", read %s\n", fd < 0 ? "-" : got(read(fd, buf, sizeof(buf))));
            close(fd);
        }
        fflush(stdout);
        _exit(0);
    }
    waitpid(other, NULL, 0);
    gone(pid);
    fd = open("/proc/self/mountinfo", O_RDONLY);
    other = open("/proc/self/mounts", O_RDONLY);
    mkdir("/late", 0755);
    mount("late", "/late", "tmpfs", 0, NULL);
    n = read(fd, buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = '\0';
    m = read(other, again, sizeof(again) - 1);
    again[m > 0 ? m : 0] = '\0';
    printf("A o a mount made after the open: mountinfo %d, mounts %d\n", strstr(buf, " /late ") != NULL,
           strstr(again, " /late ") != NULL);
    umount("/late");
    n = pread(fd, buf, sizeof(buf) - 1, 0);
    buf[n > 0 ? n : 0] = '\0';
    printf("A o unmounted, read at 0 again: %d\n", strstr(buf, " /late ") != NULL);
    close(fd);
    close(other);
    fd = open("/proc/self/comm", O_RDONLY);
    pid = open("/proc/self/comm", O_WRONLY);
    n = write(pid, "renamed", 7);
    close(pid);
    n = read(fd, buf, sizeof(buf) - 1);
    buf[n > 0 ? n : 0] = '\0';
    printf("A o comm written after the open: %s", buf);
    close(fd);
    fd = open("/proc/stat", O_RDONLY);
    n = pread(fd, buf, 3, 1);
    printf("A o /proc/stat: pread at 1 first: %.*s\n", (int)(n > 0 ? n : 0), buf);
    n = read(fd, buf, 3);
    printf("A o /proc/stat: then read: %.*s\n", (int)(n > 0 ? n : 0), buf);
    printf("A o /proc/stat: at 1 << 20: %s\n", got(pread(fd, buf, 3, 1 << 20)));
    printf("A o /proc/stat: size %ld, ", fstat(fd, &st) == 0 ? (long)st.st_size : -1L);
    printf("seek to the end %s, ", said(lseek(fd, 0, SEEK_END)));
    printf("a bad buffer %s\n", got(pread(fd, (void *)16, 3, 0)));
    close(fd);
    for (i = 0, n = 0; i < 9; i++) {
        static const char *const system[] = {"stat",   "meminfo",  "cpuinfo", "loadavg",   "uptime",
                                             "vmstat", "diskstats", "devices", "filesystems"};
        ssize_t whole = 0;

        snprintf(path, sizeof(path), "/proc/%s", system[i]);
        fd = open(path, O_RDONLY);
        while ((n = read(fd, buf, 1000)) > 0) {
            whole += n;
            again[0] = buf[n - 1];
        }
        printf("A o %s: read in pieces: %s, ends in a line's end %d\n", path, whole > 0 ? "a text" : "nothing",
               again[0] == '\n');
        close(fd);
    }
}

/* Part t. */

static int texts[6];
static const char *const text_files[] = {"/proc/stat", "/proc/meminfo", "/proc/self/mountinfo",
                                         "/proc/self/status", "/proc/loadavg", "/proc/self/comm"};
static const char *const text_begins[] = {"cpu", "Mem", NULL, "Nam", NULL, "ini"};

/** Read the shared descriptors at 0, on, and after a seek, against the others. */
static void *text_reader(void *arg)
{
    unsigned seed = (unsigned)(uintptr_t)arg;
    char buf[3000];
    long bad = 0, n = 0;

    while (!sh->stop) {
        int i = (int)(rand_r(&seed) % 6), fd = texts[i];
        ssize_t got;

        switch (rand_r(&seed) % 4) {
        case 0:
            got = pread(fd, buf, 1 + rand_r(&seed) % sizeof(buf), 0);
            bad += got <= 0 || (text_begins[i] && got > 2 && memcmp(buf, text_begins[i], 3) != 0);
            break;
        case 1:
            bad += read(fd, buf, 1 + rand_r(&seed) % sizeof(buf)) < 0;
            break;
        case 2:
            bad += lseek(fd, rand_r(&seed) % 100, SEEK_SET) < 0;
            break;
        default:
            fd = open(text_files[i], O_RDONLY);
            bad += fd < 0;
            if (rand_r(&seed) % 2) {
                bad += read(fd, buf, sizeof(buf)) <= 0;
            }
            close(fd);
            break;
        }
        n++;
    }
    return (void *)(bad ? -bad : n);
}

static long slab(void)
{
    char line[128];
    long kib = 0;
    FILE *f = fopen("/proc/meminfo", "r");

    while (f && fgets(line, sizeof(line), f)) {
        sscanf(line, "Slab: %ld", &kib);
    }
    fclose(f);
    return kib;
}

static void text_race(void)
{
    pthread_t t[6];
    long rounds = 0, ended = 0, texts_read = 0, bad = 0, before;
    double end;
    int i;

    memset(sh, 0, sizeof(*sh));
    fflush(stdout);
    prctl(PR_SET_NAME, "init"); /* part o writes another */
    before = slab();
    for (i = 0; i < 6; i++) {
        texts[i] = open(text_files[i], O_RDONLY);
    }
    for (i = 0; i < 6; i++) {
        pthread_create(&t[i], NULL, text_reader, (void *)(uintptr_t)(i + 1));
    }
    mkdir("/late", 0755);
    end = now() + seconds * 1e6;
    while (now() < end) {
        char path[64], buf[600];
        int pid = sleeper(), fd, unread;

        snprintf(path, sizeof(path), "/proc/%d/%s", pid, rounds % 2 ? "stat" : "status");
        fd = open(path, O_RDONLY);
        unread = open(path, O_RDONLY);
        if (read(fd, buf, 3) != 3) {
            bad++;
        }
        mount("late", "/late", "tmpfs", 0, NULL);
        gone(pid);
        umount("/late");
        if (read(fd, buf, sizeof(buf)) <= 0) {
            bad++;
        }
        ended += read(unread, buf, sizeof(buf)) < 0 && errno == ESRCH;
        close(fd);
        close(unread);
        rounds++;
    }
    sh->stop = 1;
    for (i = 0; i < 6; i++) {
        void *n;

        pthread_join(t[i], &n);
        texts_read += (long)n > 0 ? (long)n : 0;
        bad += (long)n < 0 ? -(long)n : 0;
        close(texts[i]);
    }
    usleep(300000);
    printf("T %ld processes ended between open and read, %ld of them ESRCH, %ld calls beside them, %ld wrong; heap "
           "%ld KiB before, %ld after\n", rounds, ended, texts_read, bad, before, slab());
    if (bad) {
        fault("a read of a shared text", bad, 0);
    }
}

/* Part c. */

#define ROUNDS 400

static int sleepers[4096], sleeping;

static void sleep_beside(int n)
{
    while (sleeping < n) {
        int pid = fork();

        if (pid == 0) {
            for (;;) {
                pause();
            }
        }
        if (pid < 0) {
            die("fork of a sleeper");
        }
        sleepers[sleeping++] = pid;
    }
    while (sleeping > n) {
        kill(sleepers[--sleeping], SIGKILL);
        waitpid(sleepers[sleeping], NULL, 0);
    }
}

static int by_value(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;

    return x < y ? -1 : x > y;
}

static double middle(double *t, int n)
{
    qsort(t, (size_t)n, sizeof(*t), by_value);
    return t[n / 2];
}

static double time_rmdir(const char *top)
{
    static double t[ROUNDS];
    char path[160];
    double from;
    int i;

    snprintf(path, sizeof(path), "%s/cost", top);
    for (i = 0; i < ROUNDS; i++) {
        if (mkdir(path, 0755) != 0) {
            die("mkdir");
        }
        from = now();
        if (rmdir(path) != 0) {
            die("rmdir");
        }
        t[i] = now() - from;
    }
    return middle(t, ROUNDS);
}

static double time_readonly(const char *place, unsigned long flags)
{
    static double t[ROUNDS];
    double from;
    int i;

    for (i = 0; i < ROUNDS; i++) {
        from = now();
        if (mount(NULL, place, NULL, MS_REMOUNT | MS_RDONLY | flags, NULL) != 0) {
            die("remount");
        }
        t[i] = now() - from;
        mount(NULL, place, NULL, MS_REMOUNT | flags, NULL);
    }
    return middle(t, ROUNDS);
}

static double time_list(void)
{
    static double t[40];
    char buf[32768];
    double from;
    int i, fd;

    for (i = 0; i < 40; i++) {
        fd = open("/proc", O_RDONLY | O_DIRECTORY);
        from = now();
        while (syscall(SYS_getdents64, fd, buf, sizeof(buf)) > 0) {
        }
        t[i] = now() - from;
        close(fd);
    }
    return middle(t, 40);
}

/** The time of an open and close of `path`, or with `reads` of a read of it
 * too. */
static double time_open(const char *path, int reads)
{
    static double t[ROUNDS];
    static char buf[65536];
    double from;
    int i, fd;

    for (i = 0; i < ROUNDS; i++) {
        from = now();
        fd = open(path, O_RDONLY);
        if (fd < 0) {
            die(path);
        }
        while (reads && read(fd, buf, sizeof(buf)) > 0) {
        }
        close(fd);
        t[i] = now() - from;
    }
    return middle(t, ROUNDS);
}

static void costs(void)
{
    static const int beside[] = {0, 250, 1000}, files[] = {0, 2000, 10000};
    static int fds[10000];
    struct rlimit lim = {20000, 20000};
    int i, k, open_files = 0;

    setrlimit(RLIMIT_NOFILE, &lim);
    mkdir("/cost", 0755);
    mkdir("/cbind", 0755);
    if (mount("tmpfs", "/cost", "tmpfs", 0, NULL) != 0 || mkdir("/cost/d", 0755) != 0 ||
        mount("/cost/d", "/cbind", NULL, MS_BIND, NULL) != 0) {
        die("/cost");
    }
    for (i = 0; i < 3; i++) {
        double ext2, tmpfs, list, whole;

        sleep_beside(beside[i]);
        ext2 = time_rmdir("/mnt");
        tmpfs = time_rmdir("/cost");
        list = time_list();
        whole = time_open("/proc/stat", 1);
        printf("C %d sleeping processes: rmdir ext2 %.1f us, tmpfs %.1f us, list of /proc %.0f us, /proc/stat read "
               "%.1f us\n",
               beside[i], ext2, tmpfs, list, whole);
        fflush(stdout);
    }
    sleep_beside(0);
    for (i = 0; i < 3; i++) {
        double bind, whole;

        for (; open_files < files[i]; open_files++) {
            fds[open_files] = open("/proc/version", O_RDONLY);
            if (fds[open_files] < 0) {
                die("open files");
            }
        }
        bind = time_readonly("/cbind", MS_BIND);
        whole = time_readonly("/cost", 0);
        printf("C %d open files: bind read-only %.1f us, file system read-only %.1f us\n", files[i], bind, whole);
        fflush(stdout);
    }
    for (k = 0; k < open_files; k++) {
        close(fds[k]);
    }
    {
        static const char *const texts[] = {"/proc/self/stat", "/proc/self/status", "/proc/self/maps",
                                            "/proc/self/mountinfo", "/proc/stat", "/proc/meminfo",
                                            "/proc/version", "/proc/cpuinfo", "/sys/kernel/mm/transparent_hugepage/enabled"};

        for (i = 0; i < 9; i++) {
            if (access(texts[i], R_OK) == 0) {
                printf("C %s: opened and closed %.1f us, read too %.1f us\n", texts[i], time_open(texts[i], 0),
                       time_open(texts[i], 1));
            }
        }
    }
    umount("/cbind");
    umount("/cost");
}

static void load_modules(void)
{
    char name[128], path[160];
    FILE *in = fopen("/mods/list", "r");
    int fd;

    while (in && fscanf(in, "%127s", name) == 1) {
        snprintf(path, sizeof(path), "/mods/%s", name);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0 || (syscall(SYS_finit_module, fd, "", 0) != 0 && errno != EEXIST)) {
            die(path);
        }
        close(fd);
    }
}

/** Print what the lock checker found, from the kernel's log, and the lines of
 * its state that count the reports; nothing on a kernel without it. */
static void say_lockdep(void)
{
    static char log[1 << 20];
    char line[256], *p, *end;
    FILE *f = fopen("/proc/lockdep_stats", "r");
    int n, reports = 0;

    if (!f) {
        return;
    }
    while (fgets(line, sizeof(line), f)) {
        printf("L lockdep_stats: %s", line);
    }
    fclose(f);
    n = klogctl(3, log, sizeof(log) - 1);
    log[n > 0 ? n : 0] = 0;
    for (p = log; *p; p = end) {
        end = strchrnul(p, '\n');
        end += *end != 0;
        if (memmem(p, (size_t)(end - p), "lockdep: ", 9)) {
            printf("L %.*s", (int)(end - p), p);
            reports++;
        }
    }
    printf("L lines of the checker in the log: %d, log of %d bytes\n", reports, n);
}

/** The writes, sectors written and flushes of the disk so far. */
static void disk_counts(const char *disk, unsigned long *c)
{
    char line[512], name[32];
    unsigned long v[17];
    FILE *f = fopen("/proc/diskstats", "r");

    c[0] = c[1] = c[2] = 0;
    while (f && fgets(line, sizeof(line), f)) {
        memset(v, 0, sizeof(v));
        if (sscanf(line, "%*u %*u %31s %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu",
                   name, &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9], &v[10],
                   &v[11], &v[12], &v[13], &v[14], &v[15]) > 8 && strcmp(name, disk) == 0) {
            c[0] = v[4];
            c[1] = v[6];
            c[2] = v[15];
        }
    }
    if (f) {
        fclose(f);
    }
    f = on_linux ? NULL : fopen("/proc/disk", "r");
    while (f && fgets(line, sizeof(line), f)) {
        char *at = strstr(line, "flush");

        if (at && (at = strpbrk(at, "0123456789"))) {
            c[2] = strtoul(at, NULL, 10);
            break;
        }
    }
    if (f) {
        fclose(f);
    }
}

/** Do one fixed set of calls that change names, and print what each kind
 * wrote, with the sync after it. */
static void disk_load(const char *disk)
{
    static const char *const kinds[] = {"mkdir", "create", "link", "rename", "unlink", "rmdir"};
    unsigned long was[3], is[3];
    char a[64], b[64];
    int kind, i, bad;

    mkdir("/mnt/load", 0755);
    sync();
    for (kind = 0; kind < 6; kind++) {
        bad = 0;
        disk_counts(disk, was);
        for (i = 0; i < 200; i++) {
            int fd, rc = -1;

            snprintf(a, sizeof(a), "/mnt/load/d%d", i);
            snprintf(b, sizeof(b), "/mnt/load/d%d/%s", i, kind == 2 ? "l" : "f");
            switch (kind) {
            case 0: rc = mkdir(a, 0755); break;
            case 1: fd = open(b, O_CREAT | O_EXCL | O_WRONLY, 0644); rc = write(fd, a, 8) == 8 ? close(fd) : -1; break;
            case 2: snprintf(a, sizeof(a), "/mnt/load/d%d/f", i); rc = link(a, b); break;
            case 3: snprintf(a, sizeof(a), "/mnt/load/d%d/r", i); rc = rename(b, a); break;
            case 4: snprintf(b, sizeof(b), "/mnt/load/d%d/r", i); rc = unlink(b);
                    snprintf(b, sizeof(b), "/mnt/load/d%d/l", i); rc |= unlink(b); break;
            default: rc = rmdir(a); break;
            }
            bad += rc != 0;
        }
        sync();
        disk_counts(disk, is);
        printf("W disk %-7s %5lu writes %6lu sectors %5lu flushes, %d calls failed\n", kinds[kind],
               is[0] - was[0], is[1] - was[1], is[2] - was[2], bad);
    }
    rmdir("/mnt/load");
}

int main(int argc, char **argv)
{
    static const char *const disks[] = {"/dev/disk0", "/dev/vda", "/dev/sda"};
    char line[1024] = "", cases[16] = "arwlc", *p;
    int i, k, fd, disk, to_file = 0;
    ssize_t got;

    while (argc > 1 && strcmp(argv[1], "pause") == 0) { /* what `exec_thread` executes */
        pause();
    }
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    mkdir("/proc", 0555);
    if (access("/proc/cmdline", R_OK) != 0) {
        on_linux = 1;
        mkdir("/sys", 0555);
        mkdir("/dev", 0755);
        mount("proc", "/proc", "proc", 0, NULL);
        mount("sysfs", "/sys", "sysfs", 0, NULL);
        mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
        fd = open("/dev/console", O_WRONLY);
        dup2(fd, 1);
        load_modules();
        for (i = 0; i < 100 && access("/dev/vda", F_OK) != 0; i++) {
            usleep(50000);
        }
    }
    fd = open("/proc/sys/kernel/printk", O_WRONLY);
    (void)!write(fd, "1\n", 2);
    close(fd);
    fd = open("/proc/cmdline", O_RDONLY);
    got = read(fd, line, sizeof(line) - 1);
    close(fd);
    line[got > 0 ? got : 0] = 0;
    for (p = strtok(line, " \n"); p; p = strtok(NULL, " \n")) {
        sscanf(p, "ps.seconds=%d", &seconds);
        sscanf(p, "ps.file=%d", &to_file);
        sscanf(p, "ps.cases=%15s", cases);
    }
    mkdir("/mnt", 0755);
    mkdir("/tmpfs", 0755);
    for (i = 0; i < 3 && access(disks[i], F_OK) != 0; i++) {
    }
    if (i == 3 || mount(disks[i], "/mnt", on_linux ? "ext4" : "ext2", MS_RELATIME, NULL) != 0) {
        die("mount /mnt");
    }
    disk = i;
    if (mount("tmpfs", "/tmpfs", "tmpfs", 0, NULL) != 0) {
        die("mount /tmpfs");
    }
    if (to_file) {
        fd = open("/mnt/results", O_CREAT | O_TRUNC | O_WRONLY, 0644);
        dup2(fd, 1);
        close(fd);
    }
    sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (k = 0; cases[k]; k++) {
        switch (cases[k]) {
        case 'a':
            for (i = 0; i < 2; i++) {
                const char *top = i ? "/tmpfs" : "/mnt";
                struct statvfs before, after;

                sync();
                statvfs(top, &before);
                answers(i ? "tmpfs" : "ext2", top);
                writer_answers(i ? "tmpfs" : "ext2", top);
                sync();
                statvfs(top, &after);
                printf("A %s: inodes still in use after it: %ld\n", i ? "tmpfs" : "ext2",
                       (long)before.f_ffree - (long)after.f_ffree);
            }
            break;
        case 'r':
            race("ext2", "/mnt");
            race("tmpfs", "/tmpfs");
            break;
        case 'w':
            writers();
            break;
        case 'l':
            listings();
            break;
        case 'o':
            open_answers();
            break;
        case 't':
            text_race();
            break;
        case 'p':
            list_answers();
            break;
        case 'c':
            costs();
            break;
        case 'd':
            disk_load(disks[disk] + 5);
            break;
        default:
            break;
        }
        fflush(stdout);
    }
    umount("/tmpfs");
    if (!to_file && umount("/mnt") != 0) {
        fault("umount of /mnt", errno, 0);
    }
    say_lockdep();
    printf("passes: %s: %s, %d faults\n", on_linux ? "linux" : "rach2", faults ? "FAIL" : "done", faults);
    if (to_file) {
        fflush(stdout);
        close(1);
        umount("/mnt");
    }
    power_off();
    return 0;
}
