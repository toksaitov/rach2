/**
 * inotifyloadmusl: a manual check that inotify loses no event and reports
 * none twice while watches are added and removed beside the opens, reads,
 * writes, closes, renames, links and unlinks they report
 * (rach2/sys/io/inotify.c).
 *
 * Usage: inotifyloadmusl TYPE DEVICE SECONDS [bare] [nolink]
 *        inotifyloadmusl dir PATH SECONDS [bare] [nolink]
 *
 * It mounts DEVICE, a volume of TYPE with nothing on it to keep, or `none`
 * for tmpfs, or works in the empty directory PATH, and runs there:
 *
 *     WORKERS  threads that make the same calls in turn, STEPS to a round,
 *              on files of their own in the two directories all share: a
 *              file made, written, read, closed, renamed, linked and removed
 *              under a new name each round, and one kept, opened by its
 *              path, below a directory's descriptor, through a symbolic link
 *              and through a bind mount in turn;
 *     a standing watcher, which watches both directories and each kept file
 *              for every event from before the first call to the last;
 *     COMERS   threads that add a watch of one of these for some or all
 *              events, let the workers go on, remove it and judge what came.
 *
 * With `bare` there is no standing watcher, so that the file system goes from
 * no watch to its first and back. With `nolink` no file is opened through a
 * symbolic link, for a kernel that reports such an open to the file's own
 * watches alone.
 *
 * No clock judges. A worker counts each call before it begins and again when
 * it has returned, and what each call reports is fixed. So the standing
 * watcher must read exactly each worker's events in their order, and a watch
 * that came and went every event of the calls that began after its add
 * returned and ended before its removal began, none of those that ended
 * before the one or began after the other, and of those between any, in
 * order. The two events of a rename must have one cookie that no other has.
 * After its removal a watch must report IN_IGNORED once.
 *
 * With `bare` a directory's watch is not asked for the reads, writes and
 * close of a file opened before it was added, whose name the kernel records
 * only for a file system with a watch (rach2/sys/io/Readme.md). Two equal
 * events with none between them are one, as Linux merges them, so an event
 * reported twice is seen only when another worker's came between.
 *
 * It prints its counts every ten seconds, then INOTIFYLOADMUSL OK, and exits
 * 0, or INOTIFYLOADMUSL FAIL and exits 1. Run it as root on a machine of four
 * processors:
 *
 *     exec /musl/inotifyloadmusl ext2 /dev/disk0 60
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define WORKERS 4u
#define COMERS  3u
#define STEPS   24u
#define AHEAD   600u /* the calls a worker may be ahead of the standing watcher */
#define DIRS    2u
#define KEPT    2u /* the place of a worker's kept file, after the directories */
#define PLACES  3u
#define NAME    40u
#define AFTER   12u        /* the events shown after one the standing watcher did not expect */
#define QUEUE   (1u << 20) /* the events a queue may hold, for the run */
#define LIMIT   "/proc/sys/fs/inotify/max_queued_events"

/* One event of a call: where, what, and the name's last letter, 0 for the
 * file itself. */
struct told {
    unsigned char step, place;
    uint32_t mask;
    char name;
};

/* The events of the calls of a round, by step (`act`), those of one place in
 * their order. The names: a and b in the first directory, c and d in the
 * second, k the kept file in the first. */
static const struct told TOLD[] = {
    {0, 0, IN_CREATE, 'a'},      {0, 0, IN_OPEN, 'a'},          {1, 0, IN_MODIFY, 'a'},
    {2, 0, IN_ACCESS, 'a'},      {3, 0, IN_CLOSE_WRITE, 'a'},   {4, 0, IN_ATTRIB, 'a'},
    {5, 0, IN_MOVED_FROM, 'a'},  {5, 0, IN_MOVED_TO, 'b'},      {6, 0, IN_OPEN, 'b'},
    {7, 0, IN_ACCESS, 'b'},      {8, 0, IN_CLOSE_NOWRITE, 'b'}, {9, 1, IN_CREATE, 'c'},
    {10, 1, IN_OPEN, 'c'},       {11, 1, IN_ACCESS, 'c'},       {12, 1, IN_CLOSE_NOWRITE, 'c'},
    {13, 0, IN_MOVED_FROM, 'b'}, {13, 1, IN_MOVED_TO, 'd'},     {14, 1, IN_OPEN, 'd'},
    {15, 1, IN_MODIFY, 'd'},     {16, 1, IN_CLOSE_WRITE, 'd'},  {17, 1, IN_DELETE, 'c'},
    {18, 1, IN_DELETE, 'd'},     {19, 0, IN_OPEN, 'k'},         {19, KEPT, IN_OPEN, 0},
    {20, 0, IN_MODIFY, 'k'},     {20, KEPT, IN_MODIFY, 0},      {21, 0, IN_ACCESS, 'k'},
    {21, KEPT, IN_ACCESS, 0},    {22, 0, IN_CLOSE_WRITE, 'k'},  {22, KEPT, IN_CLOSE_WRITE, 0},
};
#define TOLDS ((unsigned)(sizeof(TOLD) / sizeof(TOLD[0])))

/* What a coming watch asks for. The same event of one name never follows
 * itself under any of them, which would make one event of two. */
static const uint32_t ASKED[] = {
    IN_ALL_EVENTS,
    IN_ALL_EVENTS,
    IN_OPEN | IN_CLOSE,
    IN_MODIFY | IN_CLOSE_WRITE,
    IN_CREATE | IN_MOVED_FROM | IN_MOVED_TO | IN_DELETE,
};
#define ASKS ((unsigned)(sizeof(ASKED) / sizeof(ASKED[0])))

/* A worker's calls, counted from 1: those begun and those that returned, and
 * the last whose events the standing watcher has read. No two workers' are in
 * one line of the processor's cache. */
static struct calls {
    volatile uint32_t begun, done, seen;
} __attribute__((aligned(128))) calls[WORKERS];

/* An event as it was read or is due, its name taken apart. */
struct event {
    uint32_t call; /* of one due; 0 in one read */
    uint32_t mask, cookie, round;
    char name;
};

/* Events in order. */
struct list {
    struct event *ev;
    uint32_t n, room;
};

static char root[200], bound[208];
static int have_bind, bare, nolink;
static volatile int stop, ended;
static volatile uint32_t failures, watches, came, between, standing, renamed;

/** Report a failed check, the first 40 of them. */
static void fail(const char *fmt, ...)
{
    char line[600];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (__sync_fetch_and_add(&failures, 1) < 40) {
        dprintf(1, "inotifyloadmusl: fail: %s\n", line);
    }
}

/** End the program for the call `what`, which failed. */
static void refused(const char *what)
{
    dprintf(1, "inotifyloadmusl: %s: errno %d\nINOTIFYLOADMUSL FAIL\n", what, errno);
    exit(2);
}

/** Fail for the call `what` of worker `w`, unless `ok`. */
static void must(int ok, const char *what, unsigned w)
{
    if (!ok) {
        fail("worker %u: %s: errno %d", w, what, errno);
    }
}

/** Write the path of the name `c` of worker `w` in round `r` below `top`. */
static void path_of(char *out, const char *top, unsigned w, uint32_t r, char c)
{
    if (c == 'k' || c == 'l') {
        snprintf(out, 256, "%s/%u/%u.%c", top, c == 'k' ? 0u : 1u, w, c);
    } else {
        snprintf(out, 256, "%s/%u/%u.%u.%c", top, c < 'c' ? 0u : 1u, w, r, c);
    }
}

/** Open the kept file of worker `w`, by the way that round `r` takes. */
static int open_kept(unsigned w, uint32_t r)
{
    char path[256];
    int fd, dir;

    switch (r % 4) {
    case 1:
        snprintf(path, sizeof(path), "%s/1", root);
        dir = open(path, O_PATH | O_DIRECTORY);
        snprintf(path, sizeof(path), "../0/%u.k", w);
        fd = openat(dir, path, O_RDWR);
        close(dir);
        return fd;
    case 2:
        path_of(path, root, w, r, nolink ? 'k' : 'l');
        return open(path, O_RDWR);
    case 3:
        path_of(path, have_bind ? bound : root, w, r, 'k');
        return open(path, O_RDWR);
    default:
        path_of(path, root, w, r, 'k');
        return open(path, O_RDWR);
    }
}

/** Make call `step` of round `r` of worker `w`, whose open file is `*fd`. The
 * last step reports nothing. */
static void act(unsigned w, uint32_t r, unsigned step, int *fd)
{
    char a[256], b[256], c[256], d[256], byte = 'x';

    path_of(a, root, w, r, 'a');
    path_of(b, root, w, r, 'b');
    path_of(c, root, w, r, 'c');
    path_of(d, root, w, r, 'd');
    switch (step) {
    case 0:
        must((*fd = open(a, O_CREAT | O_EXCL | O_RDWR, 0600)) >= 0, "create", w);
        break;
    case 1:
    case 15:
    case 20:
        must(pwrite(*fd, &byte, 1, 0) == 1, "write", w);
        break;
    case 2:
    case 7:
    case 11:
    case 21:
        must(pread(*fd, &byte, 1, 0) == 1, "read", w);
        break;
    case 3:
    case 8:
    case 12:
    case 16:
    case 22:
        must(close(*fd) == 0, "close", w);
        break;
    case 4:
        must(chmod(a, 0640) == 0, "chmod", w);
        break;
    case 5:
        must(rename(a, b) == 0, "rename", w);
        break;
    case 6:
        must((*fd = open(b, O_RDONLY)) >= 0, "open", w);
        break;
    case 9:
        must(link(b, c) == 0, "link", w);
        break;
    case 10:
        must((*fd = open(c, O_RDONLY)) >= 0, "open of the link", w);
        break;
    case 13:
        must(rename(b, d) == 0, "rename to the other directory", w);
        break;
    case 14:
        must((*fd = open(d, O_WRONLY)) >= 0, "open for writing", w);
        break;
    case 17:
        must(unlink(c) == 0, "unlink of the link", w);
        break;
    case 18:
        must(unlink(d) == 0, "unlink", w);
        break;
    case 19:
        must((*fd = open_kept(w, r)) >= 0, "open of the kept file", w);
        break;
    default:
        must(stat(root, &(struct stat){0}) == 0, "stat", w);
        break;
    }
}

/** A worker: whole rounds until the end, no further ahead of the standing
 * watcher than AHEAD calls. */
static void *work(void *arg)
{
    unsigned w = (unsigned)(uintptr_t)arg;
    struct calls *me = &calls[w];
    uint32_t call = 0;
    int fd = -1;

    while (!stop || call % STEPS != 0) {
        while (!bare && call - me->seen > AHEAD && failures == 0) {
            sched_yield();
        }
        call++;
        __atomic_store_n(&me->begun, call, __ATOMIC_SEQ_CST);
        act(w, (call - 1) / STEPS, (call - 1) % STEPS, &fd);
        __atomic_store_n(&me->done, call, __ATOMIC_SEQ_CST);
    }
    return NULL;
}

/** Put `ev` at the end of `l`. */
static void put(struct list *l, const struct event *ev)
{
    if (l->n == l->room) {
        l->room = l->room ? l->room * 2 : 256;
        l->ev = realloc(l->ev, l->room * sizeof(*l->ev));
        if (!l->ev) {
            refused("realloc");
        }
    }
    l->ev[l->n++] = *ev;
}

/** The step in which the file of `step` was opened, or `step` for a call that
 * is not on an open file. */
static unsigned opened_in(unsigned step)
{
    static const unsigned char by[STEPS] = {0,  0,  0,  0,  4,  5,  6,  6,  6,  9,  10, 10,
                                            10, 13, 14, 14, 14, 17, 18, 19, 19, 19, 19, 23};

    return by[step];
}

/** Add to `l` what the calls of a worker from `from` to `to` report to a
 * watch of `place` for `asked`. */
static void due(struct list *l, unsigned place, uint32_t asked, uint32_t from, uint32_t to)
{
    struct event ev;
    unsigned i;
    uint32_t r;

    memset(&ev, 0, sizeof(ev));
    for (r = (from - 1) / STEPS; from <= to && r <= (to - 1) / STEPS; r++) {
        for (i = 0; i < TOLDS; i++) {
            ev.call = r * STEPS + TOLD[i].step + 1;
            if (TOLD[i].place == place && (TOLD[i].mask & asked) && ev.call >= from &&
                ev.call <= to) {
                ev.mask = TOLD[i].mask;
                ev.name = TOLD[i].name;
                ev.round = ev.name == 'k' || ev.name == 0 ? 0 : r;
                put(l, &ev);
            }
        }
    }
}

/** Whether `got` is the event `want`. */
static int same(const struct event *got, const struct event *want)
{
    return got->mask == want->mask && got->name == want->name && got->round == want->round;
}

/** Take the name of `in` apart into `ev`, and return its worker, or WORKERS
 * for a name that is no worker's. A file's own event has none, and is worker
 * `self`'s. */
static unsigned parse(const struct inotify_event *in, struct event *ev, unsigned self)
{
    char again[NAME];
    unsigned w = self, r = 0;
    char c = 0;

    memset(ev, 0, sizeof(*ev));
    ev->mask = in->mask;
    ev->cookie = in->cookie;
    if (in->len == 0) {
        return self;
    }
    if (sscanf(in->name, "%u.%u.%c", &w, &r, &c) == 3) {
        snprintf(again, sizeof(again), "%u.%u.%c", w, r, c);
    } else if (sscanf(in->name, "%u.%c", &w, &c) == 2) {
        snprintf(again, sizeof(again), "%u.%c", w, c);
    } else {
        return WORKERS;
    }
    ev->round = r;
    ev->name = c;
    return w < WORKERS && strcmp(again, in->name) == 0 ? w : WORKERS;
}

/** What `ev` is, for a message. */
static const char *told(const struct event *ev, char *out)
{
    snprintf(out, 80, "0x%x of %u.%c", ev->mask, ev->round, ev->name ? ev->name : '-');
    return out;
}

/** Whether the `n` events at `got` are some of the `m` at `want`, in order. */
static int some_of(const struct event *got, uint32_t n, const struct event *want, uint32_t m)
{
    uint32_t i, j = 0;

    for (i = 0; i < n; i++) {
        while (j < m && !same(&got[i], &want[j])) {
            j++;
        }
        if (j++ == m) {
            return 0;
        }
    }
    return 1;
}

/** Judge what a watch of `place` read of worker `w`, `got`: every event of
 * `want` from number `whole[0]` up to `whole[1]`, and before and after them
 * some of the others, in order. */
static void judge(unsigned w, unsigned place, uint32_t asked, const struct list *got,
                  const struct list *want, const uint32_t whole[2])
{
    char x[80], y[80];
    uint32_t first = whole[0], last = whole[1], k, i, m = last - first, best = 0, at = 0;

    if (m == 0) {
        if (!some_of(got->ev, got->n, want->ev, want->n)) {
            fail("watch of %u for 0x%x: worker %u: %u events that no call made, first %s", place,
                 asked, w, got->n, told(&got->ev[0], x));
        }
        return;
    }
    for (k = 0; k <= first && k <= got->n; k++) {
        for (i = 0; i < m && k + i < got->n && same(&got->ev[k + i], &want->ev[first + i]); i++) {
        }
        if (i == m && some_of(got->ev, k, want->ev, first) &&
            some_of(got->ev + k + m, got->n - k - m, want->ev + last, want->n - last)) {
            return;
        }
        if (i > best) {
            best = i;
            at = k;
        }
    }
    fail("watch of %u for 0x%x: worker %u: %u events read, %u due of calls %u to %u; after %u of "
         "them came %s, not %s",
         place, asked, w, got->n, m, want->ev[first].call, want->ev[last - 1].call, best,
         at + best < got->n ? told(&got->ev[at + best], x) : "none",
         best < m ? told(&want->ev[first + best], y) : "none");
}

/** Wait until each worker has returned from the call it was in at `at`. */
static void past(const uint32_t at[WORKERS])
{
    unsigned w;

    for (w = 0; w < WORKERS; w++) {
        while ((int32_t)(__atomic_load_n(&calls[w].done, __ATOMIC_SEQ_CST) - at[w]) < 0) {
            sched_yield();
        }
    }
}

/** Read the events queued on `in`, all of the watch `wd`, by worker into
 * `got`. A watch of a kept file is of worker `self`'s. */
static void drain(int in, int wd, unsigned self, struct list got[WORKERS])
{
    char buf[16384] __attribute__((aligned(8)));
    const struct inotify_event *e;
    struct event ev;
    unsigned w, ignored = 0;
    ssize_t n, at;

    while ((n = read(in, buf, sizeof(buf))) > 0) {
        for (at = 0; at < n; at += (ssize_t)sizeof(*e) + (ssize_t)e->len) {
            e = (const struct inotify_event *)(const void *)(buf + at);
            if (e->wd != wd) {
                fail("an event 0x%x of watch %d, which is %s, not of %d", e->mask, e->wd,
                     e->wd == -1 ? "a full queue" : "gone", wd);
            } else if (e->mask == IN_IGNORED) {
                ignored++;
            } else if ((w = parse(e, &ev, self)) >= WORKERS) {
                fail("an event 0x%x of the name \"%.40s\"", e->mask, e->len ? e->name : "");
            } else {
                put(&got[w], &ev);
            }
        }
    }
    if (n < 0 && errno != EAGAIN) {
        fail("read of the instance: errno %d", errno);
    }
    if (ignored != 1) {
        fail("watch %d: %u IN_IGNORED after its removal", wd, ignored);
    }
}

/** Add a watch, let the workers go on for up to `span` calls, remove it, and
 * judge what it read. */
static void come_and_go(int in, uint32_t *rnd)
{
    uint32_t a0[WORKERS], a1[WORKERS], r0[WORKERS], r1[WORKERS], ask, span, whole[2];
    struct list got[WORKERS], want;
    unsigned place, self, w;
    char path[256];
    int wd;

    *rnd = *rnd * 1103515245u + 12345u;
    self = (*rnd >> 8) % WORKERS;
    place = (*rnd >> 12) % PLACES;
    ask = ASKED[(*rnd >> 16) % (place == KEPT ? ASKS - 1 : ASKS)];
    span = (*rnd >> 20) % 8 == 0 ? (*rnd >> 23) % 400 : (*rnd >> 23) % 40;
    if (place == KEPT) {
        path_of(path, root, self, 0, 'k');
    } else {
        snprintf(path, sizeof(path), "%s/%u", root, place);
    }
    for (w = 0; w < WORKERS; w++) {
        a0[w] = __atomic_load_n(&calls[w].done, __ATOMIC_SEQ_CST);
    }
    wd = inotify_add_watch(in, path, ask);
    if (wd < 0) {
        fail("inotify_add_watch %s: errno %d", path, errno);
        return;
    }
    for (w = 0; w < WORKERS; w++) {
        a1[w] = __atomic_load_n(&calls[w].begun, __ATOMIC_SEQ_CST);
    }
    while (!stop && (int32_t)(calls[self].done - a1[self]) < (int32_t)span) {
        sched_yield();
    }
    for (w = 0; w < WORKERS; w++) {
        r0[w] = __atomic_load_n(&calls[w].done, __ATOMIC_SEQ_CST);
    }
    if (inotify_rm_watch(in, wd) != 0) {
        fail("inotify_rm_watch: errno %d", errno);
    }
    for (w = 0; w < WORKERS; w++) {
        r1[w] = __atomic_load_n(&calls[w].begun, __ATOMIC_SEQ_CST);
    }
    past(r1);
    memset(got, 0, sizeof(got));
    drain(in, wd, self, got);
    for (w = 0; w < WORKERS; w++) {
        memset(&want, 0, sizeof(want));
        if (place != KEPT || w == self) {
            due(&want, place, ask, a0[w] + 1, r1[w]);
        }
        for (whole[0] = 0; whole[0] < want.n; whole[0]++) {
            uint32_t c = want.ev[whole[0]].call, step = (c - 1) % STEPS;

            if (c > a1[w] && (!bare || place == KEPT || c - step + opened_in(step) > a1[w])) {
                break;
            }
        }
        for (whole[1] = whole[0]; whole[1] < want.n && want.ev[whole[1]].call <= r0[w];
             whole[1]++) {
        }
        judge(w, place, ask, &got[w], &want, whole);
        (void)__sync_fetch_and_add(&came, got[w].n);
        (void)__sync_fetch_and_add(&between, want.n - (whole[1] - whole[0]));
        free(want.ev);
        free(got[w].ev);
    }
    (void)__sync_fetch_and_add(&watches, 1);
}

/** A thread that adds and removes watches, on an instance of its own that it
 * makes anew now and then. */
static void *come(void *arg)
{
    uint32_t rnd = 77u + 1000003u * (uint32_t)(uintptr_t)arg, n;
    int in = -1;

    for (n = 0; !stop && failures == 0; n++) {
        if (n % 50 == 0) {
            if (in >= 0) {
                close(in);
            }
            in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
            if (in < 0) {
                refused("inotify_init1");
            }
        }
        come_and_go(in, &rnd);
    }
    close(in);
    return NULL;
}

/* The standing watcher: its instance, its watches, and of each worker and
 * place the round and the number in TOLD of the event it must read next. */
static struct {
    int in, dir[DIRS], kept[WORKERS];
    struct {
        uint32_t round;
        unsigned i;
    } next[WORKERS][PLACES];
    uint32_t cookie[WORKERS], last_cookie;
    unsigned lost_of, lost; /* the worker whose events after a failure are shown, and how many */
} st;

/** Move the place `p` of worker `w` on to the next event it reports. */
static void onward(unsigned w, unsigned p)
{
    do {
        if (++st.next[w][p].i >= TOLDS) {
            st.next[w][p].i = 0;
            st.next[w][p].round++;
        }
    } while (TOLD[st.next[w][p].i].place != p);
}

/** The event that the place `p` of worker `w` must report next. */
static struct event next_of(unsigned w, unsigned p)
{
    const struct told *t = &TOLD[st.next[w][p].i];
    struct event ev;

    memset(&ev, 0, sizeof(ev));
    ev.call = st.next[w][p].round * STEPS + t->step + 1;
    ev.mask = t->mask;
    ev.name = t->name;
    ev.round = t->name == 'k' || t->name == 0 ? 0 : st.next[w][p].round;
    return ev;
}

/** Judge one event `e` of the standing watcher. */
static void stood(const struct inotify_event *e)
{
    unsigned w, p, self = WORKERS;
    struct event ev, want;
    char x[80], y[80];

    for (w = 0; w < WORKERS; w++) {
        if (e->wd == st.kept[w]) {
            self = w;
        }
    }
    p = e->wd == st.dir[0] ? 0 : e->wd == st.dir[1] ? 1 : KEPT;
    w = parse(e, &ev, self);
    if (w >= WORKERS || (p == KEPT) != (e->len == 0)) {
        fail("standing: event 0x%x of watch %d, name \"%.40s\"", e->mask, e->wd,
             e->len ? e->name : "");
        return;
    }
    if (st.lost) {
        if (w == st.lost_of && st.lost-- > 1) {
            dprintf(1, "inotifyloadmusl: then: place %u: %s\n", p, told(&ev, x));
        }
        return;
    }
    want = next_of(w, p);
    if (!same(&ev, &want)) {
        fail("standing: worker %u, place %u, call %u: read %s, not %s", w, p, want.call,
             told(&ev, x), told(&want, y));
        st.lost_of = w;
        st.lost = AFTER + 1;
        return;
    }
    if (ev.mask == IN_MOVED_FROM) {
        if (ev.cookie == 0 || ev.cookie == st.last_cookie) {
            fail("standing: worker %u: cookie %u twice or 0", w, ev.cookie);
        }
        st.cookie[w] = st.last_cookie = ev.cookie;
        renamed++;
    } else if (ev.cookie != (ev.mask == IN_MOVED_TO ? st.cookie[w] : 0u)) {
        fail("standing: worker %u: cookie %u of %s, not %u", w, ev.cookie, told(&ev, x),
             st.cookie[w]);
    }
    onward(w, p);
    if (p == 0) {
        calls[w].seen = want.call;
    }
    standing++;
}

/** The standing watcher: read until the workers have ended and the queue is
 * empty, then ask that no event is missing. */
static void *stand(void *arg)
{
    char buf[65536] __attribute__((aligned(8)));
    const struct inotify_event *e;
    struct pollfd pfd;
    struct event ev;
    unsigned w, p;
    ssize_t n, at;
    int over;

    (void)arg;
    for (;;) {
        over = ended;
        n = read(st.in, buf, sizeof(buf));
        if (n < 0 && errno == EAGAIN) {
            if (over || failures) {
                break;
            }
            pfd.fd = st.in;
            pfd.events = POLLIN;
            (void)poll(&pfd, 1, 50);
            continue;
        }
        if (n <= 0) {
            fail("standing: read: errno %d", errno);
            break;
        }
        for (at = 0; at < n && (failures == 0 || st.lost);
             at += (ssize_t)sizeof(*e) + (ssize_t)e->len) {
            e = (const struct inotify_event *)(const void *)(buf + at);
            stood(e);
        }
    }
    for (w = 0; w < WORKERS && failures == 0; w++) {
        for (p = 0; p < PLACES; p++) {
            ev = next_of(w, p);
            if (ev.call <= calls[w].done) {
                fail("standing: worker %u, place %u: call %u of %u reported nothing", w, p, ev.call,
                     calls[w].done);
            }
        }
    }
    return NULL;
}

/** Make the directories, each worker's kept file and its link, and the bind
 * of the root where one can be made. */
static void prepare(const char *type, const char *device)
{
    char path[256], to[64];
    unsigned w, i;
    int fd;

    if (strcmp(type, "dir") == 0) {
        snprintf(root, sizeof(root), "%s", device);
    } else {
        snprintf(root, sizeof(root), "/inotifyload");
        if ((mkdir(root, 0755) != 0 && errno != EEXIST) ||
            mount(device, root, type, 0, NULL) != 0) {
            refused("mount");
        }
    }
    for (i = 0; i < DIRS; i++) {
        snprintf(path, sizeof(path), "%s/%u", root, i);
        if (mkdir(path, 0755) != 0) {
            refused("mkdir");
        }
    }
    for (w = 0; w < WORKERS; w++) {
        path_of(path, root, w, 0, 'k');
        fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (fd < 0 || write(fd, "k", 1) != 1 || close(fd) != 0) {
            refused("the kept file");
        }
        path_of(path, root, w, 0, 'l');
        snprintf(to, sizeof(to), "../0/%u.k", w);
        if (symlink(to, path) != 0) {
            refused("symlink");
        }
    }
    snprintf(bound, sizeof(bound), "%s.bind", root);
    have_bind = (mkdir(bound, 0755) == 0 || errno == EEXIST) &&
                mount(root, bound, NULL, MS_BIND, NULL) == 0;
}

/** Set the standing watcher's watches. */
static void prepare_stand(void)
{
    char path[256];
    unsigned w, p;

    st.in = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    for (p = 0; p < DIRS; p++) {
        snprintf(path, sizeof(path), "%s/%u", root, p);
        st.dir[p] = inotify_add_watch(st.in, path, IN_ALL_EVENTS);
        if (st.dir[p] < 0) {
            refused("inotify_add_watch");
        }
    }
    for (w = 0; w < WORKERS; w++) {
        path_of(path, root, w, 0, 'k');
        st.kept[w] = inotify_add_watch(st.in, path, IN_ALL_EVENTS);
        if (st.kept[w] < 0) {
            refused("inotify_add_watch of a kept file");
        }
        for (p = 0; p < PLACES; p++) {
            st.next[w][p].i = TOLDS;
            st.next[w][p].round = (uint32_t)-1;
            onward(w, p);
        }
    }
}

/** Write `n` to the queue's limit and return the limit before, or 0. */
static unsigned limit(unsigned n)
{
    char text[32] = "";
    unsigned was = 0;
    int fd = open(LIMIT, O_RDWR), len;

    if (fd < 0) {
        return 0;
    }
    if (read(fd, text, sizeof(text) - 1) > 0) {
        was = (unsigned)strtoul(text, NULL, 10);
    }
    len = snprintf(text, sizeof(text), "%u\n", n);
    if (pwrite(fd, text, (size_t)len, 0) != len) {
        was = 0;
    }
    close(fd);
    return was;
}

/** Print the counts at `s` seconds. */
static void counts(unsigned s)
{
    uint32_t made = 0;
    unsigned w;

    for (w = 0; w < WORKERS; w++) {
        made += calls[w].done;
    }
    dprintf(1,
            "inotifyloadmusl: %u s: %u calls, %u events and %u moves to the standing watcher, %u "
            "watches came and went with %u events, %u calls' events beside an add or a removal\n",
            s, made, standing, renamed, watches, came, between);
}

/** Take the volume away, whose standing watches must then each report
 * IN_UNMOUNT, those of the directories with IN_ISDIR, and IN_IGNORED. */
static void finish(const char *type)
{
    char buf[4096] __attribute__((aligned(8)));
    const struct inotify_event *e;
    unsigned unmounts = 0, dirs = 0, ignored = 0, want = bare ? 0 : DIRS + WORKERS;
    ssize_t n, at;

    if (have_bind && umount(bound) != 0) {
        fail("umount of the bind: errno %d", errno);
    }
    if (strcmp(type, "dir") == 0) {
        return;
    }
    if (umount(root) != 0) {
        fail("umount: errno %d", errno);
        return;
    }
    while (!bare && (n = read(st.in, buf, sizeof(buf))) > 0) {
        for (at = 0; at < n; at += (ssize_t)sizeof(*e) + (ssize_t)e->len) {
            e = (const struct inotify_event *)(const void *)(buf + at);
            unmounts += (e->mask & ~(uint32_t)IN_ISDIR) == IN_UNMOUNT;
            dirs += e->mask == (IN_UNMOUNT | IN_ISDIR);
            ignored += e->mask == IN_IGNORED;
        }
    }
    if (unmounts != want || dirs != (bare ? 0 : DIRS) || ignored != want) {
        fail("the unmount reported %u IN_UNMOUNT, %u of directories, and %u IN_IGNORED to %u "
             "watches",
             unmounts, dirs, ignored, want);
    }
}

int main(int argc, char **argv)
{
    pthread_t worker[WORKERS], comer[COMERS], stander;
    unsigned i, s, seconds, was;

    for (i = 4; i < (unsigned)argc; i++) {
        bare |= strcmp(argv[i], "bare") == 0;
        nolink |= strcmp(argv[i], "nolink") == 0;
    }
    if (argc < 4 || bare + nolink != argc - 4) {
        dprintf(2, "usage: inotifyloadmusl TYPE DEVICE SECONDS [bare] [nolink]\n");
        return 2;
    }
    seconds = (unsigned)strtoul(argv[3], NULL, 10);
    prepare(argv[1], argv[2]);
    was = limit(QUEUE);
    if (!bare) {
        prepare_stand();
        if (pthread_create(&stander, NULL, stand, NULL) != 0) {
            refused("pthread_create");
        }
    }
    for (i = 0; i < WORKERS; i++) {
        if (pthread_create(&worker[i], NULL, work, (void *)(uintptr_t)i) != 0) {
            refused("pthread_create");
        }
    }
    for (i = 0; i < COMERS; i++) {
        if (pthread_create(&comer[i], NULL, come, (void *)(uintptr_t)i) != 0) {
            refused("pthread_create");
        }
    }
    for (s = 1; s <= seconds && failures == 0; s++) {
        sleep(1); /* interval: the load runs for the seconds given */
        if (s % 10 == 0 || s == seconds) {
            counts(s);
        }
    }
    stop = 1;
    for (i = 0; i < COMERS; i++) {
        pthread_join(comer[i], NULL);
    }
    for (i = 0; i < WORKERS; i++) {
        pthread_join(worker[i], NULL);
    }
    ended = 1;
    if (!bare) {
        pthread_join(stander, NULL);
    }
    counts(s - 1);
    finish(argv[1]);
    if (was) {
        (void)limit(was);
    }
    dprintf(1, "INOTIFYLOADMUSL %s\n", failures ? "FAIL" : "OK");
    return failures != 0;
}
