/*
 * namecheck.c: a root's init that checks, on the ext2 of the first disk, that
 * a directory's descriptor always names the directory where it now is, and
 * that a large directory has the names it was given and no others.
 *
 * `paths` renames directories at every depth above and at an open one, within
 * a parent and across parents, and asks for the descriptor's path after each;
 * `race` does so while two other threads ask for it all the time, when each
 * answer must be one the directory has had; `names` adds, removes, renames and
 * replaces names of many lengths at random in a directory of some 40 blocks,
 * asks after each for a name it has and one it lacks, and compares the whole
 * list with its own every 2,000 changes. The machine powers off at the end,
 * with the volume unmounted, so that e2fsck can read it.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <unistd.h>

#define NAMES   4000
#define CHANGES 30000
#define MOVES   3000

static int faults;

/** Report a fault, the first 20 of them. */
static void fault(const char *what, const char *is, const char *want)
{
    if (__atomic_add_fetch(&faults, 1, __ATOMIC_RELAXED) <= 20) {
        printf("namecheck: fault: %s: %s, not %s (errno %d)\n", what, is, want, errno);
        fflush(stdout);
    }
}

/** End the program when a call that must succeed did not. */
static void need(const char *what, int rc)
{
    if (rc < 0) {
        printf("namecheck: %s: %s\n", what, strerror(errno));
        fflush(stdout);
        sync();
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

/** The path of descriptor `fd` into `path`, of 512 bytes; empty on an error. */
static void path_of(int fd, char *path)
{
    char link[64];
    ssize_t n;

    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, path, 511);
    path[n > 0 ? n : 0] = 0;
}

/** Check that `fd` is at `want`: by the path the kernel gives, and by a name
 * made through the descriptor, found by its path and removed through the
 * descriptor. */
static void expect(const char *what, int fd, const char *want)
{
    char path[512];
    struct stat st;

    path_of(fd, path);
    if (strcmp(path, want) != 0) {
        fault(what, path, want);
    }
    if (mkdirat(fd, "probe", 0755) != 0) {
        fault(what, "mkdirat failed", want);
        return;
    }
    snprintf(path, sizeof(path), "%s/probe", want);
    if (stat(path, &st) != 0) {
        fault(what, "the name made is not there", path);
    }
    if (unlinkat(fd, "probe", AT_REMOVEDIR) != 0) {
        fault(what, "unlinkat failed", want);
    }
}

/** The paths of open directories after renames of them and of those above. */
static void paths(void)
{
    char path[512];
    int deep, mid, gone, i;

    need("mkdir", mkdir("/mnt/a", 0755) | mkdir("/mnt/a/b", 0755) | mkdir("/mnt/a/b/c", 0755) |
                      mkdir("/mnt/a/b/c/d", 0755) | mkdir("/mnt/z", 0755));
    need("open", deep = open("/mnt/a/b/c/d", O_RDONLY | O_DIRECTORY));
    need("open", mid = open("/mnt/a/b", O_RDONLY | O_DIRECTORY));
    for (i = 0; i < 100; i++) {
        expect("start", deep, "/mnt/a/b/c/d");
        expect("start", mid, "/mnt/a/b");
        need("rename", rename("/mnt/a/b/c/d", "/mnt/a/b/c/e"));
        expect("its own name", deep, "/mnt/a/b/c/e");
        need("rename", rename("/mnt/a", "/mnt/y"));
        expect("the top", deep, "/mnt/y/b/c/e");
        expect("the top", mid, "/mnt/y/b");
        need("rename", rename("/mnt/y/b", "/mnt/z/b"));
        expect("across", deep, "/mnt/z/b/c/e");
        expect("across", mid, "/mnt/z/b");
        need("mkdir", mkdir("/mnt/y/b", 0755));
        need("rename", rename("/mnt/z/b/c", "/mnt/y/b"));
        expect("over an empty one", deep, "/mnt/y/b/e");
        need("rename", rename("/mnt/y/b/e", "/mnt/z/b/e"));
        expect("up", deep, "/mnt/z/b/e");
        errno = 0;
        if (rename("/mnt/z/b", "/mnt/z/b/e/f") == 0 || errno != EINVAL) {
            fault("below itself", "not refused", "EINVAL");
        }
        expect("a refused rename", deep, "/mnt/z/b/e");
        need("back", rmdir("/mnt/y/b") | rename("/mnt/z/b", "/mnt/y/b") | rename("/mnt/y", "/mnt/a") |
                         mkdir("/mnt/a/b/c", 0755) | rename("/mnt/a/b/e", "/mnt/a/b/c/d"));
    }
    need("mkdir", mkdir("/mnt/a/gone", 0755));
    need("open", gone = open("/mnt/a/gone", O_RDONLY | O_DIRECTORY));
    expect("before rmdir", gone, "/mnt/a/gone");
    need("rmdir", rmdir("/mnt/a/gone"));
    need("mkdir", mkdir("/mnt/a/gone", 0755));
    if (mkdirat(gone, "probe", 0755) == 0) {
        path_of(gone, path);
        fault("after rmdir", "mkdirat made a name", path);
    }
    close(gone);
    close(deep);
    close(mid);
    puts("namecheck: paths: done");
}

static int racing = 1, raced;
static long asked, seen[3];

/** Ask for the path of the raced directory until told to end. */
static void *asker(void *unused)
{
    static const char *const may[3] = {"/mnt/r/one/s/t", "/mnt/r/two/s/t", "/mnt/q/s/t"};
    char path[512];
    int k;

    while (__atomic_load_n(&racing, __ATOMIC_ACQUIRE)) {
        path_of(raced, path);
        for (k = 0; k < 3 && strcmp(path, may[k]) != 0; k++) {
        }
        if (k < 3) {
            __atomic_add_fetch(&seen[k], 1, __ATOMIC_RELAXED);
        } else if (path[0]) { /* a rename between two steps leaves no name */
            fault("race", path, "one of three");
        }
        __atomic_add_fetch(&asked, 1, __ATOMIC_RELAXED);
    }
    return unused;
}

/** Move a directory above an open one to and fro under two askers. The mover's
 * own question after each move must have the new answer. */
static void race(void)
{
    pthread_t t[2];
    int i;

    need("mkdir", mkdir("/mnt/r", 0755) | mkdir("/mnt/q", 0755) | mkdir("/mnt/r/one", 0755) |
                      mkdir("/mnt/r/one/s", 0755) | mkdir("/mnt/r/one/s/t", 0755));
    need("open", raced = open("/mnt/r/one/s/t", O_RDONLY | O_DIRECTORY));
    pthread_create(&t[0], 0, asker, 0);
    pthread_create(&t[1], 0, asker, 0);
    for (i = 0; i < MOVES; i++) {
        need("rename", rename("/mnt/r/one", "/mnt/r/two"));
        expect("race: within", raced, "/mnt/r/two/s/t");
        need("rename", rename("/mnt/r/two/s", "/mnt/q/s"));
        expect("race: across", raced, "/mnt/q/s/t");
        need("back", rename("/mnt/q/s", "/mnt/r/two/s") | rename("/mnt/r/two", "/mnt/r/one"));
        expect("race: back", raced, "/mnt/r/one/s/t");
    }
    __atomic_store_n(&racing, 0, __ATOMIC_RELEASE);
    pthread_join(t[0], 0);
    pthread_join(t[1], 0);
    close(raced);
    printf("namecheck: race: done: %ld answers, %ld %ld %ld\n", asked, seen[0], seen[1], seen[2]);
}

static ino_t here[NAMES]; /* each name's inode, 0 when the directory lacks it */

/** Name `i`, of 5 to 124 bytes, below the directory. */
static const char *name(int i)
{
    static char path[2][256];
    static int turn;
    char *p = path[turn ^= 1];
    int n = snprintf(p, 256, "/mnt/big/%05d", i), more = i * 37 % 120;

    memset(p + n, 'a' + i % 26, more);
    p[n + more] = 0;
    return p;
}

/** Whether the directory answers for name `i` as it should. */
static void ask(const char *what, int i)
{
    struct stat st;
    int rc = lstat(name(i), &st);

    if ((rc == 0) != (here[i] != 0) || (rc == 0 && st.st_ino != here[i])) {
        fault(what, rc == 0 ? "there" : "not there", name(i));
    }
}

/** Compare the directory's list with the names it should have. */
static void compare(void)
{
    static char listed[NAMES];
    DIR *d = opendir("/mnt/big");
    struct dirent *e;
    int i;

    memset(listed, 0, sizeof(listed));
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') {
            continue;
        }
        i = atoi(e->d_name);
        if (i < 0 || i >= NAMES || strcmp(e->d_name, name(i) + 9) != 0 || listed[i]++ ||
            e->d_ino != here[i]) {
            fault("list", e->d_name, "a name once");
        }
    }
    closedir(d);
    for (i = 0; i < NAMES; i++) {
        if (here[i] && !listed[i]) {
            fault("list", "missing", name(i));
        }
        ask("every name", i);
    }
}

/** Change names at random and keep account of them. */
static void names(void)
{
    static const char other[] = "/mnt/big-other";
    struct stat st;
    unsigned seed = 6877;
    int i, j, k, fd, count = 0, most = 0;

    need("mkdir", mkdir("/mnt/big", 0755));
    need("other", fd = open(other, O_CREAT | O_WRONLY, 0644));
    close(fd);
    for (k = 0; k < CHANGES; k++) {
        i = rand_r(&seed) % NAMES;
        j = rand_r(&seed) % NAMES;
        if (!here[i]) {
            if (rand_r(&seed) % 4 == 0 && k % 6000 > 3000) {
                continue; /* a time when the directory empties */
            }
            if (k % 3) {
                need("link", link(other, name(i)));
            } else {
                need("create", fd = open(name(i), O_CREAT | O_EXCL | O_WRONLY, 0644));
                close(fd);
            }
            need("stat", lstat(name(i), &st));
            here[i] = st.st_ino;
            count++;
        } else if (k % 5 == 0 && j != i && here[j] != here[i]) {
            need("rename", rename(name(i), name(j)));
            count -= here[j] != 0;
            here[j] = here[i];
            here[i] = 0;
            ask("renamed to", j);
        } else {
            need("unlink", unlink(name(i)));
            here[i] = 0;
            count--;
        }
        most = count > most ? count : most;
        ask("changed", i);
        ask("another", j);
        if (k % 2000 == 1999) {
            compare();
        }
    }
    need("stat", stat("/mnt/big", &st));
    printf("namecheck: names: done: %d changes, %d names at most, %ld blocks\n", k, most,
           (long)st.st_size / 4096);
}

int main(void)
{
    static const char *const disks[] = {"/dev/disk0", "/dev/vda", "/dev/sda"};
    int i;

    for (i = 0; i < 2 && access(disks[i], F_OK) != 0; i++) {
    }
    need("mount", mount(disks[i], "/mnt", "ext2", MS_RELATIME, 0));
    paths();
    race();
    names();
    need("umount", umount("/mnt"));
    printf("namecheck: %s: %d faults\n", faults ? "FAILED" : "OK", faults);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
