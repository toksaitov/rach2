/* names.c: mounts on a file that has several names, beside the binds, moves,
 * renames, links and removals of those names in three mount namespaces, whose
 * answers are printed for a comparison of two kernels. As the init of a guest it
 * runs on Rach2 and on Linux. /turns names the first random seed, how many
 * seeds, the turns of each, whether every answer is printed whole (1) or by
 * its sum (0), and whether the names are files apart (1), which is the control:
 * each name is then a file of its own with the same bytes, and a link makes a
 * copy, so that a kernel that takes a mount to be on the file answers as one
 * that takes it to be on the name.
 *
 * A mount is on one name of a file and on no other: the second name still
 * leads to the file below, can be removed, renamed and mounted on by itself,
 * and a name that another namespace alone has a mount on can be removed or
 * replaced, which takes that mount away. The scenes written out below ask
 * these one by one, as the seeds 1 to SCENES; the seeds from /turns draw their
 * turns at random.
 *
 * Each scene has a tmpfs of its own at /t, shared, with one file, F, of three
 * names, /t/a, /t/b and /t/d/a, and a second file, /t/c. The sources of the
 * binds are /tmp/s1 and /tmp/s2. The first process has a copy of the namespace,
 * the second a copy that is its peer, the third one in a user namespace of its
 * own, which only receives. A turn is made by one of the three and prints its
 * error; then each of the three prints its mounts at /t, what every name leads
 * to, and the descriptor it holds. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define SPACES 3
#define LINES  600 /* of one table; a longer one is said, since its first lines differ */
#define FULL   60 /* mounts in all tables past which no bind is made */
#define MOST   20 /* turns of a scene written out here */

enum {
    END,
    BIND,
    RBIND,
    UMOUNT,
    LAZY,
    MOVE,
    RENAME,
    EXCHANGE,
    UNLINK,
    LINK,
    MAKE,
    MKDIR,
    RMDIR,
    SHARED,
    SLAVE,
    PRIVATE,
    HOLD,
    CLOSE,
    KINDS,
    LOOK = KINDS
};

/* What a turn that is drawn names: nothing, a file, a directory, a source or a
 * file, a file or now and then a directory, the tree's own mount. */
enum { NO, NAME, DIRECTORY, SOURCE, EITHER, TOP };

struct turn {
    int space, kind;
    char from[24], at[24];
    int number;
};

struct scene {
    const char *name;
    struct turn turn[MOST];
};

/* The fields of struct statx that are read here, at the offsets of the ABI. */
struct sx {
    unsigned mask, blksize;
    unsigned long long attributes;
    unsigned nlink, uid, gid;
    unsigned short mode, pad;
    unsigned long long rest[28];
};

#define A  "/t/a"
#define B  "/t/b"
#define C  "/t/c"
#define D  "/t/d"
#define E  "/t/e"
#define DA "/t/d/a"
#define DB "/t/d/b"
#define EA "/t/e/a"
#define EB "/t/e/b"
#define S1 "/tmp/s1"
#define S2 "/tmp/s2"

static const struct {
    const char *name;
    int weight, from, at;
} kinds[KINDS] = {
    [BIND] = {"bind", 8, SOURCE, NAME},      [RBIND] = {"rbind", 1, DIRECTORY, DIRECTORY},
    [UMOUNT] = {"umount", 4, NO, EITHER},    [LAZY] = {"umount-l", 3, NO, EITHER},
    [MOVE] = {"move", 4, EITHER, EITHER},    [RENAME] = {"rename", 6, EITHER, EITHER},
    [EXCHANGE] = {"exchange", 1, NAME, NAME}, [UNLINK] = {"unlink", 5, NO, NAME},
    [LINK] = {"link", 5, NAME, NAME},        [MAKE] = {"make", 2, NO, NAME},
    [MKDIR] = {"mkdir", 1, NO, DIRECTORY},   [RMDIR] = {"rmdir", 1, NO, DIRECTORY},
    [SHARED] = {"shared", 1, NO, TOP},       [SLAVE] = {"slave", 1, NO, TOP},
    [PRIVATE] = {"private", 2, NO, TOP},     [HOLD] = {"hold", 1, NO, NAME},
    [CLOSE] = {"close", 1, NO, NO},
};
static const char *const names[] = {A, B, C, DA, DB, EA, EB};
static const char *const dirs[] = {D, E};
static const char *const sources[] = {S1, S2};

/* The scenes. Each line of the comment before one says what Linux answers. */
static const struct scene scenes[] = {
    /* The second and third names lead to F and are no mount points; a second
     * mount goes on the second name, and a descriptor through it holds it. */
    {"the walk",
     {{0, BIND, S1, A}, {0, UMOUNT, "", B}, {0, UMOUNT, "", DA}, {0, BIND, S2, B}, {0, HOLD, "", B},
      {0, UMOUNT, "", A}, {0, UMOUNT, "", B}, {0, CLOSE, "", ""}, {0, UMOUNT, "", B}}},
    /* A bind of the second name shows F with the root /b, one of the first name
     * the source; a copy of the directory takes the mount on the third name. */
    {"the bind",
     {{0, BIND, S1, A}, {0, BIND, B, C}, {0, BIND, A, DA}, {0, MKDIR, "", E}, {0, RBIND, D, E},
      {0, BIND, DA, B}, {0, LAZY, "", E}, {0, UMOUNT, "", DA}, {0, UMOUNT, "", B}, {0, UMOUNT, "", C},
      {0, UMOUNT, "", A}}},
    /* A mount moves from one name to another and back onto a mounted one. */
    {"the move",
     {{0, PRIVATE, "", "/t"}, {0, BIND, S1, A}, {0, MOVE, A, B}, {0, MOVE, B, DA}, {0, MOVE, A, B},
      {0, BIND, S2, A}, {0, MOVE, DA, A}, {0, UMOUNT, "", A}, {0, UMOUNT, "", A}, {0, UMOUNT, "", A},
      {2, BIND, S1, B}, {2, MOVE, B, A}, {2, MOVE, A, DA}}},
    /* The names without the mount are renamed and replaced; the one with it is
     * EBUSY either way, and follows a rename of its directory. */
    {"the rename",
     {{0, BIND, S1, A}, {0, RENAME, B, DB}, {0, RENAME, A, B}, {0, RENAME, DB, A}, {0, RENAME, C, A},
      {0, EXCHANGE, A, C}, {0, EXCHANGE, DB, C}, {0, RENAME, DB, DA}, {0, RENAME, D, E}, {0, BIND, S2, EA},
      {0, RENAME, E, D}, {0, RENAME, DA, DB}, {0, UMOUNT, "", DA}, {0, UMOUNT, "", A}}},
    /* The names without the mount are removed; the one with it is EBUSY, and a
     * link of it is one of the source. */
    {"the removal",
     {{0, BIND, S1, A}, {0, UNLINK, "", B}, {0, UNLINK, "", A}, {0, UNLINK, "", DA}, {0, LINK, A, B},
      {0, LINK, C, A}, {0, MAKE, "", A}, {0, RMDIR, "", D}, {0, UMOUNT, "", A}, {0, UNLINK, "", A}}},
    /* The third namespace alone has the mount: the others remove the other
     * names, which leaves it, and then the name itself, which takes it away;
     * a rename over a name mounted on there takes that mount away too. */
    {"the removal, mounted elsewhere",
     {{2, BIND, S1, A}, {0, UNLINK, "", B}, {1, UNLINK, "", DA}, {0, LINK, A, B}, {0, UNLINK, "", A},
      {2, UMOUNT, "", A}, {2, BIND, S2, B}, {0, MAKE, "", A}, {0, RENAME, A, B}, {2, UMOUNT, "", B}}},
    /* The mount of the third namespace follows its name through renames and an
     * exchange, and goes when another file is renamed over it. */
    {"the rename, mounted elsewhere",
     {{2, BIND, S1, A}, {0, RENAME, B, DB}, {0, RENAME, A, B}, {0, RENAME, DB, A}, {0, EXCHANGE, B, C},
      {0, RENAME, D, E}, {1, RENAME, B, C}, {2, UMOUNT, "", C}, {2, BIND, S2, EA}, {0, RENAME, E, D},
      {1, RENAME, C, DA}}},
    /* Each name has a mount, one of them elsewhere alone. */
    {"two names mounted on",
     {{2, BIND, S1, A}, {0, BIND, S2, B}, {0, UNLINK, "", B}, {0, UNLINK, "", A}, {1, PRIVATE, "", "/t"},
      {1, UMOUNT, "", B}, {1, UNLINK, "", B}, {0, UNLINK, "", DA}}},
    /* A descriptor of the second name, and one through the mount. */
    {"held",
     {{0, HOLD, "", B}, {0, BIND, S1, A}, {0, UNLINK, "", B}, {1, HOLD, "", A}, {0, UMOUNT, "", A},
      {0, LAZY, "", A}, {0, CLOSE, "", ""}, {1, CLOSE, "", ""}, {0, UNLINK, "", A}}},
    /* The namespace that only receives puts a mount of its own on a received
     * one, which stays when the others unmount theirs and goes when they remove
     * the name; then it takes a received one off by itself. */
    {"received",
     {{0, BIND, S1, A}, {2, BIND, S2, A}, {2, UNLINK, "", B}, {0, UMOUNT, "", A}, {0, UNLINK, "", DA},
      {0, UNLINK, "", A}, {2, UMOUNT, "", A}, {0, BIND, S1, C}, {2, UMOUNT, "", C}, {1, UNLINK, "", C}}},
    /* A bind of the directory shows the same names once more. A mount on a name
     * seen through the bind is not on that name of the directory itself, which
     * still cannot be removed or renamed in this namespace. */
    {"a second view of the names",
     {{0, MKDIR, "", E}, {0, BIND, D, E}, {0, BIND, S1, EA}, {0, UNLINK, "", DA}, {0, UNLINK, "", A},
      {0, RENAME, DA, DB}, {0, UMOUNT, "", EA}, {0, BIND, S2, DA}, {0, RENAME, EA, EB}, {0, UNLINK, "", B},
      {0, UMOUNT, "", DA}, {0, RENAME, EA, EB}, {0, UMOUNT, "", E}}},
    /* A copy of the namespace that passes nothing on has the mount: a rename in
     * the first moves it, a removal takes it away. */
    {"a copy apart",
     {{1, PRIVATE, "", "/t"}, {1, BIND, S1, A}, {0, UNLINK, "", B}, {0, RENAME, A, B}, {1, BIND, S2, DA},
      {0, RENAME, B, DB}, {0, UNLINK, "", DA}, {0, UNLINK, "", DB}, {1, UMOUNT, "", DB}}},
    /* A bind of the second name still shows F when that name is removed, as a
     * removed file. No bind is made of it then, a descriptor through it says
     * that it is removed, and a new file of the old name is another name. */
    {"a mount that shows a removed name",
     {{0, BIND, B, C}, {0, UNLINK, "", B}, {0, BIND, C, DA}, {0, HOLD, "", C}, {0, MAKE, "", B},
      {0, BIND, C, B}, {0, BIND, S1, B}, {0, UMOUNT, "", C}, {0, CLOSE, "", ""}, {0, UMOUNT, "", C},
      {0, UMOUNT, "", B}}},
    /* Two names have mounts that are peers, each with a mount on it. Another
     * namespace renames a file over one name: the mounts there go, and those
     * of the peer stay, since this unmount is passed on to nobody. */
    {"taken away beside a peer",
     {{0, PRIVATE, "", "/t"}, {0, BIND, S1, B}, {0, SHARED, "", B}, {0, BIND, B, DA}, {0, BIND, S2, DA},
      {1, RENAME, C, DA}, {0, UMOUNT, "", B}, {0, UMOUNT, "", B}, {0, UMOUNT, "", B}}},
};
#define SCENES ((int)(sizeof scenes / sizeof scenes[0]))

static unsigned long long state;
static int apart; /* the control: every name a file of its own */

static unsigned pick(unsigned n)
{
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)(state >> 33) % n;
}

/* Make the file at path with text in it; -1 with errno when it is there. */
static int put(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);

    if (fd < 0)
        return -1;
    write(fd, text, strlen(text));
    close(fd);
    return 0;
}

static int tree(void)
{
    if (mount("t0", "/t", "tmpfs", 0, NULL) != 0 || mount(NULL, "/t", NULL, MS_SHARED, NULL) != 0)
        return -1;
    if (mkdir(D, 0755) != 0 || put(A, "F") != 0 || put(C, "c") != 0)
        return -1;
    if (apart)
        return put(B, "F") != 0 || put(DA, "F") != 0 ? -1 : 0;
    return link(A, B) != 0 || link(A, DA) != 0 ? -1 : 0;
}

/* The control's link: a new file with the bytes that from leads to. */
static int copy(const char *from, const char *at)
{
    char got[8];
    int fd = open(from, O_RDONLY | O_NONBLOCK), n;

    if (fd < 0)
        return -1;
    n = (int)read(fd, got, sizeof got - 1);
    close(fd);
    if (n < 0)
        return -1;
    got[n] = '\0';
    return put(at, got);
}

struct line {
    int id, up;
    char at[80], root[80], source[20], group;
};

static int by_text(const void *a, const void *b)
{
    return strcmp(a, b);
}

/* The mounts at /t and below, a line for each: its place, the root it shows, its
 * source, the place and source of the mount it is on, and S, M or B for one that
 * sends, receives or does both. Returns the length of what it wrote. */
static int table(char *out, size_t size, int *count)
{
    static struct line l[LINES];
    static char text[LINES][240], raw[1 << 16];
    FILE *f = fopen("/proc/self/mountinfo", "r");
    int n = 0, i, j, len = 0;

    out[0] = '\0';
    *count = 0;
    if (!f)
        return snprintf(out, size, "  /t no table: %s\n", strerror(errno));
    setvbuf(f, raw, _IOFBF, sizeof raw);
    while (n < LINES && fgets(text[0], sizeof text[0], f)) {
        const char *rest = strstr(text[0], " - ");

        if (sscanf(text[0], "%d %d %*s %79s %79s", &l[n].id, &l[n].up, l[n].root, l[n].at) != 4 || !rest ||
            sscanf(rest, " - %*s %19s", l[n].source) != 1 || strncmp(l[n].at, "/t", 2) ||
            (l[n].at[2] && l[n].at[2] != '/'))
            continue;
        l[n].group = strstr(text[0], " shared:") ? 'S' : '-';
        if (strstr(text[0], " master:"))
            l[n].group = l[n].group == 'S' ? 'B' : 'M';
        n++;
    }
    fclose(f);
    if (n == LINES)
        dprintf(1, "TURNS a table is too long\n");
    for (i = 0; i < n; i++) {
        for (j = 0; j < n && l[j].id != l[i].up; j++)
            ;
        snprintf(text[i], sizeof text[i], "%s root %s %s %c on %s %s\n", l[i].at, l[i].root, l[i].source,
                 l[i].group, j < n ? l[j].at : "-", j < n ? l[j].source : "-");
    }
    qsort(text, n, sizeof text[0], by_text);
    for (i = 0; i < n; i++)
        len += snprintf(out + len, len < (int)size ? size - len : 0, "  %s", text[i]);
    *count = n;
    return len;
}

/* What a path leads to: nothing, with the error; a directory; or a file, with
 * its first bytes and its count of names. "mount" marks the root of a mount. */
static int leads(char *out, size_t size, const char *path)
{
    struct sx sx;
    char got[8];
    const char *mark;
    int fd, n;

    memset(&sx, 0, sizeof sx);
    if (syscall(SYS_statx, AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, 0x7ff, &sx) != 0)
        return snprintf(out, size, "  %s is not: %s\n", path, strerror(errno));
    mark = sx.attributes & 0x2000 ? " mount" : "";
    if (S_ISDIR(sx.mode))
        return snprintf(out, size, "  %s is a directory%s\n", path, mark);
    fd = open(path, O_RDONLY | O_NONBLOCK);
    n = fd < 0 ? -1 : (int)read(fd, got, sizeof got - 1);
    if (n < 0) {
        n = snprintf(out, size, "  %s is not read: %s\n", path, strerror(errno));
    } else {
        got[n] = '\0';
        n = snprintf(out, size, "  %s is %s of %u names%s\n", path, got, sx.nlink, mark);
    }
    close(fd);
    return n;
}

/* The descriptor that is held: its path as /proc has it, its bytes, its names. */
static int holds(char *out, size_t size, int held)
{
    char link[40], path[120], got[8];
    struct stat st;
    int n;

    snprintf(link, sizeof link, "/proc/self/fd/%d", held);
    n = (int)readlink(link, path, sizeof path - 1);
    if (n < 0)
        return snprintf(out, size, "  /t holds no link: %s\n", strerror(errno));
    path[n] = '\0';
    n = (int)pread(held, got, sizeof got - 1, 0);
    got[n < 0 ? 0 : n] = '\0';
    if (fstat(held, &st) != 0)
        st.st_nlink = 0;
    return snprintf(out, size, "  /t holds %s, %s of %u names\n", path, got, (unsigned)st.st_nlink);
}

/* All that one namespace shows after a turn. */
static void look(char *out, size_t size, int held, int *count)
{
    int len = table(out, size, count);
    unsigned i;

    for (i = 0; i < sizeof names / sizeof names[0] && len < (int)size - 200; i++)
        len += leads(out + len, size - len, names[i]);
    for (i = 0; i < sizeof dirs / sizeof dirs[0] && len < (int)size - 200; i++)
        len += leads(out + len, size - len, dirs[i]);
    if (held >= 0 && len < (int)size - 200)
        holds(out + len, size - len, held);
}

static int act_mount(const struct turn *t)
{
    switch (t->kind) {
    case BIND: return mount(t->from, t->at, NULL, MS_BIND, NULL);
    case RBIND: return mount(t->from, t->at, NULL, MS_BIND | MS_REC, NULL);
    case UMOUNT: return umount2(t->at, 0);
    case LAZY: return umount2(t->at, MNT_DETACH);
    case MOVE: return mount(t->from, t->at, NULL, MS_MOVE, NULL);
    case SHARED: return mount(NULL, t->at, NULL, MS_SHARED, NULL);
    case SLAVE: return mount(NULL, t->at, NULL, MS_SLAVE, NULL);
    case PRIVATE: return mount(NULL, t->at, NULL, MS_PRIVATE, NULL);
    }
    return 0;
}

static int act(const struct turn *t, int *held)
{
    char text[20];

    switch (t->kind) {
    case RENAME: return rename(t->from, t->at);
    case EXCHANGE: return (int)syscall(SYS_renameat2, AT_FDCWD, t->from, AT_FDCWD, t->at, 2);
    case UNLINK: return unlink(t->at);
    case LINK: return apart ? copy(t->from, t->at) : link(t->from, t->at);
    case MKDIR: return mkdir(t->at, 0755);
    case RMDIR: return rmdir(t->at);
    case MAKE:
        snprintf(text, sizeof text, "n%d", t->number);
        return put(t->at, text);
    case HOLD:
        close(*held);
        *held = open(t->at, O_RDONLY | O_NONBLOCK);
        return *held < 0 ? -1 : 0;
    case CLOSE:
        close(*held);
        *held = -1;
        return 0;
    }
    return act_mount(t);
}

static void write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, text, strlen(text)) < 0)
        dprintf(1, "TURNS %s: %s\n", path, strerror(errno));
    close(fd);
}

/* One of the three: it makes the turns it is sent and answers each with its
 * error and, for LOOK, the count of its mounts and the text of what it shows. */
static void space(int which, int from, int to)
{
    static char text[1 << 17];
    struct turn t;
    int answer[2], held = -1;

    if (which == 1 && unshare(CLONE_NEWNS) != 0)
        _exit(1);
    if (which == 2) {
        if (unshare(CLONE_NEWUSER | CLONE_NEWNS) != 0)
            _exit(1);
        write_file("/proc/self/setgroups", "deny");
        write_file("/proc/self/uid_map", "0 0 1");
        write_file("/proc/self/gid_map", "0 0 1");
    }
    answer[0] = 0;
    write(to, answer, sizeof answer);
    while (read(from, &t, sizeof t) == sizeof t) {
        if (t.kind == LOOK) {
            look(text, sizeof text, held, &answer[1]);
            answer[0] = (int)strlen(text) + 1;
            write(to, answer, sizeof answer);
            write(to, text, answer[0]);
            continue;
        }
        answer[0] = act(&t, &held) == 0 ? 0 : errno;
        answer[1] = 0;
        write(to, answer, sizeof answer);
    }
    _exit(0);
}

static int get(int fd, void *to, int n)
{
    int done = 0, r;

    while (done < n && (r = (int)read(fd, (char *)to + done, n - done)) > 0)
        done += r;
    return done == n;
}

static void sum(unsigned *h, const char *s)
{
    while (*s)
        *h = (*h ^ (unsigned char)*s++) * 16777619u;
}

static const char *place(int class, int dir)
{
    switch (class) {
    case NAME: return names[pick(sizeof names / sizeof names[0])];
    case DIRECTORY: return dirs[pick(2)];
    case SOURCE: return pick(5) < 3 ? sources[pick(2)] : names[pick(sizeof names / sizeof names[0])];
    case EITHER: return dir ? dirs[pick(2)] : names[pick(sizeof names / sizeof names[0])];
    case TOP: return "/t";
    }
    return "";
}

/* Draw turn i. With the tables full a bind becomes an unmount. */
static void draw(struct turn *t, int i, int full)
{
    int total = 0, k, n, dir;

    memset(t, 0, sizeof *t);
    n = (int)pick(7);
    t->space = n < 3 ? 0 : n < 5 ? 1 : 2;
    for (k = 1; k < KINDS; k++)
        total += kinds[k].weight;
    n = (int)pick(total);
    for (k = 1; n >= kinds[k].weight; k++)
        n -= kinds[k].weight;
    dir = pick(6) == 0;
    strcpy(t->from, place(kinds[k].from, dir));
    strcpy(t->at, place(kinds[k].at, dir));
    if (full && (k == BIND || k == RBIND)) {
        k = LAZY;
        t->from[0] = '\0';
    }
    t->kind = k;
    t->number = i + 1;
}

struct spaces {
    int to[SPACES], back[SPACES];
    pid_t pid[SPACES];
};

static void start(struct spaces *sp)
{
    int to[2], back[2], s, i, answer[2];

    fflush(stdout);
    for (s = 0; s < SPACES; s++) {
        pipe2(to, O_CLOEXEC);
        pipe2(back, O_CLOEXEC);
        sp->pid[s] = fork();
        if (sp->pid[s] == 0) {
            for (i = 0; i < s; i++) {
                close(sp->to[i]);
                close(sp->back[i]);
            }
            close(to[1]);
            close(back[0]);
            if (s == 0 && unshare(CLONE_NEWNS) != 0)
                _exit(1);
            space(s, to[0], back[1]);
        }
        close(to[0]);
        close(back[1]);
        sp->to[s] = to[1];
        sp->back[s] = back[0];
        if (!get(sp->back[s], answer, sizeof answer))
            printf("TURNS space %d did not start\n", s);
    }
}

static void end(struct spaces *sp, unsigned seed)
{
    int s, status;

    for (s = 0; s < SPACES; s++) {
        close(sp->to[s]);
        close(sp->back[s]);
        waitpid(sp->pid[s], &status, 0);
        if (status != 0)
            printf("TURNS seed %u: space %d ended with %#x\n", seed, s, status);
    }
}

/* Have every namespace print what it shows, into the sum; the count of all
 * mounts, or -1 when one did not answer. */
static int looks(struct spaces *sp, unsigned *h, int whole)
{
    static char text[1 << 17];
    struct turn t;
    int k, n = 0, answer[2];

    memset(&t, 0, sizeof t);
    t.kind = LOOK;
    for (k = 0; k < SPACES; k++) {
        write(sp->to[k], &t, sizeof t);
        if (!get(sp->back[k], answer, sizeof answer) || answer[0] > (int)sizeof text ||
            !get(sp->back[k], text, answer[0]))
            return -1;
        n += answer[1];
        sum(h, text);
        if (whole)
            printf(" space %d\n%s", k, text);
    }
    return n;
}

/* One seed: a scene written out above, or turns drawn from the seed. */
static void scene(unsigned seed, int turns, int whole)
{
    const struct scene *written = seed <= SCENES ? &scenes[seed - 1] : NULL;
    static char text[200];
    struct spaces sp;
    int i, mounts = 0, answer[2];
    unsigned h = 2166136261u;

    state = seed * 1000003ull + 17;
    if (tree() != 0) {
        printf("TURNS no tree: %s\n", strerror(errno));
        return;
    }
    start(&sp);
    umount2("/t", 0); /* passed on to nobody: the three have mounts of their own */
    if (written && whole)
        printf("scene %u: %s\n", seed, written->name);
    for (i = 0; i < (written ? MOST : turns); i++) {
        struct turn t;

        if (written)
            t = written->turn[i];
        else
            draw(&t, i, mounts > FULL);
        if (t.kind == END)
            break;
        t.number = i + 1;
        write(sp.to[t.space], &t, sizeof t);
        if (!get(sp.back[t.space], answer, sizeof answer)) {
            printf("TURNS seed %u turn %d: space %d ended\n", seed, i, t.space);
            break;
        }
        snprintf(text, sizeof text, "seed %u turn %d: %d %s %s%s%s: %d\n", seed, i, t.space, kinds[t.kind].name,
                 t.from, t.from[0] ? " " : "", t.at, answer[0]);
        sum(&h, text);
        if (whole)
            printf("%s", text);
        mounts = looks(&sp, &h, whole);
        if (mounts < 0) {
            printf("TURNS seed %u turn %d: a space did not answer\n", seed, i);
            break;
        }
        if (!whole)
            printf("%s%u:%d:%08x", i ? " " : "TURN ", seed, i, h);
        else
            fflush(stdout); /* a turn in one write, so that the kernel's lines come between two */
    }
    printf("\n");
    end(&sp, seed);
}

int main(void)
{
    unsigned first = SCENES + 1, i;
    int seeds = 0, turns = 30, whole = 1;
    FILE *f = fopen("/turns", "r");

    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    if (f && fscanf(f, "%u %d %d %d %d", &first, &seeds, &turns, &whole, &apart) != 5)
        printf("TURNS /turns: not five numbers\n");
    if (first <= SCENES) {
        printf("TURNS the seeds to %d are the scenes, the first drawn one is %d\n", SCENES, SCENES + 1);
        first = SCENES + 1;
    }
    mkdir("/proc", 0755);
    mkdir("/t", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("src", "/tmp", "tmpfs", 0, NULL);
    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    if (put(S1, "1") != 0 || put(S2, "2") != 0)
        printf("TURNS no sources: %s\n", strerror(errno));
    for (i = 1; i <= SCENES; i++)
        scene(i, 0, whole);
    for (i = 0; i < (unsigned)seeds; i++)
        scene(first + i, turns, whole);
    printf("TURNS end\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
