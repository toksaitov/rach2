/* other.c: the init of a guest in which the calls whose want of memory has an
 * error of its own find no frame free: record locks and flock's (ENOLCK),
 * timer_create (EAGAIN), the netlink requests that add an address, a route or a
 * rule (ENOBUFS in the answer), and two that gave another error for it,
 * open_by_handle_at of a file down a tree (ESTALE) and a write to a uevent file
 * (EPERM), which root alone makes. The kernel's line sets the load:
 *
 *   c.load=burst  four processes of root fill pipes and close them again and
 *                 again beside a full file cache, which takes the last frames
 *                 for moments, while root and the user 1000, in a network
 *                 namespace of its own, make the calls
 *   c.load=heard  the same four beside a process that adds rules and one that
 *                 passes events on as udevd does, and a listener to each
 *   c.load=none   a process of root that may not be ended takes every frame
 *                 with pipes it fills, and then makes each call until one fails
 *                 and times that one; a request that waits is ended by SIGKILL
 *   c.time=N      seconds of the first two, 15 unless given
 *   c.first=N     the first kind that c.load=none makes, in the order of
 *                 `other_names`, 0 unless given, for a part of it alone
 *
 * rach2.loglevel=4 beside it keeps the line for each address off the console,
 * which is slower than the calls.
 *
 * What is shared with call.c is taken from it whole. */
#define main call_main
#include "call.c"
#undef main
#include <arpa/inet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/syscall.h>

#define FRA_PRIORITY 6
#define HELD         300 /* what a caller has of one kind before it lets go */

enum { RECORD, FLOCK, TIMER, ROUTE, RULE, ADDR, HANDLE, UEVENT, OTHERS };
static const char *other_names[OTHERS] = { "fcntl", "flock", "timer_create", "route", "rule", "address",
                                            "open_by_handle_at", "uevent" };

struct others {
    volatile unsigned long calls[OTHERS], failed[OTHERS], errors[OTHERS][140];
    volatile double worst;
    volatile long cached;
    volatile int left; /* rules there at the end beside the first ones */
};
static struct others *counts;
static int nl = -1, bridge;

/* A request: its header, `n` bytes of body and attributes put after. */
struct ask {
    struct nlmsghdr h;
    char body[512];
};

static void ask_attr(struct ask *a, int type, const void *data, int len)
{
    struct rtattr *r = (struct rtattr *)((char *)a + NLMSG_ALIGN(a->h.nlmsg_len));

    r->rta_type = (unsigned short)type;
    r->rta_len = (unsigned short)RTA_LENGTH(len);
    memcpy(RTA_DATA(r), data, (size_t)len);
    a->h.nlmsg_len = NLMSG_ALIGN(a->h.nlmsg_len) + RTA_ALIGN(r->rta_len);
}

/* Send `a` and read its acknowledgement: 0, the error it has, or that of the
 * send as 1000 more. */
static int ask(struct ask *a, int type, int flags)
{
    static unsigned seq;
    char in[4096];
    struct nlmsghdr *h = (struct nlmsghdr *)in;
    ssize_t n;

    a->h.nlmsg_type = (unsigned short)type;
    a->h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | NLM_F_ACK | flags);
    a->h.nlmsg_seq = ++seq;
    if (send(nl, a, a->h.nlmsg_len, 0) < 0) {
        return 1000 + errno;
    }
    do {
        n = recv(nl, in, sizeof(in), 0);
        if (n < 0) {
            return 2000 + errno;
        }
    } while (h->nlmsg_seq != seq);
    return h->nlmsg_type == NLMSG_ERROR ? -((struct nlmsgerr *)NLMSG_DATA(h))->error : 3000;
}

/* Add or remove the `i`th route, rule or address. */
static int net_one(int kind, int i, int add)
{
    struct ask a;
    unsigned dst = htonl((kind == ADDR ? 0x0a090000u : 0x0a010000u) + (unsigned)i + 1), prio = 1000u + (unsigned)i;

    memset(&a, 0, sizeof(a));
    if (kind == ADDR) {
        struct ifaddrmsg *m = (struct ifaddrmsg *)a.body;

        a.h.nlmsg_len = NLMSG_LENGTH(sizeof(*m));
        m->ifa_family = AF_INET;
        m->ifa_prefixlen = 32;
        m->ifa_index = (unsigned)bridge;
        ask_attr(&a, IFA_LOCAL, &dst, 4);
        ask_attr(&a, IFA_ADDRESS, &dst, 4);
        return ask(&a, add ? RTM_NEWADDR : RTM_DELADDR, add ? NLM_F_CREATE | NLM_F_EXCL : 0);
    } else {
        struct rtmsg *m = (struct rtmsg *)a.body;

        a.h.nlmsg_len = NLMSG_LENGTH(sizeof(*m));
        m->rtm_family = AF_INET;
        m->rtm_table = kind == RULE ? 100 : RT_TABLE_MAIN;
        m->rtm_type = kind == RULE ? 1 /* FR_ACT_TO_TBL */ : RTN_BLACKHOLE;
        m->rtm_protocol = RTPROT_STATIC;
        if (kind == RULE) {
            ask_attr(&a, FRA_PRIORITY, &prio, 4);
            return ask(&a, add ? RTM_NEWRULE : RTM_DELRULE, add ? NLM_F_CREATE | NLM_F_EXCL : 0);
        }
        m->rtm_dst_len = 32;
        ask_attr(&a, RTA_DST, &dst, 4);
        return ask(&a, add ? RTM_NEWROUTE : RTM_DELROUTE, add ? NLM_F_CREATE | NLM_F_EXCL : 0);
    }
}

/* Open the netlink socket and make the bridge that gets the addresses. */
static void net_start(void)
{
    struct ask a;
    struct ifinfomsg *m = (struct ifinfomsg *)a.body;
    struct rtattr *info;
    int rc;

    nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
    memset(&a, 0, sizeof(a));
    a.h.nlmsg_len = NLMSG_LENGTH(sizeof(*m));
    ask_attr(&a, IFLA_IFNAME, "br7", 4);
    info = (struct rtattr *)((char *)&a + NLMSG_ALIGN(a.h.nlmsg_len));
    ask_attr(&a, IFLA_LINKINFO, "", 0);
    ask_attr(&a, IFLA_INFO_KIND, "bridge", 6);
    info->rta_len = (unsigned short)((char *)&a + a.h.nlmsg_len - (char *)info);
    rc = ask(&a, RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL);
    for (bridge = 1; bridge < 200; bridge++) {
        char in[4096];
        struct nlmsghdr *h = (struct nlmsghdr *)in;

        memset(&a, 0, sizeof(a));
        a.h.nlmsg_len = NLMSG_LENGTH(sizeof(*m));
        a.h.nlmsg_type = RTM_GETLINK;
        a.h.nlmsg_flags = NLM_F_REQUEST;
        m->ifi_index = bridge;
        send(nl, &a, a.h.nlmsg_len, 0);
        if (recv(nl, in, sizeof(in), 0) > 0 && h->nlmsg_type == RTM_NEWLINK && memmem(in, h->nlmsg_len, "br7", 4)) {
            break;
        }
    }
    if (rc != 0 || bridge == 200) {
        printf("OTHER no bridge: %d\n", rc);
    }
}

static int held_fd[HELD], held_open[HELD];
static timer_t held_timer[HELD];
static int lock_fd, tree_fd, uevent_fd;

/* A file handle, as fcntl.h's struct with room for its bytes. */
static struct {
    unsigned bytes;
    int type;
    unsigned char f[128];
} handle;

/* Make a file four directories below `top` and take its handle, and open a
 * disk's uevent file. */
static void found_start(const char *top)
{
    char path[64];
    int i, id, fd;

    strcpy(path, top);
    for (i = 0; i < 4; i++) {
        strcat(path, "/d");
        mkdir(path, 0755);
    }
    strcat(path, "/f");
    fd = open(path, O_RDWR | O_CREAT, 0644);
    close(fd);
    handle.bytes = sizeof(handle.f);
    tree_fd = open(top, O_RDONLY);
    uevent_fd = open("/sys/class/block/disk0/uevent", O_WRONLY);
    if (syscall(SYS_name_to_handle_at, AT_FDCWD, path, &handle, &id, 0) != 0 || tree_fd < 0 || uevent_fd < 0) {
        perror("OTHER handle and uevent");
    }
}

/* Whether `kind` takes any number, and not one below HELD alone. */
static int any_number(int kind)
{
    return kind == RECORD || (kind >= ROUTE && kind <= ADDR);
}

/* Take the `i`th of `kind`, or with `add` 0 let it go: 0 or its error. */
static int other(int kind, int i, int add)
{
    struct flock l = { 0 };
    struct sigevent ev = { 0 };

    switch (kind) {
    case RECORD:
        l.l_type = add ? F_WRLCK : F_UNLCK;
        l.l_whence = SEEK_SET;
        l.l_start = 2 * i;
        l.l_len = 1;
        return fcntl(lock_fd, F_SETLK, &l) != 0 ? errno : 0;
    case FLOCK:
        return flock(held_fd[i], add ? LOCK_SH | LOCK_NB : LOCK_UN) != 0 ? errno : 0;
    case TIMER:
        ev.sigev_notify = SIGEV_NONE;
        return (add ? timer_create(CLOCK_MONOTONIC, &ev, &held_timer[i]) : timer_delete(held_timer[i])) ? errno : 0;
    case HANDLE:
        if (!add) {
            return close(held_open[i]) != 0 ? errno : 0;
        }
        held_open[i] = (int)syscall(SYS_open_by_handle_at, tree_fd, &handle, O_RDONLY);
        return held_open[i] < 0 ? errno : 0;
    case UEVENT:
        return add && write(uevent_fd, "change", 6) != 6 ? errno : 0;
    default:
        return net_one(kind, i, add);
    }
}

static void files(void)
{
    char path[64];
    int i;

    snprintf(path, sizeof(path), "/tmp/lock.%d", (int)getpid());
    lock_fd = open(path, O_RDWR | O_CREAT, 0600);
    for (i = 0; i < HELD; i++) {
        held_fd[i] = open(path, O_RDWR);
    }
    if (lock_fd < 0 || held_fd[HELD - 1] < 0) {
        perror("OTHER files");
    }
}

/* Be the user 1000, in a user and a network namespace of its own. */
static void user_start(void)
{
    if (setgid(1000) != 0 || setuid(1000) != 0 || unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) {
        perror("OTHER user");
    }
}

/* Take and let go of each kind from `first` to `last` without end. */
static void other_caller(struct others *c, int first, int last)
{
    int kind = first, i, got, most, error;
    double t;

    for (;; kind = kind == last ? first : kind + 1) {
        most = kind == TIMER ? 60 : HELD;
        for (got = 0; got < most; got++) {
            t = now();
            error = other(kind, got, 1);
            t = now() - t;
            c->worst = t > c->worst ? t : c->worst;
            c->calls[kind]++;
            if (error) {
                c->failed[kind]++;
                c->errors[kind][error % 1000 < 140 ? error % 1000 : 139]++;
                c->cached = field("/proc/meminfo", "Cached");
                break;
            }
        }
        for (i = 0; i < got; i++) {
            error = other(kind, i, 0);
            if (error) {
                printf("OTHER %s %d could not be let go: %d\n", other_names[kind], i, error);
                fflush(stdout);
            }
        }
    }
}

/* Fill 12 MiB of pipes and close them, without end. */
static void filler(void)
{
    static char block[1 << 16];
    struct rlimit many = { 100000, 100000 };
    int fd[400], i, n;

    setrlimit(RLIMIT_NOFILE, &many);
    for (;;) {
        for (n = 0; n < 384; n += 2) {
            if (pipe2(fd + n, O_NONBLOCK) != 0) {
                break;
            }
            if (write(fd[n + 1], block, sizeof(block)) < 0) {
                n += 2;
                break;
            }
        }
        for (i = 0; i < n; i++) {
            close(fd[i]);
        }
    }
}

/* What the listeners had: the datagrams read, the receives that
 * failed with ENOBUFS, and for the monitor of events those sent to it and the
 * sends that failed. */
struct heard {
    volatile unsigned long read, missed, sent, unsent;
};
static struct heard *heard;

/* Read what comes to `groups` of `protocol` without end, twenty times a second,
 * so that the queue grows and takes new frames, with room for 8 MiB of it, so
 * that a full queue is not why something is missed. */
static void listener(struct heard *h, int protocol, unsigned groups)
{
    static char got[1 << 16];
    struct sockaddr_nl at = { AF_NETLINK, 0, 0, groups };
    int room = 8 << 20, fd = socket(AF_NETLINK, SOCK_RAW, protocol);

    if (setsockopt(fd, SOL_SOCKET, SO_RCVBUFFORCE, &room, sizeof(room)) != 0 ||
        bind(fd, (struct sockaddr *)&at, sizeof(at)) != 0) {
        perror("OTHER listener");
    }
    mlockall(MCL_CURRENT);
    for (;;) {
        if (recv(fd, got, sizeof(got), MSG_DONTWAIT) >= 0) {
            h->read++;
        } else if (errno == EAGAIN) {
            usleep(50000);
        } else {
            h->missed += errno == ENOBUFS;
        }
    }
}

/* Send events to the monitors, as udevd does, sixteen at a time. */
static void event_sender(struct heard *h)
{
    static char event[600] = "add@/devices/model";
    struct sockaddr_nl to = { AF_NETLINK, 0, 0, 2 };
    struct timespec gap = { 0, 200000 };
    int i, fd = socket(AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT);

    mlockall(MCL_CURRENT);
    for (;; nanosleep(&gap, NULL)) {
        for (i = 0; i < 16; i++) {
            if (sendto(fd, event, sizeof(event), 0, (struct sockaddr *)&to, sizeof(to)) < 0) {
                h->unsent++;
            } else {
                h->sent++;
            }
        }
    }
}

static void other_burst(int seconds, int hear)
{
    pid_t pids[16];
    double end;
    int i, k, e, n = 0;

    fill(field("/proc/meminfo", "MemTotal"));
    for (i = 0; !hear && i < 7; i++) { /* root's locks, timers and requests, the user's, and root's files */
        pids[n] = fork();
        if (pids[n++] == 0) {
            if (i == 6) {
                found_start("/tmp/mnt");
                other_caller(&counts[i], HANDLE, UEVENT);
            }
            files();
            if (i >= 3) {
                user_start();
            }
            if (i % 3 == 2) {
                net_start();
            }
            other_caller(&counts[i], i % 3 == 0 ? RECORD : i % 3 == 1 ? TIMER : ROUTE,
                         i % 3 == 0 ? FLOCK : i % 3 == 1 ? TIMER : ADDR);
        }
    }
    heard = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    for (i = 0; hear && i < 4; i++) {
        pids[n] = fork();
        if (pids[n++] == 0) {
            if (i == 0) { /* the group of IPv4's rules */
                listener(&heard[0], NETLINK_ROUTE, 1u << 7);
            } else if (i == 1) {
                listener(&heard[1], NETLINK_KOBJECT_UEVENT, 2);
            }
            usleep(200000);
            if (i == 2) {
                event_sender(&heard[1]);
            }
            net_start();
            other_caller(&counts[0], RULE, RULE);
        }
    }
    sleep(1);
    for (i = 0; i < 4; i++) {
        pids[n] = fork();
        if (pids[n++] == 0) {
            filler();
        }
    }
    for (end = now() + seconds; now() < end;) {
        usleep(50000);
        fill(8192);
    }
    for (i = 0; i < n; i++) {
        if (waitpid(pids[i], NULL, WNOHANG) != 0) {
            printf("OTHER process %d ended\n", i);
        }
        kill(pids[i], SIGKILL);
        waitpid(pids[i], NULL, 0);
    }
    for (k = 0; k < OTHERS; k++) {
        for (i = 0; i < 7; i++) {
            if (counts[i].calls[k] == 0) {
                continue;
            }
            printf("OTHER %s %s: %lu calls, %lu failed", i < 3 || i == 6 ? "root" : "user", other_names[k],
                   counts[i].calls[k], counts[i].failed[k]);
            for (e = 0; e < 140; e++) {
                if (counts[i].errors[k][e]) {
                    printf(", %s %lu", strerror(e), counts[i].errors[k][e]);
                }
            }
            if (counts[i].failed[k]) {
                printf(", cached then %ld KiB", counts[i].cached);
            }
            printf(", longest %.2f s\n", counts[i].worst);
        }
    }
    if (hear) {
        printf("OTHER notices of rules: %lu read, ENOBUFS %lu\n", heard[0].read, heard[0].missed);
        printf("OTHER events to a monitor: %lu sent, %lu failed, %lu read, ENOBUFS %lu\n",
               heard[1].sent, heard[1].unsent, heard[1].read, heard[1].missed);
    }
    printf("OTHER oom_kill %ld\n", field("/proc/vmstat", "oom_kill"));
}

/* Take every frame, and time the call of each kind that then fails. The file
 * opened by its handle is on tmpfs, since ext2 asks for a block's buffer until
 * it has one, which here is never. */
static void other_none(void)
{
    struct rlimit many = { 100000, 100000 };
    struct timespec tick = { 0, 10000000 };
    volatile int *full = (volatile int *)(seen + 1);
    unsigned long kib;
    int error = 0, st, i, k, spare[2];
    double t = 0;
    pid_t holder, late;
    static char block[1 << 16];

    adjust("-1000");
    mkdir("/tmp/shm", 0755);
    if (mount("tmpfs", "/tmp/shm", "tmpfs", 0, NULL) != 0) {
        perror("OTHER tmpfs");
    }
    holder = fork();
    if (holder == 0) {
        setrlimit(RLIMIT_NOFILE, &many);
        files();
        net_start();
        found_start("/tmp/shm");
        for (k = 0; k < OTHERS; k++) {
            other(k, 0, 1);
            other(k, 0, 0);
        }
        if (pipe2(spare, O_NONBLOCK) != 0 || write(spare[1], block, sizeof(block)) < 0) {
            perror("OTHER spare");
        }
        printf("OTHER ");
        mlockall(MCL_CURRENT);
        take(&error, &kib);
        printf("%lu MiB in pipes\n", kib / 1024);
        for (k = option("c.first=", 0); k < OTHERS; k++) {
            if (k == ROUTE) { /* the send's own room, which a request needs first */
                close(spare[0]);
                close(spare[1]);
            }
            for (i = 0, error = 0; i < (any_number(k) ? 4000 : HELD) && !error; i++) {
                t = now();
                error = other(k, i, 1);
                t = now() - t;
            }
            printf("OTHER %s %d then: %s%s after %.2f s\n", other_names[k], i,
                   error >= 1000 ? "the send: " : "", error ? strerror(error % 1000) : "made", t);
        }
        fflush(stdout);
        *full = 1;
        for (;;) {
            nanosleep(&tick, NULL);
        }
    }
    late = fork();
    if (late == 0) {
        files();
        user_start();
        net_start();
        mlockall(MCL_CURRENT);
        while (!*full) {
            nanosleep(&tick, NULL);
        }
        for (i = 0;; i++) {
            net_one(RULE, i, 1);
        }
    }
    mlockall(MCL_CURRENT);
    while (!*full) {
        nanosleep(&tick, NULL);
    }
    sleep(2);
    t = now();
    kill(late, SIGKILL);
    waitpid(late, &st, 0);
    printf("OTHER a request that waits ends %.2f s after SIGKILL\n", now() - t);
    kill(holder, SIGKILL);
    waitpid(holder, &st, 0);
    files();
    net_start();
    found_start("/tmp/shm");
    for (k = 0; k < OTHERS; k++) {
        for (i = 0, error = 0; i < 70 && !error; i++) {
            t = now();
            error = other(k, k >= ROUTE && any_number(k) ? 5000 + i : i, 1);
            t = now() - t;
        }
        printf("OTHER %s with the frames back: %d made, then %s after %.2f s\n", other_names[k],
               error ? i - 1 : i, error ? strerror(error % 1000) : "no error", t);
    }
    printf("OTHER oom_kill %ld\n", field("/proc/vmstat", "oom_kill"));
}

int main(void)
{
    mkdir("/proc", 0755);
    mkdir("/tmp", 01777);
    mkdir("/tmp/mnt", 0755);
    if (access("/proc/cmdline", R_OK) != 0) {
        mount("proc", "/proc", "proc", 0, NULL);
    }
    mkdir("/sys", 0755);
    if (access("/sys/class", R_OK) != 0) {
        mount("sysfs", "/sys", "sysfs", 0, NULL);
    }
    field("/proc/cmdline", "none");
    memcpy(cmd, text, sizeof(cmd) - 1);
    seen = mmap(NULL, 1u << 16, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    counts = mmap(NULL, 1u << 17, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mount("/dev/disk0", "/tmp/mnt", "ext2", 0, NULL) != 0) {
        perror("mount");
    }
    if (strstr(cmd, "c.load=none")) {
        other_none();
    } else {
        other_burst(option("c.time=", 15), strstr(cmd, "c.load=heard") != NULL);
    }
    printf("OTHER end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
