/*
 * overlay-races.c: as process 1 of a guest, walks of an overlay beside every
 * change of its names, checked by what each process knows.
 *
 * Two changers own names in directories that all share and check each change by
 * the calls that follow it: a name removed is gone, a name made or moved is
 * there with its own bytes, over copy-ups, whiteouts and moved directories.
 * Four walkers look up, open, read, map and list the same directories, whose
 * lasting files must always be there with their bytes, once each in a listing.
 * One process floods the name cache and takes memory, and one mounts a second overlay of the same
 * lower layers, walks it and unmounts it under its walker. At the end the first
 * is unmounted and mounted again, and every name must be as its owner left it.
 *
 * The words low= and up= on the command line say where the layers are, ext2 or
 * tmpfs, and secs= for how long.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SHARED   4   /* the directories that all use */
#define LASTING  40  /* the files of each that never change */
#define NAMES    48  /* the names a changer owns, in all of them together */
#define CHANGERS 2
#define WALKERS  4

struct shared {
    volatile int stop, bad;
    volatile long walks, changes, mounts, busy, drops, lists, maps;
};
static struct shared *shared;
static char where[32] = "/tmp/merged";
static unsigned long long seed;

static unsigned rnd(unsigned n)
{
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)(seed >> 33) % n;
}
static void bad(const char *what, const char *name, int a, int b)
{
    if (__sync_fetch_and_add(&shared->bad, 1) < 20) {
        printf("BAD %s %s %d %d (%s)\n", what, name, a, b, strerror(errno));
    }
}
static void must(int ok, const char *what)
{
    if (!ok) {
        printf("overlay-races: stop: %s: %s\n", what, strerror(errno));
        fflush(stdout);
        if (getpid() == 1) {
            reboot(RB_POWER_OFF);
        }
        _exit(1);
    }
}

/** The text of the lasting file `i` of directory `d`. */
static void lasting_text(char *text, int d, int i)
{
    sprintf(text, "lasting %d %d", d, i);
}
static void put(const char *name, const char *text)
{
    int fd = open(name, O_CREAT | O_TRUNC | O_WRONLY, 0644);

    must(fd >= 0, name);
    must(write(fd, text, strlen(text)) == (ssize_t)strlen(text), name);
    close(fd);
}
/** Whether the file `name` holds `text`: 1, 0, or -errno of its open. */
static int holds(const char *name, const char *text)
{
    char got[64];
    int fd = open(name, O_RDONLY);
    ssize_t n;

    if (fd < 0) {
        return -errno;
    }
    n = read(fd, got, sizeof(got) - 1);
    close(fd);
    got[n > 0 ? n : 0] = 0;
    return strcmp(got, text) == 0;
}

/* What a changer's name is: nothing, a file with a text and a mode, a link,
 * or a directory with one file in it. */
enum { NONE, FILE_, LINK_, DIR_ };
struct own {
    int kind, version, mode;
};
static void own_path(char *path, int c, int i)
{
    sprintf(path, "%s/shared-%d/own-%d-%d", where, i % SHARED, c, i);
}
static void own_text(char *text, int c, const struct own *o)
{
    sprintf(text, "owner %d version %d", c, o->version);
}
static void own_check(int c, int i, const struct own *o)
{
    char path[128], text[64], got[64];
    struct stat st;
    int rc;

    own_path(path, c, i);
    own_text(text, c, o);
    rc = lstat(path, &st) ? -errno : 0;
    if (o->kind == NONE) {
        if (rc != -ENOENT) {
            bad("a removed name is there", path, rc, 0);
        }
        return;
    }
    if (rc) {
        bad("a name is missing", path, rc, o->kind);
        return;
    }
    if (o->kind == FILE_) {
        if (!S_ISREG(st.st_mode) || (int)(st.st_mode & 0777) != o->mode) {
            bad("a file's mode", path, (int)st.st_mode, o->mode);
        }
        rc = holds(path, text);
        if (rc != 1) {
            bad("a file's bytes", path, rc, o->version);
        }
    } else if (o->kind == LINK_) {
        rc = (int)readlink(path, got, sizeof(got) - 1);
        got[rc > 0 ? rc : 0] = 0;
        if (!S_ISLNK(st.st_mode) || strcmp(got, text)) {
            bad("a link's text", path, rc, 0);
        }
    } else {
        strcat(path, "/inside");
        rc = holds(path, text);
        if (!S_ISDIR(st.st_mode) || rc != 1) {
            bad("a directory's file", path, rc, 0);
        }
    }
}
/** Remove the name `i`, whatever it is. */
static void own_remove(int c, int i, struct own *o)
{
    char path[128], in[160];

    own_path(path, c, i);
    if (o->kind == DIR_) {
        sprintf(in, "%s/inside", path);
        if (unlink(in) || rmdir(path)) {
            bad("remove a directory", path, errno, 0);
        }
    } else if (unlink(path)) {
        bad("remove", path, errno, 0);
    }
    o->kind = NONE;
}
static void changer(int c, struct own *own)
{
    char path[128], other[128], text[64], in[160];
    int i, k, fd;

    seed = 77 + (unsigned)c;
    while (!shared->stop) {
        struct own *o;

        i = (int)rnd(NAMES);
        o = &own[i];
        own_path(path, c, i);
        switch (rnd(7)) {
        case 0: /* write: a copy-up at the first */
            if (o->kind != FILE_ || !(o->mode & 0200)) {
                continue;
            }
            o->version = (int)rnd(1000000) + 1000000;
            own_text(text, c, o);
            fd = open(path, O_RDWR);
            if (fd < 0 || pwrite(fd, text, strlen(text), 0) != (ssize_t)strlen(text) ||
                ftruncate(fd, (off_t)strlen(text))) {
                bad("write", path, fd, 0);
            }
            close(fd);
            break;
        case 1:
            if (o->kind == NONE) {
                continue;
            }
            own_remove(c, i, o);
            break;
        case 2: /* make */
            fd = open(path, O_CREAT | O_EXCL | O_WRONLY, 0644);
            if ((fd >= 0) != (o->kind == NONE)) {
                bad("make", path, fd, o->kind);
            }
            if (fd >= 0) {
                close(fd);
                unlink(path);
            }
            if (o->kind != NONE) {
                break;
            }
            o->version = (int)rnd(1000000) + 1000000;
            o->mode = 0644;
            own_text(text, c, o);
            k = (int)rnd(3);
            o->kind = k == 0 ? FILE_ : k == 1 ? LINK_ : DIR_;
            if (o->kind == FILE_) {
                put(path, text);
                if (chmod(path, 0644)) {
                    bad("chmod", path, 0, 0);
                }
            } else if (o->kind == LINK_) {
                if (symlink(text, path)) {
                    bad("symlink", path, 0, 0);
                }
            } else {
                if (mkdir(path, 0755)) {
                    bad("mkdir", path, 0, 0);
                }
                sprintf(in, "%s/inside", path);
                put(in, text);
            }
            break;
        case 3: /* move, over another name of ours or none */
            k = (int)rnd(NAMES);
            if (o->kind == NONE || k == i) {
                continue;
            }
            own_path(other, c, k);
            if (own[k].kind == DIR_ || (o->kind == DIR_ && own[k].kind != NONE)) {
                own_remove(c, k, &own[k]);
                own_check(c, k, &own[k]);
            }
            if (rename(path, other)) {
                /* a directory of a lower layer does not move without redirect_dir */
                if (errno != EXDEV || o->kind != DIR_) {
                    bad("rename", path, errno, o->kind);
                }
                break;
            }
            own[k] = *o;
            o->kind = NONE;
            own_check(c, k, &own[k]);
            break;
        case 4: /* a second name for the same file, and the first removed */
            k = (int)rnd(NAMES);
            if (o->kind != FILE_ || own[k].kind != NONE) {
                continue;
            }
            own_path(other, c, k);
            if (link(path, other)) {
                bad("link", path, errno, 0);
                break;
            }
            own[k] = *o;
            own_check(c, k, &own[k]);
            own_check(c, i, o);
            own_remove(c, i, o);
            break;
        case 5:
            if (o->kind != FILE_) {
                continue;
            }
            o->mode = rnd(2) ? 0644 : 0600;
            if (chmod(path, (mode_t)o->mode)) {
                bad("chmod", path, errno, 0);
            }
            break;
        default:
            break;
        }
        own_check(c, i, o);
        shared->changes++;
    }
}

/** List a shared directory of `at` in calls of `size` bytes: each lasting
 * name once. */
static void list(const char *at, int d, unsigned size)
{
    static char b[8192] __attribute__((aligned(8)));
    int seen[LASTING], fd, i;
    char dir[96];
    long n, k;

    memset(seen, 0, sizeof(seen));
    sprintf(dir, "%s/shared-%d", at, d);
    fd = open(dir, O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        bad("open a directory", dir, errno, 0);
        return;
    }
    while ((n = syscall(SYS_getdents64, fd, b, size)) > 0) {
        for (k = 0; k < n;) {
            struct dirent *e = (void *)(b + k);

            k += e->d_reclen;
            if (sscanf(e->d_name, "lasting-%d", &i) == 1 && i >= 0 && i < LASTING) {
                seen[i]++;
            }
        }
    }
    if (n < 0) {
        bad("list", dir, errno, 0);
    }
    close(fd);
    for (i = 0; i < LASTING; i++) {
        if (seen[i] != 1) {
            bad("a lasting name in a listing", dir, i, seen[i]);
        }
    }
    shared->lists++;
}
static void walker(int w)
{
    char path[128], text[64], got[64];
    struct stat st;
    int d, i, rc, fd;
    char *p;

    seed = 1000 + (unsigned)w;
    while (!shared->stop) {
        d = (int)rnd(SHARED);
        i = (int)rnd(LASTING);
        sprintf(path, "%s/shared-%d/lasting-%d", where, d, i);
        lasting_text(text, d, i);
        switch (rnd(8)) {
        case 0:
        case 1:
            if (stat(path, &st) || st.st_size != (off_t)strlen(text)) {
                bad("stat of a lasting file", path, errno, 0);
            }
            break;
        case 2:
            rc = holds(path, text);
            if (rc != 1) {
                bad("bytes of a lasting file", path, rc, 0);
            }
            break;
        case 3:
            fd = open(path, O_RDONLY);
            p = fd >= 0 ? mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
            if (p == MAP_FAILED || strcmp(p, text)) {
                bad("a mapping of a lasting file", path, fd, 0);
            }
            if (p != MAP_FAILED) {
                munmap(p, 4096);
            }
            close(fd);
            shared->maps++;
            break;
        case 4:
            sprintf(path, "%s/shared-%d/nothing-%d", where, d, i);
            if (access(path, F_OK) == 0 || errno != ENOENT) {
                bad("a name of nothing", path, errno, 0);
            }
            break;
        case 5:
            list(where, d, rnd(2) ? 200 : 4096);
            break;
        default: /* a name that changes: absent, or something of its owner's */
            i = (int)rnd(NAMES);
            sprintf(path, "%s/shared-%d/own-%d-%d", where, i % SHARED, (int)rnd(CHANGERS), i);
            fd = open(path, O_RDONLY | O_NOFOLLOW);
            if (fd >= 0) {
                rc = (int)read(fd, got, sizeof(got) - 1);
                if (rc > 0 && strncmp(got, "owner ", 6)) {
                    bad("a changing file's bytes", path, rc, 0);
                }
                close(fd);
            } else if (errno != ENOENT && errno != ELOOP) {
                bad("open of a changing name", path, errno, 0);
            }
            strcat(path, "/inside");
            if (stat(path, &st) && errno != ENOENT && errno != ENOTDIR) {
                bad("stat below a changing name", path, errno, 0);
            }
            break;
        }
        shared->walks++;
    }
}
/** Push the names of the others out of the name cache by names of nothing,
 * more than it keeps, and take memory until the caches give some back. */
static void dropper(void)
{
    char path[128];
    struct stat st;
    size_t bytes = 48u << 20, at;
    char *p;
    int i = 0, k;

    while (!shared->stop) {
        for (k = 0; k < 10000 && !shared->stop; k++, i++) {
            sprintf(path, "%s/shared-%d/junk-%d", where, i % SHARED, i % 100000);
            if (stat(path, &st) == 0 || errno != ENOENT) {
                bad("a name of nothing", path, errno, 1);
            }
        }
        p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        for (at = 0; p != MAP_FAILED && at < bytes; at += 4096) {
            p[at] = 1;
        }
        munmap(p, bytes);
        shared->drops++;
    }
}
static void mounter(const char *options)
{
    struct timespec t = {0, 300000};
    char path[128], text[64];
    pid_t pid;
    int i, st, tries;

    while (!shared->stop) {
        if (mount("overlay", "/tmp/second", "overlay", 0, options)) {
            bad("mount the second", "", errno, 0);
            return;
        }
        pid = fork();
        if (pid == 0) {
            for (i = 0;; i++) { /* until the mount goes from under it */
                sprintf(path, "/tmp/second/shared-%d/lasting-%d", i % SHARED, i % LASTING);
                lasting_text(text, i % SHARED, i % LASTING);
                st = holds(path, text);
                if (st == -ENOENT) {
                    _exit(0);
                }
                if (st != 1) {
                    bad("a file of the second", path, st, i);
                    _exit(1);
                }
            }
        }
        nanosleep(&t, NULL);
        for (tries = 0; umount("/tmp/second"); tries++) {
            if (errno != EBUSY || tries > 200000) {
                bad("unmount the second", "", errno, tries);
                kill(pid, SIGKILL);
                waitpid(pid, &st, 0);
                return;
            }
            shared->busy++;
        }
        waitpid(pid, &st, 0);
        shared->mounts++;
    }
}

static const char *word(const char *line, const char *key, const char *other)
{
    static char got[4][16];
    static int n;
    const char *p = strstr(line, key);

    if (!p) {
        return other;
    }
    n = (n + 1) % 4;
    sscanf(p + strlen(key), "%15[a-z0-9]", got[n]);
    return got[n];
}

int main(void)
{
    char line[512] = "", low[64], up[64], options[256], second[256], path[128], text[64];
    struct own *own;
    const char *l, *u;
    pid_t pids[16];
    int i, d, c, n = 0, fd, secs, st;

    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/tmp", 0755);
    fd = open("/proc/cmdline", O_RDONLY);
    must(fd >= 0 && read(fd, line, sizeof(line) - 1) > 0, "command line");
    close(fd);
    l = word(line, "low=", "ext2");
    u = word(line, "up=", "tmpfs");
    secs = atoi(word(line, "secs=", "5"));
    mkdir("/tmp/back", 0755);
    mkdir("/tmp/mem", 0755);
    mkdir("/tmp/merged", 0755);
    mkdir("/tmp/second", 0755);
    must(mount("/dev/disk0", "/tmp/back", "ext2", 0, NULL) == 0, "disk");
    must(mount("tmpfs", "/tmp/mem", "tmpfs", 0, "size=64m") == 0, "tmpfs");
    shared = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    must(shared != MAP_FAILED, "mmap");
    own = (struct own *)(shared + 1);
    sprintf(low, "/tmp/%s/low", strcmp(l, "ext2") ? "mem" : "back");
    sprintf(up, "/tmp/%s", strcmp(u, "ext2") ? "mem" : "back");
    must(mkdir(low, 0755) == 0, low);
    for (d = 0; d < SHARED; d++) {
        sprintf(path, "%s/shared-%d", low, d);
        must(mkdir(path, 0755) == 0, path);
        for (i = 0; i < LASTING; i++) {
            sprintf(path, "%s/shared-%d/lasting-%d", low, d, i);
            lasting_text(text, d, i);
            put(path, text);
        }
    }
    for (c = 0; c < CHANGERS; c++) {
        for (i = 0; i < NAMES; i++) {
            struct own *o = &own[c * NAMES + i];

            o->kind = i % 3 == 2 ? NONE : i % 8 == 1 ? DIR_ : FILE_;
            o->version = 1000000 + i;
            o->mode = 0644;
            if (o->kind == NONE) {
                continue;
            }
            sprintf(path, "%s/shared-%d/own-%d-%d", low, i % SHARED, c, i);
            own_text(text, c, o);
            if (o->kind == DIR_) {
                must(mkdir(path, 0755) == 0, path);
                strcat(path, "/inside");
            }
            put(path, text);
            must(chmod(path, 0644) == 0, path);
        }
    }
    sprintf(path, "%s/up", up);
    must(mkdir(path, 0755) == 0, path);
    sprintf(path, "%s/work", up);
    must(mkdir(path, 0755) == 0, path);
    must(mkdir("/tmp/mem/up2", 0755) == 0 && mkdir("/tmp/mem/work2", 0755) == 0, "second");
    sprintf(options, "lowerdir=%s,upperdir=%s/up,workdir=%s/work", low, up, up);
    sprintf(second, "lowerdir=%s,upperdir=/tmp/mem/up2,workdir=/tmp/mem/work2", low);
    must(mount("overlay", where, "overlay", 0, options) == 0, "overlay");
    printf("overlay-races: lower %s, upper %s, %d s\n", l, u, secs);
    for (i = 0; i < CHANGERS + WALKERS + 2; i++) {
        pids[n] = fork();
        if (pids[n] == 0) {
            if (i < CHANGERS) {
                changer(i, own + i * NAMES);
            } else if (i < CHANGERS + WALKERS) {
                walker(i);
            } else if (i == CHANGERS + WALKERS) {
                dropper();
            } else {
                mounter(second);
            }
            _exit(0);
        }
        n++;
    }
    for (i = 0; i < secs && !shared->bad; i++) {
        sleep(1);
    }
    shared->stop = 1;
    for (i = 0; i < n; i++) {
        must(waitpid(pids[i], &st, 0) == pids[i], "wait");
        if (st) {
            bad("a process ended", "", i, st);
        }
    }
    for (c = 0; c < CHANGERS; c++) {
        for (i = 0; i < NAMES; i++) {
            own_check(c, i, &own[c * NAMES + i]);
        }
    }
    if (umount(where)) {
        bad("unmount", where, errno, 0);
    }
    if (mount("overlay", where, "overlay", 0, options)) {
        bad("mount again", where, errno, 0);
    }
    for (c = 0; c < CHANGERS; c++) {
        for (i = 0; i < NAMES; i++) {
            own_check(c, i, &own[c * NAMES + i]);
        }
    }
    for (d = 0; d < SHARED; d++) {
        list(where, d, 333);
    }
    if (umount(where) || umount("/tmp/mem") || umount("/tmp/back")) {
        bad("unmount all", "", errno, 0);
    }
    printf("RACES %s: %ld walks, %ld lists, %ld maps, %ld changes, %ld floods, %ld mounts with %ld "
           "busy, %d bad\n",
           shared->bad ? "FAIL" : "OK", shared->walks, shared->lists, shared->maps, shared->changes,
           shared->drops, shared->mounts, shared->busy, shared->bad);
    reboot(RB_POWER_OFF);
    return 0;
}
