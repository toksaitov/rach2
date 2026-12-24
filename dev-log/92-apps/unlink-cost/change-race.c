/*
 * change-race.c: a root's init that changes the names of four directories from
 * several processes at once and keeps account of them.
 *
 * Three processes, one of them not root's, make, link, rename, exchange and
 * remove the same few names, each call by one of five ways to its directory.
 * Beside them one renames the directory above, one mounts over a name and
 * unmounts it, and one takes the right to write one directory away and gives
 * it back. Another name is a mount's all the time. Each call must answer as its
 * kind may. In the end each directory must list as many names as were made
 * there and not removed, a file must have as many links as names and a
 * directory as many as its subdirectories give it; with all removed, the file
 * system must have the free inodes it began with, and the unmount must find
 * nothing in use. The word on.tmpfs=0 takes the ext2 of the first disk in place
 * of a tmpfs, race.seconds= gives the time, 6 s without it, and race.seed= the
 * seed.
 */
#define _GNU_SOURCE
#include "guest.h"
#include <dirent.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>

#define DIRS     4 /* d1 is sticky, d2 the one whose rights change, d3 has the mounts */
#define NAMES    12
#define OWN      6 /* names no other process touches */
#define CHANGERS 3
#define WAYS     5

static struct shared {
    volatile int stop;
    int faults;
    long made[DIRS], gone[DIRS]; /* names of each directory */
    long inside_made, inside_gone; /* names `in` below a directory among them */
    long calls, done, moves, mounts, turns;
} *shared;

static int top, dir_fd[DIRS], me;
static unsigned seed;

static void add(long *count, long n)
{
    __atomic_add_fetch(count, n, __ATOMIC_RELAXED);
}

/** Report a fault, the first 20 of them. */
static void fault(const char *what, const char *where, long got)
{
    if (__atomic_add_fetch(&shared->faults, 1, __ATOMIC_RELAXED) <= 20) {
        printf("change-race: fault: process %d: %s: %s: %ld %s\n", me, what, where, got,
               got > 0 && got < 134 ? strerror((int)got) : "");
        fflush(stdout);
    }
}

static int any(int n)
{
    return (int)((unsigned)rand_r(&seed) % (unsigned)n);
}

/* A name as a call gives it: its path and what the path is relative to. */
struct at {
    int fd, dir, way;
    char path[96];
};

/** `name` of directory `d` by a way of its own. */
static struct at at_name(int d, const char *name)
{
    struct at a;

    a.dir = d;
    a.way = any(WAYS);
    a.fd = a.way == 1 || a.way == 3 ? dir_fd[d] : a.way == 2 ? top : AT_FDCWD;
    snprintf(a.path, sizeof(a.path),
             a.way == 0   ? "/mnt/top/d%d/%s"
             : a.way == 1 ? "%.0d%s"
             : a.way == 2 ? "d%d/%s"
             : a.way == 3 ? "./../d%d/%s"
                          : "../d%d//%s",
             a.way == 1 ? 0 : d, name);
    return a;
}

/** Whether the call `what` on `a`, and on `b` unless NULL, may have answered
 * `err`: one of the errnos `may`, up to a 0, or one that a rename above, a
 * change of rights or the sticky bit gives. Counts it. */
static int went(const char *what, int rc, const struct at *a, const struct at *b, const int *may)
{
    int err = rc < 0 ? errno : 0, i;
    int moved = a->way == 0 || (b && b->way == 0);
    int user = me == CHANGERS - 1;
    int first = a->dir, second = b ? b->dir : a->dir;

    add(&shared->calls, 1);
    if (err == 0) {
        add(&shared->done, 1);
        return 1;
    }
    for (i = 0; may[i]; i++) {
        if (err == may[i]) {
            return 0;
        }
    }
    if ((err == ENOENT && moved) || (user && err == EACCES && (first == 2 || second == 2)) ||
        (user && err == EPERM && (first == 1 || second == 1))) {
        return 0;
    }
    fault(what, a->path, err);
    return 0;
}

/** One change of the names all share. */
static void change(void)
{
    static const int make[] = {EEXIST, 0}, take[] = {ENOENT, EISDIR, 0};
    static const int take_dir[] = {ENOENT, ENOTDIR, ENOTEMPTY, 0};
    static const int from_to[] = {ENOENT, EEXIST, EPERM, 0};
    static const int swap[] = {ENOENT, 0}, no_swap[] = {ENOENT, EINVAL, 0}; /* ext2 has none */
    static const int in[] = {ENOENT, EEXIST, ENOTDIR, ELOOP, EACCES, 0};
    static const int out[] = {ENOENT, ENOTDIR, EISDIR, ELOOP, EACCES, 0};
    static const int busy[] = {ENOENT, EBUSY, 0}, kept[] = {EBUSY, 0};
    char name[16], other[16];
    struct at a, b;
    int d = any(DIRS), e = any(DIRS), fd;

    snprintf(name, sizeof(name), "n%d", any(NAMES));
    snprintf(other, sizeof(other), "n%d", any(NAMES));
    a = at_name(d, name);
    b = at_name(e, other);
    switch (any(12)) {
    case 0:
    case 1:
        if (went("mkdir", mkdirat(a.fd, a.path, 0777), &a, NULL, make)) {
            add(&shared->made[d], 1);
        }
        break;
    case 2:
        if (went("symlink", symlinkat("nowhere", a.fd, a.path), &a, NULL, make)) {
            add(&shared->made[d], 1);
        }
        break;
    case 3:
        fd = openat(a.fd, a.path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
        if (went("create", fd, &a, NULL, make)) {
            add(&shared->made[d], 1);
            close(fd);
        }
        break;
    case 4:
    case 5:
        if (went("link", linkat(a.fd, a.path, b.fd, b.path, 0), &a, &b, from_to)) {
            add(&shared->made[e], 1);
        }
        break;
    case 6:
        if (went("unlink", unlinkat(a.fd, a.path, 0), &a, NULL, take)) {
            add(&shared->gone[d], 1);
        }
        break;
    case 7:
        if (went("rmdir", unlinkat(a.fd, a.path, AT_REMOVEDIR), &a, NULL, take_dir)) {
            add(&shared->gone[d], 1);
        }
        break;
    case 8:
        if (went("rename", (int)syscall(SYS_renameat2, a.fd, a.path, b.fd, b.path, 1), &a, &b,
                 from_to)) {
            add(&shared->gone[d], 1);
            add(&shared->made[e], 1);
        }
        break;
    case 9:
        went("exchange", (int)syscall(SYS_renameat2, a.fd, a.path, b.fd, b.path, 2), &a, &b,
             guest_word("on.tmpfs=", 1) ? swap : no_swap);
        break;
    case 10: /* a name within a directory among them */
        strcat(a.path, "/in");
        if (any(2) ? went("mkdir in", mkdirat(a.fd, a.path, 0777), &a, NULL, in)
                   : went("symlink in", symlinkat("nowhere", a.fd, a.path), &a, NULL, in)) {
            add(&shared->inside_made, 1);
        } else if (went("remove in", unlinkat(a.fd, a.path, any(2) ? AT_REMOVEDIR : 0), &a, NULL, out)) {
            add(&shared->inside_gone, 1);
        }
        break;
    case 11: /* the name that may be a mount's, and the one that is */
        a = at_name(3, any(2) ? "m" : "k");
        if (a.path[strlen(a.path) - 1] == 'm') {
            if (went("rmdir m", unlinkat(a.fd, a.path, AT_REMOVEDIR), &a, NULL, busy)) {
                add(&shared->gone[3], 1);
            }
        } else if (any(2) ? went("rmdir k", unlinkat(a.fd, a.path, AT_REMOVEDIR), &a, NULL, kept)
                          : went("rename k", renameat(a.fd, a.path, dir_fd[3], "k2"), &a, NULL, kept)) {
            fault("a mount's name went", a.path, 0);
        }
        break;
    }
}

/** One change of the names of this process alone, whose state is in `own`: the
 * files it has there, each of which a call must find as it left it. */
static void change_own(int own[DIRS][OWN])
{
    static const int none[] = {0};
    char name[16], other[16];
    int d = any(DIRS), e = any(DIRS), i = any(OWN), j = any(OWN), fd;
    struct at a, b;
    struct stat st;

    snprintf(name, sizeof(name), "p%d-%d", me, i);
    snprintf(other, sizeof(other), "p%d-%d", me, j);
    a = at_name(d, name);
    b = at_name(e, other);
    if (!own[d][i]) {
        if (fstatat(a.fd, a.path, &st, AT_SYMLINK_NOFOLLOW) == 0) {
            fault("own name there", a.path, 0);
        }
        fd = openat(a.fd, a.path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0666);
        if (went("own create", fd, &a, NULL, none)) {
            own[d][i] = 1;
            add(&shared->made[d], 1);
            close(fd);
        }
    } else if (any(3) == 0) {
        if (went("own unlink", unlinkat(a.fd, a.path, 0), &a, NULL, none)) {
            own[d][i] = 0;
            add(&shared->gone[d], 1);
        }
    } else if (d != e || i != j) {
        if (went("own rename", renameat(a.fd, a.path, b.fd, b.path), &a, &b, none)) {
            own[d][i] = 0;
            add(&shared->gone[d], 1);
            add(&shared->made[e], own[e][j] ? 0 : 1);
            own[e][j] = 1;
        }
    }
}

/** Change names until told to end. */
static void changer(void)
{
    static int own[DIRS][OWN];
    int i;

    need("chdir", fchdir(dir_fd[any(DIRS)]));
    if (me == CHANGERS - 1) {
        need("another user", setresgid(1000, 1000, 1000) | setresuid(1000, 1000, 1000));
    }
    while (!shared->stop) {
        for (i = 0; i < 50; i++) {
            if (any(4)) {
                change();
            } else {
                change_own(own);
            }
        }
    }
}

/** Rename the directory above the four, to and fro. */
static void mover(void)
{
    while (!shared->stop) {
        if (rename("/mnt/top", "/mnt/pot") != 0 || rename("/mnt/pot", "/mnt/top") != 0) {
            fault("rename above", "/mnt/top", errno);
        }
        add(&shared->moves, 2);
        usleep((unsigned)any(200));
    }
}

/** Mount over the name `m` of the last directory, see that it stays, unmount. */
static void mounter(void)
{
    struct stat under, over, still;
    int tries;

    need("chdir", fchdir(dir_fd[3]));
    need("stat", stat(".", &under));
    while (!shared->stop) {
        if (mkdir("m", 0755) == 0) {
            add(&shared->made[3], 1);
        } else if (errno != EEXIST) {
            fault("mkdir m", "m", errno);
        }
        if (mount("tmpfs", "m", "tmpfs", 0, NULL) != 0) {
            if (errno != ENOENT) {
                fault("mount", "m", errno);
            }
            continue;
        }
        add(&shared->mounts, 1);
        if (stat("m", &over) != 0 || over.st_dev == under.st_dev) {
            fault("the mount is not there", "m", errno);
        }
        usleep((unsigned)any(300));
        if (stat("m", &still) != 0 || still.st_dev != over.st_dev) {
            fault("the mount did not stay", "m", errno);
        }
        for (tries = 0; umount2("m", 0) != 0; tries++) {
            if (errno != EBUSY || tries == 2000) {
                fault("umount", "m", errno);
                break;
            }
            usleep(100);
        }
    }
}

/** Take the right to write the third directory, and give it back. */
static void turner(void)
{
    while (!shared->stop) {
        if (fchmod(dir_fd[2], 0555) != 0 || fchmod(dir_fd[2], 0777) != 0) {
            fault("chmod", "d2", errno);
        }
        add(&shared->turns, 2);
        usleep((unsigned)any(100));
    }
}

static struct found {
    unsigned long long ino;
    unsigned long links;
    int names;
} found[4096];
static int nfound;

/** Count the names of the directory `path` and all below it, and its links;
 * `*inside` those named `in`. The names of `path` itself. */
static long count(const char *path, long *inside)
{
    char below[512];
    struct dirent *e;
    struct stat st;
    DIR *d = opendir(path);
    long names = 0, subdirs = 0;
    int i;

    if (!d) {
        fault("opendir", path, errno);
        return 0;
    }
    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        names++;
        *inside += strcmp(e->d_name, "in") == 0;
        snprintf(below, sizeof(below), "%s/%s", path, e->d_name);
        if (lstat(below, &st) != 0) {
            fault("a name listed is not there", below, errno);
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            subdirs++;
            (void)count(below, inside);
            continue;
        }
        for (i = 0; i < nfound && found[i].ino != st.st_ino; i++) {
        }
        if (i < 4096) {
            nfound += i == nfound;
            found[i].ino = st.st_ino;
            found[i].links = st.st_nlink;
            found[i].names++;
        }
    }
    closedir(d);
    if (stat(path, &st) != 0 || (long)st.st_nlink != 2 + subdirs) {
        fault("links of a directory", path, (long)st.st_nlink);
    }
    return names;
}

/** Remove the directory `path` and all below it. */
static void clear(const char *path)
{
    char below[512];
    struct dirent *e;
    DIR *d = opendir(path);

    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            snprintf(below, sizeof(below), "%s/%s", path, e->d_name);
            if (unlink(below) != 0) {
                clear(below);
            }
        }
    }
    if (d) {
        closedir(d);
    }
    if (rmdir(path) != 0) {
        fault("rmdir", path, errno);
    }
}

int main(void)
{
    static void (*const work[])(void) = {changer, changer, changer, mover, mounter, turner};
    static const unsigned modes[DIRS] = {0777, 01777, 0777, 0777};
    struct statvfs before, after;
    char path[64];
    long inside = 0, names;
    int d, i, processes = (int)(sizeof(work) / sizeof(work[0]));

    guest_begin();
    guest_mount(20000);
    setvbuf(stdout, NULL, _IOLBF, 0);
    shared = mmap(NULL, sizeof(*shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    umask(0);
    need("statvfs", statvfs("/mnt", &before));
    need("mkdir", mkdir("/mnt/top", 0755));
    need("open", top = open("/mnt/top", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    for (d = 0; d < DIRS; d++) {
        snprintf(path, sizeof(path), "/mnt/top/d%d", d);
        need(path, mkdir(path, 0755) | chmod(path, modes[d]));
        need(path, dir_fd[d] = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    }
    need("k", mkdir("/mnt/top/d3/k", 0755) | mount("tmpfs", "/mnt/top/d3/k", "tmpfs", 0, NULL));
    shared->made[3] = 1;
    for (i = 0; i < processes; i++) {
        if (fork() == 0) {
            me = i;
            seed = (unsigned)(i * 7919 + guest_word("race.seed=", 1));
            work[i]();
            _exit(0);
        }
    }
    me = processes;
    sleep((unsigned)guest_word("race.seconds=", 6));
    shared->stop = 1;
    while (wait(NULL) > 0) {
    }
    need("k", umount("/mnt/top/d3/k"));
    for (d = 0; d < DIRS; d++) {
        snprintf(path, sizeof(path), "/mnt/top/d%d", d);
        names = count(path, &inside);
        if (names != shared->made[d] - shared->gone[d]) {
            fault("names in the directory", path, names);
            printf("change-race: %ld made and %ld gone\n", shared->made[d], shared->gone[d]);
        }
        close(dir_fd[d]);
    }
    if (inside != shared->inside_made - shared->inside_gone) {
        fault("names within", "in", inside);
        printf("change-race: %ld made and %ld gone\n", shared->inside_made, shared->inside_gone);
    }
    for (i = 0; i < nfound; i++) {
        if (found[i].links != (unsigned long)found[i].names) {
            fault("links of a file", "", (long)found[i].links);
        }
    }
    close(top);
    clear("/mnt/top");
    sync();
    need("statvfs", statvfs("/mnt", &after));
    if (after.f_ffree != before.f_ffree) {
        fault("free inodes", "/mnt", (long)before.f_ffree - (long)after.f_ffree);
    }
    printf("change-race: %ld calls, %ld done, %ld moves above, %ld mounts, %ld changes of rights, "
           "%d files left\n",
           shared->calls, shared->done, shared->moves, shared->mounts, shared->turns, nfound);
    printf("change-race: %s: %d faults\n", shared->faults ? "FAILED" : "OK", shared->faults);
    fflush(stdout);
    if (!guest_word("ps.file=", 0) && umount("/mnt") != 0) {
        printf("change-race: FAILED: umount: %s\n", strerror(errno));
    }
    guest_end();
    return 0;
}
