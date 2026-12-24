/*
 * load: many processes that make, write, map, move and remove files in memory
 * at once, for the lock checker, a crash and a leak.
 *
 * Run as init of a guest. Each process works on names it shares with the
 * others in a tmpfs mounted at /tmp and in /dev/shm, and on memfds of its own,
 * whose pages must have what it wrote. At the end every name is removed, and
 * the pages and inodes the mounts then give free must be those they gave at the
 * beginning. Prints a line of counts and powers off.
 */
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
#include <sys/syscall.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKERS 12
#define NAMES   12
#define SECONDS 12

struct counts {
    volatile unsigned rounds, bad;
};
static struct counts *seen;
static unsigned seed;

static unsigned pick(unsigned n)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 16) % n;
}

static void fault(const char *what, long a, long b)
{
    __sync_fetch_and_add(&seen->bad, 1);
    printf("load: FAULT %s: %ld %ld: %s\n", what, a, b, strerror(errno));
}

/* A memfd: written, mapped shared and private, grown, cut, punched, sealed. */
static void one_memfd(int id)
{
    int fd = memfd_create("load", MFD_CLOEXEC | MFD_ALLOW_SEALING), i;
    unsigned pages = 1 + pick(40);
    unsigned char *m, *p, b[64];
    struct stat st;

    if (fd < 0) {
        fault("memfd_create", errno, 0);
        return;
    }
    if (ftruncate(fd, pages * 4096L) != 0) {
        fault("ftruncate", errno, 0);
    }
    m = mmap(NULL, pages * 4096L, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED) {
        fault("mmap", errno, 0);
        close(fd);
        return;
    }
    for (i = 0; i < (int)pages; i++) {
        m[i * 4096] = (unsigned char)(id + i);
    }
    memset(b, id, sizeof(b));
    if (pwrite(fd, b, sizeof(b), 4096 - 32) != sizeof(b) ||
        pread(fd, b, sizeof(b), 4096 - 32) != sizeof(b) || b[0] != id || b[63] != id) {
        fault("pwrite and pread", b[0], b[63]);
    }
    for (i = 2; i < (int)pages; i++) {
        if (m[i * 4096] != (unsigned char)(id + i)) {
            fault("a page of the mapping", i, m[i * 4096]);
        }
    }
    if (pages > 3) {
        if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 2 * 4096, 4096) != 0 ||
            m[2 * 4096] != 0) {
            fault("a hole", errno, m[2 * 4096]);
        }
    }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE) != -1 || errno != EBUSY) {
        fault("a seal beside a mapping", errno, 0);
    }
    if (pick(4) == 0) {
        pid_t child = fork();

        if (child == 0) {
            m[0] = 77;
            _exit(m[0] == 77 ? 0 : 1);
        }
        if (child > 0) {
            waitpid(child, &i, 0);
            if (m[0] != 77) {
                fault("a child's store", m[0], i);
            }
        }
    }
    p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (p != MAP_FAILED) {
        p[1] = 1;
        munmap(p, 4096);
    }
    munmap(m, pages * 4096L);
    if (ftruncate(fd, 100) != 0 || ftruncate(fd, 8192) != 0 || fstat(fd, &st) != 0 ||
        st.st_size != 8192 || pread(fd, b, 1, 200) != 1 || b[0] != 0) {
        fault("a cut and a growth", st.st_size, b[0]);
    }
    if (fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK) != 0 || write(fd, b, 1) != -1 ||
        errno != EPERM) {
        fault("a write after the seal", errno, 0);
    }
    close(fd);
}

/* A step on a name the workers share: every error a race may give is taken. */
static void one_name(const char *dir, int id)
{
    char a[64], b[64], text[300];
    struct stat st;
    int fd, n;

    snprintf(a, sizeof(a), "%s/d%u/n%u", dir, pick(3), pick(NAMES));
    snprintf(b, sizeof(b), "%s/d%u/n%u", dir, pick(3), pick(NAMES));
    switch (pick(12)) {
    case 0:
    case 1:
        fd = open(a, O_RDWR | O_CREAT | O_NONBLOCK | (pick(2) ? O_EXCL : 0), 0600);
        if (fd >= 0) {
            memset(text, id, sizeof(text));
            n = write(fd, text, sizeof(text));
            if (n != sizeof(text) && errno != EAGAIN) {
                fault("a write", n, errno);
            }
            if (pick(2) && ftruncate(fd, pick(9000)) != 0 && errno != EINVAL) { /* a FIFO's */
                fault("a truncation", errno, 0);
            }
            close(fd);
        } else if (errno != EEXIST && errno != EISDIR && errno != ENXIO && errno != ENOENT &&
                   errno != EACCES) { /* a device's on /dev/shm */
            fault("an open", errno, 0);
        }
        break;
    case 2:
        fd = open(a, O_RDONLY | O_NONBLOCK);
        if (fd >= 0) {
            if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                unsigned char *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);

                if (m != MAP_FAILED) {
                    munmap(m, 4096);
                }
            }
            (void)read(fd, text, sizeof(text));
            close(fd);
        }
        break;
    case 3:
    case 4:
        unlink(a);
        break;
    case 5:
        mkdir(a, 0755);
        break;
    case 6:
        rmdir(a);
        break;
    case 7:
        rename(a, b);
        break;
    case 8:
        syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2 /* RENAME_EXCHANGE */);
        break;
    case 9:
        link(a, b);
        break;
    case 10:
        mknod(a, pick(2) ? S_IFIFO | 0600 : S_IFCHR | 0600, 0);
        break;
    default:
        symlink("nowhere", a);
        (void)readlink(a, text, sizeof(text));
        break;
    }
}

/* A directory moved below others while its path is asked for. */
static void one_tree(const char *dir, int id)
{
    char a[64], b[96], link[64], path[256];
    int fd, n;

    snprintf(a, sizeof(a), "%s/t%d", dir, id);
    snprintf(b, sizeof(b), "%s/d%u/t%d", dir, pick(3), id);
    if (mkdir(a, 0755) != 0) {
        fault("mkdir of a tree", errno, 0);
        return;
    }
    fd = open(a, O_RDONLY | O_DIRECTORY);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = rename(a, b);
    if (n == 0) {
        n = readlink(link, path, sizeof(path) - 1);
    }
    path[n > 0 ? n : 0] = 0;
    if (strcmp(path, b) != 0) {
        fault("the path of a moved directory", errno, n);
    }
    if (rmdir(b) != 0) {
        fault("the end of a tree", errno, 0);
    }
    close(fd);
}

static void work(int id, time_t end)
{
    char list[16384];
    const char *dir;
    int fd;

    seed = (unsigned)id * 7919u + 1u;
    while (time(NULL) < end) {
        dir = pick(2) ? "/tmp" : "/dev/shm";
        one_name(dir, id);
        one_name(dir, id);
        one_name(dir, id);
        one_memfd(id);
        if (pick(4) == 0) {
            one_tree(dir, id);
        }
        if (pick(8) == 0) {
            snprintf(list, sizeof(list), "%s/d%u", dir, pick(3));
            fd = open(list, O_RDONLY | O_DIRECTORY);
            if (fd >= 0) {
                while (syscall(SYS_getdents64, fd, list, sizeof(list)) > 0) {
                }
                close(fd);
            }
        }
        __sync_fetch_and_add(&seen->rounds, 1);
    }
    _exit(0);
}

static void names(const char *dir, int make)
{
    char a[64];
    int d, n;

    for (d = 0; d < 3; d++) {
        for (n = 0; n < NAMES && !make; n++) {
            snprintf(a, sizeof(a), "%s/d%d/n%d", dir, d, n);
            if (unlink(a) != 0) {
                rmdir(a);
            }
        }
        snprintf(a, sizeof(a), "%s/d%d/nowhere", dir, d); /* made through a link */
        unlink(a);
        snprintf(a, sizeof(a), "%s/d%d", dir, d);
        if ((make ? mkdir(a, 0755) : rmdir(a)) != 0) {
            fault("a directory of names", d, make);
        }
    }
}

static long shmem_kb(void)
{
    static char text[8192];
    int fd = open("/proc/meminfo", O_RDONLY);
    long n = read(fd, text, sizeof(text) - 1);
    char *at;

    close(fd);
    text[n > 0 ? n : 0] = 0;
    at = strstr(text, "Shmem:");
    return at ? atol(at + 6) : -1;
}

int main(void)
{
    static const char *const dirs[2] = {"/tmp", "/dev/shm"};
    struct statvfs was[2], now[2];
    time_t end;
    long kb;
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    seen = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("tmpfs", "/tmp", "tmpfs", 0, "size=64m") != 0) {
        printf("load: mount: %s\n", strerror(errno));
    }
    seen->rounds = 0; /* its page counts too */
    kb = shmem_kb();
    for (i = 0; i < 2; i++) {
        statvfs(dirs[i], &was[i]);
        names(dirs[i], 1);
    }
    end = time(NULL) + SECONDS;
    for (i = 0; i < WORKERS; i++) {
        if (fork() == 0) {
            work(i + 1, end);
        }
    }
    while (wait(&i) > 0) {
        if (i != 0) {
            fault("a worker's end", i, 0);
        }
    }
    for (i = 0; i < 2; i++) {
        names(dirs[i], 0);
        statvfs(dirs[i], &now[i]);
        if (now[i].f_bfree != was[i].f_bfree || now[i].f_ffree != was[i].f_ffree) {
            fault(dirs[i], (long)(was[i].f_bfree - now[i].f_bfree),
                  (long)(was[i].f_ffree - now[i].f_ffree));
        }
    }
    if (shmem_kb() != kb) {
        fault("Shmem", kb, shmem_kb());
    }
    printf("load: %u rounds, %u faults\n", seen->rounds, seen->bad);
    if (umount("/tmp") != 0) {
        printf("load: umount: %s\n", strerror(errno));
    }
    printf("load: done\n");
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
