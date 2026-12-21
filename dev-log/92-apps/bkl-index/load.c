/* Exercise the attachment count, maps and synthetic directory listing
 * under an indexing load. Run in a disposable musl guest as root. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define NCHILD 48
#define NTHREAD 32
#define NMAP 2048
#define NMOUNT 4096
#define NREAD 8

static int ready[2], finish[2], segment, mode;
static char *shared;

/** End the guest's load on a failed operation. */
static void fail(const char *what)
{
    perror(what);
    exit(1);
}

/** Keep a thread in the process list until the parent closes the pipe. */
static void *hold(void *arg)
{
    char ch;

    (void)arg;
    if (read(finish[0], &ch, 1) != 0) {
        fail("hold");
    }
    return NULL;
}

/** Make threads sharing the inherited mappings, and wait for the parent. */
static void child(void)
{
    pthread_t t[NTHREAD];
    int i;

    close(ready[0]);
    close(finish[1]);
    for (i = 0; i < NTHREAD; i++) {
        if (pthread_create(&t[i], NULL, hold, NULL) != 0) {
            fail("pthread_create");
        }
    }
    if (write(ready[1], "r", 1) != 1) {
        fail("ready");
    }
    for (i = 0; i < NTHREAD; i++) {
        if (pthread_join(t[i], NULL) != 0) {
            fail("pthread_join");
        }
    }
    _exit(0);
}

/** Read a small file, check its stat, and walk a virtual directory or
 * count the shared segment's attachments, depending on the phase. */
static void *indexer(void *arg)
{
    int i;
    char buf[4096];
    struct stat st;

    (void)arg;
    for (i = 0; i < NREAD; i++) {
        int fd = open("/bin/busybox", O_RDONLY);

        if (fd < 0 || fstat(fd, &st) != 0 || read(fd, buf, 64) != 64 || close(fd) != 0) {
            fail("read and stat");
        }
        if (mode == 0) {
            struct shmid_ds ds;

            if (shmctl(segment, IPC_STAT, &ds) != 0) {
                fail("shmctl");
            }
            if (ds.shm_nattch != NCHILD + 1) {
                fprintf(stderr, "attachments: %lu\n", (unsigned long)ds.shm_nattch);
                exit(1);
            }
        } else if (mode == 1) {
            ssize_t n;
            unsigned long bytes = 0;

            fd = open("/proc/self/maps", O_RDONLY);
            if (fd < 0) {
                fail("open maps");
            }
            while ((n = read(fd, buf, sizeof(buf))) > 0) {
                bytes += (unsigned long)n;
            }
            if (n < 0 || bytes < NMAP * 40 || close(fd) != 0) {
                fail("read maps");
            }
        } else if (mode == 2) {
            DIR *d = opendir("/dev");
            int count = 0;

            if (!d) {
                fail("opendir");
            }
            errno = 0;
            while (readdir(d)) {
                count++;
            }
            if (errno || count < 8 || closedir(d) != 0) {
                fail("readdir");
            }
        } else {
            struct iovec local, remote;
            size_t len = 4u * 1024u * 1024u;

            local.iov_base = calloc(1, len);
            remote.iov_base = calloc(1, len);
            local.iov_len = remote.iov_len = len;
            if (!local.iov_base || !remote.iov_base) {
                fail("copy buffers");
            }
            ((char *)remote.iov_base)[len - 1] = 7;
            if (process_vm_readv(getpid(), &local, 1, &remote, 1, 0) != (ssize_t)len ||
                ((char *)local.iov_base)[len - 1] != 7) {
                fail("process_vm_readv");
            }
            free(remote.iov_base);
            free(local.iov_base);
        }
    }
    return NULL;
}

/** Clear the lock trace, run one phase, and print the trace and counters. */
static void phase(int kind)
{
    pthread_t t[4];
    int i;

    mode = kind;
    printf("phase %d\n", mode);
    fflush(stdout);
    if (system("grep '^bkl_hold_max_us ' /proc/stat; "
               "echo 0 > /sys/kernel/debug/bkl/long; echo 0 > /sys/kernel/debug/bkl/calls") != 0) {
        fail("clear trace");
    }
    for (i = 0; i < 4; i++) {
        if (pthread_create(&t[i], NULL, indexer, NULL) != 0) {
            fail("index pthread_create");
        }
    }
    for (i = 0; i < 4; i++) {
        if (pthread_join(t[i], NULL) != 0) {
            fail("index pthread_join");
        }
    }
    if (system("cat /sys/kernel/debug/bkl/long; cat /sys/kernel/debug/bkl/calls; "
               "grep '^bkl_hold_max_us ' /proc/stat") != 0) {
        fail("read trace");
    }
    puts("phase complete");
    fflush(stdout);
}

/** Fill the mount table and make many regions in every child. The guest
 * is powered off after this program, losing the scratch tmpfs mounts. */
int main(void)
{
    char path[80], ch;
    char *space;
    int fd, i, status;
    pid_t p;

    if (mkdir("/tmp/bkl-index", 0700) != 0 ||
        mount("tmpfs", "/tmp/bkl-index", "tmpfs", 0, NULL) != 0 ||
        mkdir("/tmp/bkl-index/source", 0700) != 0) {
        fail("mount scratch");
    }
    for (i = 0; i < NMOUNT; i++) {
        snprintf(path, sizeof(path), "/tmp/bkl-index/d%d", i);
        if (mkdir(path, 0700) != 0 || mount("/tmp/bkl-index/source", path, NULL, MS_BIND, NULL) != 0) {
            fail("bind mount");
        }
    }
    puts("mounts ready");
    fflush(stdout);
    fd = open("/bin/busybox", O_RDONLY);
    space = mmap(NULL, NMAP * 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (fd < 0 || space == MAP_FAILED) {
        fail("reserve mappings");
    }
    for (i = 0; i < NMAP; i++) {
        if (mmap(space + i * 8192, 4096, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0) == MAP_FAILED) {
            fail("map file");
        }
    }
    close(fd);
    segment = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
    if (segment < 0 || (shared = shmat(segment, NULL, 0)) == (void *)-1 ||
        pipe(ready) != 0 || pipe(finish) != 0) {
        fail("setup shared memory");
    }
    *shared = 1;
    for (i = 0; i < NCHILD; i++) {
        p = fork();
        if (p < 0) {
            fail("fork");
        }
        if (p == 0) {
            child();
        }
        if (read(ready[0], &ch, 1) != 1) {
            fail("child ready");
        }
    }
    puts("children ready");
    fflush(stdout);
    phase(0);
    phase(1);
    phase(2);
    phase(3);
    close(finish[1]);
    close(finish[0]);
    for (i = 0; i < NCHILD; i++) {
        if (wait(&status) <= 0 || status != 0) {
            fail("wait");
        }
    }
    if (shmdt(shared) != 0 || shmctl(segment, IPC_RMID, NULL) != 0) {
        fail("detach and remove");
    }
    puts("BKL INDEX OK");
    return 0;
}
