/* Race cached path walks against removal, rename, mount and unmount. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define THREADS 4
#define ROUNDS 300

static atomic_int running, ready, opened;
static const char *path;
static int missing;
static int covering;

/** Stop the disposable guest after reporting a failure. */
static void fail(const char *message)
{
    perror(message);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Write the byte that identifies this file before publishing its name. */
static void file(const char *name, char value)
{
    int fd = open(name, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd < 0 || write(fd, &value, 1) != 1 || close(fd))
        fail(name);
}

/** Check that an open has a complete inode from one of the two views. */
static void *reader(void *arg)
{
    (void)arg;
    atomic_fetch_add(&ready, 1);
    while (atomic_load(&running)) {
        struct stat st;
        char byte;
        int fd = open(path, O_RDONLY);

        if (fd < 0) {
            if (!missing || errno != ENOENT)
                fail("open");
        } else {
            if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != 1 ||
                read(fd, &byte, 1) != 1 || (byte != 'A' && (!covering || byte != 'B')) || close(fd))
                fail("open inode");
            atomic_fetch_add(&opened, 1);
        }
        if (stat(path, &st) ? (!missing || errno != ENOENT) :
            (!S_ISREG(st.st_mode) || st.st_size != 1))
            fail("stat inode");
    }
    return NULL;
}

/** Start four readers on the same path and wait for their first opens. */
static void start(pthread_t *threads, const char *name, int may_miss, int may_cover)
{
    int i;

    path = name;
    missing = may_miss;
    covering = may_cover;
    atomic_store(&opened, 0);
    atomic_store(&ready, 0);
    atomic_store(&running, 1);
    for (i = 0; i < THREADS; i++) {
        if (pthread_create(&threads[i], NULL, reader, NULL))
            fail("pthread_create");
    }
    while (atomic_load(&ready) != THREADS || atomic_load(&opened) < THREADS)
        sched_yield();
}

/** Join the readers and record completed opens. */
static void finish(pthread_t *threads, const char *name)
{
    int i;

    atomic_store(&running, 0);
    for (i = 0; i < THREADS; i++) {
        if (pthread_join(threads[i], NULL))
            fail("pthread_join");
    }
    printf("RACE %s: %d opens\n", name, atomic_load(&opened));
}

/** Check the view after a mutator returns. */
static void expect(const char *name, char value)
{
    char byte;
    int fd = open(name, O_RDONLY);

    if (fd < 0 || read(fd, &byte, 1) != 1 || byte != value || close(fd))
        fail("view after change");
}

/** Run one race for each change and power off. */
int main(void)
{
    pthread_t threads[THREADS];
    int i, fd, status;
    pid_t child;
    FILE *reports;
    struct stat st;
    char line[256];

    setvbuf(stdout, NULL, _IONBF, 0);
    if (mkdir("/walk", 0755) || mkdir("/walk/cover", 0755) || mkdir("/walk/source", 0755))
        fail("mkdir");
    file("/walk/name", 'A');
    if (symlink("cover", "/walk/alias") || stat("/walk/alias", &st) || !S_ISDIR(st.st_mode) ||
        lstat("/walk/alias", &st) || !S_ISLNK(st.st_mode) ||
        lstat("/walk/alias/", &st) || !S_ISDIR(st.st_mode))
        fail("stat links");
    start(threads, "/walk/name", 1, 0);
    for (i = 0; i < ROUNDS; i++) {
        if (rename("/walk/name", "/walk/other") || rename("/walk/other", "/walk/name"))
            fail("rename");
        expect("/walk/name", 'A');
    }
    finish(threads, "rename");
    start(threads, "/walk/name", 1, 0);
    for (i = 0; i < ROUNDS; i++) {
        file("/walk/new", 'A');
        if (unlink("/walk/name"))
            fail("unlink");
        fd = open("/walk/name", O_RDONLY);
        if (fd >= 0 || errno != ENOENT)
            fail("unlinked name");
        if (rename("/walk/new", "/walk/name"))
            fail("publish file");
        expect("/walk/name", 'A');
    }
    finish(threads, "unlink");
    file("/walk/cover/name", 'A');
    file("/walk/source/name", 'B');
    start(threads, "/walk/cover/name", 0, 1);
    for (i = 0; i < ROUNDS; i++) {
        if (mount("/walk/source", "/walk/cover", NULL, MS_BIND, NULL))
            fail("mount");
        expect("/walk/cover/name", 'B');
        if (umount2("/walk/cover", MNT_DETACH))
            fail("unmount");
        expect("/walk/cover/name", 'A');
    }
    finish(threads, "mount and unmount");
    start(threads, "/walk/cover/name", 0, 0);
    child = fork();
    if (child < 0)
        fail("fork");
    if (!child) {
        if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL))
            fail("mount namespace");
        for (i = 0; i < ROUNDS; i++) {
            if (mount("/walk/source", "/walk/cover", NULL, MS_BIND, NULL))
                fail("namespace mount");
            expect("/walk/cover/name", 'B');
            if (umount("/walk/cover"))
                fail("namespace unmount");
            expect("/walk/cover/name", 'A');
        }
        _exit(0);
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        fail("namespace child");
    finish(threads, "namespace");
    reports = fopen("/proc/lockdep_stats", "r");
    if (reports) {
        while (fgets(line, sizeof(line), reports))
            fputs(line, stdout);
        fclose(reports);
    }
    puts("RACE DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
