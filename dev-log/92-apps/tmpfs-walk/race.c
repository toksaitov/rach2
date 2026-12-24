/* Race path walks through a tmpfs root against the changes of its names,
 * its mounts and its permissions, and check at each row's end that every
 * node the row made was freed; run as init, it powers the guest off. Words
 * on the kernel's command line choose: race.row=NAME one row, race.times=N
 * the table N times, race.rounds=N the changes of a row, and race.root=ext2
 * the disk itself as the root, with no tmpfs. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define READERS 4
#define LEAST   200 /* the reads each reader makes before a row may end */

#define FILE_PATH "/usr/lib/file" /* the one file of ext2, seen below a bind */

/* What the readers and the changer share: a row's flag, each reader's reads
 * and how many of them found the name missing or were refused. */
struct shared {
    volatile int running;
    volatile unsigned reads[READERS];
    volatile unsigned misses[READERS];
};
static struct shared *sh;
static ino_t file_ino;
static int me; /* a reader's number */
static int rounds = 3000, least = LEAST;

/** Report a wrong answer or a failed step and end the guest. */
static void fail(const char *form, ...)
{
    int e = errno, n;
    char line[512];
    va_list ap;

    va_start(ap, form);
    n = snprintf(line, sizeof(line), "RACE FAIL: ");
    n += vsnprintf(line + n, sizeof(line) - (size_t)n, form, ap);
    va_end(ap);
    printf("%.400s: %s\n", line, strerror(e));
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Fail unless `rc` is 0. */
static void ok(int rc, const char *what)
{
    if (rc != 0) {
        fail("%s", what);
    }
}

/** Make the regular file `path` of one byte. */
static void file(const char *path)
{
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0644);

    if (fd < 0 || write(fd, "x", 1) != 1 || close(fd) != 0) {
        fail("%s", path);
    }
}

/** A reader's check of the link `path`: one of `a` and `b` whole, or, when
 * `may_miss`, no such name. */
static void see_link(const char *path, const char *a, const char *b, int may_miss)
{
    char got[256];
    ssize_t n = readlink(path, got, sizeof(got) - 1);

    if (n < 0) {
        if (!may_miss || errno != ENOENT) {
            fail("readlink %s", path);
        }
        sh->misses[me]++;
        return;
    }
    got[n] = '\0';
    if (strcmp(got, a) != 0 && strcmp(got, b) != 0) {
        fail("readlink %s gave \"%s\"", path, got);
    }
}

/** A reader's check by stat of `path`, which names the file of ext2 or,
 * when `error` is not 0, may answer that. */
static void see_stat(const char *path, int error)
{
    struct stat st;

    if (stat(path, &st) != 0) {
        if (!error || errno != error) {
            fail("stat %s", path);
        }
        sh->misses[me]++;
    } else if (st.st_ino != file_ino) {
        fail("stat %s gave another file", path);
    }
}

/** `see_stat` and the same by an open, which keeps the file's mount busy
 * for a moment. */
static void see_file(const char *path, int error)
{
    struct stat st;
    int fd;

    see_stat(path, error);
    fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (!error || errno != error) {
            fail("open %s", path);
        }
        sh->misses[me]++;
        return;
    }
    if (fstat(fd, &st) != 0 || st.st_ino != file_ino || close(fd) != 0) {
        fail("opened %s", path);
    }
}

/* Exchange: two directories swap names, so both names are always there. */
static void exchange_make(void)
{
    ok(mkdir("/a", 0755) | mkdir("/b", 0755), "mkdir");
    ok(symlink("A", "/a/id") | symlink("B", "/b/id"), "symlink");
}
static void exchange_change(int i)
{
    (void)i;
    ok((int)syscall(SYS_renameat2, AT_FDCWD, "/a", AT_FDCWD, "/b", 2), "exchange");
}
static void exchange_read(void)
{
    see_link("/a/id", "A", "B", 0);
    see_link("/b/id", "A", "B", 0);
}
static void exchange_drop(void)
{
    ok(unlink("/a/id") | unlink("/b/id") | rmdir("/a") | rmdir("/b"), "drop");
}

/* Replace: a link renamed over another, whose node and target are freed. */
#define SHORT FILE_PATH
#define LONG  "/usr/../usr/./lib/../lib/../../usr/lib/../../../usr/lib/./././././././file"
static void replace_make(void)
{
    ok(symlink(SHORT, "/cur"), "symlink");
}
static void replace_change(int i)
{
    ok(symlink((i & 1) ? SHORT : LONG, "/new"), "symlink");
    ok(rename("/new", "/cur"), "rename");
}
static void replace_read(void)
{
    see_link("/cur", SHORT, LONG, 0);
    see_file("/cur", 0);
}
static void replace_drop(void)
{
    ok(unlink("/cur"), "drop");
}

/* Remove: one name that is a link, a directory, a file, and none in turn.
 * The file stays open past its name, and what is made next must not have its
 * node. */
static void remove_change(int i)
{
    struct stat made, st;
    int fd;

    (void)i;
    ok(symlink(SHORT, "/q") | unlink("/q"), "link");
    ok(mkdir("/q", 0755) | symlink(SHORT, "/q/in") | unlink("/q/in") | rmdir("/q"), "directory");
    fd = open("/q", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || fstat(fd, &made) != 0 || unlink("/q") != 0) {
        fail("file");
    }
    ok(symlink("a", "/q1") | symlink("b", "/q2"), "links");
    if (fstat(fd, &st) != 0 || st.st_ino != made.st_ino || st.st_nlink != 0 ||
        write(fd, "x", 1) != 1 || close(fd) != 0) {
        fail("the open file is node %lu with %lu links, not %lu", (unsigned long)st.st_ino,
             (unsigned long)st.st_nlink, (unsigned long)made.st_ino);
    }
    ok(unlink("/q1") | unlink("/q2"), "links");
}
static void remove_read(void)
{
    char got[256];
    struct stat st;

    if (readlink("/q", got, sizeof(got)) < 0 && errno != ENOENT && errno != EINVAL) {
        fail("readlink /q");
    }
    if (stat("/q/in", &st) == 0 ? st.st_ino != file_ino : errno != ENOENT && errno != ENOTDIR) {
        fail("stat /q/in");
    }
    if (stat("/q/none", &st) == 0 || (errno != ENOENT && errno != ENOTDIR)) {
        fail("stat /q/none");
    }
}

/* Move: a directory with a bind in the way goes from one parent to another,
 * and `..` climbs out of it. */
static void move_make(void)
{
    ok(mkdir("/t", 0755) | mkdir("/t/a", 0755) | mkdir("/t/b", 0755) | mkdir("/t/a/s", 0755),
       "mkdir");
    ok(symlink("../../f", "/t/a/s/up") | symlink(FILE_PATH, "/t/f"), "symlink");
}
static void move_change(int i)
{
    ok((i & 1) ? rename("/t/b/s", "/t/a/s") : rename("/t/a/s", "/t/b/s"), "rename");
}
static void move_read(void)
{
    see_file("/t/a/s/up", ENOENT);
    see_file("/t/b/s/../../f", ENOENT);
    see_file("/t/a/../f", 0);
}
static void move_drop(void)
{
    ok(unlink("/t/f") | unlink("/t/a/s/up") | rmdir("/t/a/s") | rmdir("/t/a") | rmdir("/t/b") |
           rmdir("/t"),
       "drop");
}

/** Unmount `path`, which no reader's walk may keep busy. The readers open no
 * file there. */
static void unmount(const char *path, int detach)
{
    ok(umount2(path, detach ? MNT_DETACH : 0), "unmount");
}

/* Bind: a directory of ext2 over one of the tmpfs. */
static void bind_make(void)
{
    ok(mkdir("/m", 0755) | symlink("under", "/m/id"), "make");
}
static void bind_change(int i)
{
    ok(mount("/usr/lib", "/m", NULL, MS_BIND, NULL), "bind");
    see_link("/m/id", "over", "over", 0);
    unmount("/m", i & 1);
    see_link("/m/id", "under", "under", 0);
}
static void bind_read(void)
{
    see_link("/m/id", "under", "over", 0);
    see_stat("/m/file", ENOENT);
}
static void bind_drop(void)
{
    ok(unlink("/m/id") | rmdir("/m"), "drop");
}

/* Tmpfs: one is mounted, filled and unmounted, which frees its whole tree. */
static void tmpfs_make(void)
{
    ok(mkdir("/n", 0755), "mkdir");
}
static void tmpfs_change(int i)
{
    ok(mount("tmpfs", "/n", "tmpfs", 0, "mode=755"), "mount");
    ok(mkdir("/n/d", 0755) | symlink(SHORT, "/n/d/l"), "fill");
    unmount("/n", i & 1);
}
static void tmpfs_read(void)
{
    see_stat("/n/d/l", ENOENT);
    see_stat("/n/d/../d/l", ENOENT);
}
static void tmpfs_drop(void)
{
    ok(rmdir("/n"), "drop");
}

/* Namespace: the same bind and tmpfs made where the readers cannot see. */
static void space_change(int i)
{
    if (i == 0) {
        ok(unshare(CLONE_NEWNS), "unshare");
        ok(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), "private");
    }
    bind_change(i);
}
static void space_read(void)
{
    see_link("/m/id", "under", "under", 0);
}

/* Permission: a directory's mode and ACL change under readers that are not
 * its owner; each ACL set frees the one before. */
static void mode_make(void)
{
    ok(mkdir("/s", 0755) | symlink(FILE_PATH, "/s/l"), "make");
}
/** Give `/s` the access ACL of `n` entries, each a tag and its bits in `e`;
 * a named user, tag 2, is `uid`. */
static void acl_set(const unsigned char (*e)[2], int n, unsigned uid)
{
    unsigned char acl[4 + 5 * 8]; /* version 2, then a tag, bits and an id each */
    int k;

    memset(acl, 0xFF, sizeof(acl));
    memset(acl, 0, 4);
    acl[0] = 2;
    for (k = 0; k < n; k++) {
        unsigned char *to = acl + 4 + k * 8;

        to[0] = e[k][0];
        to[1] = 0;
        to[2] = e[k][1];
        to[3] = 0;
        if (e[k][0] == 2) {
            to[4] = uid & 0xFF;
            to[5] = uid >> 8;
            to[6] = to[7] = 0;
        }
    }
    ok(setxattr("/s", "system.posix_acl_access", acl, 4 + n * 8, 0), "setxattr");
}
static void mode_change(int i)
{
    /* user::rwx, user:1000:r-x or ---, group::r-x, mask::r-x, other::--- */
    unsigned char e[5][2] = {{0x01, 7}, {0x02, 5}, {0x04, 5}, {0x10, 5}, {0x20, 0}};

    e[1][1] = (i & 1) ? 5 : 0;
    acl_set(e, 5, 1000);
    if (i % 3 == 0) {
        ok(removexattr("/s", "system.posix_acl_access"), "removexattr");
    }
    ok(chmod("/s", (i & 2) ? 0755 : 0700), "chmod");
}
static void mode_read(void)
{
    see_file("/s/l", EACCES);
}
static void mode_drop(void)
{
    ok(unlink("/s/l") | rmdir("/s"), "drop");
}

/* Cwd: each reader stands in a directory of its own, removes it, and walks
 * from it, which has the last hold on it. */
static void cwd_change(int i)
{
    ok(mkdir("/other", 0755) | rmdir("/other"), "mkdir");
    (void)i;
}
static void cwd_read(void)
{
    char name[16];
    struct stat st;

    snprintf(name, sizeof(name), "/w%d", me);
    ok(mkdir(name, 0755) | chdir(name) | symlink(FILE_PATH, "l"), "stand");
    see_file("l", 0);
    ok(unlink("l") | rmdir(name), "remove");
    if (stat("l", &st) == 0 || errno != ENOENT) {
        fail("stat in a removed directory");
    }
    ok(chdir("/"), "chdir");
}

/* A list whose mask gives the group's bits of the mode what the group's own
 * entry does not, and the mode alone, in turn: no state admits the group. */
static void mask_make(void)
{
    mode_make();
    ok(chown("/s", 0, 1000) | chmod("/s", 0700), "chown");
}
static void mask_change(int i)
{
    static const unsigned char list[5][2] = {{0x01, 7}, {0x02, 7}, {0x04, 0}, {0x10, 7}, {0x20, 0}};
    static const unsigned char plain[3][2] = {{0x01, 7}, {0x04, 0}, {0x20, 0}};

    (void)i;
    acl_set(list, 5, 1001);
    acl_set(plain, 3, 0);
}
static void mask_read(void)
{
    struct stat st;

    if (stat("/s/l", &st) == 0 || errno != EACCES) {
        fail("the group was let in");
    }
    sh->misses[me]++;
}
struct row {
    const char *name;
    void (*make)(void);
    void (*change)(int i);
    void (*read)(void);
    void (*drop)(void);
    int own_space; /* the changer is a child, in a mount namespace of its own */
    int uid;       /* the readers' user */
};

static const struct row table[] = {
    {"exchange", exchange_make, exchange_change, exchange_read, exchange_drop, 0, 0},
    {"replace", replace_make, replace_change, replace_read, replace_drop, 0, 0},
    {"remove", NULL, remove_change, remove_read, NULL, 0, 0},
    {"move", move_make, move_change, move_read, move_drop, 0, 0},
    {"bind", bind_make, bind_change, bind_read, bind_drop, 0, 0},
    {"tmpfs", tmpfs_make, tmpfs_change, tmpfs_read, tmpfs_drop, 0, 0},
    {"namespace", bind_make, space_change, space_read, bind_drop, 1, 0},
    {"permission", mode_make, mode_change, mode_read, mode_drop, 0, 1000},
    {"mask", mask_make, mask_change, mask_read, mode_drop, 0, 1000},
    {"cwd", NULL, cwd_change, cwd_read, NULL, 0, 0},
};

/** The inodes the root's tmpfs has left. */
static unsigned long inodes_left(void)
{
    struct statfs s;

    ok(statfs("/", &s), "statfs");
    return (unsigned long)s.f_ffree;
}

/** Whether each reader has made `least` reads. */
static int read_enough(void)
{
    int k, enough = 1;

    for (k = 0; k < READERS; k++) {
        enough &= sh->reads[k] >= (unsigned)least;
    }
    return enough;
}

/** Make the changes of `r` until `rounds` are done and each reader has read
 * enough, each second change undoing the first. */
static void changes(const struct row *r)
{
    int i;

    for (i = 0; i < rounds || (i & 1) || !read_enough(); i++) {
        r->change(i);
    }
}

/** Run the row `r`: its readers, processes, beside its changes. */
static void run(const struct row *r)
{
    pid_t pid[READERS], changer;
    unsigned long before = inodes_left(), after;
    unsigned reads = 0, misses = 0;
    int k, status;

    if (r->make) {
        r->make();
    }
    memset(sh, 0, sizeof(*sh));
    sh->running = 1;
    for (k = 0; k < READERS; k++) {
        pid[k] = fork();
        if (pid[k] < 0) {
            fail("fork");
        }
        if (pid[k] == 0) {
            me = k;
            if (r->uid) {
                ok(setresgid(r->uid, r->uid, r->uid) | setresuid(r->uid, r->uid, r->uid), "setuid");
            }
            while (sh->running) {
                r->read();
                sh->reads[k]++;
            }
            _exit(0);
        }
    }
    if (r->own_space) {
        changer = fork();
        if (changer == 0) {
            changes(r);
            _exit(0);
        }
        if (changer < 0 || waitpid(changer, &status, 0) != changer || status != 0) {
            fail("changer");
        }
    } else {
        changes(r);
    }
    sh->running = 0;
    for (k = 0; k < READERS; k++) {
        if (waitpid(pid[k], &status, 0) != pid[k] || status != 0) {
            fail("reader");
        }
        reads += sh->reads[k];
        misses += sh->misses[k];
    }
    if (r->drop) {
        r->drop();
    }
    after = inodes_left();
    if (after != before) {
        errno = 0;
        fail("%s: %lu inodes left of %lu", r->name, after, before);
    }
    printf("RACE %-10s %8u reads, %7u missed or refused\n", r->name, reads, misses);
}

/** Give the process a root in a tmpfs with the tree on ext2 bound at /usr,
 * as bubblewrap does. */
static void contain(void)
{
    ok(unshare(CLONE_NEWNS) | mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL), "unshare");
    ok(mount("tmpfs", "/tmp", "tmpfs", 0, "mode=755") | chdir("/tmp"), "tmpfs");
    ok(mkdir("newroot", 0755) | mkdir("oldroot", 0755), "mkdir");
    ok(mount("tmpfs", "newroot", "tmpfs", 0, "mode=755"), "newroot");
    ok((int)syscall(SYS_pivot_root, "/tmp", "oldroot") | chdir("/"), "pivot_root");
    ok(mkdir("/newroot/usr", 0755) | mkdir("/newroot/proc", 0755), "mkdir");
    ok(mount("/oldroot/rt", "/newroot/usr", NULL, MS_BIND | MS_REC, NULL), "bind usr");
    ok(mount("/oldroot/proc", "/newroot/proc", NULL, MS_BIND | MS_REC, NULL), "bind proc");
    ok(umount2("/oldroot", MNT_DETACH) | chdir("/newroot"), "leave");
    ok((int)syscall(SYS_pivot_root, ".", ".") | umount2(".", MNT_DETACH) | chdir("/"), "enter");
}

/** The value of the word `name=` of the kernel's command line `words`, in a
 * static buffer, or "" when it is not there. */
static const char *word(const char *words, const char *name)
{
    static char value[32];
    const char *at = strstr(words, name);
    size_t n = at ? strcspn(at + strlen(name), " \n") : 0;

    snprintf(value, sizeof(value), "%.*s", (int)n, at ? at + strlen(name) : "");
    return value;
}

int main(void)
{
    struct stat st;
    char line[256], words[1024], only[32];
    FILE *f;
    unsigned k;
    int times;

    setvbuf(stdout, NULL, _IONBF, 0);
    mkdir("/proc", 0755);
    mkdir("/tmp", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    ok(mkdir("/rt", 0755) | mkdir("/rt/lib", 0755), "tree");
    file("/rt/lib/file");
    ok(symlink("over", "/rt/lib/id") | stat("/rt/lib/file", &st), "tree");
    file_ino = st.st_ino;
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) {
        fail("mmap");
    }
    f = fopen("/proc/cmdline", "r");
    if (!f || !fgets(words, sizeof(words), f) || fclose(f) != 0) {
        fail("cmdline");
    }
    snprintf(only, sizeof(only), "%s", word(words, "race.row="));
    times = atoi(word(words, "race.times="));
    if (atoi(word(words, "race.rounds=")) > 0) {
        rounds = atoi(word(words, "race.rounds="));
        least = rounds;
    }
    if (strcmp(word(words, "race.root="), "ext2") == 0) {
        ok(mkdir("/usr", 0755) | mount("/rt", "/usr", NULL, MS_BIND, NULL), "bind usr");
    } else {
        contain();
    }
    do {
        for (k = 0; k < sizeof(table) / sizeof(table[0]); k++) {
            if (!only[0] || strcmp(only, table[k].name) == 0) {
                run(&table[k]);
            }
        }
    } while (--times > 0);
    f = fopen("/proc/lockdep_stats", "r");
    while (f && fgets(line, sizeof(line), f)) {
        fputs(line, stdout);
    }
    puts("RACE DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
