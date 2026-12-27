/*
 * share.c: mount the virtiofs share of tag "share" again and again and do with
 * it what a program does, and count each answer that is not the one due. The
 * tree of the host holds `big`, of 3 MiB and 1000 bytes, whose byte i is
 * (i * 7 + i / 4096) & 255, and is writable. Usage: share [ROUNDS]
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BIG  (3 * 1024 * 1024 + 1000)
#define STEP (1024 * 1024)

static int bad, done;
static unsigned char *buf;

/* Count one answer, `ok` when it is the one due. */
static int told(const char *what, int ok)
{
    done++;
    if (!ok) {
        bad++;
        printf("share: %s: %s\n", what, strerror(errno));
    }
    errno = 0;
    return ok;
}

/* Whether the `n` bytes at `p` are those of `big` from `at`. */
static int right(const unsigned char *p, long at, long n)
{
    long i;

    for (i = 0; i < n && p[i] == (unsigned char)((at + i) * 7 + (at + i) / 4096); i++) {
    }
    return i == n;
}

/* Read `big` by reads of 1 MiB, and through a mapping. */
static void reads(int flags)
{
    int fd = open("/mnt/big", O_RDONLY | flags);
    long at = 0, n;
    unsigned char *map;

    if (!told("open big", fd >= 0))
        return;
    while ((n = read(fd, buf, STEP)) > 0 && told("bytes read", right(buf, at, n)))
        at += n;
    told("read big", n == 0 && at == BIG);
    map = mmap(NULL, BIG, PROT_READ, MAP_PRIVATE, fd, 0);
    if (told("mmap big", map != MAP_FAILED)) {
        told("bytes mapped", right(map, 0, BIG));
        munmap(map, BIG);
    }
    told("close big", close(fd) == 0);
}

/* Make, write, sync, read, rename and remove a file and a directory. */
static void changes(void)
{
    struct stat st;
    struct dirent *e;
    DIR *d;
    int fd, i, n = 0;

    fd = open("/mnt/new", O_CREAT | O_EXCL | O_RDWR, 0644);
    if (told("create", fd >= 0)) {
        for (i = 0; i < BIG; i++)
            buf[i] = (unsigned char)(i * 7 + i / 4096);
        told("write", pwrite(fd, buf, BIG, 0) == BIG);
        told("fsync", fsync(fd) == 0);
        told("fstat", fstat(fd, &st) == 0 && st.st_size == BIG);
        told("close", close(fd) == 0);
    }
    told("rename", rename("/mnt/new", "/mnt/moved") == 0);
    told("stat", stat("/mnt/moved", &st) == 0 && st.st_size == BIG);
    told("unlink", unlink("/mnt/moved") == 0);
    told("mkdir", mkdir("/mnt/dir", 0755) == 0);
    for (i = 0; i < 100; i++) {
        char name[32];

        sprintf(name, "/mnt/dir/n%d", i);
        told("mknod", mknod(name, S_IFREG | 0644, 0) == 0);
    }
    d = opendir("/mnt/dir");
    while (d && (e = readdir(d)) != NULL)
        n += e->d_name[0] == 'n';
    told("readdir", n == 100);
    if (d)
        closedir(d);
    for (i = 0; i < 100; i++) {
        char name[32];

        sprintf(name, "/mnt/dir/n%d", i);
        told("unlink name", unlink(name) == 0);
    }
    told("rmdir", rmdir("/mnt/dir") == 0);
}

int main(int argc, char **argv)
{
    int i, rounds = argc > 1 ? atoi(argv[1]) : 6;
    pid_t p;

    buf = mmap(NULL, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    mkdir("/mnt", 0755);
    for (i = 0; i < rounds; i++) {
        if (!told("mount", mount("share", "/mnt", "virtiofs", 0, NULL) == 0))
            continue;
        reads(0);
        reads(O_DIRECT);
        changes();
        p = fork();
        if (p == 0) {
            (void)open("/mnt/big", O_RDONLY);
            raise(SIGKILL);
        }
        waitpid(p, NULL, 0);
        told("umount", umount("/mnt") == 0);
    }
    printf("share: %d of %d answers wrong\n", bad, done);
    return bad != 0;
}
