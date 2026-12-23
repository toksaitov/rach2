/* Check descriptor-relative opens through directory exchanges and mounts. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define READERS 3
#define ROUNDS 300

static int dirfd;
static atomic_int stop, ready, opens;

/** End the disposable guest on a failed check. */
static void fail(const char *what)
{
    perror(what);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Make one file whose contents identify the directory. */
static void file(const char *path, char byte)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);

    if (fd < 0 || write(fd, &byte, 1) != 1 || close(fd))
        fail(path);
}

/** Check that the held descriptor still names directory A. */
static void inspect(void)
{
    char byte;
    int fd = openat(dirfd, "name", O_RDONLY);

    if (fd < 0 || read(fd, &byte, 1) != 1 || byte != 'A' || close(fd))
        fail("relative hit");
    fd = openat(dirfd, "miss", O_RDONLY);
    if (fd >= 0 || errno != ENOENT)
        fail("relative miss");
    atomic_fetch_add(&opens, 1);
}

/** Repeatedly open from the same held directory during its moves. */
static void *reader(void *unused)
{
    (void)unused;
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&stop))
        inspect();
    return NULL;
}

/** Exercise the cached miss, cached hit, permission checks and name reports. */
int main(void)
{
    char target[256], path[64], events[4096];
    pthread_t threads[READERS];
    int fd, i, status, inotify_fd, found = 0;
    ssize_t n, offset;
    pid_t child;

    setvbuf(stdout, NULL, _IONBF, 0);
    if (mkdir("/walk", 0755) || mkdir("/walk/a", 0755) || mkdir("/walk/b", 0755))
        fail("mkdir");
    if (mkdir("/proc", 0755) && errno != EEXIST)
        fail("proc directory");
    if (mount("proc", "/proc", "proc", 0, NULL) && errno != EBUSY)
        fail("proc mount");
    file("/walk/a/name", 'A');
    file("/walk/b/name", 'B');
    file("/walk/b/miss", 'B');
    dirfd = open("/walk/a", O_DIRECTORY | O_RDONLY);
    if (dirfd < 0)
        fail("directory");
    for (i = 0; i < 100; i++)
        inspect();
    for (i = 0; i < READERS; i++)
        if (pthread_create(&threads[i], NULL, reader, NULL))
            fail("pthread_create");
    while (atomic_load(&ready) != READERS)
        sched_yield();
    for (i = 0; i < ROUNDS; i++) {
        if (rename("/walk/a", "/walk/temp") || rename("/walk/b", "/walk/a") ||
            rename("/walk/temp", "/walk/b"))
            fail("exchange directories");
        inspect();
        if ((i + 1) % 100 == 0)
            printf("EXCHANGE %d\n", i + 1);
    }
    atomic_store(&stop, 1);
    for (i = 0; i < READERS; i++)
        if (pthread_join(threads[i], NULL))
            fail("pthread_join");
    printf("EXCHANGE DONE %d\n", atomic_load(&opens));
    if (mount("/walk/b", "/walk/a", NULL, MS_BIND, NULL))
        fail("cover directory");
    inspect();
    if (umount2("/walk/a", MNT_DETACH))
        fail("uncover directory");
    inspect();
    puts("COVER DONE");
    inotify_fd = inotify_init1(IN_NONBLOCK);
    if (inotify_fd < 0 || inotify_add_watch(inotify_fd, "/walk/a", IN_OPEN) < 0)
        fail("watch");
    fd = openat(dirfd, "name", O_RDONLY);
    if (fd < 0)
        fail("watched open");
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    n = readlink(path, target, sizeof(target) - 1);
    if (n < 0)
        fail("readlink");
    target[n] = '\0';
    if (strcmp(target, "/walk/a/name") || close(fd))
        fail("reported name");
    n = read(inotify_fd, events, sizeof(events));
    for (offset = 0; n > 0 && offset + (ssize_t)sizeof(struct inotify_event) <= n;) {
        struct inotify_event event;
        memcpy(&event, events + offset, sizeof(event));
        if ((event.mask & IN_OPEN) && event.len && !strcmp(events + offset + sizeof(event), "name"))
            found = 1;
        offset += sizeof(event) + event.len;
    }
    if (!found || close(inotify_fd))
        fail("open event");
    puts("NAME DONE");
    if (chmod("/walk/a", 0000))
        fail("chmod");
    child = fork();
    if (child < 0)
        fail("fork");
    if (!child) {
        if (setgid(65534) || setuid(65534))
            _exit(2);
        fd = openat(dirfd, "name", O_RDONLY);
        if (fd >= 0 || errno != EACCES)
            _exit(3);
        fd = openat(dirfd, "miss", O_RDONLY);
        _exit(fd >= 0 || errno != EACCES ? 4 : 0);
    }
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) {
        fprintf(stderr, "permission status %d\n", status);
        fail("search permission");
    }
    if (chmod("/walk/a", 0755))
        fail("restore mode");
    puts("PERMISSION DONE");
    if (close(dirfd))
        fail("close directory");
    puts("RELATIVE RACE DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
