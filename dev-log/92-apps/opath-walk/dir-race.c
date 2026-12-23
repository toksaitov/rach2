/* Race naming descriptors of directories under a container root. */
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
#include <unistd.h>

#define ROUNDS 300
#define READERS 3

static atomic_int running, opened;
static char path[256];

/** Report a failure and stop the disposable guest. */
static void fail(const char *msg)
{
    perror(msg);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

/** Check every successful naming descriptor, including a removed directory. */
static void *reader(void *arg)
{
    struct stat st;
    char byte;
    int fd;

    (void)arg;
    while (atomic_load(&running)) {
        fd = open(path, O_PATH | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) {
            if (errno != ENOENT)
                fail("directory open");
            continue;
        }
        if (fstat(fd, &st) || !S_ISDIR(st.st_mode) ||
            read(fd, &byte, 1) != -1 || errno != EBADF || close(fd))
            fail("directory descriptor");
        atomic_fetch_add(&opened, 1);
    }
    return NULL;
}

/** Start readers, change the name and mount, and wait for their exits. */
static void race(const char *base)
{
    pthread_t t[READERS];
    char other[256], source[256];
    int i;

    snprintf(path, sizeof(path), "%s/one", base);
    snprintf(other, sizeof(other), "%s/two", base);
    snprintf(source, sizeof(source), "%s/source", base);
    if (mkdir(path, 0755) || mkdir(source, 0755))
        fail("fixture");
    atomic_store(&opened, 0);
    atomic_store(&running, 1);
    for (i = 0; i < READERS; i++) {
        if (pthread_create(&t[i], NULL, reader, NULL))
            fail("reader start");
    }
    while (atomic_load(&opened) < READERS)
        sched_yield();
    for (i = 0; i < ROUNDS; i++) {
        if (rename(path, other) || rename(other, path))
            fail("rename directory");
    }
    printf("DIR RACE %s rename %d opens\n", base, atomic_load(&opened));
    for (i = 0; i < ROUNDS; i++) {
        if (rmdir(path) || mkdir(path, 0755))
            fail("remove directory");
    }
    printf("DIR RACE %s removal %d opens\n", base, atomic_load(&opened));
    for (i = 0; i < ROUNDS; i++) {
        if (mount(source, path, NULL, MS_BIND, NULL) || umount2(path, MNT_DETACH))
            fail("directory mount");
    }
    atomic_store(&running, 0);
    for (i = 0; i < READERS; i++) {
        if (pthread_join(t[i], NULL))
            fail("reader finish");
    }
    printf("DIR RACE %s all %d opens\n", base, atomic_load(&opened));
}

int main(void)
{
    FILE *reports;
    char line[256];

    setvbuf(stdout, NULL, _IONBF, 0);
    if (mkdir("/vol", 0755) || mkdir("/box", 0755) || unshare(CLONE_NEWNS) ||
        mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
        mount("tmpfs", "/box", "tmpfs", 0, NULL) || mkdir("/box/vol", 0755) ||
        mkdir("/box/mem", 0755) || mkdir("/box/proc", 0755) ||
        mount("/vol", "/box/vol", NULL, MS_BIND, NULL) ||
        mount("/proc", "/box/proc", NULL, MS_BIND, NULL) ||
        chroot("/box") || chdir("/"))
        fail("container setup");
    race("/vol");
    race("/mem");
    reports = fopen("/proc/lockdep_stats", "r");
    if (reports) {
        while (fgets(line, sizeof(line), reports))
            fputs(line, stdout);
        fclose(reports);
    }
    puts("DIR RACE DONE");
    sync();
    reboot(RB_POWER_OFF);
    return 1;
}
