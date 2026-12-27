/* turns.c: random turns of mounts, binds, changes of propagation and unmounts in
 * three mount namespaces, whose tables are printed for a comparison of two
 * kernels. As the init of a guest it runs on Rach2 and on Linux. /turns names
 * the first seed, how many seeds, the turns of each, and whether every table is
 * printed whole (1) or by its sum (0).
 *
 * The first process has the tree /t, shared. The second has a copy of its
 * namespace, the third one in a user namespace of its own, which only receives
 * and whose mounts are locked together. Each tmpfs has a source of its own, tN,
 * and the same directories, so that a line of a table says which mount is
 * meant. A turn is made by one of the three, prints its error, and then the
 * tables of all. */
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
#include <sys/wait.h>
#include <unistd.h>

#define SPACES 3
#define LINES  5000 /* of one table; a longer one is said, since its first lines differ */
#define FULL   70 /* mounts in a table past which no bind is made */

enum { TMPFS, BIND, RBIND, SHARED, SLAVE, PRIVATE, UMOUNT, LAZY, OPEN, CLOSE, MOVE, TABLE, KINDS };

struct turn {
    int kind, number;
    char at[40], from[40];
};

static const char *const kind_name[] = {"tmpfs", "bind",   "rbind", "shared", "slave", "private",
                                        "umount", "umount-l", "open", "close", "move",  "table"};
static const char *const paths[] = {"/t",     "/t/a",   "/t/b",     "/t/a/a",  "/t/a/b",
                                    "/t/b/a", "/t/b/b", "/t/a/a/a", "/t/a/b/a"};
static unsigned long long state;

static unsigned pick(unsigned n)
{
    state = state * 6364136223846793005ull + 1442695040888963407ull;
    return (unsigned)(state >> 33) % n;
}

static int tmpfs(const char *at, int number)
{
    static const char *const dirs[] = {"a", "b", "a/a", "a/b", "b/a", "b/b", "a/a/a", "a/b/a"};
    char name[60];
    unsigned i;

    snprintf(name, sizeof name, "t%d", number);
    if (mount(name, at, "tmpfs", 0, NULL) != 0)
        return -1;
    for (i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        snprintf(name, sizeof name, "%s/%s", at, dirs[i]);
        mkdir(name, 0755);
    }
    return 0;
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
 * sends, receives or does both. */
static int table(char *out, size_t size, int *count)
{
    static struct line l[LINES];
    static char text[LINES][240], raw[1 << 17];
    FILE *f = fopen("/proc/self/mountinfo", "r");
    int n = 0, i, j, len = 0;

    if (!f)
        return -1;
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
    out[0] = '\0';
    for (i = 0; i < n; i++)
        len += snprintf(out + len, len < (int)size ? size - len : 0, "  %s", text[i]);
    *count = n;
    return 0;
}

static int act(const struct turn *t)
{
    static int held = -1;

    switch (t->kind) {
    case TMPFS: return tmpfs(t->at, t->number);
    case BIND: return mount(t->from, t->at, NULL, MS_BIND, NULL);
    case RBIND: return mount(t->from, t->at, NULL, MS_BIND | MS_REC, NULL);
    case SHARED: return mount(NULL, t->at, NULL, MS_SHARED, NULL);
    case SLAVE: return mount(NULL, t->at, NULL, MS_SLAVE, NULL);
    case PRIVATE: return mount(NULL, t->at, NULL, MS_PRIVATE, NULL);
    case UMOUNT: return umount2(t->at, 0);
    case LAZY: return umount2(t->at, MNT_DETACH);
    case MOVE: return mount(t->from, t->at, NULL, MS_MOVE, NULL);
    case OPEN:
        close(held);
        held = open(t->at, O_RDONLY | O_DIRECTORY);
        return held < 0 ? -1 : 0;
    case CLOSE:
        close(held);
        held = -1;
        return 0;
    }
    return 0;
}

static void write_file(const char *path, const char *text)
{
    int fd = open(path, O_WRONLY);

    if (fd < 0 || write(fd, text, strlen(text)) < 0)
        dprintf(1, "TURNS %s: %s\n", path, strerror(errno));
    close(fd);
}

/* One of the three: it makes the turns it is sent and answers each with the error
 * and, for TABLE, the count and the text of its table. */
static void space(int which, int from, int to)
{
    static char text[1 << 20];
    struct turn t;
    int answer[2];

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
        if (t.kind == TABLE) {
            answer[0] = table(text, sizeof text, &answer[1]);
            write(to, answer, sizeof answer);
            answer[0] = (int)strlen(text) + 1;
            write(to, &answer[0], sizeof answer[0]);
            write(to, text, answer[0]);
            continue;
        }
        answer[0] = act(&t) == 0 ? 0 : errno;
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

static void scene(unsigned seed, int turns, int whole)
{
    static const int weight[] = {6, 3, 4, 3, 2, 1, 4, 6, 1, 1, 1};
    static char text[1 << 20];
    int to[SPACES][2], back[SPACES][2], most[SPACES] = {0, 0, 0}, i, s, n, answer[2];
    pid_t pid[SPACES];
    unsigned h = 2166136261u;

    state = seed * 1000003ull + 17;
    if (tmpfs("/t", 0) != 0 || mount(NULL, "/t", NULL, MS_SHARED, NULL) != 0) {
        printf("TURNS no tree: %s\n", strerror(errno));
        return;
    }
    fflush(stdout);
    for (s = 0; s < SPACES; s++) {
        pipe2(to[s], O_CLOEXEC);
        pipe2(back[s], O_CLOEXEC);
        pid[s] = fork();
        if (pid[s] == 0) {
            for (i = 0; i <= s; i++) {
                close(to[i][1]);
                close(back[i][0]);
            }
            if (s == 0 && unshare(CLONE_NEWNS) != 0)
                _exit(1);
            space(s, to[s][0], back[s][1]);
        }
        close(to[s][0]);
        close(back[s][1]);
        if (!get(back[s][0], answer, sizeof answer))
            printf("TURNS space %d did not start\n", s);
    }
    umount2("/t", 0); /* passed on to nobody: the three have mounts of their own */
    for (i = 0; i < turns; i++) {
        struct turn t;
        int total = 0, k;

        memset(&t, 0, sizeof t);
        s = (int)pick(7);
        s = s < 4 ? 0 : s < 6 ? 1 : 2;
        for (k = 0; k < (int)(sizeof weight / sizeof weight[0]); k++)
            total += weight[k];
        n = (int)pick(total);
        for (k = 0; n >= weight[k]; k++)
            n -= weight[k];
        t.kind = k;
        t.number = i + 1;
        strcpy(t.at, paths[t.kind == TMPFS || t.kind >= UMOUNT ? 1 + pick(8) : pick(9)]);
        strcpy(t.from, paths[pick(9)]);
        if ((k == BIND || k == RBIND || k == TMPFS) && most[0] + most[1] + most[2] > FULL * 2)
            t.kind = LAZY;
        write(to[s][1], &t, sizeof t);
        if (!get(back[s][0], answer, sizeof answer)) {
            printf("TURNS seed %u turn %d: space %d ended\n", seed, i, s);
            break;
        }
        snprintf(text, sizeof text, "seed %u turn %d: %d %s %s%s%s: %d\n", seed, i, s, kind_name[t.kind],
                 t.kind == BIND || t.kind == RBIND || t.kind == MOVE ? t.from : "",
                 t.kind == BIND || t.kind == RBIND || t.kind == MOVE ? " " : "", t.at, answer[0]);
        sum(&h, text);
        if (whole)
            printf("%s", text);
        for (k = 0; k < SPACES; k++) {
            t.kind = TABLE;
            write(to[k][1], &t, sizeof t);
            if (!get(back[k][0], answer, sizeof answer) || !get(back[k][0], &n, sizeof n) ||
                !get(back[k][0], text, n)) {
                printf("TURNS seed %u turn %d: no table of %d\n", seed, i, k);
                break;
            }
            most[k] = answer[1];
            sum(&h, text);
            if (whole)
                printf(" space %d\n%s", k, text);
        }
        if (!whole)
            printf("%s%u:%d:%08x", i ? " " : "TURN ", seed, i, h);
    }
    printf("\n");
    for (s = 0; s < SPACES; s++) {
        close(to[s][1]);
        close(back[s][0]);
        waitpid(pid[s], &i, 0);
        if (i != 0)
            printf("TURNS seed %u: space %d ended with %#x\n", seed, s, i);
    }
}

int main(void)
{
    unsigned first = 1, i;
    int seeds = 10, turns = 20, whole = 0;
    FILE *f = fopen("/turns", "r");

    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    if (f && fscanf(f, "%u %d %d %d", &first, &seeds, &turns, &whole) != 4)
        printf("TURNS /turns: not four numbers\n");
    mkdir("/proc", 0755);
    mkdir("/t", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mount("tmpfs", "/tmp", "tmpfs", 0, NULL);
    mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
    for (i = 0; i < (unsigned)seeds; i++)
        scene(first + i, turns, whole);
    printf("TURNS end\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
