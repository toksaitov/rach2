/*
 * slowdisk.c: task 6875's disk, a server of the NBD protocol on a Unix socket
 * whose commands take the time a drive would take, so that QEMU's AHCI disk
 * over it can be one that lets a read pass a running write or one that does
 * not.
 *
 *   slowdisk IMAGE SOCKET pass|fifo READ_US READ_MBS WRITE_US WRITE_MBS
 *
 * A read takes READ_US and its bytes at READ_MBS, a write WRITE_US and its
 * bytes at WRITE_MBS, in 10^6 bytes a second. With `pass` up to WAYS reads run
 * at once, beside the one write that runs. With `fifo` the drive runs one
 * command at a time, in the order they came. A flush waits for the writes
 * before it.
 *
 * IMAGE is only read. What is written goes to SOCKET.new, a sparse file that
 * is unlinked at the start, so each run begins from the same disk. Each second
 * a line goes to standard output: the time, the reads, their KiB, the mean and
 * the longest wait of a read before the drive began it, the part of all the
 * reads' waits spent behind a write, then the writes, their KiB and the
 * longest write, times in microseconds. The server ends when QEMU closes the
 * connection.
 */

#define _GNU_SOURCE
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define WAYS  8
#define MOST  256             /* commands held at once */
#define LONG  (32u << 20)     /* the longest command, NBD's own bound */
#define BLOCK 4096u
#define REPLY 0x3e889045565a9ull

struct command {
    int used, type;
    uint64_t handle, off, end; /* `end`: the nanosecond the drive answers */
    uint32_t len;
};

static struct command held[MOST];
static int image, fresh, line, passes;
static uint64_t size;
static unsigned char *written; /* one byte for each block in `fresh` */
static unsigned char *data;
static double read_ns, read_byte, write_ns, write_byte;
static uint64_t way[WAYS], write_free; /* when each is free again */
static struct {
    unsigned long reads, writes;
    uint64_t read_bytes, write_bytes, wait, behind, wait_most, write_most;
} s;

static void die(const char *what)
{
    fprintf(stderr, "slowdisk: %s: %s\n", what, strerror(errno));
    exit(1);
}

static uint64_t now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

/** Read or write all `n` bytes of the connection; 0 at its end. */
static int whole(int out, void *buf, size_t n)
{
    char *p = buf;
    ssize_t k;

    while (n > 0) {
        k = out ? send(line, p, n, MSG_NOSIGNAL) : recv(line, p, n, 0);
        if (k < 0 && errno == EINTR) {
            continue;
        }
        if (k <= 0) {
            return 0;
        }
        p += k;
        n -= (size_t)k;
    }
    return 1;
}

/** Copy between `data` and the disk, each block from the file that has it. */
static void copy(int out, uint64_t off, uint32_t n)
{
    uint32_t at = 0, k;
    uint64_t b;
    unsigned char edge[BLOCK];

    while (at < n) {
        b = (off + at) / BLOCK;
        k = BLOCK - (uint32_t)((off + at) % BLOCK);
        if (k > n - at) {
            k = n - at;
        }
        if (out) {
            if (!written[b] && k < BLOCK) {
                memset(edge, 0, sizeof(edge));
                if (pread(image, edge, BLOCK, (off_t)(b * BLOCK)) < 0 ||
                    pwrite(fresh, edge, BLOCK, (off_t)(b * BLOCK)) != BLOCK) {
                    die("the first copy of a block");
                }
            }
            written[b] = 1;
            /* Whole runs of blocks go in one call. */
            while (at + k < n && n - at - k >= BLOCK) {
                written[(off + at + k) / BLOCK] = 1;
                k += BLOCK;
            }
            if (pwrite(fresh, data + at, k, (off_t)(off + at)) != (ssize_t)k) {
                die("write");
            }
        } else {
            while (at + k < n && written[(off + at + k) / BLOCK] == written[b]) {
                k += n - at - k < BLOCK ? n - at - k : BLOCK;
            }
            if (pread(written[b] ? fresh : image, data + at, k, (off_t)(off + at)) != (ssize_t)k) {
                die("read");
            }
        }
        at += k;
    }
}

/** Say when the drive answers `c`, which came at `t`, and count its wait. */
static void place(struct command *c, uint64_t t)
{
    uint64_t from, wait, behind = 0;
    int i, w = 0;

    if (c->type == 0) {
        if (passes) {
            for (i = 1; i < WAYS; i++) {
                w = way[i] < way[w] ? i : w;
            }
            from = way[w] > t ? way[w] : t;
        } else {
            /* way[0] is the whole drive's; write_free the last write's end. */
            from = way[0] > t ? way[0] : t;
            behind = write_free > t ? write_free - t : 0;
        }
        c->end = from + (uint64_t)(read_ns + read_byte * c->len);
        way[w] = c->end;
        wait = from - t;
        s.reads++;
        s.read_bytes += c->len;
        s.wait += wait;
        s.behind += behind < wait ? behind : wait;
        s.wait_most = wait > s.wait_most ? wait : s.wait_most;
    } else if (c->type == 1) {
        from = passes ? write_free : way[0];
        from = from > t ? from : t;
        c->end = from + (uint64_t)(write_ns + write_byte * c->len);
        write_free = c->end;
        if (!passes) {
            way[0] = c->end;
        }
        s.writes++;
        s.write_bytes += c->len;
        s.write_most = c->end - t > s.write_most ? c->end - t : s.write_most;
    } else {
        c->end = write_free > t ? write_free : t;
    }
}

/** Take one command off the connection; 0 when it has ended. */
static int take(void)
{
    struct {
        uint32_t magic;
        uint16_t flags, type;
        uint64_t handle, off;
        uint32_t len;
    } __attribute__((packed)) q;
    struct command *c = held;
    uint64_t t;

    if (!whole(0, &q, sizeof(q)) || be16toh(q.type) == 2) {
        return 0;
    }
    t = now();
    while (c < held + MOST && c->used) {
        c++;
    }
    if (c == held + MOST || be32toh(q.magic) != 0x25609513u) {
        errno = EPROTO;
        die("a command");
    }
    c->type = be16toh(q.type);
    c->handle = q.handle;
    c->off = be64toh(q.off);
    c->len = be32toh(q.len);
    if (c->type > 3 || (c->type < 2 && (c->len > LONG || c->off + c->len > size))) {
        errno = EINVAL;
        die("a command's range");
    }
    if (c->type == 1) {
        if (!whole(0, data, c->len)) {
            return 0;
        }
        copy(1, c->off, c->len);
    }
    place(c, t);
    c->used = 1;
    return 1;
}

/** Answer every command whose time has come, the earliest first, and set the
 * timer `clock` for the next. */
static int answer(int clock)
{
    struct {
        uint32_t magic, error;
        uint64_t handle;
    } __attribute__((packed)) a = {htobe32(0x67446698u), 0, 0};
    struct itimerspec at;
    struct command *c;
    int i;

    for (;;) {
        c = NULL;
        for (i = 0; i < MOST; i++) {
            if (held[i].used && (!c || held[i].end < c->end)) {
                c = &held[i];
            }
        }
        if (!c || c->end > now()) {
            break;
        }
        a.handle = c->handle;
        if (c->type == 0) {
            copy(0, c->off, c->len);
        }
        if (!whole(1, &a, sizeof(a)) || (c->type == 0 && !whole(1, data, c->len))) {
            return 0;
        }
        c->used = 0;
    }
    memset(&at, 0, sizeof(at));
    if (c) {
        at.it_value.tv_sec = (time_t)(c->end / 1000000000u);
        at.it_value.tv_nsec = (long)(c->end % 1000000000u);
    }
    timerfd_settime(clock, TFD_TIMER_ABSTIME, &at, NULL);
    return 1;
}

/** NBD's handshake, up to the export's size and flags. */
static int greet(void)
{
    struct {
        uint64_t magic, option;
        uint16_t flags;
    } __attribute__((packed)) hello = {htobe64(0x4e42444d41474943ull), htobe64(0x49484156454f5054ull), htobe16(3)};
    struct {
        uint64_t magic;
        uint32_t option, len;
    } __attribute__((packed)) o;
    struct {
        uint64_t magic;
        uint32_t option, type, len;
    } __attribute__((packed)) r;
    struct {
        uint16_t type;
        uint64_t size;
        uint16_t flags;
    } __attribute__((packed)) info = {0, htobe64(size), htobe16(1 | 4)};
    uint32_t flags, option;

    if (!whole(1, &hello, sizeof(hello)) || !whole(0, &flags, 4)) {
        return 0;
    }
    for (;;) {
        if (!whole(0, &o, sizeof(o)) || be32toh(o.len) > LONG || !whole(0, data, be32toh(o.len))) {
            return 0;
        }
        option = be32toh(o.option);
        r.magic = htobe64(REPLY);
        r.option = o.option;
        r.len = 0;
        if (option == 6 || option == 7) { /* INFO, GO */
            r.type = htobe32(3);
            r.len = htobe32(sizeof(info));
            if (!whole(1, &r, sizeof(r)) || !whole(1, &info, sizeof(info))) {
                return 0;
            }
            r.type = htobe32(1);
            r.len = 0;
        } else {
            r.type = htobe32(option == 2 ? 1u : 0x80000001u);
        }
        if (!whole(1, &r, sizeof(r)) || option == 2) {
            return 0;
        }
        if (option == 7) {
            return 1;
        }
    }
}

int main(int argc, char **argv)
{
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    struct pollfd p[2];
    struct stat st;
    char name[sizeof(a.sun_path) + 8];
    uint64_t second, ticks;
    int door;

    if (argc != 8 || (strcmp(argv[3], "pass") != 0 && strcmp(argv[3], "fifo") != 0) ||
        strlen(argv[2]) >= sizeof(a.sun_path)) {
        fprintf(stderr, "usage: slowdisk IMAGE SOCKET pass|fifo READ_US READ_MBS WRITE_US WRITE_MBS\n");
        return 2;
    }
    passes = argv[3][0] == 'p';
    read_ns = atof(argv[4]) * 1e3;
    read_byte = 1e3 / atof(argv[5]);
    write_ns = atof(argv[6]) * 1e3;
    write_byte = 1e3 / atof(argv[7]);
    snprintf(name, sizeof(name), "%s.new", argv[2]);
    image = open(argv[1], O_RDONLY);
    fresh = open(name, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (image < 0 || fresh < 0 || fstat(image, &st) != 0) {
        die(argv[1]);
    }
    unlink(name);
    size = (uint64_t)st.st_size;
    written = calloc(size / BLOCK + 1, 1);
    data = malloc(LONG);
    if (!written || !data || ftruncate(fresh, st.st_size) != 0) {
        die("memory");
    }
    strcpy(a.sun_path, argv[2]);
    unlink(argv[2]);
    door = socket(AF_UNIX, SOCK_STREAM, 0);
    if (door < 0 || bind(door, (struct sockaddr *)&a, sizeof(a)) != 0 || listen(door, 1) != 0) {
        die(argv[2]);
    }
    line = accept(door, NULL, NULL);
    unlink(argv[2]);
    if (line < 0 || !greet()) {
        die("the greeting");
    }
    p[0].fd = line;
    p[1].fd = timerfd_create(CLOCK_MONOTONIC, 0);
    p[0].events = p[1].events = POLLIN;
    second = now() + 1000000000u;
    while (answer(p[1].fd)) {
        if (poll(p, 2, 1000) < 0 && errno != EINTR) {
            die("poll");
        }
        if (p[1].revents && read(p[1].fd, &ticks, sizeof(ticks)) < 0) {
            die("the timer");
        }
        if (p[0].revents && !take()) {
            break;
        }
        if (now() >= second) {
            printf("%ld reads %lu %lu wait %lu most %lu behind %lu writes %lu %lu most %lu\n", (long)time(NULL),
                   s.reads, (unsigned long)(s.read_bytes >> 10),
                   (unsigned long)(s.reads ? s.wait / s.reads / 1000u : 0), (unsigned long)(s.wait_most / 1000u),
                   (unsigned long)(s.behind / 1000u), s.writes, (unsigned long)(s.write_bytes >> 10),
                   (unsigned long)(s.write_most / 1000u));
            fflush(stdout);
            memset(&s, 0, sizeof(s));
            second = now() + 1000000000u;
        }
    }
    return 0;
}
