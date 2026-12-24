/*
 * races.c: each race of seccomp's filters, of the eBPF programs, maps and
 * attachments and of a clone into a group, forced once with its protection off
 * and once with it, on a kernel with the holds of hold.py; then a program whose
 * last socket ends in an arrival. The init of a guest of ../last-reads/guest.sh.
 *
 * One thread is held at a spot between a look and the change that rests on it,
 * and another makes the call that would come between. `early` below says that
 * its call ended before the first went on. Powers off.
 */
#define main devbpf_main
#include "tests/cases/machine/devbpf_guest.c"
#undef main
#include "setup.h"
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/prctl.h>
#include <time.h>

#define G CG "/race"

static volatile int done, ready, over, held_done, counted;
static int wrongs[2], met, unmet, race_off, race_spot;
static long ra, rb; /* the answers of the held call and of the other */

static long ctl(int cmd, long off, long spot)
{
    return prctl(0x52414346, cmd, off, spot, 0);
}

static void ms(int n)
{
    struct timespec t = {n / 1000, n % 1000 * 1000000L};

    nanosleep(&t, NULL);
}

/* Keep the caller on processor `cpu`, so that none waits for another's. */
static void on(int cpu)
{
    cpu_set_t set;

    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    sched_setaffinity(0, sizeof(set), &set);
}

struct pair {
    void (*call)(void);
    void (*after)(void); /* what the other thread looks at once both ended */
};

static void *rival_main(void *arg)
{
    struct pair *p = arg;

    on(1);
    ready = 1;
    while (ctl(2, 0, 0) != 1) {
        if (over) {
            return NULL;
        }
    }
    ctl(11, 0, 0);
    while (!counted && !over) {
    }
    p->call();
    done = 1;
    while (!held_done) { /* no call, whose filters the held one may free */
    }
    if (p->after) {
        p->after();
    }
    return NULL;
}

static void *held_main(void *arg)
{
    on(2);
    ctl(1, race_off, race_spot);
    ((void (*)(void))(uintptr_t)arg)();
    held_done = 1;
    return NULL;
}

/* Run `held`, stopped at `spot`, and `rival` once it stands there: 1 when the
 * rival's call ended before the held one went on, 0 when it waited, -1 when the
 * held call never came to the spot. */
static int meet(int off, int spot, void (*held)(void), void (*rival)(void), void (*after)(void))
{
    struct pair p = {rival, after};
    pthread_t a, b;
    int early = 0;

    on(0);
    done = ready = over = held_done = counted = 0;
    ra = rb = 0;
    race_off = off;
    race_spot = spot;
    ctl(1, off, 0);
    fflush(stdout);
    pthread_create(&b, NULL, rival_main, &p);
    while (!ready) {
        ms(1);
    }
    pthread_create(&a, NULL, held_main, (void *)(uintptr_t)held);
    while (ctl(2, 0, 0) != 1) {
        if (held_done && ctl(2, 0, 0) != 1) {
            printf("races: unmet: the hold is in state %ld\n", ctl(2, 0, 0));
            over = 1;
            pthread_join(a, NULL);
            pthread_join(b, NULL);
            return -1;
        }
    }
    ctl(11, 0, 0);
    counted = 1;
    while (ctl(2, 0, 0) == 1 && !early) {
        early = done && ctl(2, 0, 0) == 1; /* the first look may be old */
    }
    ctl(3, 0, 0);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    return early;
}

static void verdict(const char *what, int off, int early, int wrong, const char *text)
{
    printf("races: %-34s protection %-3s the other %-7s %-5s %s\n", what, off ? "off" : "on",
           early < 0 ? "-" : early ? "went on" : "waited",
           early < 0 ? "UNMET" : wrong ? "WRONG" : "right", text);
    fflush(stdout);
    early < 0 ? unmet++ : met++;
    wrongs[off != 0] += early >= 0 && wrong;
}

/* ---- Two filters installed at once, one of them for every thread ---- */

struct classic {
    uint16_t code;
    uint8_t jt, jf;
    uint32_t k;
};

static long refused[2];

/* Fail call `nr` with `error` from now on. */
static long install(int nr, int error, int flags)
{
    struct classic f[] = {
        {0x20, 0, 0, 0}, {0x15, 0, 1, (uint32_t)nr}, {0x06, 0, 0, 0x00050000u | (unsigned)error},
        {0x06, 0, 0, 0x7fff0000u}};
    struct {
        unsigned short len;
        struct classic *f;
    } prog = {4, f};
    long rc = syscall(SYS_seccomp, 1, flags, &prog);

    return rc < 0 ? -errno : rc;
}
static void install_all(void) { ra = install(SYS_getpgid, 78, 1); }
static void install_own(void) { rb = install(SYS_getppid, 77, 0); }
static void look_filters(void)
{
    refused[0] = syscall(SYS_getppid) < 0 ? errno : 0;
    refused[1] = syscall(SYS_getpgid, 0) < 0 ? errno : 0;
}

static void race_tsync(int off)
{
    long out[5] = {-1, 0, 0, 0, 0};
    char text[120];
    int fd[2];
    pid_t child;

    /* In a process of its own, which keeps the filters. */
    check(pipe(fd) == 0, "pipe");
    child = fork();
    if (child == 0) {
        prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
        out[0] = meet(off, 1, install_all, install_own, look_filters);
        out[1] = ra;
        out[2] = rb;
        out[3] = refused[0];
        out[4] = refused[1];
        _exit(write(fd[1], out, sizeof(out)) != sizeof(out));
    }
    waitpid(child, NULL, 0);
    close(fd[1]);
    check(read(fd[0], out, sizeof(out)) == sizeof(out), "the answers of the filters");
    close(fd[0]);
    snprintf(text, sizeof(text), "installs answer %ld and %ld; its calls then get %ld and %ld",
             out[1], out[2], out[3], out[4]);
    verdict("a TSYNC beside an install", off, (int)out[0], out[2] == 0 && out[3] != 77, text);
}

/* ---- The list of programs ---- */

static uint32_t id_of(int fd)
{
    struct info_attr a;
    uint8_t info[232];
    uint32_t id;

    memset(info, 0, sizeof(info));
    memset(&a, 0, sizeof(a));
    a.fd = (uint32_t)fd;
    a.len = sizeof(info);
    a.info = (uintptr_t)info;
    check(bpf(BPF_OBJ_GET_INFO_BY_FD, &a, sizeof(a)) == 0, "information");
    memcpy(&id, info + 4, 4);
    return id;
}

static long by_id(uint32_t id)
{
    struct id_attr a;

    memset(&a, 0, sizeof(a));
    a.id = id;
    return bpf(BPF_PROG_GET_FD_BY_ID, &a, sizeof(a));
}

static uint32_t next_id(uint32_t id)
{
    struct id_attr a;

    memset(&a, 0, sizeof(a));
    a.id = id;
    return bpf(BPF_PROG_GET_NEXT_ID, &a, sizeof(a)) == 0 ? a.next : 0;
}

static void load_a(void) { ra = load_deny(); }
static void load_b(void) { rb = load_deny(); }

static void race_list(int off)
{
    int early = meet(off, 2, load_a, load_b, NULL);
    long a, b;
    char text[120];

    check(ra >= 0 && rb >= 0, "two loads");
    a = by_id(id_of((int)ra));
    b = by_id(id_of((int)rb));
    snprintf(text, sizeof(text), "opened by their ids: %s and %s", a >= 0 ? "yes" : "no",
             b >= 0 ? "yes" : "no");
    verdict("two loads", off, early, a < 0 || b < 0, text);
    close((int)a);
    close((int)b);
    close((int)ra);
    close((int)rb);
}

static int one;
static uint32_t one_id;
static void close_one(void) { ra = close(one); }
static void open_by_id(void) { rb = by_id(one_id); }

static void race_last(int off)
{
    char text[120];
    int early;

    one = load_deny();
    one_id = id_of(one);
    early = meet(off, 3, close_one, open_by_id, NULL);
    snprintf(text, sizeof(text), "the open by id answers %s, %ld freed with a reference",
             rb >= 0 ? "a descriptor" : strerror((int)-rb), ctl(14, 0, 0));
    verdict("an open by id and the last close", off, early, ctl(14, 0, 0) != 0, text);
    if (rb >= 0) {
        close((int)rb);
    }
}

/* ---- The maps ---- */

static int map;
static uint32_t keys[3] = {0x11111111, 0x22222222, 0x33333333};
static uint64_t v1 = 1, v2 = 2;

static void put_a(void) { ra = elem(BPF_MAP_UPDATE_ELEM, map, &keys[0], &v1, MAP_NOEXIST); }
static void put_b(void) { rb = elem(BPF_MAP_UPDATE_ELEM, map, &keys[0], &v2, MAP_NOEXIST); }
static void del_a(void) { ra = elem(BPF_MAP_DELETE_ELEM, map, &keys[0], NULL, 0); }
static void del_b(void) { rb = elem(BPF_MAP_DELETE_ELEM, map, &keys[0], NULL, 0); }

static void race_put(int off)
{
    char text[120];
    uint64_t v = 0;
    int early, left;

    map = map_make(MAP_HASH, 4, 4, 0);
    check(map >= 0, "a hash");
    early = meet(off, 4, put_a, put_b, NULL);
    elem(BPF_MAP_DELETE_ELEM, map, &keys[0], NULL, 0);
    left = elem(BPF_MAP_LOOKUP_ELEM, map, &keys[0], &v, 0) == 0;
    snprintf(text, sizeof(text), "they answer %ld and %ld; the key %s after its deletion", ra, rb,
             left ? "is there" : "is gone");
    verdict("one new key put twice", off, early, (ra == 0 && rb == 0) || left, text);
    close(map);
}

static void race_delete(int off)
{
    char text[120];
    uint64_t v;
    int early, i, left = 0;

    map = map_make(MAP_HASH, 4, 4, 0);
    for (i = 0; i < 3; i++) {
        check(elem(BPF_MAP_UPDATE_ELEM, map, &keys[i], &v1, 0) == 0, "fill the hash");
    }
    early = meet(off, 5, del_a, del_b, NULL);
    left += elem(BPF_MAP_LOOKUP_ELEM, map, &keys[1], &v, 0) == 0;
    left += elem(BPF_MAP_LOOKUP_ELEM, map, &keys[2], &v, 0) == 0;
    snprintf(text, sizeof(text), "they answer %ld and %ld; %d of the 2 other keys left", ra, rb,
             left);
    verdict("one key deleted twice", off, early, left != 2, text);
    close(map);
}

struct trie_key {
    uint32_t bits;
    uint8_t a[4];
};
static struct trie_key nets[2] = {{8, {10, 0, 0, 0}}, {8, {11, 0, 0, 0}}};
static void net_a(void) { ra = elem(BPF_MAP_UPDATE_ELEM, map, &nets[0], &v1, 0); }
static void net_b(void) { rb = elem(BPF_MAP_UPDATE_ELEM, map, &nets[1], &v2, 0); }

static void race_trie(int off)
{
    char text[120];
    int early;

    map = map_make(MAP_LPM, 8, 1, MAP_NO_PREALLOC);
    check(map >= 0, "a trie");
    early = meet(off, 6, net_a, net_b, NULL);
    snprintf(text, sizeof(text), "room for 1 prefix; the two answer %ld and %ld", ra, rb);
    verdict("two prefixes for one place", off, early, ra == 0 && rb == 0, text);
    close(map);
}

/* ---- The attachments ---- */

static int group, p1, p2, listed;
static void attach_multi(void) { ra = attach(BPF_PROG_ATTACH, group, p1, F_ALLOW_MULTI, -1); }
static void attach_alone(void) { rb = attach(BPF_PROG_ATTACH, group, p2, 0, -1); }
static void detach_a(void) { ra = attach(BPF_PROG_DETACH, group, p1, 0, -1); }
static void detach_b(void) { rb = attach(BPF_PROG_DETACH, group, p1, 0, -1); }
static void list_a(void) { listed = query(group, 0, NULL, NULL); }

static void groups(void)
{
    check(mkdir(G, 0755) == 0, "a group");
    group = group_fd(G);
    p1 = load_deny();
    p2 = load_deny();
    check(group >= 0 && p1 >= 0 && p2 >= 0, "two programs");
}

static void groups_end(void)
{
    close(p1);
    close(p2);
    close(group);
    check(rmdir(G) == 0, "remove the group");
}

static void race_attach(int off)
{
    char text[120];
    uint32_t flags;
    int early, n;

    groups();
    early = meet(off, 7, attach_multi, attach_alone, NULL);
    n = query(group, 0, NULL, &flags);
    snprintf(text, sizeof(text), "they answer %ld and %ld; %d attached with flags %u", ra, rb, n,
             flags);
    verdict("one attached alone, one with others", off, early, n != 1, text);
    groups_end();
}

static void race_detach(int off)
{
    char text[120];
    int early;

    groups();
    check(attach(BPF_PROG_ATTACH, group, p1, 0, -1) == 0, "attach");
    early = meet(off, 8, detach_a, detach_b, NULL);
    snprintf(text, sizeof(text), "they answer %ld and %ld; %ld times a freed link", ra, rb,
             ctl(14, 0, 0));
    verdict("one program detached twice", off, early, ctl(14, 0, 0) != 0, text);
    groups_end();
}

static void race_query(int off)
{
    char text[120];
    int early;

    groups();
    check(attach(BPF_PROG_ATTACH, group, p1, 0, -1) == 0, "attach");
    early = meet(off, 9, list_a, detach_b, NULL);
    snprintf(text, sizeof(text), "%d listed, the detach %ld; %ld times a freed link", listed, rb,
             ctl(14, 0, 0));
    verdict("a query beside a detach", off, early, ctl(14, 0, 0) != 0, text);
    groups_end();
}

/* ---- The counts ---- */

static int s1, s2, prog;
static void user_a(void) { ra = load_sock_filter(map); }
static void user_b(void) { rb = load_sock_filter(map); }
static void filter_a(void) { ra = attach_filter(s1, prog, sizeof(int)); }
static void filter_b(void) { rb = attach_filter(s2, prog, sizeof(int)); }

/* The verdict of the count behind `fd`, which should be `want`; a count too
 * small is put right, so that nothing is freed in use. */
static void count_is(const char *what, int off, int early, int fd, long want)
{
    char text[120];
    long n = ctl(20, fd, 0);

    snprintf(text, sizeof(text), "%ld references counted, %ld held", n, want);
    verdict(what, off, early, n != want, text);
    while (n > 0 && n < want) {
        n = ctl(21, fd, 0);
    }
}

static void race_map_refs(int off)
{
    int early;

    map = map_make(MAP_HASH, 4, 4, 0);
    early = meet(off, 10, user_a, user_b, NULL);
    count_is("two loads of one map", off, early, map, 3);
    close((int)ra);
    close((int)rb);
    close(map);
}

static void race_prog_refs(int off)
{
    int early;

    map = map_make(MAP_HASH, 4, 4, 0);
    prog = load_sock_filter(map);
    s1 = socket(AF_INET, SOCK_DGRAM, 0);
    s2 = socket(AF_INET, SOCK_DGRAM, 0);
    early = meet(off, 11, filter_a, filter_b, NULL);
    count_is("one program on two sockets", off, early, prog, 3);
    close(s1);
    close(s2);
    close(prog);
    close(map);
}

static struct sockaddr_in at;
static int listener, client, peer;

/* A TCP listener on lo with a filter that keeps every segment, or with `half`
 * those with SYN or RST alone, so that no connection leaves SYN_RCVD. */
static void listen_filtered(int half)
{
    const struct insn keep[] = {I(MOV64K, 0, 0, 0, 0xffff), I(EXIT, 0, 0, 0, 0)};
    const struct insn some[] = {I(MOV64X, 6, 1, 0, 0), I(LDABSW, 0, 0, 0, 12),
                                I(AND32K, 0, 0, 0, 0x00060000), I(EXIT, 0, 0, 0, 0)};
    socklen_t len = sizeof(at);

    prog = load_as(TYPE_SOCKET_FILTER, half ? some : keep, half ? 4 : 2, NULL, 0);
    check(prog >= 0, "a filter of segments");
    listener = socket(AF_INET, SOCK_STREAM, 0);
    memset(&at, 0, sizeof(at));
    at.sin_family = AF_INET;
    at.sin_addr.s_addr = htonl(0x7f000001);
    check(attach_filter(listener, prog, sizeof(int)) == 0 &&
              bind(listener, (struct sockaddr *)&at, len) == 0 && listen(listener, 8) == 0 &&
              getsockname(listener, (struct sockaddr *)&at, &len) == 0,
          "a filtered listener");
}

static int dial(void)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);

    check(connect(fd, (struct sockaddr *)&at, sizeof(at)) == 0, "connect");
    return fd;
}

static void reset_peer(void)
{
    struct linger l = {1, 0};

    setsockopt(peer, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    ra = close(peer);
}
static void dial_more(void) { rb = dial(); }

static void race_shares(int off)
{
    int early;

    listen_filtered(0);
    client = dial();
    peer = accept(listener, NULL, NULL);
    check(peer >= 0 && ctl(20, listener, 0) == 2, "two shares");
    early = meet(off, 12, reset_peer, dial_more, NULL);
    count_is("a share ended beside a new one", off, early, listener, 2);
    close((int)rb);
    close(client);
    close(prog);
    close(listener);
}

/* ---- A clone into a group beside its removal ---- */

struct clone3_args {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid,
        set_tid_size, cgroup;
};

static void clone_in(void)
{
    struct clone3_args a;

    memset(&a, 0, sizeof(a));
    a.flags = 0x200000000ull; /* CLONE_INTO_CGROUP */
    a.exit_signal = SIGCHLD;
    a.cgroup = (uint64_t)group;
    ra = syscall(435, &a, sizeof(a));
    if (ra == 0) {
        for (;;) {
            pause();
        }
    }
    ra = ra < 0 ? -errno : ra;
}
static void remove_group(void) { rb = rmdir(G) == 0 ? 0 : -errno; }

static void race_clone(int off)
{
    char text[120];
    int early;

    check(mkdir(G, 0755) == 0, "a group");
    group = group_fd(G);
    early = meet(off, 13, clone_in, remove_group, NULL);
    snprintf(text, sizeof(text), "the clone %s, the removal answers %ld",
             ra > 0 ? "made a child" : strerror((int)-ra), rb);
    verdict("a clone into a group removed", off, early, ra > 0 && rb == 0, text);
    if (ra > 0) {
        kill((pid_t)ra, SIGKILL);
        waitpid((pid_t)ra, NULL, 0);
    }
    close(group);
    if (rb) {
        rmdir(G);
    }
}

/* ---- A program whose last socket ends in an arrival ---- */

/* The client of a half-open connection resets it, once the listener has given
 * its filter up: the segment's arrival frees the connection's socket, which had
 * the program's last reference. */
static void last_in_arrival(void)
{
    struct linger l = {1, 0};
    long works = ctl(22, 0, 0);
    uint32_t id;
    int i, zero = 0;

    listen_filtered(1);
    id = id_of(prog);
    client = dial();
    check(ctl(20, listener, 0) == 2, "two shares");
    check(setsockopt(listener, SOL_SOCKET, OPT_DETACH_BPF, &zero, sizeof(zero)) == 0, "detach");
    close(prog);
    check(next_id(id - 1) == id, "the program lives by its last socket");
    setsockopt(client, SOL_SOCKET, SO_LINGER, &l, sizeof(l));
    close(client);
    for (i = 0; i < 2000 && (next_id(id - 1) == id || ctl(22, 0, 0) == works); i++) {
        ms(1);
    }
    printf("races: the last socket ended: the program is %s the list, %ld freed by a work\n",
           next_id(id - 1) == id ? "ON" : "off", ctl(22, 0, 0) - works);
    fflush(stdout);
    close(listener);
}

int main(int argc, char **argv)
{
    static void (*const races[])(int) = {
        race_list,   race_last,  race_put,      race_delete,    race_trie,   race_attach,
        race_detach, race_query, race_map_refs, race_prog_refs, race_shares, race_clone,
        race_tsync};
    static const int offs[] = {2, 4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 1};
    unsigned i;

    if (argc > 1) {
        return devbpf_main(argc, argv);
    }
    setup();
    /* Every race first with its protection, then without. */
    for (i = 0; i < 2 * sizeof(offs) / sizeof(offs[0]); i++) {
        unsigned n = i % (sizeof(offs) / sizeof(offs[0]));

        if (i == sizeof(offs) / sizeof(offs[0])) {
            last_in_arrival();
        }
        races[n](i == n ? 0 : offs[n]);
    }
    printf("races: %d met, %d unmet; %d wrong with the protection, %d without\n", met, unmet,
           wrongs[0], wrongs[1]);
    fflush(stdout);
    reboot(RB_POWER_OFF);
    return 0;
}
