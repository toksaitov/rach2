/**
 * volpeer: the machine's half of volmove. It reads, sums and writes one
 * partition of one disk for the program at the other end of an ssh session.
 *
 * It runs in Rach2's recovery system, which mounts nothing of the disk and
 * whose kernel alone may write a partition's node. volmove copies it there,
 * into memory, and speaks to it through standard input and output:
 *
 *     open read|write PART START SECTORS GUID
 *     model TEXT
 *     serial TEXT
 *
 * is answered by `ready` or `refused REASON`, and then each request by one
 * answer with its number, in whatever order they end:
 *
 *     read ID BASE BYTES                  data ID BYTES SHA256, the bytes
 *     sum ID BASE COUNT, the runs         sum ID SHA256
 *     write ID BASE COUNT BYTES SHA256,
 *         the runs, the bytes             wrote ID SHA256
 *     flush ID                            flushed ID
 *
 * or by `fault ID TEXT`. BASE is a byte offset of the partition. The runs are
 * COUNT pairs of 32-bit little-endian numbers, an offset from BASE and a
 * length, rising and apart; the bytes, and the sum, are those of the runs one
 * after the other. Everything is in whole sectors.
 *
 * `wrote` says that the bytes arrived with their sum, are on the disk, were
 * flushed, and were read back from the disk the same. Reads and writes go
 * around the kernel's cache, by O_DIRECT.
 *
 * One volpeer runs at a time. A new one ends the last, whose session may hang
 * in a network that is gone, and waits until that process has left the
 * kernel, so that no write of the last lands over one of the new.
 *
 * Usage: volpeer DIRECTORY, where the lock is kept
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

#include "sha256.h"

#define SECTOR    512u
#define PIECE_MAX (16u * 1024 * 1024) /* the most bytes of one request */
#define RUNS_MAX  8192u               /* the most runs of one request */
#define CHUNK     (1024u * 1024)      /* the most one read or write asks for */
#define WORKERS   4
#define JOBS      16 /* requests held; the reader waits when all are taken */
#define LINE_LEN  512
#define END_WAIT  600 /* tenths of a second the last volpeer has to end */

/** A stretch of the partition, from its request's BASE. */
struct run {
    uint32_t at;
    uint32_t bytes;
};

/** One request, read whole before a worker takes it. */
struct job {
    char op; /* 'r', 's', 'w' or 'f' */
    unsigned long id;
    uint64_t base;
    uint32_t count, bytes; /* the runs, and the bytes in all of them */
    char sha[65];          /* what a write's bytes must sum to */
    struct run runs[RUNS_MAX];
    unsigned char *data; /* PIECE_MAX bytes on a page's boundary */
    unsigned char *back; /* as many again, for the reading back */
    struct job *next;
};

/** What the opening lines ask for, and /proc/disk must show. */
struct target {
    int writing;
    unsigned part;
    uint64_t start, sectors;
    char guid[64], model[LINE_LEN], serial[LINE_LEN];
};

static int disk = -1;
static uint64_t disk_bytes;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t moved = PTHREAD_COND_INITIALIZER;
static struct job *idle, *todo, **todo_end = &todo;
static int ended; /* the session is over: a worker takes no more */

static pthread_mutex_t out_lock = PTHREAD_MUTEX_INITIALIZER;

/** Print `refused` with the reason and leave; nothing was written. */
static void refuse(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    printf("refused ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    exit(3);
}

/** Read `n` bytes of standard input; 0, or -1 when it ends before. */
static int take(void *buf, size_t n)
{
    return fread(buf, 1, n, stdin) == n ? 0 : -1;
}

/** Read a line of standard input without its newline into `line`, of
 *  LINE_LEN bytes; 0, or -1 at the end or for a line that is too long. */
static int take_line(char *line)
{
    char *nl;

    if (!fgets(line, LINE_LEN, stdin)) {
        return -1;
    }
    nl = strchr(line, '\n');
    if (!nl) {
        return -1;
    }
    *nl = '\0';
    return 0;
}

/** Send one answer: its line, then `bytes` bytes of `data`. The session is
 *  over when it cannot be sent. */
static void answer(const char *line, const unsigned char *data, size_t bytes)
{
    pthread_mutex_lock(&out_lock);
    if (fputs(line, stdout) == EOF || (bytes != 0 && fwrite(data, 1, bytes, stdout) != bytes) ||
        fflush(stdout) != 0) {
        _exit(1);
    }
    pthread_mutex_unlock(&out_lock);
}

/** Answer request `id` with a fault: `what`, and `err` in words unless 0. */
static void fault(unsigned long id, const char *what, uint64_t at, int err)
{
    char line[LINE_LEN];

    snprintf(line, sizeof(line), "fault %lu %s at byte %llu%s%s\n", id, what,
             (unsigned long long)at, err ? ": " : "", err ? strerror(err) : "");
    answer(line, NULL, 0);
}

/** The sum of `n` bytes, as 64 hexadecimal digits. */
static void sum(const unsigned char *p, size_t n, char hex[65])
{
    static const char digit[] = "0123456789abcdef";
    unsigned char out[32];
    struct sha256 s;
    int i;

    sha256_init(&s);
    sha256_update(&s, p, n);
    sha256_final(&s, out);
    for (i = 0; i < 32; i++) {
        hex[2 * i] = digit[out[i] >> 4];
        hex[2 * i + 1] = digit[out[i] & 15];
    }
    hex[64] = '\0';
}

/**
 * Read, or write, the runs of `j` from or into `buf`, where they lie one
 * after the other. Returns 0, or -1 having answered with the fault. An end of
 * the partition inside a run is a fault: the runs were judged to lie in it.
 */
static int move_runs(const struct job *j, unsigned char *buf, int writing)
{
    uint32_t i, done;

    for (i = 0; i < j->count; i++) {
        for (done = 0; done < j->runs[i].bytes;) {
            uint32_t want = j->runs[i].bytes - done;
            uint64_t at = j->base + j->runs[i].at + done;
            ssize_t n;

            if (want > CHUNK) {
                want = CHUNK;
            }
            n = writing ? pwrite(disk, buf, want, (off_t)at) : pread(disk, buf, want, (off_t)at);
            if (n < 0 && errno == EINTR) {
                continue;
            }
            if (n <= 0 || n % SECTOR != 0) {
                fault(j->id, writing ? "write failed" : "read failed", at, n < 0 ? errno : 0);
                return -1;
            }
            buf += n;
            done += (uint32_t)n;
        }
    }
    return 0;
}

/** Do a write: judge what arrived, write it, flush, read it back from the
 *  disk and compare, and only then answer. */
static void do_write(const struct job *j)
{
    char hex[65], line[LINE_LEN];

    sum(j->data, j->bytes, hex);
    if (strcmp(hex, j->sha) != 0) {
        fault(j->id, "the bytes did not arrive as they were sent", j->base, 0);
        return;
    }
    if (move_runs(j, j->data, 1) != 0) {
        return;
    }
    if (fsync(disk) != 0) {
        fault(j->id, "flush failed", j->base, errno);
        return;
    }
    if (move_runs(j, j->back, 0) != 0) {
        return;
    }
    if (memcmp(j->data, j->back, j->bytes) != 0) {
        fault(j->id, "the disk gives back other bytes than were written", j->base, 0);
        return;
    }
    snprintf(line, sizeof(line), "wrote %lu %s\n", j->id, hex);
    answer(line, NULL, 0);
}

/** Do one request and answer it. */
static void do_job(const struct job *j)
{
    char hex[65], line[LINE_LEN];

    if (j->op == 'w') {
        do_write(j);
    } else if (j->op == 'f') {
        if (fsync(disk) != 0) {
            fault(j->id, "flush failed", 0, errno);
            return;
        }
        snprintf(line, sizeof(line), "flushed %lu\n", j->id);
        answer(line, NULL, 0);
    } else if (move_runs(j, j->data, 0) == 0) {
        sum(j->data, j->bytes, hex);
        if (j->op == 'r') {
            snprintf(line, sizeof(line), "data %lu %lu %s\n", j->id, (unsigned long)j->bytes, hex);
            answer(line, j->data, j->bytes);
        } else {
            snprintf(line, sizeof(line), "sum %lu %s\n", j->id, hex);
            answer(line, NULL, 0);
        }
    }
}

/** A worker: do requests until the session is over. */
static void *work(void *arg)
{
    struct job *j;

    (void)arg;
    pthread_mutex_lock(&lock);
    for (;;) {
        while (!todo && !ended) {
            pthread_cond_wait(&moved, &lock);
        }
        if (ended) {
            break;
        }
        j = todo;
        todo = j->next;
        if (!todo) {
            todo_end = &todo;
        }
        pthread_mutex_unlock(&lock);
        do_job(j);
        pthread_mutex_lock(&lock);
        j->next = idle;
        idle = j;
        pthread_cond_broadcast(&moved);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

/**
 * Judge the runs of `j`, which came from the other end: whole sectors, none
 * empty, rising and apart, PIECE_MAX bytes from BASE and inside the
 * partition. Sets `bytes` to what they hold. Returns 0, or -1.
 */
static int judge_runs(struct job *j)
{
    uint64_t end = 0, bytes = 0;
    uint32_t i;

    if (j->base % SECTOR != 0 || j->base >= disk_bytes) {
        return -1;
    }
    for (i = 0; i < j->count; i++) {
        const struct run *r = &j->runs[i];

        if (r->bytes == 0 || r->at % SECTOR != 0 || r->bytes % SECTOR != 0 || r->at < end) {
            return -1;
        }
        end = (uint64_t)r->at + r->bytes;
        bytes += r->bytes;
        if (end > PIECE_MAX || end > disk_bytes - j->base) {
            return -1;
        }
    }
    j->bytes = (uint32_t)bytes;
    return 0;
}

/** Read the table of the runs, whose count the request's line gave. */
static int take_runs(struct job *j)
{
    unsigned char raw[8];
    uint32_t i;

    if (j->count == 0 || j->count > RUNS_MAX) {
        return -1;
    }
    for (i = 0; i < j->count; i++) {
        if (take(raw, sizeof(raw)) != 0) {
            return -1;
        }
        j->runs[i].at = raw[0] | (raw[1] << 8) | (raw[2] << 16) | ((uint32_t)raw[3] << 24);
        j->runs[i].bytes = raw[4] | (raw[5] << 8) | (raw[6] << 16) | ((uint32_t)raw[7] << 24);
    }
    return 0;
}

/**
 * Read one request into `j`. Returns 0; 1 at the end of the session; -1 for a
 * request that is none, after which the rest of the stream means nothing.
 */
static int take_job(struct job *j, int writing)
{
    unsigned long long base = 0;
    unsigned long count = 0, bytes = 0;
    char line[LINE_LEN];

    if (take_line(line) != 0) {
        return 1;
    }
    if (sscanf(line, "flush %lu", &j->id) == 1) {
        j->op = 'f';
        return 0;
    }
    if (sscanf(line, "read %lu %llu %lu", &j->id, &base, &bytes) == 3) {
        j->op = 'r';
        j->base = base;
        j->count = 1;
        j->runs[0].at = 0;
        j->runs[0].bytes = bytes > PIECE_MAX ? 0 : (uint32_t)bytes;
        return judge_runs(j);
    }
    if (sscanf(line, "sum %lu %llu %lu", &j->id, &base, &count) == 3) {
        j->op = 's';
    } else if (writing && sscanf(line, "write %lu %llu %lu %lu %64s", &j->id, &base, &count, &bytes,
                                 j->sha) == 5) {
        j->op = 'w';
    } else {
        return -1;
    }
    j->base = base;
    j->count = count > RUNS_MAX ? 0 : (uint32_t)count;
    if (take_runs(j) != 0 || judge_runs(j) != 0) {
        return -1;
    }
    if (j->op == 'w' && (bytes != j->bytes || take(j->data, j->bytes) != 0)) {
        return -1;
    }
    return 0;
}

/** Take the place of the last volpeer: end it, and wait until the lock says
 *  that it has left the kernel with every write it began. */
static void take_place(const char *dir)
{
    char path[LINE_LEN], text[32];
    long pid = 0;
    ssize_t n;
    int fd, i;

    if (snprintf(path, sizeof(path), "%s/volpeer.lock", dir) >= (int)sizeof(path)) {
        refuse("the directory's name is too long");
    }
    fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) {
        refuse("cannot open %s: %s", path, strerror(errno));
    }
    for (i = 0; flock(fd, LOCK_EX | LOCK_NB) != 0; i++) {
        n = pread(fd, text, sizeof(text) - 1, 0);
        text[n > 0 ? n : 0] = '\0';
        pid = strtol(text, NULL, 10);
        if (pid > 1) {
            (void)kill((pid_t)pid, SIGKILL);
        }
        if (i == END_WAIT) {
            refuse("the last volpeer, process %ld, does not end", pid);
        }
        usleep(100000);
    }
    n = snprintf(text, sizeof(text), "%ld\n", (long)getpid());
    if (ftruncate(fd, 0) != 0 || pwrite(fd, text, (size_t)n, 0) != n) {
        refuse("cannot write %s: %s", path, strerror(errno));
    }
}

/** Read the opening lines into `t`. */
static void take_target(struct target *t)
{
    char line[LINE_LEN], mode[8];
    unsigned long long start, sectors;

    if (take_line(line) != 0 || sscanf(line, "open %7s %u %llu %llu %63s", mode, &t->part, &start,
                                       &sectors, t->guid) != 5) {
        refuse("no opening line");
    }
    t->writing = strcmp(mode, "write") == 0;
    t->start = start;
    t->sectors = sectors;
    if (take_line(line) != 0 || strncmp(line, "model ", 6) != 0) {
        refuse("no model");
    }
    strcpy(t->model, line + 6);
    if (take_line(line) != 0 || strncmp(line, "serial ", 7) != 0) {
        refuse("no serial number");
    }
    strcpy(t->serial, line + 7);
}

/** The text of `line` after its `n`-th space, or "" when it has fewer. */
static const char *after(const char *line, int n)
{
    while (n > 0 && *line != '\0') {
        n -= *line++ == ' ';
    }
    return line;
}

/**
 * The number of the one disk whose model and serial number are those of `t`,
 * by /proc/disk's `disk` and `identity` lines, each of which ends with one of
 * the two. Disks are numbered in the order they are found, so a number means
 * nothing from one start to the next.
 */
static int find_disk(FILE *f, const struct target *t)
{
    char line[LINE_LEN], state[16] = "";
    int model = -1, found = -1, number;

    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        if (sscanf(line, "disk %d ", &number) == 1) {
            model = strcmp(after(line, 6), t->model) == 0 ? number : -1;
        } else if (sscanf(line, "identity %d %*u %*s %15s", &number, state) == 2 &&
                   number == model && strcmp(after(line, 5), t->serial) == 0) {
            if (found >= 0) {
                refuse("two disks have this model and serial number");
            }
            if (strcmp(state, "free") != 0) {
                refuse("a partition of disk %d is mounted or in use", number);
            }
            found = number;
        }
    }
    if (found < 0) {
        refuse("no disk here has the model and the serial number given");
    }
    return found;
}

/** Require the partition of `t` on disk `number` to begin where `t` says, to
 *  be as long and to have the GUID, by the `part` lines of /proc/disk. */
static void judge_part(FILE *f, int number, const struct target *t)
{
    unsigned long long start, sectors;
    char line[LINE_LEN], guid[64];
    unsigned part;
    int n;

    rewind(f);
    while (fgets(line, sizeof(line), f)) {
        if (sscanf(line, "part %d %u %llu %llu %63s", &n, &part, &start, &sectors, guid) != 5 ||
            n != number || part != t->part) {
            continue;
        }
        if (start != t->start || sectors != t->sectors) {
            refuse("partition %u begins at sector %llu with %llu sectors, not at %llu with %llu",
                   part, start, sectors, (unsigned long long)t->start,
                   (unsigned long long)t->sectors);
        }
        if (strcmp(guid, t->guid) != 0) {
            refuse("partition %u has the GUID %s, not %s", part, guid, t->guid);
        }
        return;
    }
    refuse("disk %d has no partition %u", number, t->part);
}

/** Open the partition of `t`, once everything about it is as given. */
static void open_disk(const struct target *t)
{
    char path[64];
    off_t end;
    int number;
    FILE *f = fopen("/proc/disk", "r");

    if (!f) {
        refuse("no /proc/disk: this is not Rach2's recovery system");
    }
    number = find_disk(f, t);
    judge_part(f, number, t);
    fclose(f);
    snprintf(path, sizeof(path), "/dev/disk%dp%u", number, t->part);
    disk = open(path, (t->writing ? O_RDWR : O_RDONLY) | O_DIRECT | O_CLOEXEC);
    if (disk < 0) {
        refuse("cannot open %s: %s", path, strerror(errno));
    }
    end = lseek(disk, 0, SEEK_END);
    if (end < 0 || (uint64_t)end != t->sectors * SECTOR) {
        refuse("%s has %lld bytes, not %llu sectors", path, (long long)end,
               (unsigned long long)t->sectors);
    }
    disk_bytes = (uint64_t)end;
}

/** Make the requests' room, and the workers. */
static void start(pthread_t *worker)
{
    struct job *j;
    int i;

    for (i = 0; i < JOBS; i++) {
        j = calloc(1, sizeof(*j));
        if (!j || posix_memalign((void **)&j->data, 4096, PIECE_MAX) != 0 ||
            posix_memalign((void **)&j->back, 4096, PIECE_MAX) != 0) {
            refuse("no memory for %d pieces", JOBS);
        }
        j->next = idle;
        idle = j;
    }
    for (i = 0; i < WORKERS; i++) {
        if (pthread_create(&worker[i], NULL, work, NULL) != 0) {
            refuse("no thread");
        }
    }
}

int main(int argc, char **argv)
{
    pthread_t worker[WORKERS];
    struct target t;
    struct job *j;
    int i, rc;

    if (argc != 2) {
        fprintf(stderr, "usage: volpeer DIRECTORY\n");
        return 2;
    }
    take_target(&t);
    take_place(argv[1]);
    open_disk(&t);
    start(worker);
    answer("ready\n", NULL, 0);
    for (;;) {
        pthread_mutex_lock(&lock);
        while (!idle) {
            pthread_cond_wait(&moved, &lock);
        }
        j = idle;
        idle = j->next;
        pthread_mutex_unlock(&lock);
        rc = take_job(j, t.writing);
        if (rc != 0) {
            break;
        }
        pthread_mutex_lock(&lock);
        j->next = NULL;
        *todo_end = j;
        todo_end = &j->next;
        pthread_cond_broadcast(&moved);
        pthread_mutex_unlock(&lock);
    }
    if (rc < 0) {
        fprintf(stderr, "volpeer: a request that is none; nothing more is taken\n");
    }
    pthread_mutex_lock(&lock);
    ended = 1;
    pthread_cond_broadcast(&moved);
    pthread_mutex_unlock(&lock);
    for (i = 0; i < WORKERS; i++) {
        pthread_join(worker[i], NULL);
    }
    return rc < 0 ? 1 : 0;
}
