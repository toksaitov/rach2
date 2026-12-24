/*
 * grouprace.c: forced races of the control groups' files and of ptrace's links,
 * as a guest's init: names, moves and controllers changed through two mounts at
 * once, a group's owners and its share, its freeze and the event of it, and a
 * thread that several processes would trace at one moment.
 */
#define _GNU_SOURCE
#include "crew.h"
#include <poll.h>
#include <sys/inotify.h>
#include <sys/ptrace.h>

#define CG1 "/mnt/cg1"
#define CG2 "/mnt/cg2"
static const char *const view[2] = {CG1, CG2};

/* The number after `key` in a file, or its first when `key` is "". */
static long number(const char *path, const char *key)
{
    char b[4096], *w;
    if (slurp(path, b, sizeof(b)) < 0) return -1;
    w = strstr(b, key);
    return w ? strtol(w + strlen(key), NULL, 10) : -1;
}
/* A process that waits to be killed. */
static pid_t sleeper(void)
{
    pid_t p = fork();
    if (p == 0) for (;;) pause();
    return p;
}
static void end(pid_t p)
{
    kill(p, SIGKILL);
    waitpid(p, NULL, 0);
}

/* ---- one name made, renamed and removed by four threads, on two mounts */

static void names_thread(int me)
{
    char a[64], b[64];
    int i;
    pin(me % 3);
    snprintf(a, sizeof(a), "%s/one", view[me & 1]);
    snprintf(b, sizeof(b), "%s/two", view[me & 1]);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 4);
        if (mkdir(a, 0755) == 0) __sync_fetch_and_add(&sh->at[0], 1);
        meet(THREADS, i * 4 + 1);
        if (me == 0) { if (sh->at[0] != 1) bad("mkdirs of one name", sh->at[0], i); sh->at[0] = 0; }
        meet(THREADS, i * 4 + 2);
        if (me & 2) rename(a, b); else (void)number(b, "");
        if (rmdir(a) == 0) __sync_fetch_and_add(&sh->at[1], 1);
        if (rmdir(b) == 0) __sync_fetch_and_add(&sh->at[1], 1);
        meet(THREADS, i * 4 + 3);
        if (me == 0) {
            if (rmdir(a) == 0) sh->at[1]++;
            if (rmdir(b) == 0) sh->at[1]++;
            if (sh->at[1] != 1) bad("rmdirs of one group", sh->at[1], i);
            sh->at[1] = 0;
            if (number(CG1 "/cgroup.stat", "nr_descendants ") != 0) bad("descendants", number(CG1 "/cgroup.stat", "nr_descendants "), i);
        }
    }
}
static void names(void) { crew(names_thread); }

/* ---- a process moved into a group beside its removal, and a controller given
 * to the children of a group beside a move into it */

static pid_t moved;
static void moves_thread(int me)
{
    char path[80], pid[16], *what;
    int i;
    pin(me % 3);
    snprintf(pid, sizeof(pid), "%d", moved);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 3);
        if (me == 0) sh->at[0] = put(CG1 "/box/cgroup.procs", pid) > 0;
        if (me == 1) { spin(i % 32 * 40); sh->at[1] = rmdir(CG2 "/box") == 0; }
        if (me == 2) sh->at[2] = put(CG1 "/dom/cgroup.subtree_control", "+pids") > 0;
        if (me == 3) { char s[16]; snprintf(s, sizeof(s), "%ld", sh->at[5]); spin(i % 32 * 40); sh->at[3] = put(CG2 "/dom/cgroup.procs", s) > 0; }
        meet(THREADS, i * 3 + 1);
        if (me == 0) {
            if (sh->at[0] + sh->at[1] != 1) bad("a move and a removal", sh->at[0], sh->at[1]);
            if (sh->at[2] + sh->at[3] != 1) bad("a controller and a member", sh->at[2], sh->at[3]);
            if (sh->at[0] && number(CG1 "/box/cgroup.procs", "") != moved) bad("moved process", number(CG1 "/box/cgroup.procs", ""), i);
            if (sh->at[0] && number(CG1 "/box/cgroup.events", "populated ") != 1) bad("populated", 0, i);
            put(CG1 "/cgroup.procs", pid);
            snprintf(path, sizeof(path), "%ld", sh->at[5]);
            put(CG1 "/cgroup.procs", path);
            put(CG1 "/dom/cgroup.subtree_control", "-pids");
            mkdir(CG1 "/box", 0755);
            what = CG1 "/box/cgroup.events";
            if (number(what, "populated ") != 0) bad("empty group", number(what, "populated "), i);
        }
        meet(THREADS, i * 3 + 2);
    }
}
static void moves(void)
{
    mkdir(CG1 "/box", 0755); mkdir(CG1 "/dom", 0755);
    moved = sleeper(); sh->at[5] = sleeper();
    crew(moves_thread);
    end(moved); end(sh->at[5]);
    if (rmdir(CG1 "/box") != 0 || rmdir(CG1 "/dom") != 0) bad("last rmdir", errno, 0);
}

/* ---- forks and ends in groups that their process leaves meanwhile */

static void forks_thread(int me)
{
    char pid[16];
    int i;
    pin(me % 3);
    snprintf(pid, sizeof(pid), "%d", getpid());
    for (i = 0; i < rounds * 2; i++) {
        if (me < 2) {
            put(i & 1 ? CG1 "/left/cgroup.procs" : CG2 "/right/cgroup.procs", pid);
        } else {
            pid_t p = fork();
            if (p == 0) _exit(0);
            waitpid(p, NULL, 0);
        }
    }
}
static void forks_child(void) { crew(forks_thread); }
static void forks(void)
{
    int turns = 0;
    mkdir(CG1 "/left", 0755); mkdir(CG1 "/right", 0755);
    apart(forks_child, 0);
    while ((number(CG1 "/left/cgroup.events", "populated ") || number(CG1 "/right/cgroup.events", "populated ")) && ++turns < 100) usleep(1000);
    if (rmdir(CG1 "/left") != 0 || rmdir(CG1 "/right") != 0) bad("groups left", errno, turns);
}

/* ---- the two owners of a group beside a reader */

static void owners_thread(int me)
{
    struct stat st;
    int i;
    pin(me % 3);
    for (i = 0; i < rounds * 20; i++) {
        if (me < 2) chown(me ? CG1 "/own" : CG2 "/own", i % 2 ? 7 : 9, i % 2 ? 7 : 9);
        else if (stat(CG1 "/own", &st) != 0 || st.st_uid != st.st_gid) bad("owners", st.st_uid, st.st_gid);
    }
}
static void owners(void)
{
    mkdir(CG1 "/own", 0755); chown(CG1 "/own", 7, 7);
    crew(owners_thread);
    rmdir(CG1 "/own");
}

/* ---- a weight and an idleness at once: the kernel of groupoff.py answers a
 * read of cpu.idle with an error when the share is not that of the two */

static void shares_thread(int me)
{
    char s[8];
    int i;
    pin(me % 3);
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 2);
        if (me == 0) { snprintf(s, sizeof(s), "%d", 100 + i % 50); put(CG1 "/own/cpu.weight", s); }
        if (me == 1) put(CG2 "/own/cpu.idle", i & 1 ? "0" : "1");
        meet(THREADS, i * 2 + 1);
        if (me == 0 && number(CG1 "/own/cpu.idle", "") != !(i & 1)) bad("share", number(CG1 "/own/cpu.idle", ""), i);
    }
}
static void shares(void)
{
    mkdir(CG1 "/own", 0755);
    crew(shares_thread);
    rmdir(CG1 "/own");
}

/* ---- the event of a freeze, and pressure read as groups come and go */

static void freeze_thread(int me)
{
    char g[64], path[96], pid[16], b[512];
    int i;
    pin(me % 3);
    snprintf(g, sizeof(g), "%s/ice%d", view[me & 1], me);
    for (i = 0; i < rounds / 4; i++) {
        struct pollfd ev;
        pid_t p;
        if (mkdir(g, 0755) != 0) { bad("mkdir", errno, i); return; }
        p = sleeper();
        snprintf(pid, sizeof(pid), "%d", p);
        snprintf(path, sizeof(path), "%s/cgroup.procs", g);
        if (put(path, pid) <= 0) bad("move", errno, i);
        snprintf(path, sizeof(path), "%s/cgroup.events", g);
        ev.fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC); ev.events = POLLIN;
        inotify_add_watch(ev.fd, path, IN_MODIFY);
        snprintf(path, sizeof(path), "%s/cgroup.freeze", g);
        put(path, "1");
        if (poll(&ev, 1, 5000) != 1) bad("no event of a freeze", me, i);
        snprintf(path, sizeof(path), "%s/%s.pressure", g, i & 1 ? "cpu" : "memory");
        if (slurp(path, b, sizeof(b)) <= 0 || strncmp(b, "some avg10=", 11)) bad("pressure", errno, i);
        kill(p, SIGKILL);
        waitpid(p, NULL, 0);
        close(ev.fd);
        while (rmdir(g) != 0) { if (errno != EBUSY) { bad("rmdir", errno, i); break; } sched_yield(); }
    }
}
static void freeze(void) { crew(freeze_thread); }

/* ---- a TRACEME and two seizures of one process at one moment */

static long tracer_of(pid_t p)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/status", p);
    return number(path, "TracerPid:");
}
static void trace_seizer(int me)
{
    int i;
    pin(me);
    for (i = 0; i < rounds; i++) {
        meet(4, i * 3);
        meet(4, i * 3 + 1);
        spin(i % 16 * 60);
        sh->at[me] = ptrace(PTRACE_SEIZE, (pid_t)sh->at[4], 0, 0) == 0 ? getpid() : 0;
        meet(4, i * 3 + 2);
        while (sh->at[5] != i + 1) sched_yield();
        if (sh->at[me] && waitpid(sh->at[4], NULL, __WALL) != sh->at[4]) bad("the tracer's wait", errno, i);
        sh->at[6 + me] = i + 1;
    }
    _exit(0);
}
static void trace(void)
{
    pid_t s[2];
    int i, n;
    for (i = 0; i < 2; i++) if ((s[i] = fork()) == 0) trace_seizer(i + 1);
    pin(0);
    for (i = 0; i < rounds; i++) {
        pid_t p = fork();
        if (p == 0) {
            pin(0);
            meet(4, i * 3 + 1);
            spin(i / 16 % 16 * 60);
            sh->at[0] = ptrace(PTRACE_TRACEME, 0, 0, 0) == 0;
            meet(4, i * 3 + 2);
            for (;;) pause();
        }
        sh->at[4] = p;
        __sync_fetch_and_add(&sh->go, 1);
        meet(4, i * 3);
        __sync_fetch_and_add(&sh->go, 1);
        meet(4, i * 3 + 2);
        n = (sh->at[0] != 0) + (sh->at[1] != 0) + (sh->at[2] != 0);
        if (n != 1) bad("tracers of one process", n, i);
        n = sh->at[0] ? getpid() : sh->at[1] ? sh->at[1] : sh->at[2];
        if (tracer_of(p) != n) bad("TracerPid", tracer_of(p), n);
        kill(p, SIGKILL);
        sh->at[5] = i + 1;
        while (sh->at[7] != i + 1 || sh->at[8] != i + 1) sched_yield();
        if (waitpid(p, NULL, __WALL) != p) bad("the parent's wait", errno, i);
    }
    waitpid(s[0], NULL, 0); waitpid(s[1], NULL, 0);
}

/* ---- two threads of a tracer that let one stopped thread go at once, beside
 * the end of the tracer */

static pid_t held;
static void detach_thread(int me)
{
    int i, st;
    pin(me % 3);
    /* The first thread attaches: a stop is any thread's to end. */
    for (i = 0; i < rounds; i++) {
        meet(THREADS, i * 3);
        if (me == 0) {
            held = sleeper();
            if (ptrace(PTRACE_ATTACH, held, 0, 0) != 0 || waitpid(held, &st, __WALL) != held || !WIFSTOPPED(st)) bad("attach", errno, i);
            sh->at[0] = 0;
        }
        meet(THREADS, i * 3 + 1);
        if (ptrace(PTRACE_DETACH, held, 0, 0) == 0) __sync_fetch_and_add(&sh->at[0], 1);
        meet(THREADS, i * 3 + 2);
        if (me == 0) {
            if (sh->at[0] != 1) bad("detaches of one stop", sh->at[0], i);
            end(held);
        }
    }
}
static void detach(void) { crew(detach_thread); }
static void gone(void)
{
    int i;
    for (i = 0; i < rounds; i++) {
        pid_t p = sleeper(), s[2];
        int k;
        for (k = 0; k < 2; k++) {
            if ((s[k] = fork()) == 0) {
                ptrace(PTRACE_SEIZE, p, 0, 0);
                spin(k ? i % 64 * 40 : 0);
                _exit(0);
            }
        }
        spin(i % 128 * 40);
        kill(p, SIGKILL);
        if (waitpid(p, NULL, 0) != p) bad("wait beside a tracer's end", errno, i);
        waitpid(s[0], NULL, 0); waitpid(s[1], NULL, 0);
    }
}

/* ---- threads that each wait for a child of their own, all ending at once */

static void waits_thread(int me)
{
    int i;
    pin(me % 3);
    for (i = 0; i < rounds * 4; i++) {
        pid_t p = fork();
        if (p == 0) { spin((i * 7 + me * 13) % 64 * 40); _exit(0); }
        if (waitpid(p, NULL, 0) != p) bad("wait for a child", errno, i);
    }
}
static void waits_child(void) { alarm(8); crew(waits_thread); }
static void waits(void) { apart(waits_child, 0); }

static const struct row rows[] = {{"names", names}, {"moves", moves}, {"forks", forks}, {"owners", owners}, {"shares", shares},
                                  {"freeze", freeze}, {"trace", trace}, {"detach", detach}, {"gone", gone}, {"waits", waits}};
int main(void)
{
    mkdir("/proc", 0755); mount("proc", "/proc", "proc", 0, NULL);
    mount("mnt", "/mnt", "tmpfs", 0, NULL);
    mkdir(CG1, 0755); mkdir(CG2, 0755);
    if (mount("cg", CG1, "cgroup2", 0, NULL) != 0 || mount("cg", CG2, "cgroup2", 0, NULL) != 0) { write(1, "grouprace: wrong: mount\n", 24); }
    put(CG1 "/cgroup.subtree_control", "+cpu +pids +memory");
    return crew_main("grouprace", rows, sizeof(rows) / sizeof(rows[0]));
}
