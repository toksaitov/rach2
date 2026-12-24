/*
 * holds: how often each call on a file in memory, and each fault on a
 * mapping of one, takes the big lock.
 *
 * Run as init. Makes each call 100 times on a file of a tmpfs, of /dev/shm
 * and of the KRFFS root and on a memfd, reads the thread's rows of debugfs's
 * bkl/calls after each, prints calls and holds, the faults' among them, and
 * powers off.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/sendfile.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define TIMES 100
#define PAGES 16

static char text[1 << 18], buf[65536];
static int calls = -1;
static const char *where;
static int bad;

static void choose(void)
{
    char line[64];

    snprintf(line, sizeof(line), "thread %d", (int)syscall(SYS_gettid));
    if (write(calls, line, strlen(line)) < 0) {
        printf("holds: bkl/calls: %s\n", strerror(errno));
    }
}

/* The calls and the holds of every kind since the last choice, those of the
 * read of the rows themselves apart. */
static void row(const char *name, int failed)
{
    unsigned n, count, wall, holds, us, all = 0, held = 0;
    ssize_t got = pread(calls, text, sizeof(text) - 1, 0);
    char kind[16], *at, which[256] = "";

    text[got > 0 ? got : 0] = 0;
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n")) {
        if (sscanf(at, "%15s %u %u %u %u %u", kind, &n, &count, &wall, &holds, &us) == 6) {
            all += count;
            held += holds;
            if (holds && strlen(which) < 200) {
                sprintf(which + strlen(which), " %s %u: %u of %u", kind, n, holds, count);
            }
        }
    }
    printf("holds: %-8s %-28s %5u calls %4u holds%s%s\n", where, name, all, held, which,
           failed ? " FAILED" : "");
    if (failed) {
        printf("holds: %s: %s\n", name, strerror(failed));
    }
    bad += failed != 0;
}

#define COUNT(name, call)               \
    do {                                \
        int i_, f_ = 0;                 \
        choose();                       \
        for (i_ = 0; i_ < TIMES; i_++) { \
            if ((long)(call) < 0) {     \
                f_ = errno;             \
            }                           \
        }                               \
        row(name, f_);                  \
    } while (0)

static long touch(char *m, int store)
{
    volatile char *p = m;
    int i;

    for (i = 0; i < PAGES; i++) {
        if (store) {
            p[i * 4096] = (char)i;
        } else {
            (void)p[i * 4096];
        }
    }
    return 0;
}

static long mapped(int fd, int prot, int flags, int store)
{
    char *m = mmap(NULL, PAGES * 4096, prot, flags, fd, 0);

    if (m == MAP_FAILED) {
        return -1;
    }
    touch(m, store);
    return munmap(m, PAGES * 4096);
}

static long forked(int fd)
{
    char *m = mmap(NULL, PAGES * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    pid_t pid;

    if (m == MAP_FAILED) {
        return -1;
    }
    touch(m, 1);
    pid = fork();
    if (pid == 0) {
        touch(m, 1);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    return munmap(m, PAGES * 4096);
}

static void bytes(int fd)
{
    struct iovec v[2] = {{buf, 100}, {buf + 100, 5000}};
    struct stat st;
    int null = open("/dev/null", O_WRONLY);

    COUNT("write", write(fd, buf, 4096));
    COUNT("pwrite", pwrite(fd, buf, 9000, 100));
    COUNT("writev", pwritev(fd, v, 2, 4096));
    COUNT("lseek", lseek(fd, 0, i_ & 1 ? SEEK_END : SEEK_SET));
    COUNT("read", (lseek(fd, 0, SEEK_SET), read(fd, buf, 4096)));
    COUNT("readv", preadv(fd, v, 2, 0));
    COUNT("fstat", fstat(fd, &st));
    COUNT("sendfile", (lseek(fd, 0, SEEK_SET), sendfile(null, fd, NULL, 8192)));
    COUNT("fsync", fsync(fd));
    COUNT("ftruncate", ftruncate(fd, i_ & 1 ? 65536 : 100));
    ftruncate(fd, 65536);
    COUNT("fchmod", fchmod(fd, 0600 | (i_ & 7)));
    COUNT("fcntl F_SETFL", fcntl(fd, F_SETFL, i_ & 1 ? O_NONBLOCK : 0));
    COUNT("dup and close", close(dup(fd)));
    COUNT("map private, read", mapped(fd, PROT_READ, MAP_PRIVATE, 0));
    COUNT("map private, store", mapped(fd, PROT_READ | PROT_WRITE, MAP_PRIVATE, 1));
    close(null);
}

static void shared(int fd)
{
    char *m;

    ftruncate(fd, 65536);
    COUNT("fallocate", fallocate(fd, 0, 0, 65536));
    COUNT("fallocate punch", fallocate(fd, 3, 4096, 8192));
    COUNT("map shared, read", mapped(fd, PROT_READ, MAP_SHARED, 0));
    COUNT("map shared, store", mapped(fd, PROT_READ | PROT_WRITE, MAP_SHARED, 1));
    COUNT("map shared, fork", forked(fd));
    m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    COUNT("write beside a mapping", pwrite(fd, buf, 9000, 100));
    COUNT("ftruncate beside a mapping", (touch(m, 1), ftruncate(fd, 65536)));
    COUNT("punch beside a mapping", (touch(m, 1), fallocate(fd, 3, 4096, 8192)));
    COUNT("msync", msync(m, 65536, MS_SYNC));
    COUNT("madvise MADV_DONTNEED", madvise(m, 65536, MADV_DONTNEED));
    munmap(m, 65536);
}

static void names(void)
{
    struct sockaddr_un sa;
    struct stat st;
    struct statvfs vs;
    char a[64], *raw = buf;
    int list, i;

    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, "sock");
    COUNT("mkdir and rmdir", (mkdir("d", 0755), rmdir("d")));
    mkdir("d", 0755);
    COUNT("create, close, unlink", (close(open("d/n", O_CREAT | O_RDWR | O_EXCL, 0600)), unlink("d/n")));
    COUNT("O_CREAT of a new name", (snprintf(a, sizeof(a), "d/f%d", i_), close(open(a, O_CREAT | O_WRONLY, 0644))));
    COUNT("O_CREAT of a name there", (snprintf(a, sizeof(a), "d/f%d", i_), close(open(a, O_CREAT | O_WRONLY, 0644))));
    COUNT("O_CREAT in a sticky one", close(open("sticky", O_CREAT | O_WRONLY, 0644)));
    COUNT("open to read", close(open("d/f1", O_RDONLY)));
    COUNT("open to write", close(open("d/f1", O_RDWR)));
    COUNT("O_TRUNC", close(open("d/f1", O_RDWR | O_TRUNC)));
    COUNT("O_PATH", close(open("d/f1", O_PATH)));
    COUNT("stat", stat("d/f1", &st));
    COUNT("access", access("d/f1", R_OK));
    COUNT("statvfs", statvfs("d/f1", &vs));
    COUNT("chmod", chmod("d/f1", 0600 | (i_ & 7)));
    COUNT("chown", chown("d/f1", i_ & 1, 0));
    COUNT("utimensat", utimensat(AT_FDCWD, "d/f1", NULL, 0));
    COUNT("truncate", truncate("d/f1", i_));
    COUNT("rename", rename(i_ & 1 ? "d/g1" : "d/f1", i_ & 1 ? "d/f1" : "d/g1"));
    list = open("d", O_RDONLY | O_DIRECTORY);
    COUNT("getdents64", (lseek(list, 0, SEEK_SET), syscall(SYS_getdents64, list, raw, 65536)));
    close(list);
    for (i = 0; i < TIMES; i++) {
        snprintf(a, sizeof(a), "d/f%d", i);
        unlink(a);
    }
    COUNT("bind of a socket", ({
              int s = socket(AF_UNIX, SOCK_STREAM, 0), r = bind(s, (void *)&sa, sizeof(sa));
              close(s);
              unlink("sock");
              r;
          }));
    COUNT("mknod of a FIFO", (mknod("d/p", S_IFIFO | 0600, 0), unlink("d/p")));
    COUNT("mknod of a file", (mknod("d/p", S_IFREG | 0600, 0), unlink("d/p")));
    rmdir("d");
}

static void more_names(void)
{
    char a[64];

    mkdir("d", 0755);
    close(open("d/f", O_CREAT | O_RDWR, 0644));
    COUNT("link and unlink", (link("d/f", "d/h"), unlink("d/h")));
    COUNT("symlink, readlink", (symlink("f", "d/s"), readlink("d/s", a, 60), unlink("d/s")));
    COUNT("mknod of a device", (mknod("d/p", S_IFCHR | 0600, 0x103), unlink("d/p")));
    COUNT("setxattr", setxattr("d/f", "user.a", "b", 1, 0));
    COUNT("O_TMPFILE", close(open("d", O_TMPFILE | O_RDWR, 0600)));
    unlink("d/f");
    rmdir("d");
}

static void one_system(const char *name, const char *at, int memory)
{
    int fd;

    where = name;
    if (chdir(at) != 0) {
        printf("holds: %s: %s\n", at, strerror(errno));
        return;
    }
    names();
    if (memory) {
        more_names();
    }
    fd = open("file", O_CREAT | O_RDWR, 0644);
    bytes(fd);
    if (memory) {
        shared(fd);
    }
    close(fd);
    unlink("file");
}

static void memfds(void)
{
    int fd = memfd_create("m", MFD_ALLOW_SEALING), id;
    char *m;

    where = "memfd";
    bytes(fd);
    shared(fd);
    COUNT("memfd_create and close", close(memfd_create("n", MFD_CLOEXEC | MFD_ALLOW_SEALING)));
    COUNT("F_GET_SEALS", fcntl(fd, F_GET_SEALS));
    COUNT("F_ADD_SEALS", fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK));
    COUNT("a picture", ({
              int p = memfd_create("picture", MFD_CLOEXEC | MFD_ALLOW_SEALING);
              long r = ftruncate(p, 65536) | mapped(p, PROT_READ | PROT_WRITE, MAP_SHARED, 1) |
                       fcntl(p, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE);
              close(p);
              r;
          }));
    close(fd);
    where = "shared";
    COUNT("anonymous, store", mapped(-1, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, 1));
    id = shmget(IPC_PRIVATE, 65536, 0600);
    COUNT("shmat, store, shmdt", (m = shmat(id, NULL, 0), touch(m, 1), shmdt(m)));
    COUNT("shmget and IPC_RMID", shmctl(shmget(IPC_PRIVATE, 65536, 0600), IPC_RMID, NULL));
    shmctl(id, IPC_RMID, NULL);
}

int main(void)
{
    mkdir("/t", 0755);
    mkdir("/g", 0755);
    mkdir("/k", 0755);
    if (mount("t", "/t", "tmpfs", 0, "") != 0 || mount("g", "/g", "debugfs", 0, "") != 0) {
        printf("holds: mounts: %s\n", strerror(errno));
    }
    calls = open("/g/bkl/calls", O_RDWR);
    where = "none";
    COUNT("getppid", getppid());
    mkdir("/t/x", 0755);
    one_system("tmpfs", "/t", 1);
    mkdir("/dev/shm/x", 0755);
    one_system("shm", "/dev/shm", 1);
    memfds();
    one_system("krffs", "/k", 0);
    printf("holds: end, %d failed\n", bad);
    reboot(RB_POWER_OFF);
    return 0;
}
