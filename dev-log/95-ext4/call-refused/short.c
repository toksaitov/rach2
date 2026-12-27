/* short.c: the init of a guest in which a call that moves the bytes of a file
 * finds no frame free after it has moved some, on each file system, and what it
 * returns. It needs a kernel whose /dev/framefail (rach2.framefail) refuses a
 * run of requests as a shortage does, of which short.patch makes one: a count of
 * K + 12 there lets K requests pass and refuses the next 12.
 *
 * Each call asks for LARGE bytes. It is told apart what moved them all, what
 * moved fewer though the disk has room and the file the bytes, and what failed;
 * the bytes themselves are compared each time.
 *
 * /dev/disk0 is ext4, /dev/disk1 FAT32, /dev/disk2 exFAT; the root is KRFFS, and a
 * child serves one file by FUSE, cached, written back or direct. The
 * word short.place=NAME of the kernel's command line keeps to one of them, so
 * that each has a guest of its own. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/io_uring.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define LARGE (256 << 10)
#define RUN   12

enum { READ, READV, PREADV2, RINGREAD, SENDFILE, SPLICE, COPY, WRITE, WRITEV, APPEND, RINGWRITE, KINDS };
static const char *names[KINDS] = { "read",   "readv",           "preadv2", "ring read", "sendfile", "splice",
                                    "copy_file_range", "write", "writev",  "append",    "ring write" };
static char out[LARGE], in[LARGE];
static int arm_fd, ring;
static struct io_uring_params params;
static char *queues;
static struct io_uring_sqe *sqes;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void arm(int count)
{
    char text[16];
    int n = snprintf(text, sizeof(text), "%d", count);

    if (write(arm_fd, text, (size_t)n) != n) {
        perror("SHORT framefail");
    }
}

static void ring_open(void)
{
    size_t size;

    ring = (int)syscall(SYS_io_uring_setup, 4, &params);
    size = params.cq_off.cqes + params.cq_entries * sizeof(struct io_uring_cqe);
    queues = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQ_RING);
    sqes = mmap(NULL, params.sq_entries * sizeof(*sqes), PROT_READ | PROT_WRITE, MAP_SHARED, ring, IORING_OFF_SQES);
    if (ring < 0 || queues == MAP_FAILED || sqes == MAP_FAILED) {
        perror("SHORT ring");
    }
}

/* One request of the ring and its result. */
static long ring_one(int op, int fd, char *p, unsigned long long at)
{
    unsigned *tail = (unsigned *)(queues + params.sq_off.tail), *head = (unsigned *)(queues + params.cq_off.head);
    unsigned slot = *tail & (params.sq_entries - 1);
    struct io_uring_cqe *cqe;

    memset(&sqes[slot], 0, sizeof(sqes[slot]));
    sqes[slot].opcode = (unsigned char)op;
    sqes[slot].fd = fd;
    sqes[slot].addr = (unsigned long)p;
    sqes[slot].len = LARGE;
    sqes[slot].off = at;
    ((unsigned *)(queues + params.sq_off.array))[slot] = slot;
    __atomic_store_n(tail, *tail + 1, __ATOMIC_RELEASE);
    if (syscall(SYS_io_uring_enter, ring, 1, 1, IORING_ENTER_GETEVENTS, NULL, 0) < 0) {
        return -1;
    }
    cqe = (struct io_uring_cqe *)(queues + params.cq_off.cqes) + (*head & (params.cq_entries - 1));
    errno = cqe->res < 0 ? -cqe->res : 0;
    __atomic_store_n(head, *head + 1, __ATOMIC_RELEASE);
    return cqe->res < 0 ? -1 : cqe->res;
}

/* The call `kind` between the file `fd` and memory or `to`, armed by the
 * caller. */
static long call(int kind, int fd, int to, int hole[2])
{
    char *p = kind < WRITE ? in : out;
    struct iovec v[3] = { { p, 100000 }, { p + 100000, 7 }, { p + 100007, LARGE - 100007 } };
    off_t at = 0;
    loff_t from = 0, into = 0;

    switch (kind) {
    case READ:
        return read(fd, in, LARGE);
    case READV:
        return readv(fd, v, 3);
    case PREADV2:
        return preadv2(fd, v, 3, 0, 0);
    case RINGREAD:
        return ring_one(IORING_OP_READ, fd, in, 0);
    case SENDFILE:
        return sendfile(to, fd, &at, LARGE);
    case SPLICE:
        return splice(fd, &from, hole[1], NULL, LARGE, 0);
    case COPY:
        return copy_file_range(fd, &from, to, &into, LARGE, 0);
    case WRITEV:
        return writev(fd, v, 3);
    case RINGWRITE:
        return ring_one(IORING_OP_WRITE, fd, out, 0);
    default:
        return write(fd, out, LARGE);
    }
}

/* The server of a FUSE file system of one file, "file", 64 KiB a request. Its own
 * calls may be refused memory too, and are made again. */
static void serve(int dev, unsigned flags, unsigned open_flags)
{
    static char bytes[LARGE], request[(64 << 10) + 4096], reply[(64 << 10) + 4096];
    struct fuse_in_header *in = (struct fuse_in_header *)request;
    struct fuse_out_header *head = (struct fuse_out_header *)reply;
    void *body = request + sizeof(*in), *answer = reply + sizeof(*head);
    static unsigned long long size;

    for (;;) {
        struct fuse_attr attr = { .ino = in->nodeid, .mode = in->nodeid == 1 ? 040755 : 0100644, .nlink = 1, .blksize = 4096 };
        ssize_t n = read(dev, request, sizeof(request));
        size_t len = 0;
        int error = 0;

        if (n < 0) {
            if (errno == ENODEV) {
                _exit(0);
            }
            continue;
        }
        memset(answer, 0, 256);
        attr.ino = in->nodeid;
        attr.mode = in->nodeid == 1 ? 040755 : 0100644;
        switch (in->opcode) {
        case FUSE_INIT: {
            struct fuse_init_out *o = answer;

            o->major = 7;
            o->minor = 31;
            o->max_readahead = 64 << 10;
            o->flags = ((struct fuse_init_in *)body)->flags & flags;
            o->max_write = 64 << 10;
            o->max_pages = 16;
            len = sizeof(*o);
            break;
        }
        case FUSE_LOOKUP: {
            struct fuse_entry_out *o = answer;

            if (strcmp(body, "file") != 0) {
                error = -ENOENT;
                break;
            }
            attr.ino = 2;
            attr.mode = 0100644;
            attr.size = size;
            o->nodeid = 2;
            o->attr = attr;
            len = sizeof(*o);
            break;
        }
        case FUSE_SETATTR:
            if (((struct fuse_setattr_in *)body)->valid & FATTR_SIZE) {
                size = ((struct fuse_setattr_in *)body)->size;
            } /* fall through */
        case FUSE_GETATTR:
            attr.size = in->nodeid == 2 ? size : 0;
            ((struct fuse_attr_out *)answer)->attr = attr;
            len = sizeof(struct fuse_attr_out);
            break;
        case FUSE_OPEN:
            ((struct fuse_open_out *)answer)->open_flags = open_flags; /* fall through */
        case FUSE_OPENDIR:
            len = sizeof(struct fuse_open_out);
            break;
        case FUSE_READ: {
            struct fuse_read_in *q = body;

            len = q->offset >= size ? 0 : size - q->offset < q->size ? size - q->offset : q->size;
            memcpy(answer, bytes + q->offset, len);
            break;
        }
        case FUSE_WRITE: {
            struct fuse_write_in *q = body;

            memcpy(bytes + q->offset, (char *)body + sizeof(*q), q->size);
            size = q->offset + q->size > size ? q->offset + q->size : size;
            ((struct fuse_write_out *)answer)->size = q->size;
            len = sizeof(struct fuse_write_out);
            break;
        }
        case FUSE_FLUSH:
        case FUSE_FSYNC:
        case FUSE_RELEASE:
        case FUSE_RELEASEDIR:
            break;
        case FUSE_FORGET:
        case FUSE_BATCH_FORGET:
        case FUSE_INTERRUPT:
            continue;
        default:
            error = -ENOSYS;
        }
        head->len = sizeof(*head) + len;
        head->error = error;
        head->unique = in->unique;
        while (write(dev, reply, head->len) < 0 && errno == ENOMEM) {
        }
    }
}

/* Mount the served file system on `dir`. */
static void served(const char *dir, unsigned flags, unsigned open_flags)
{
    char options[96];
    int dev = open("/dev/fuse", O_RDWR);

    if (fork() == 0) {
        close(arm_fd);
        serve(dev, flags, open_flags);
    }
    mkdir(dir, 0755);
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", dev);
    if (mount("short", dir, "fuse", 0, options) != 0) {
        perror("SHORT fuse");
    }
    close(dev);
}

static void place(const char *dir, const char *name)
{
    static const int passed[] = { 0, 1, 2, 3, 4, 5, 6, 8, 10, 13, 17, 22, 29, 38, 50, 64 };
    static int round;
    char path[64], copy[64];
    int kind, k, i, fd, to, hole[2], moved, less, failed, wrong, error;
    long n, least;
    double t, worst;

    snprintf(path, sizeof(path), "%s/file", dir);
    snprintf(copy, sizeof(copy), "/shm/copy");
    for (kind = 0; kind < KINDS; kind++) {
        moved = less = failed = wrong = error = 0;
        least = LARGE;
        worst = 0;
        for (k = 0; k < (int)(sizeof(passed) / sizeof(passed[0])); k++) {
            round++;
            for (i = 0; i < LARGE; i++) {
                out[i] = (char)(i * 7 + (i >> 9) + round);
            }
            fd = open(path, O_RDWR | O_CREAT | (kind == APPEND ? O_APPEND | O_TRUNC : kind < WRITE ? 0 : O_TRUNC), 0644);
            to = open(copy, O_RDWR | O_CREAT | O_TRUNC, 0644);
            if (fd < 0 || to < 0 || pipe2(hole, O_NONBLOCK) != 0) {
                perror("SHORT open");
                return;
            }
            fcntl(hole[1], F_SETPIPE_SZ, LARGE * 2);
            if (kind < WRITE) {
                if (pwrite(fd, out, LARGE, 0) != LARGE) {
                    perror("SHORT the file");
                }
            }
            fsync(fd);
            posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED); /* so that the read brings them in */
            if (kind < WRITE) {
                close(fd); /* an open drops the pages of FUSE, a new mount FAT's buffers */
                if ((dir[1] == 'v' || dir[1] == 'x') &&
                    (umount(dir) != 0 || mount(dir[1] == 'v' ? "/dev/disk1" : "/dev/disk2", dir,
                                               dir[1] == 'v' ? "vfat" : "exfat", 0, NULL) != 0)) {
                    perror("SHORT a new mount");
                }
                fd = open(path, O_RDWR);
            }
            memset(in, 0, sizeof(in));
            lseek(fd, 0, SEEK_SET);
            t = now();
            arm(passed[k] + RUN);
            n = call(kind, fd, to, hole);
            i = errno;
            arm(0);
            t = now() - t;
            worst = t > worst ? t : worst;
            moved += n == LARGE;
            less += n >= 0 && n < LARGE;
            failed += n < 0;
            error = n < 0 ? i : error;
            least = n >= 0 && n < least ? n : least;
            if (n > 0) { /* the bytes, from where they went */
                if (kind >= SENDFILE && kind != SPLICE) {
                    memset(in, 0, sizeof(in));
                    if (pread(kind < WRITE ? to : fd, in, LARGE, 0) != n) {
                        wrong++;
                    }
                } else if (kind == SPLICE) {
                    (void)!read(hole[0], in, LARGE);
                }
                wrong += memcmp(in, out, (size_t)n) != 0;
            }
            close(fd);
            close(to);
            close(hole[0]);
            close(hole[1]);
        }
        printf("SHORT %s, %s: %d whole, %d short, %d failed, %d wrong", name, names[kind], moved, less, failed, wrong);
        if (less) {
            printf(", the least %ld", least);
        }
        printf("%s%s, longest %.2f s\n", failed ? ", " : "", failed ? strerror(error) : "", worst);
        fflush(stdout);
    }
    unlink(path);
}

int main(void)
{
    static const char *dirs[] = { "/proc", "/shm", "/d", "/v", "/x", "/o" };
    static const char *places[][2] = { { "/d", "ext4" },    { "/v", "FAT32" },  { "/x", "exFAT" },
                                       { "/tmp", "KRFFS" }, { "/shm", "tmpfs" }, { "/o", "overlay" },
                                       { "/f", "fuse-cached" }, { "/b", "fuse-back" }, { "/i", "fuse-direct" } };
    char line[512] = "";
    const char *only;
    int i, fd;

    for (i = 0; i < 6; i++) {
        mkdir(dirs[i], 0755);
    }
    mount("proc", "/proc", "proc", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    (void)!read(fd, line, sizeof(line) - 1);
    close(fd);
    only = strstr(line, "short.place=");
    arm_fd = open("/dev/framefail", O_WRONLY);
    if (arm_fd < 0) {
        perror("SHORT framefail");
    }
    ring_open();
    if (mount("tmpfs", "/shm", "tmpfs", 0, NULL) != 0 || mount("/dev/disk0", "/d", "ext4", 0, NULL) != 0 ||
        mount("/dev/disk1", "/v", "vfat", 0, NULL) != 0 || mount("/dev/disk2", "/x", "exfat", 0, NULL) != 0) {
        perror("SHORT mounts");
    }
    mkdir("/d/low", 0755);
    mkdir("/d/up", 0755);
    mkdir("/d/work", 0755);
    if (mount("overlay", "/o", "overlay", 0, "lowerdir=/d/low,upperdir=/d/up,workdir=/d/work") != 0) {
        perror("SHORT overlay");
    }
    served("/f", FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_MAX_PAGES, 0);
    served("/b", FUSE_ASYNC_READ | FUSE_BIG_WRITES | FUSE_MAX_PAGES | FUSE_WRITEBACK_CACHE, 0);
    served("/i", FUSE_BIG_WRITES | FUSE_MAX_PAGES, FOPEN_DIRECT_IO);
    for (i = 0; i < 9; i++) {
        if (!only || strncmp(only + 12, places[i][1], strlen(places[i][1])) == 0) {
            place(places[i][0], places[i][1]);
        }
    }
    printf("SHORT end\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
