/**
 * closeheldmusl: check that a close by one thread ends the file at once,
 * whatever number another thread's call has given back, and that a call keeps
 * the file it uses when its number is closed and given to another
 * (rach2/sys/fs/fd.c).
 *
 * Threads of one process share its descriptors. A call that opens something
 * first reserves a number, and gives it back when it fails or begins again.
 * If the kernel then still took the number for held by that call, the next
 * thread to get it would close its file and find it open. The rows make such
 * calls from CALLERS threads, CALLED of them at least, while the main thread
 * CLOSES times or more writes a file, closes it and executes it. The text is
 * no program, so execve must answer ENOEXEC; ETXTBSY says that the file is
 * still open for writing:
 *
 *     relative    new files opened by a name in the working directory
 *     absolute    new files opened by their whole path
 *     missing     opens of files that are not there
 *     pipe        pipe with an address that cannot be written
 *     socketpair  socketpair with such an address
 *     range       close_range of many removed files, whose first number is
 *                 free while the call frees the blocks of the rest
 *     marked      close_range with CLOSE_RANGE_CLOEXEC of every number, whose
 *                 mark must not take the place of the close's own
 *
 * The other rows ask that a call in progress keeps its file:
 *
 *     blocked     a thread sleeps in a read of a pipe whose number is closed
 *                 and given to a file; it must read what the pipe then gets
 *     reused      two threads read and write by one number, which the main
 *                 thread closes and opens again on one of two files in turn;
 *                 each read must be all of one file or EBADF, and each write
 *                 all in one file
 *
 * Usage: closeheldmusl [dir=PATH]
 *
 * The files are in a directory of PATH, or of /, made for the run and removed
 * at its end. Prints a line for each row, then CLOSEHELDMUSL OK, and exits 0,
 * or CLOSEHELDMUSL FAIL and exits 1.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define CALLERS       3u
#define CLOSES        2000u /* the main thread's closes in a row, at least */
#define CALLED        200u  /* the callers' calls in it, at least */
#define REUSES        4000u
#define RANGE         32     /* the descriptors one caller of `range` opens and closes */
#define RANGE_CLOEXEC 4u     /* close_range's CLOSE_RANGE_CLOEXEC */
#define BLOCK         65536u /* the bytes of a file that a read of `reused` takes */
#define WRITTEN       'w'    /* what its writes put after them */

static char dir[200];
static volatile uintptr_t nowhere = 8; /* an address that is not mapped */
static volatile int stop, number;
static volatile uint32_t calls, failures, whole, gone;

/** Print the failed check `what` of row `row`, with errno, and count it. */
static void fail(const char *row, const char *what)
{
    dprintf(1, "closeheldmusl: %s: fail: %s: errno %d\n", row, what, errno);
    (void)__sync_fetch_and_add(&failures, 1);
}

/** Remove what a run may have left, at its end or a failure's. */
static void cleanup(void)
{
    static const char *const names[] = {"prog", "A", "B", "file"};
    char path[256];
    unsigned i;

    for (i = 0; i < CALLERS; i++) {
        snprintf(path, sizeof(path), "%s/new.%u", dir, i);
        unlink(path);
    }
    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        snprintf(path, sizeof(path), "%s/%s", dir, names[i]);
        unlink(path);
    }
    if (chdir("/") == 0) {
        rmdir(dir);
    }
}

/** End the program for the call `what`, which failed and is no row's. */
static void refused(const char *what)
{
    dprintf(1, "closeheldmusl: %s: errno %d\nCLOSEHELDMUSL FAIL\n", what, errno);
    exit(1);
}

/** Open a new file by `path`, close and remove it. O_EXCL is left out, since
 * the kernel reserves no number before it takes the long way with it. */
static void new_file(const char *path)
{
    int fd = open(path, O_CREAT | O_RDWR, 0600);

    if (fd < 0 || close(fd) != 0 || unlink(path) != 0) {
        fail("new file", path);
    }
}

/** `relative`: a new file by its name. */
static void by_name(unsigned self, uint32_t n)
{
    char path[32];

    (void)n;
    snprintf(path, sizeof(path), "new.%u", self);
    new_file(path);
}

/** `absolute`: a new file by its whole path. */
static void by_path(unsigned self, uint32_t n)
{
    char path[256];

    (void)n;
    snprintf(path, sizeof(path), "%s/new.%u", dir, self);
    new_file(path);
}

/** `missing`: a name not asked for before, so that no cache answers. */
static void missing(unsigned self, uint32_t n)
{
    char path[64];

    snprintf(path, sizeof(path), "missing.%u.%u", self, n);
    if (open(path, O_RDONLY) >= 0 || errno != ENOENT) {
        fail("missing", "open of a file that is not there");
    }
}

/** `pipe`: an array the kernel cannot write, by the call itself, since a
 * library may write it too. */
static void bad_pipe(unsigned self, uint32_t n)
{
    (void)self;
    (void)n;
    if (syscall(SYS_pipe2, (int *)nowhere, 0) != -1 || errno != EFAULT) {
        fail("pipe", "pipe2 of a bad address");
    }
}

/** `socketpair`: the same. */
static void bad_pair(unsigned self, uint32_t n)
{
    (void)self;
    (void)n;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, (int *)nowhere) != -1 || errno != EFAULT) {
        fail("socketpair", "socketpair with a bad address");
    }
}

/** `range`: open RANGE files, write and remove them, and close each run of
 * numbers that follow one another by one close_range, so that none but the
 * caller's are closed. The close of such a file frees its blocks and may
 * sleep, which lets the other threads at the numbers already free. */
static void close_many(unsigned self, uint32_t n)
{
    static const char text[4096];
    char name[16];
    int fd[RANGE], i, first;

    (void)n;
    snprintf(name, sizeof(name), "new.%u", self);
    for (i = 0; i < RANGE; i++) {
        fd[i] = open(name, O_CREAT | O_EXCL | O_WRONLY, 0600);
        if (fd[i] < 0 || write(fd[i], text, sizeof(text)) != (ssize_t)sizeof(text) ||
            unlink(name) != 0) {
            refused("the files of range");
        }
    }
    for (first = 0, i = 1; i <= RANGE; i++) {
        if (i < RANGE && fd[i] == fd[i - 1] + 1) {
            continue;
        }
        if (syscall(SYS_close_range, fd[first], fd[i - 1], 0) != 0) {
            fail("range", "close_range");
        }
        first = i;
    }
}

/** `marked`: set close-on-exec on every descriptor above the standard ones. */
static void mark_all(unsigned self, uint32_t n)
{
    (void)self;
    (void)n;
    if (syscall(SYS_close_range, 3u, ~0u, RANGE_CLOEXEC) != 0) {
        fail("marked", "close_range");
    }
}

/* The rows of a number given back. */
static const struct way {
    const char *name;
    void (*call)(unsigned self, uint32_t n);
} WAYS[] = {
    {"relative", by_name},    {"absolute", by_path}, {"missing", missing}, {"pipe", bad_pipe},
    {"socketpair", bad_pair}, {"range", close_many}, {"marked", mark_all},
};
#define NWAYS ((unsigned)(sizeof(WAYS) / sizeof(WAYS[0])))

static const struct way *way;

/** A caller, number `arg`: the row's call until the row ends. */
static void *caller(void *arg)
{
    uint32_t n;

    for (n = 0; !stop; n++) {
        way->call((unsigned)(uintptr_t)arg, n);
        (void)__sync_fetch_and_add(&calls, 1);
    }
    return NULL;
}

/** Write the file `path`, close it and execute it: 1 when it is still open
 * for writing after the close. */
static int late(const char *path)
{
    static const char text[] = "no program\n";
    char *argv[2], *envp[1] = {NULL};
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0700);

    argv[0] = (char *)path;
    argv[1] = NULL;
    if (fd < 0 || write(fd, text, sizeof(text)) != (ssize_t)sizeof(text) || close(fd) != 0) {
        fail(way->name, "write of the program");
        return 0;
    }
    (void)execve(path, argv, envp);
    if (errno != ENOEXEC && errno != ETXTBSY) {
        fail(way->name, "execve");
    }
    return errno == ETXTBSY;
}

/** The row `w`: the closes beside its calls. */
static void given_back(const struct way *w)
{
    pthread_t t[CALLERS];
    char path[256];
    uint32_t n, busy = 0;
    uintptr_t i;

    way = w;
    stop = 0;
    calls = 0;
    snprintf(path, sizeof(path), "%s/prog", dir);
    for (i = 0; i < CALLERS; i++) {
        if (pthread_create(&t[i], NULL, caller, (void *)i) != 0) {
            refused("pthread_create");
        }
    }
    for (n = 0; n < CLOSES || calls < CALLED; n++) {
        busy += (uint32_t)late(path);
    }
    stop = 1;
    for (i = 0; i < CALLERS; i++) {
        pthread_join(t[i], NULL);
    }
    dprintf(1, "closeheldmusl: %s: %u closes beside %u calls, %u files open after their close\n",
            w->name, n, calls, busy);
    failures += busy != 0;
}

/* The reader of `blocked`: its thread's number, and what it read. */
static volatile pid_t reader;
static volatile ssize_t got;
static char got_byte;

/** Read a byte by `number`. */
static void *read_one(void *arg)
{
    (void)arg;
    reader = (pid_t)syscall(SYS_gettid);
    got = read(number, &got_byte, 1);
    return NULL;
}

/** Wait until the thread `reader` sleeps, as its state in /proc says. */
static void until_asleep(void)
{
    char path[64], text[256];
    const char *state = NULL;
    ssize_t n;
    int fd;

    while (!state || state[2] != 'S') {
        struct timespec nap = {0, 1000000};

        nanosleep(&nap, NULL); /* interval: the reader's state is looked at again every ms */
        if (reader == 0) {
            continue;
        }
        snprintf(path, sizeof(path), "/proc/self/task/%d/stat", (int)reader);
        fd = open(path, O_RDONLY);
        n = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);
        if (n <= 0) {
            refused("the reader's state");
        }
        close(fd);
        text[n] = 0;
        state = strrchr(text, ')');
    }
}

/** The row `blocked`. */
static void blocked(void)
{
    pthread_t t;
    int ends[2], fd;

    if (pipe(ends) != 0) {
        refused("pipe");
    }
    number = ends[0];
    if (pthread_create(&t, NULL, read_one, NULL) != 0) {
        refused("pthread_create");
    }
    until_asleep();
    if (close(ends[0]) != 0) {
        fail("blocked", "close of the pipe");
    }
    fd = open("file", O_CREAT | O_RDWR, 0600);
    if (fd < 0 || write(fd, "f", 1) != 1 || write(ends[1], "p", 1) != 1) {
        fail("blocked", "write to the file and the pipe");
    }
    pthread_join(t, NULL);
    if (got != 1 || got_byte != 'p') {
        fail("blocked", "the read did not end with the pipe's byte");
    }
    if (pread(fd, &got_byte, 1, 0) != 1 || got_byte != 'f') {
        fail("blocked", "the file lost its byte");
    }
    close(fd);
    close(ends[1]);
    dprintf(1, "closeheldmusl: blocked: a read kept its pipe past the close of its number\n");
}

/** One of `reused`'s threads: read by the number, or for `arg` 1 write by
 * it, until the row ends. */
static void *use(void *arg)
{
    char *buf = malloc(BLOCK);
    ssize_t n;
    uint32_t i;

    if (!buf) {
        refused("malloc");
    }
    while (!stop) {
        if (arg) {
            memset(buf, WRITTEN, 4096);
            n = pwrite(number, buf, 4096, BLOCK);
        } else {
            n = pread(number, buf, BLOCK, 0);
        }
        if (n < 0 && errno == EBADF) {
            (void)__sync_fetch_and_add(&gone, 1);
            continue;
        }
        if (n != (arg ? 4096 : (ssize_t)BLOCK)) {
            fail("reused", arg ? "write by the number" : "read by the number");
            break;
        }
        for (i = 1; !arg && i < BLOCK; i++) {
            if (buf[i] != buf[0]) {
                fail("reused", "one read gave bytes of two files");
                break;
            }
        }
        (void)__sync_fetch_and_add(&whole, 1);
    }
    free(buf);
    return NULL;
}

/** The row `reused`. */
static void reused(void)
{
    static const char *const names[2] = {"A", "B"};
    static char block[BLOCK];
    pthread_t t[2];
    uint32_t n, i, before = failures;
    struct stat st;
    int fd;

    stop = 0;
    for (n = 0; n < 2; n++) {
        memset(block, names[n][0], sizeof(block));
        fd = open(names[n], O_CREAT | O_TRUNC | O_RDWR, 0600);
        if (fd < 0 || write(fd, block, sizeof(block)) != (ssize_t)sizeof(block)) {
            refused("the two files");
        }
        close(fd);
    }
    number = open(names[0], O_RDWR);
    for (n = 0; n < 2; n++) {
        if (pthread_create(&t[n], NULL, use, (void *)(uintptr_t)n) != 0) {
            refused("pthread_create");
        }
    }
    for (n = 1; n <= REUSES || (whole < REUSES && failures == before); n++) {
        if (close(number) != 0) {
            fail("reused", "close of the number");
        }
        fd = open(names[n % 2], O_RDWR);
        if (fd < 0) {
            refused("open of the next file");
        }
        number = fd;
    }
    stop = 1;
    for (i = 0; i < 2; i++) {
        pthread_join(t[i], NULL);
    }
    close(number);
    for (i = 0; i < 2; i++) {
        uint32_t k, bad = 0;

        fd = open(names[i], O_RDONLY);
        if (fd < 0 || fstat(fd, &st) != 0 || read(fd, block, sizeof(block)) != (ssize_t)BLOCK) {
            refused("the two files at the end");
        }
        for (k = 0; k < BLOCK; k++) {
            bad += block[k] != names[i][0];
        }
        if (bad || (st.st_size != (off_t)BLOCK && st.st_size != (off_t)BLOCK + 4096)) {
            fail("reused", "a file holds what no write put there");
        }
        close(fd);
    }
    dprintf(1, "closeheldmusl: reused: %u closes of a number in use, %u calls whole, %u EBADF\n",
            n - 1, whole, gone);
}

int main(int argc, char **argv)
{
    const char *top = "";
    unsigned i;
    int a;

    for (a = 1; a < argc; a++) {
        if (strncmp(argv[a], "dir=", 4) == 0) {
            top = argv[a] + 4;
        }
    }
    snprintf(dir, sizeof(dir), "%s/closeheldmusl", top);
    atexit(cleanup);
    if (mkdir(dir, 0700) != 0 || chdir(dir) != 0) {
        refused("mkdir");
    }
    for (i = 0; i < NWAYS; i++) {
        given_back(&WAYS[i]);
    }
    blocked();
    reused();
    dprintf(1, "CLOSEHELDMUSL %s\n", failures ? "FAIL" : "OK");
    return failures != 0;
}
