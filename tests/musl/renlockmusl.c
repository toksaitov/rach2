/*
 * renlockmusl: check that a rename of a directory on a volume with mounts
 * locks out no other change of names there, and that the places of the
 * mounts below it are right once it has returned.
 *
 * Usage: renlockmusl [-n ROUNDS] [-r ROW] [DEVICE]
 *
 * Works in /renlock, which it makes and removes, on the root, or with DEVICE,
 * an ext2 volume, on that volume mounted there. Two threads run each row, or
 * ROW alone, ROUNDS times, 300 by default, and `freed` ten times that:
 *
 *   inside  one renames a directory in p, the other p itself
 *   rmdir   one renames a directory in p, the other tries to remove p
 *   move    one moves a mount from r/s to r/t and back, the other tries to
 *           remove r/t, beside a process whose root is r and whose working
 *           directory is on the mount, and which makes and removes a file in
 *           r, so that the move, which asks for the path of r, waits for it
 *   order   a mount is below p/a: one renames a and the other p at once
 *   placed  one mounts below p while the other renames p
 *   copied  one takes a mount namespace of its own while the other renames
 *           the directory above a mount
 *   bound   one binds p with what is below it by its new name as soon as the
 *           other's rename of p shows it
 *   refused one renames the directory above a mount, the other is refused an
 *           unmount of the mount that both are in
 *   freed   one unmounts a bind whose target the other removes as soon as it
 *           may, beside a thread that renames a directory and one that reads
 *           the root of a process in the volume, whose namespace lock the
 *           unmount then waits for
 *   made    a mount below p stands at the walk gate, made and not yet
 *           active, while p is renamed (once)
 *
 * The first three end only if no two calls wait for each other: before the
 * repair each stood still within seconds, a directory's lock held by one and
 * wanted by the other. After each round of the others the place that
 * mountinfo gives the mount must be the path that leads to it; `freed` ends
 * unless the rename takes a hold on the target while the unmount's put frees
 * it, which stops the kernel or gives a rename EBUSY. Prints
 * `renlockmusl: ROW: N rounds` for each row, with a line for every 300 of a
 * longer one, which tells a slow round, some 0.1 s on a busy host, from a
 * stand, and RENLOCKMUSL OK, or what failed and RENLOCKMUSL FAIL with status
 * 1. The runner does not count these lines as progress, so the case's bounds
 * must hold for the 3000 rounds of `freed`. Needs root, and debugfs for the
 * last row.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define TOP  "/renlock"
#define GATE "/sys/kernel/debug/vfs/walk_gate"

/* The two states a row's renames leave the names in, by the round. */
static const char *const outer[2] = {TOP "/p", TOP "/q"};
static const char *const inner[2] = {"a", "b"};

static int rounds = 300;
static const char *device; /* the volume mounted on TOP, or NULL */
static const char *only;   /* the one row to run, or NULL */
static const char *row = "setup";
static int dirfd_p = -1; /* p, whatever its name is */
static pid_t dweller;    /* the process of the row `move`, or 0 */
static pthread_barrier_t gate;
static char seen[4096]; /* what a thread's own namespace gave its mount for a place */

/** Fail the row: `what`, with errno's number, and the end of the program. */
static void fail(const char *what)
{
    dprintf(1, "renlockmusl: %s: %s: errno %d\nRENLOCKMUSL FAIL\n", row, what, errno);
    exit(1);
}

/** Take away all the rows make, whichever of it is there. */
static void cleanup(void)
{
    static const char *const mounts[] = {"/x",     "/p/a/m", "/p/b/m", "/q/a/m", "/q/b/m",
                                         "/p/m",   "/q/m",   "/s",     "/r/s",   "/r/t",
                                         "/w/p/m", "/w/q/m", "/w/on",  "/w"};
    static const char *const dirs[] = {
        "/p/a/m", "/p/b/m", "/q/a/m", "/q/b/m", "/p/a", "/p/b",    "/q/a",   "/q/b", "/p/m",
        "/q/m",   "/p",     "/q",     "/x",     "/s",   "/r/s",    "/r/t/k", "/r/t", "/r",
        "/w/p/m", "/w/q/m", "/w/p",   "/w/q",   "/w/r", "/w/from", "/w/on",  "/w"};
    char path[64];
    size_t i;

    if (dweller > 0) {
        kill(dweller, SIGKILL);
        waitpid(dweller, NULL, 0);
        dweller = 0;
    }
    if (dirfd_p >= 0) {
        close(dirfd_p);
        dirfd_p = -1;
    }
    for (i = 0; i < sizeof(mounts) / sizeof(mounts[0]); i++) {
        snprintf(path, sizeof(path), TOP "%s", mounts[i]);
        while (umount2(path, MNT_DETACH) == 0) {
        }
    }
    unlink(TOP "/r/f");
    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof(path), TOP "%s", dirs[i]);
        rmdir(path);
    }
}

/** `cleanup`, and the volume and the directory of the run. */
static void cleanup_all(void)
{
    cleanup();
    if (device) {
        umount2(TOP, MNT_DETACH);
    }
    rmdir(TOP);
}

/** Make the directory TOP`name`. */
static void make(const char *name)
{
    char path[64];

    snprintf(path, sizeof(path), TOP "%s", name);
    if (mkdir(path, 0755) != 0) {
        fail(path);
    }
}

/** Mount a tmpfs named `source` on TOP`name`. */
static void mount_on(const char *source, const char *name)
{
    char path[64];

    snprintf(path, sizeof(path), TOP "%s", name);
    if (mount(source, path, "tmpfs", 0, "") != 0) {
        fail(path);
    }
}

/** The place of the tmpfs `source` in the calling thread's mountinfo, into
 * `out` of `cap` bytes, the last listed of several: how many there are. */
static int place_of(const char *source, char *out, size_t cap)
{
    FILE *f = fopen("/proc/thread-self/mountinfo", "r");
    char line[8192], at[4096], from[256], *tail;
    int n = 0;

    if (!f) {
        fail("open mountinfo");
    }
    while (fgets(line, sizeof(line), f)) {
        tail = strstr(line, " - tmpfs ");
        if (tail && sscanf(tail, " - tmpfs %255s", from) == 1 && strcmp(from, source) == 0 &&
            sscanf(line, "%*s %*s %*s %*s %4095s", at) == 1) {
            snprintf(out, cap, "%s", at);
            n++;
        }
    }
    fclose(f);
    return n;
}

/** Fail unless `at` is `want`, after round `i`. */
static void place_check(const char *at, const char *want, int i)
{
    if (strcmp(at, want) != 0) {
        dprintf(1, "renlockmusl: %s: round %d: the mount is at %s, recorded at %s\n", row, i, want,
                at);
        errno = 0;
        fail("a place stayed old");
    }
}

/* One row: what each of the two threads does in round `i`, and the check
 * the first makes once both have. With `free` neither waits for the other's
 * round. */
struct pair {
    void (*first)(int i);
    void (*second)(int i);
    void (*check)(int i);
    int free;
};

/** Wait for the other thread, unless the row runs free. */
static void meet(const struct pair *p)
{
    if (!p->free) {
        pthread_barrier_wait(&gate);
    }
}

/** The second thread of the row `arg`. */
static void *second_main(void *arg)
{
    const struct pair *p = arg;
    int i;

    for (i = 0; i < rounds; i++) {
        meet(p);
        p->second(i);
        meet(p);
    }
    return NULL;
}

/** Begin the row `name`: whether it is to run. */
static int row_begin(const char *name)
{
    row = name;
    return !only || strcmp(only, name) == 0;
}

/** Run the row `name` of `p`. */
static void pair_run(const char *name, const struct pair *p)
{
    pthread_t t;
    int i;

    if (!row_begin(name)) {
        return;
    }
    if (pthread_create(&t, NULL, second_main, (void *)p) != 0) {
        fail("pthread_create");
    }
    for (i = 0; i < rounds; i++) {
        meet(p);
        p->first(i);
        meet(p);
        if (p->check) {
            p->check(i);
        }
        if ((i + 1) % 300 == 0 && i + 1 < rounds) {
            printf("renlockmusl: %s: %d of %d rounds\n", name, i + 1, rounds);
            fflush(stdout);
        }
    }
    pthread_join(t, NULL);
    printf("renlockmusl: %s: %d rounds\n", name, rounds);
    fflush(stdout);
}

/** Rename the directory in p. */
static void rename_inner(int i)
{
    if (renameat(dirfd_p, inner[i & 1], dirfd_p, inner[!(i & 1)]) != 0) {
        fail("rename in p");
    }
}

/** Rename p. */
static void rename_outer(int i)
{
    if (rename(outer[i & 1], outer[!(i & 1)]) != 0) {
        fail("rename p");
    }
}

/** Try to remove p, which has a directory in it. */
static void remove_outer(int i)
{
    (void)i;
    if (rmdir(outer[0]) == 0 || errno != ENOTEMPTY) {
        fail("rmdir of a directory with a name in it");
    }
}

/** Move the mount to r/t and back. */
static void move_mount(int i)
{
    (void)i;
    if (mount(TOP "/r/s", TOP "/r/t", NULL, MS_MOVE, NULL) != 0 ||
        mount(TOP "/r/t", TOP "/r/s", NULL, MS_MOVE, NULL) != 0) {
        fail("move a mount");
    }
}

/** Try to remove r/t, which a mount is on or a directory in. */
static void remove_target(int i)
{
    (void)i;
    if (rmdir(TOP "/r/t") == 0 || (errno != EBUSY && errno != ENOTEMPTY)) {
        fail("rmdir of a mount's target");
    }
}

/** After round `i` of `order`. */
static void order_check(int i)
{
    char at[4096] = "", want[64];

    snprintf(want, sizeof(want), "%s/%s/m", outer[!(i & 1)], inner[!(i & 1)]);
    (void)place_of("renlock", at, sizeof(at));
    place_check(at, want, i);
}

/** Mount below p, by a descriptor of p. */
static void mount_inner(int i)
{
    char path[64];

    (void)i;
    snprintf(path, sizeof(path), "/proc/self/fd/%d/m", dirfd_p);
    if (mount("renlock", path, "tmpfs", 0, "") != 0) {
        fail("mount below p");
    }
}

/** After round `i` of `placed`: check the mount and take it off. */
static void placed_check(int i)
{
    char at[4096] = "", want[64];

    snprintf(want, sizeof(want), "%s/m", outer[!(i & 1)]);
    (void)place_of("renlock", at, sizeof(at));
    place_check(at, want, i);
    if (umount(want) != 0) {
        fail("umount below p");
    }
}

/** A thread that takes a mount namespace of its own, and after the round
 * reads there where the mount is. */
static void *copier_main(void *arg)
{
    pthread_barrier_t *b = arg;

    if (unshare(CLONE_NEWNS) != 0) {
        fail("unshare");
    }
    pthread_barrier_wait(b);
    pthread_barrier_wait(b);
    (void)place_of("renlock", seen, sizeof(seen));
    return NULL;
}

static pthread_t copier;
static pthread_barrier_t copied;

/** Have a new thread copy the mount namespace. */
static void copy_mounts(int i)
{
    (void)i;
    if (pthread_create(&copier, NULL, copier_main, &copied) != 0) {
        fail("pthread_create");
    }
    pthread_barrier_wait(&copied);
}

/** After round `i` of `copied`. */
static void copied_check(int i)
{
    char want[64];

    pthread_barrier_wait(&copied);
    pthread_join(copier, NULL);
    snprintf(want, sizeof(want), "%s/m", outer[!(i & 1)]);
    place_check(seen, want, i);
}

/** Bind p by the name the other's rename is about to give it. */
static void bind_new(int i)
{
    while (mount(outer[!(i & 1)], TOP "/x", NULL, MS_BIND | MS_REC, NULL) != 0) {
        if (errno != ENOENT) {
            fail("bind p");
        }
    }
}

/** After round `i` of `bound`: the bind has the mount below p too. */
static void bound_check(int i)
{
    char at[4096];

    if (place_of("renlock", at, sizeof(at)) != 2) {
        dprintf(1, "renlockmusl: bound: round %d\n", i);
        errno = 0;
        fail("a recursive bind left out the mount below");
    }
    if (umount2(TOP "/x", MNT_DETACH) != 0) {
        fail("umount the bind");
    }
}

/** Rename the directory above the mount in the bind w. */
static void rename_bound(int i)
{
    static const char *const names[2] = {TOP "/w/p", TOP "/w/q"};

    if (rename(names[i & 1], names[!(i & 1)]) != 0) {
        fail("rename in the bind");
    }
}

/** Ask three times for an unmount of w, which the mount in it refuses. */
static void unmount_busy(int i)
{
    (void)i;
    for (i = 0; i < 3; i++) {
        if (umount(TOP "/w") == 0 || errno != EBUSY) {
            fail("umount of a mount with one on it");
        }
    }
}

/** After round `i` of `refused`. */
static void refused_check(int i)
{
    char at[4096] = "";

    (void)place_of("renlock", at, sizeof(at));
    place_check(at, i & 1 ? TOP "/w/p/m" : TOP "/w/q/m", i);
}

/* The rounds of the row `freed` for each of another row: one in about a
 * thousand has the rename read the target while the put frees it. */
#define FREED_TIMES 10

static volatile int freed_done; /* the row `freed` is over */

/** Before a round of `freed`: a directory bound over another. */
static void freed_ready(void)
{
    make("/w/on");
    if (mount(TOP "/w/from", TOP "/w/on", NULL, MS_BIND, NULL) != 0) {
        fail("bind a directory");
    }
}

/** Unmount the bind. */
static void unmount_bind(int i)
{
    (void)i;
    if (umount(TOP "/w/on") != 0) {
        fail("umount a bind");
    }
}

/** Remove the target as soon as the unmount has hidden the bind, so that the
 * unmount's put of it is the last and frees it. */
static void remove_covered(int i)
{
    (void)i;
    while (rmdir(TOP "/w/on") != 0) {
        if (errno != EBUSY) {
            fail("rmdir of an unmount's target");
        }
    }
}

/** The thread that renames a directory for all of the row `freed`. */
static void *renamer_main(void *arg)
{
    (void)arg;
    while (!freed_done) {
        if (rename(TOP "/w/p", TOP "/w/q") != 0 || rename(TOP "/w/q", TOP "/w/p") != 0) {
            fail("rename beside an unmount");
        }
    }
    return NULL;
}

/** The thread that reads the root of the process of `dweller`. */
static void *reader_main(void *arg)
{
    char link[64], root[4096];

    (void)arg;
    snprintf(link, sizeof(link), "/proc/%d/root", (int)dweller);
    while (!freed_done) {
        if (readlink(link, root, sizeof(root)) < 0) {
            fail("read a process's root");
        }
    }
    return NULL;
}

/** After round `i` of `freed`: ready the next. */
static void freed_check(int i)
{
    if (i + 1 < rounds) {
        freed_ready();
    }
}

/** The row `freed`, of the pair `p`. */
static void freed_row(const struct pair *p)
{
    pthread_t renamer, reader;

    if (!row_begin("freed")) {
        return;
    }
    make("/w");
    make("/w/p");
    make("/w/r");
    make("/w/from");
    dweller = fork();
    if (dweller == 0) {
        if (chroot(TOP "/w/r") != 0) {
            _exit(1);
        }
        for (;;) {
            pause();
        }
    }
    if (dweller < 0) {
        fail("fork");
    }
    freed_ready();
    if (pthread_create(&renamer, NULL, renamer_main, NULL) != 0 ||
        pthread_create(&reader, NULL, reader_main, NULL) != 0) {
        fail("pthread_create");
    }
    rounds *= FREED_TIMES;
    pair_run("freed", p);
    rounds /= FREED_TIMES;
    freed_done = 1;
    pthread_join(renamer, NULL);
    pthread_join(reader, NULL);
}

/** Write `text` to the walk gate. */
static void gate_write(const char *text)
{
    int fd = open(GATE, O_WRONLY);

    if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text)) {
        fail("write the walk gate");
    }
    close(fd);
}

/** Whether a thread stands at the walk gate. */
static int gate_waits(void)
{
    char line[1024];
    int fd = open(GATE, O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, line, sizeof(line) - 1);

    if (n < 0) {
        fail("read the walk gate");
    }
    close(fd);
    line[n] = '\0';
    return strstr(line, " waiting 1") != NULL;
}

/** The thread of the row `made`, which its mount stops at the gate. */
static void *maker_main(void *arg)
{
    char line[64];

    (void)arg;
    snprintf(line, sizeof(line), "arm %ld effect", (long)syscall(SYS_gettid));
    gate_write(line);
    mount_inner(0);
    return NULL;
}

/** The row `made`. */
static void made_row(void)
{
    pthread_t t;

    if (!row_begin("made")) {
        return;
    }
    if (pthread_create(&t, NULL, maker_main, NULL) != 0) {
        fail("pthread_create");
    }
    while (!gate_waits()) {
        sched_yield();
    }
    rename_outer(0);
    gate_write("off");
    pthread_join(t, NULL);
    placed_check(0);
    printf("renlockmusl: made: 1 round\n");
    fflush(stdout);
}

/** Open p, for the calls that name it by a descriptor. */
static void open_p(void)
{
    dirfd_p = open(outer[0], O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dirfd_p < 0) {
        fail("open p");
    }
}

/** Give p and the directory in it their first names again, which an odd
 * count of rounds leaves changed. */
static void names_reset(void)
{
    if (access(outer[1], F_OK) == 0) {
        rename_outer(1);
    }
    if (faccessat(dirfd_p, inner[1], F_OK, 0) == 0) {
        rename_inner(1);
    }
}

/** Start the process of the row `move`, with its root at r, where it works,
 * and its working directory on the mount at r/s. */
static void dweller_start(void)
{
    int ready[2];
    char c;

    if (pipe(ready) != 0 || (dweller = fork()) < 0) {
        fail("fork");
    }
    if (dweller == 0) {
        if (chroot(TOP "/r") != 0 || chdir("/s") != 0 || write(ready[1], "r", 1) != 1) {
            _exit(1);
        }
        for (;;) {
            int fd = open("/f", O_CREAT | O_WRONLY | O_CLOEXEC, 0644);

            if (fd < 0 || close(fd) != 0 || unlink("/f") != 0) {
                _exit(1);
            }
        }
    }
    close(ready[1]);
    if (read(ready[0], &c, 1) != 1) {
        fail("start a process on the mount");
    }
    close(ready[0]);
}

/** Every row, in the order of the comment at the top. */
static void rows(void)
{
    static const struct pair inside_pair = {rename_inner, rename_outer, NULL, 1};
    static const struct pair rmdir_pair = {rename_inner, remove_outer, NULL, 1};
    static const struct pair move_pair = {move_mount, remove_target, NULL, 1};
    static const struct pair order_pair = {rename_inner, rename_outer, order_check, 0};
    static const struct pair placed_pair = {mount_inner, rename_outer, placed_check, 0};
    static const struct pair copied_pair = {copy_mounts, rename_outer, copied_check, 0};
    static const struct pair bound_pair = {bind_new, rename_outer, bound_check, 0};
    static const struct pair refused_pair = {rename_bound, unmount_busy, refused_check, 0};
    static const struct pair freed_pair = {unmount_bind, remove_covered, freed_check, 0};

    make("/p");
    make("/p/a");
    make("/s");
    mount_on("renlock", "/s");
    open_p();
    pair_run("inside", &inside_pair);
    names_reset();
    pair_run("rmdir", &rmdir_pair);
    make("/r");
    make("/r/s");
    make("/r/t");
    make("/r/t/k");
    mount_on("renlock", "/r/s");
    dweller_start();
    pair_run("move", &move_pair);
    if (waitpid(dweller, NULL, WNOHANG) != 0) {
        dweller = 0;
        fail("the process on the mount ended");
    }
    cleanup();

    make("/p");
    make("/p/a");
    make("/p/a/m");
    mount_on("renlock", "/p/a/m");
    open_p();
    pair_run("order", &order_pair);
    cleanup();

    make("/p");
    make("/p/m");
    open_p();
    pair_run("placed", &placed_pair);
    names_reset();
    made_row();
    cleanup();

    make("/p");
    make("/p/m");
    make("/x");
    mount_on("renlock", "/p/m");
    open_p();
    pair_run("copied", &copied_pair);
    names_reset();
    pair_run("bound", &bound_pair);
    cleanup();

    make("/w");
    if (mount(TOP "/w", TOP "/w", NULL, MS_BIND, NULL) != 0) {
        fail("bind w");
    }
    make("/w/p");
    make("/w/p/m");
    mount_on("renlock", "/w/p/m");
    pair_run("refused", &refused_pair);
    cleanup();

    freed_row(&freed_pair);
}

int main(int argc, char **argv)
{
    int c;

    while ((c = getopt(argc, argv, "n:r:")) != -1) {
        if (c == 'r') {
            only = optarg;
        } else if (c != 'n' || (rounds = atoi(optarg)) < 1) {
            fprintf(stderr, "usage: renlockmusl [-n ROUNDS] [-r ROW] [DEVICE]\n");
            return 2;
        }
    }
    device = optind < argc ? argv[optind] : NULL;
    if (mkdir(TOP, 0755) != 0) {
        fail("mkdir " TOP);
    }
    atexit(cleanup_all);
    if (device && mount(device, TOP, "ext2", 0, "") != 0) {
        fail(device);
    }
    pthread_barrier_init(&gate, NULL, 2);
    pthread_barrier_init(&copied, NULL, 2);
    rows();
    cleanup_all();
    printf("RENLOCKMUSL OK\n");
    return 0;
}
