/* ring.c: the init of a guest in which requests of io_uring of root and of a
 * user find no frame free, and what their completions say. The kernel's line
 * sets the load:
 *
 *   r.load=cache  four processes of root at once submit requests of every kind
 *                 that takes memory while the file cache holds nearly all of
 *                 it, then four of the user 1000's. Two processes of root
 *                 that fill pipes and close them take the last frames for
 *                 moments
 *   r.load=heap   one process of root writes 1 MiB at a time from its
 *                 registered buffer while the buffers of the disk hold the
 *                 kernel heap's addresses, which i686 has few of
 *   r.load=none   a process of root that may not be ended takes every frame
 *                 with pipes it fills; then others make a request of each kind,
 *                 a write to tmpfs and a user's poll beside write(2) and
 *                 pipe(2) too. What still waits after eight seconds is ended,
 *                 and each is made again once the frames are back
 *   r.time=N      the rounds of the first, 6 unless given
 *
 * /dev/disk0 is the ext2 volume with the file big, and the machine has two
 * processors or more. The FUSE commands use the wire of the suite's check. */
#define main fuse_check_main
#include "../../../tests/system/fuse/uring/check.c"
#undef main

enum { READ, WRITE, FIXED, VECTOR, SYNC, POLL, TIMEOUT, COMMAND, KINDS };
static const char *names[KINDS] = {"read", "write",   "write-fixed", "writev",
                                   "fsync", "poll", "timeout",     "command"};

#define PIECE  65536u
#define LARGE  (1u << 20) /* a write from the registered buffer, whose copy the kernel's heap holds */
#define STEPS  128 /* of one process in a round */
#define DEPTH  256
#define BATCH  32  /* the steps after which the requests that wait go */

/* What one process that submits counts, which it alone writes. */
struct seen {
    volatile unsigned long made[KINDS], failed[KINDS];
    volatile long cached; /* KiB, at its last failure */
    volatile double worst;
};
static struct seen *seen;
static struct daemon connection;
static char cmd[4096], text[65536];
static char block[LARGE] __attribute__((aligned(4096)));
static struct iovec fetch[2];
static int64_t hour[2] = {3600, 0};

/* What a process submits through and what its requests name. */
struct user {
    struct daemon ring;
    int memory, disk, big, idle[2];
    uint64_t at; /* where the next piece is written and read */
};

static double now(void)
{
    return (double)stamp() / 1e9;
}

static int option(const char *name, int missing)
{
    char *p = strstr(cmd, name);

    return p ? atoi(p + strlen(name)) : missing;
}

static long field(const char *path, const char *name)
{
    size_t n = strlen(name);
    int fd = open(path, O_RDONLY);
    ssize_t got = fd < 0 ? 0 : read(fd, text, sizeof(text) - 1);
    char *p = text;

    text[got > 0 ? got : 0] = 0;
    close(fd);
    for (; p; p = strchr(p, '\n'), p = p ? p + 1 : NULL) {
        if (!strncmp(p, name, n) && (p[n] == ' ' || p[n] == ':')) {
            return strtol(p + n + 1, NULL, 10);
        }
    }
    return -1;
}

/* Make the connection whose INIT is answered, so that a ring may register. */
static void connect_fuse(void)
{
    struct fuse_init_reply init = {.major = 7,
                                   .minor = 42,
                                   .flags = INIT_EXT | FUSE_BIG_WRITES,
                                   .max_write = 8192,
                                   .flags2 = OVER_RING};
    struct request r;
    char options[96];
    int life[2];

    connection.ring = -1;
    connection.device = open("/dev/fuse", O_RDWR | O_NONBLOCK);
    require(connection.device >= 0 && pipe(life) == 0, "open /dev/fuse");
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0",
             connection.device);
    require(mount("probe", PLACE, "fuse", 0, options) == 0, "mount FUSE");
    r = take(&connection, life[0]);
    reply(&connection, &r, &init, sizeof(init), 0);
    fetch[0].iov_base = memory(PAGE);
    fetch[0].iov_len = PAGE;
    fetch[1].iov_base = memory(PAYLOAD);
    fetch[1].iov_len = PAYLOAD;
}

/* Open the ring of the calling process with its buffer registered, and its
 * files, those on /tmp/mnt by the number `n`. */
static void open_user(struct user *u, int n)
{
    struct daemon *d = &u->ring;
    struct iovec vec = {block, sizeof(block)};
    char path[32];

    memset(u, 0, sizeof(*u));
    d->params.flags = URING_SETUP_SQE128 | URING_SETUP_SUBMIT_ALL;
    d->ring = (int)syscall(URING_SETUP, DEPTH, &d->params);
    require(d->ring >= 0, "set up a ring");
    d->queues = mmap(NULL, d->params.sq.extra + d->params.sq_entries * sizeof(uint32_t),
                     PROT_READ | PROT_WRITE, MAP_SHARED, d->ring, URING_OFF_SQ_RING);
    d->sq = mmap(NULL, d->params.sq_entries * sizeof(*d->sq), PROT_READ | PROT_WRITE, MAP_SHARED,
                 d->ring, URING_OFF_SQES);
    require(d->queues != MAP_FAILED && d->sq != MAP_FAILED, "map the ring");
    d->cq = (void *)((char *)d->queues + d->params.cq.payload);
    require(syscall(URING_REGISTER, d->ring, URING_REGISTER_BUFFERS, &vec, 1) == 0,
            "register a buffer");
    snprintf(path, sizeof(path), "/shm/%d", n);
    u->memory = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    require(u->memory >= 0 && unlink(path) == 0, "a file in memory");
    snprintf(path, sizeof(path), "/tmp/mnt/own%d", n);
    u->disk = open(path, O_RDWR | O_CREAT, 0666);
    u->big = open("/tmp/mnt/big", O_RDONLY);
    (void)fchmod(u->disk, 0666);
    require(u->disk >= 0 && u->big >= 0 && pipe(u->idle) == 0, "files on the disk");
    u->at = (uint64_t)n * (8u << 20);
}

/* Submit one request of `kind`: its result, or 1 when it waits. */
static int ask(struct user *u, int kind)
{
    static const uint8_t codes[KINDS] = {URING_OP_READ,     URING_OP_WRITE,   URING_OP_WRITE_FIXED,
                                         URING_OP_WRITEV,   URING_OP_FSYNC,   URING_OP_POLL_ADD,
                                         URING_OP_TIMEOUT, URING_OP_URING_CMD};
    static struct iovec page = {block, PAGE};
    union submission s = {0};
    struct daemon *d = &u->ring;

    s.sqe.opcode = codes[kind];
    s.sqe.user_data = 7;
    switch (kind) {
    case FIXED:
        s.sqe.fd = u->memory;
        s.sqe.addr = (uintptr_t)block;
        s.sqe.len = LARGE;
        break;
    case READ:
    case WRITE:
        s.sqe.fd = kind == READ ? u->big : u->memory;
        s.sqe.off = u->at;
        s.sqe.addr = (uintptr_t)block;
        s.sqe.len = PIECE;
        u->at += PIECE;
        break;
    case VECTOR:
        s.sqe.fd = u->disk;
        s.sqe.off = u->at;
        s.sqe.addr = (uintptr_t)&page;
        s.sqe.len = 1;
        break;
    case SYNC:
        s.sqe.fd = u->disk;
        break;
    case POLL:
        s.sqe.fd = u->idle[0];
        s.sqe.op_flags = POLLIN;
        break;
    case TIMEOUT:
        s.sqe.addr = (uintptr_t)hour;
        s.sqe.len = 1;
        break;
    default:
        s.sqe.fd = connection.device;
        s.sqe.off = FUSE_REGISTER;
        s.sqe.addr = (uintptr_t)fetch;
        s.sqe.len = 2;
        break;
    }
    submit(d, &s);
    if (__atomic_load_n(word(d->queues, d->params.cq.tail), __ATOMIC_ACQUIRE) ==
        *word(d->queues, d->params.cq.head)) {
        return 1;
    }
    return completion(d).res;
}

/* Cancel the requests that wait, all of which have the one tag. */
static void cancel_all(struct user *u)
{
    union submission s = {0};
    struct uring_cqe cqe[2];

    s.sqe.opcode = URING_OP_ASYNC_CANCEL;
    s.sqe.addr = 7;
    s.sqe.user_data = 8;
    do {
        submit(&u->ring, &s);
        cqe[0] = completion(&u->ring);
        if (cqe[0].user_data == 7) {
            cqe[1] = completion(&u->ring);
            require(cqe[0].res == -ECANCELED && cqe[1].res == 0, "cancel a request");
        }
    } while (cqe[0].user_data == 7);
    require(cqe[0].res == -ENOENT, "nothing left to cancel");
}

/* One process of a round: STEPS times a request of each kind. */
static void submitter(struct seen *s, int n)
{
    static struct user u;
    int i, kind, rc;
    double t;

    open_user(&u, n);
    for (i = 0; i < STEPS; i++) {
        for (kind = 0; kind < KINDS; kind++) {
            t = now();
            rc = ask(&u, kind);
            t = now() - t;
            s->worst = t > s->worst ? t : s->worst;
            s->made[kind]++;
            if (rc == -ENOMEM) {
                s->failed[kind]++;
                s->cached = field("/proc/meminfo", "Cached");
            } else if (rc < 0 || (kind >= POLL && rc != 1)) {
                printf("RING %s: result %d\n", names[kind], rc);
            }
        }
        if (i % BATCH == BATCH - 1) {
            cancel_all(&u);
        }
    }
}

/* Read `kib` of the file big, so that the file cache holds what memory is
 * free. */
static void fill(long kib)
{
    static int fd = -1;

    if (fd < 0) {
        fd = open("/tmp/mnt/big", O_RDONLY);
    }
    for (; kib > 0; kib -= 64) {
        if (read(fd, block, PIECE) <= 0) {
            lseek(fd, 0, SEEK_SET);
        }
    }
}

/* Fill 16 MiB of pipes and close them, again and again. */
static void taker(void)
{
    struct rlimit files = {1000, 1000};
    int fd[256][2], i, n;

    setrlimit(RLIMIT_NOFILE, &files);
    for (;;) {
        for (n = 0; n < 256 && pipe2(fd[n], O_NONBLOCK) == 0; n++) {
            (void)!write(fd[n][1], block, PIECE);
        }
        for (i = 0; i < n; i++) {
            close(fd[i][0]);
            close(fd[i][1]);
        }
    }
}

/* Four processes of `uid` submit at once, `rounds` times: how many of their
 * requests find no memory though the cache could give it. */
static void cache(uid_t uid, int rounds)
{
    struct rlimit lock = {64u << 20, 64u << 20};
    unsigned long made = 0, bad = 0, sum;
    long cached = -1;
    double worst = 0;
    pid_t pids[4], takers[2];
    int i, k, st;

    for (i = 0; i < 2; i++) {
        takers[i] = fork();
        if (takers[i] == 0) {
            taker();
        }
    }
    memset(seen, 0, 4 * sizeof(*seen));
    for (k = 0; k < rounds; k++) {
        fill(field("/proc/meminfo", "MemTotal"));
        for (i = 0; i < 4; i++) {
            pids[i] = fork();
            if (pids[i] == 0) {
                setrlimit(RLIMIT_MEMLOCK, &lock);
                require(uid == 0 || (setgid(uid) == 0 && setuid(uid) == 0), "become the user");
                submitter(&seen[i], i);
                fflush(stdout);
                _exit(0);
            }
        }
        for (i = 0; i < 4; i++) {
            waitpid(pids[i], &st, 0);
            if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                printf("RING a submitter of %s ended with %#x\n", uid ? "the user" : "root", st);
            }
        }
    }
    for (i = 0; i < 2; i++) {
        kill(takers[i], SIGKILL);
        waitpid(takers[i], &st, 0);
    }
    printf("RING %s beside the cache:", uid ? "the user" : "root");
    for (k = 0; k < KINDS; k++) {
        for (sum = 0, i = 0; i < 4; i++) {
            sum += seen[i].failed[k];
            made += seen[i].made[k];
        }
        bad += sum;
        printf(" %s %lu", names[k], sum);
    }
    for (i = 0; i < 4; i++) {
        worst = seen[i].worst > worst ? seen[i].worst : worst;
        cached = seen[i].cached ? seen[i].cached : cached;
    }
    printf("; %lu of %lu failed, longest %.2f s", bad, made, worst);
    if (bad) {
        printf(", cached then %ld KiB", cached);
    }
    printf("; oom_kill %ld\n", field("/proc/vmstat", "oom_kill"));
}

/* Writes from the registered buffer of one process beside a full cache. */
static void heap(void)
{
    static struct user u;
    int i, bad = 0;

    fill(field("/proc/meminfo", "MemTotal"));
    open_user(&u, 0);
    for (i = 0; i < 2000; i++) {
        bad += ask(&u, FIXED) == -ENOMEM;
        fill(1024);
    }
    printf("RING %d writes of 1 MiB beside the buffers: %d failed, Buffers %ld KiB, Cached %ld KiB\n",
           i, bad, field("/proc/meminfo", "Buffers"), field("/proc/meminfo", "Cached"));
}

/* Take every frame with pipes, whose calls then wait four seconds and fail,
 * again until a whole pass gets none, since reclaim gives back some of what the
 * caches hold only during the first. */
static void take_all(void)
{
    struct rlimit files = {100000, 100000};
    int fd[2], got;

    setrlimit(RLIMIT_NOFILE, &files);
    do {
        for (got = 0; pipe2(fd, O_NONBLOCK) == 0 && write(fd[1], block, PIECE) > 0; got++) {
        }
    } while (got > 0);
}

#define PLAIN KINDS /* write(2) for root and pipe(2) for the user, by no ring */
#define ASKED 8     /* seconds that a request has, twice what a call waits */

/* What is asked for once every frame is taken, each by a process of its own,
 * since a request may wait without end for its page (`none`). */
static const struct {
    const char *name;
    uid_t uid;
    int kind;
} asks[] = {
    {"root's read of a file", 0, READ},
    {"root's write to a file in memory", 0, WRITE},
    {"root's write to a file in memory, by write(2)", 0, PLAIN},
    {"root's write of 1 MiB from the registered buffer", 0, FIXED},
    {"root's writev to the disk", 0, VECTOR},
    {"root's fsync", 0, SYNC},
    {"root's poll", 0, POLL},
    {"root's timeout", 0, TIMEOUT},
    {"root's command", 0, COMMAND},
    {"the user's poll", 1000, POLL},
    {"the user's pipe(2)", 1000, PLAIN},
};
#define ASKS ((int)(sizeof(asks) / sizeof(asks[0])))

/* What a process of `asks` and the first process tell each other. */
struct asked {
    volatile int ready, done, error;
    volatile unsigned long made;
    volatile double took; /* its last request */
};

/* The process of `asks[n]`: once every frame is taken it makes its request
 * until one fails, or as often as shows that there is memory for it. */
static void asker(struct asked *a, const volatile int *full, int n)
{
    static struct user u;
    struct timespec tick = {0, 10000000};
    struct rlimit lock = {64u << 20, 64u << 20}, files = {100000, 100000};
    int kind = asks[n].kind, rc, fd[2];
    unsigned long most = kind == WRITE || kind == PLAIN ? 100000 : kind < POLL ? 16 : DEPTH;
    double t;

    setrlimit(RLIMIT_MEMLOCK, &lock);
    setrlimit(RLIMIT_NOFILE, &files);
    open_user(&u, 1 + n);
    require(asks[n].uid == 0 || (setgid(asks[n].uid) == 0 && setuid(asks[n].uid) == 0),
            "become the user");
    require(mlockall(MCL_CURRENT) == 0, "keep the pages of a process that asks");
    a->ready = 1;
    while (!*full) {
        nanosleep(&tick, NULL);
    }
    do {
        t = now();
        if (kind == PLAIN) {
            rc = asks[n].uid ? pipe(fd) : (int)write(u.memory, block, PIECE);
            rc = rc < 0 ? -errno : rc;
        } else {
            rc = ask(&u, kind);
        }
        a->took = now() - t;
        a->made += rc >= 0;
    } while (rc >= 0 && a->made < most);
    a->error = rc < 0 ? -rc : 0;
    a->done = 1;
    for (;;) {
        nanosleep(&tick, NULL);
    }
}

/* The seconds until process `pid` has ended, `most` at most: -1 for one that
 * has not. */
static double ends(pid_t pid, double most)
{
    struct timespec tick = {0, 10000000};
    double t = now();
    int st;

    while (waitpid(pid, &st, WNOHANG) == 0) {
        if (now() - t >= most) {
            return -1;
        }
        nanosleep(&tick, NULL);
    }
    return now() - t;
}

/* Take every frame from one process, see what those of `asks` then do, and make
 * each request once the frames are back. Nobody may be ended, so there is no
 * memory to be had. The one that holds the frames asks for nothing, and what
 * still waits after ASKED seconds is ended: a request for a page of the
 * program's waits until there is one, and one that may not fail, as for a block
 * of the disk, until the frames are back, whatever signal comes. */
static void none(void)
{
    static struct user u;
    volatile int *full = (volatile int *)seen;
    struct asked *a = (struct asked *)(seen + 1);
    struct timespec tick = {0, 10000000};
    int fd = open("/proc/self/oom_score_adj", O_WRONLY), i, k, st;
    double killed[ASKS], freed[ASKS];
    pid_t holder, pids[ASKS];

    require(fd >= 0 && write(fd, "-1000", 5) == 5, "oom_score_adj");
    open_user(&u, 0);
    require(mlockall(MCL_CURRENT) == 0, "keep the pages of the first process");
    for (i = 0; i < ASKS; i++) {
        pids[i] = fork();
        if (pids[i] == 0) {
            asker(&a[i], full, i);
        }
        while (!a[i].ready && waitpid(pids[i], &st, WNOHANG) == 0) {
            nanosleep(&tick, NULL);
        }
        require(a[i].ready, asks[i].name);
    }
    holder = fork();
    if (holder == 0) {
        require(mlockall(MCL_CURRENT) == 0, "keep the pages of the holder");
        take_all();
        *full = 1;
        for (;;) {
            nanosleep(&tick, NULL);
        }
    }
    while (!*full) {
        nanosleep(&tick, NULL);
    }
    sleep(ASKED);
    for (i = 0; i < ASKS; i++) {
        kill(pids[i], SIGKILL);
        killed[i] = ends(pids[i], 1);
    }
    kill(holder, SIGKILL);
    waitpid(holder, &st, 0);
    for (i = 0; i < ASKS; i++) {
        freed[i] = killed[i] < 0 ? ends(pids[i], 30) : 0;
    }
    for (i = 0; i < ASKS; i++) {
        printf("RING %s with no memory, after %lu made: ", asks[i].name, a[i].made);
        if (a[i].done) {
            printf("%s after %.2f s\n", a[i].error ? strerror(a[i].error) : "the last made",
                   a[i].took);
        } else if (killed[i] >= 0) {
            printf("waits after %d s, and ends %.2f s after SIGKILL\n", ASKED, killed[i]);
        } else if (freed[i] >= 0) {
            printf("waits past SIGKILL, and ends %.2f s after the frames are back\n", freed[i]);
        } else {
            printf("NOT ENDED 30 s after the frames are back\n");
        }
    }
    for (i = 0; i < KINDS; i++) {
        k = ask(&u, i);
        printf("RING %s with the frames back: %s\n", names[i], k < 0 ? strerror(-k) : "made");
    }
    printf("RING oom_kill %ld\n", field("/proc/vmstat", "oom_kill"));
}

int main(void)
{
    mkdir("/proc", 0755);
    mkdir("/shm", 0755);
    mkdir("/tmp", 01777);
    mkdir("/tmp/mnt", 0755);
    mkdir(PLACE, 0755);
    if (access("/proc/cmdline", R_OK) != 0) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    field("/proc/cmdline", "none");
    memcpy(cmd, text, sizeof(cmd) - 1);
    seen = mmap(NULL, 1u << 16, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    require(mount("tmpfs", "/shm", "tmpfs", 0, "mode=1777") == 0, "mount tmpfs");
    require(mount("/dev/disk0", "/tmp/mnt", "ext2", 0, NULL) == 0, "mount the disk");
    connect_fuse();
    printf("ring: memory %ld MiB\n", field("/proc/meminfo", "MemTotal") / 1024);
    fflush(stdout);
    if (strstr(cmd, "r.load=none")) {
        none();
    } else if (strstr(cmd, "r.load=heap")) {
        heap();
    } else {
        cache(0, option("r.time=", 6));
        cache(1000, option("r.time=", 6));
    }
    printf("RING end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
