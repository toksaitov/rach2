/* Whether the name cache gives its names back while memory is short, as a
 * guest's init: the cache is filled, a process takes the free memory and a
 * file larger than what is left is read round and round, until the cache is
 * down to the 8192 names it keeps. Then the same beside processes that ask for
 * the files, whose inodes must stay what they were, and processes that make,
 * write, rename and remove files. At the end every file answers as before, and
 * the mount must unmount with every inode free that was. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DIRS 250
#define FILES 100
#define MB (1024 * 1024L)
#define BIG (300 * MB)
#define LEAST 8192

static struct shared {
    ino_t ino[DIRS][FILES];
    volatile int stop, bad;
    volatile long asked, made;
} *sh;

static void end(const char *line)
{
    puts(line);
    sync();
    reboot(RB_POWER_OFF);
    _exit(1);
}

static void fail(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    end("SHORT FAILED");
}

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/** The number after `name` in the text file `path`. */
static long value(const char *path, const char *name)
{
    char line[4096];
    long v = -1;
    FILE *f = fopen(path, "r");

    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, name, strlen(name)))
            v = atol(line + strlen(name));
    if (f)
        fclose(f);
    return v;
}

static void state(const char *what)
{
    char line[256];
    FILE *f = fopen("/sys/kernel/debug/reclaim", "r");

    printf("ROW %s: %ld names, %ld kB free, %ld kB of slabs", what,
           value("/proc/stat", "namecache_entries "), value("/proc/meminfo", "MemFree:"),
           value("/proc/meminfo", "Slab:"));
    while (f && fgets(line, sizeof(line), f))
        if (!strncmp(line, "names ", 6) || !strncmp(line, "kheap ", 6))
            printf("; %.*s", (int)strcspn(line, "\n"), line);
    if (f)
        fclose(f);
    puts("");
}

static const char *name(char *p, int i, int j)
{
    sprintf(p, "/mnt/directory%d/libexample%d.so.%d", i, j, i);
    return p;
}

/** Ask for file `j` of directory `i`: its inode must be the first answer's. */
static void ask(int i, int j)
{
    char p[100];
    struct stat st;

    if (stat(name(p, i, j), &st) || st.st_ino != sh->ino[i][j] || st.st_size != j)
        if (!__sync_fetch_and_add(&sh->bad, 1))
            printf("BAD %s: inode %ld for %ld, %s\n", p, (long)st.st_ino, (long)sh->ino[i][j],
                   strerror(errno));
}

/** Take the memory the kernel calls available but `leave` MB in a process of
 * its own. */
static pid_t hog(long leave)
{
    long size = value("/proc/meminfo", "MemAvailable:") * 1024 - leave * MB;
    int ready[2];
    char c;
    pid_t pid;

    if (pipe(ready) || (pid = fork()) < 0)
        fail("fork");
    if (pid == 0) {
        char *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (m == MAP_FAILED)
            fail("mmap");
        memset(m, 1, size);
        if (write(ready[1], "r", 1) != 1)
            fail("write");
        for (;;)
            pause();
    }
    close(ready[1]);
    if (read(ready[0], &c, 1) != 1)
        fail("the process that takes the memory");
    close(ready[0]);
    return pid;
}

/** Read the large file, until the names are down to LEAST or `s` seconds. */
static void press(double s, int until_least)
{
    static char buf[MB];
    double t = now();
    int fd = open("/mnt/big", O_RDONLY);
    long got = 0, n;

    while (now() - t < s && !(until_least && value("/proc/stat", "namecache_entries ") <= LEAST)) {
        n = read(fd, buf, sizeof(buf));
        if (n < 0)
            fail("read");
        if (n == 0)
            lseek(fd, 0, SEEK_SET);
        got += n;
    }
    close(fd);
    printf("ROW read %ld MB in %.2f s, %ld kB cached, %ld read from the disk\n", got / MB, now() - t,
           value("/proc/meminfo", "Cached:"), value("/proc/vmstat", "pgpgin "));
}

static void asker(unsigned seed)
{
    while (!sh->stop) {
        ask(rand_r(&seed) % DIRS, rand_r(&seed) % FILES);
        __sync_fetch_and_add(&sh->asked, 1);
    }
    _exit(0);
}

static void maker(int who)
{
    char a[64], b[64], text[64];
    struct stat st;
    int i, fd;

    for (i = 0; !sh->stop; i++) {
        sprintf(a, "/mnt/made/a%d.%d", who, i % 512), sprintf(b, "/mnt/made/b%d.%d", who, i % 512);
        fd = open(a, O_CREAT | O_EXCL | O_RDWR, 0644);
        if (fd < 0 || write(fd, a, strlen(a)) != (long)strlen(a) || close(fd) || rename(a, b) ||
            !stat(a, &st) || stat(b, &st) || st.st_size != (long)strlen(a))
            fail(a);
        memset(text, 0, sizeof(text));
        if ((fd = open(b, O_RDONLY)) < 0 || read(fd, text, sizeof(text)) < 0 || strcmp(text, a))
            fail(b);
        close(fd);
        sprintf(b, "/mnt/made/b%d.%d", who, (i + 300) % 512);
        if (unlink(b) && (errno != ENOENT || i >= 512))
            fail(b);
        __sync_fetch_and_add(&sh->made, 1);
    }
    _exit(0);
}

int main(void)
{
    static char buf[MB];
    char p[100];
    struct stat st;
    struct statvfs before, after;
    pid_t h, w[4];
    int i, j, fd;

    setvbuf(stdout, NULL, _IONBF, 0);
    sh = mmap(NULL, sizeof(*sh), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("proc", "/proc", "proc", 0, NULL) || mount("sys", "/sys", "sysfs", 0, NULL) ||
        mount("debugfs", "/sys/kernel/debug", "debugfs", 0, NULL) ||
        mount("/dev/disk1", "/mnt", "ext2", 0, NULL))
        fail("mount");
    for (i = 0; i < DIRS; i++) {
        sprintf(p, "/mnt/directory%d", i);
        if (mkdir(p, 0755))
            fail(p);
        for (j = 0; j < FILES; j++)
            if ((fd = open(name(p, i, j), O_CREAT | O_RDWR, 0644)) < 0 || ftruncate(fd, j) || close(fd))
                fail(p);
    }
    if ((fd = open("/mnt/big", O_CREAT | O_RDWR, 0644)) < 0)
        fail("big");
    for (i = 0; i < BIG / MB; i++)
        if (write(fd, buf, MB) != MB)
            fail("big");
    close(fd);
    if (mkdir("/mnt/made", 0755) || umount("/mnt") || mount("/dev/disk1", "/mnt", "ext2", 0, NULL) ||
        statvfs("/mnt", &before))
        fail("mount again");
    for (i = 0; i < DIRS; i++)
        for (j = 0; j < FILES; j++) {
            if (stat(name(p, i, j), &st))
                fail(p);
            sh->ino[i][j] = st.st_ino;
        }
    state("the cache full");
    h = hog(100);
    state("memory taken");
    press(10, 1);
    state("after the pressure");
    for (i = 0; i < 4; i++)
        if ((w[i] = fork()) == 0)
            i < 2 ? asker(i + 1) : maker(i);
    press(6, 0);
    sh->stop = 1;
    for (i = 0; i < 4; i++)
        waitpid(w[i], &j, 0);
    printf("ROW beside it: %ld asked, %ld made\n", sh->asked, sh->made);
    state("after the race");
    kill(h, SIGKILL), waitpid(h, &j, 0);
    printf("ROW the process that took the memory: %s\n",
           WIFSIGNALED(j) && WTERMSIG(j) == SIGKILL ? "alive to the end" : "gone");
    for (i = 0; i < DIRS; i++)
        for (j = 0; j < FILES; j++)
            ask(i, j);
    state("every file asked again");
    for (i = 2; i < 4; i++)
        for (j = 0; j < 512; j++)
            sprintf(p, "/mnt/made/b%d.%d", i, j), unlink(p);
    if (umount("/mnt") || mount("/dev/disk1", "/mnt", "ext2", 0, NULL) || statvfs("/mnt", &after))
        fail("mount a third time");
    if (after.f_ffree != before.f_ffree || umount("/mnt"))
        fail("the free inodes");
    end(sh->bad ? "SHORT BAD" : "SHORT DONE");
}
