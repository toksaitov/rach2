/* paths.c DIR[=TYPE]...: what a program sees after renames above mounts and
 * above the sources of binds, after a move of a mount and an end of one that
 * another stands on, in the paths of the working directory, of open files, of
 * mappings and of the program, and in the events of inotify. Each line says how
 * many were wrong. TYPE mounts /dev/disk0 on DIR, or a tmpfs.
 *
 * An init mounts /proc, /sys and /dev and runs it, on a kernel that refuses
 * each request for memory once (loop a's trial kernel of #7242). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static char big[1 << 18];
static const char *where;
static int verbose;
#define DO(x)                                                                     \
    do {                                                                          \
        if ((long)(x) < 0)                                                        \
            printf("paths: %s: line %d: %s\n", where, __LINE__, strerror(errno)); \
    } while (0)

static const char *slurp(const char *path)
{
    int fd = open(path, O_RDONLY), n = 0, r;

    while (fd >= 0 && (r = read(fd, big + n, sizeof(big) - 1 - n)) > 0)
        n += r;
    if (fd >= 0)
        close(fd);
    big[n] = 0;
    return big;
}

/* Whether a line of mountinfo has root `root` (or any for NULL) and place `at`. */
static int placed(const char *root, const char *at)
{
    char *s = (char *)slurp("/proc/self/mountinfo"), *l, *save;

    for (l = strtok_r(s, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char r[512], p[512];

        if (sscanf(l, "%*d %*d %*s %511s %511s", r, p) == 2 && !strcmp(p, at) &&
            (!root || !strcmp(r, root)))
            return 1;
    }
    return 0;
}

static const char *P(const char *dir, const char *rest)
{
    static char b[8][256];
    static int k;

    k = (k + 1) & 7;
    snprintf(b[k], sizeof(b[k]), "%s/%s", dir, rest);
    return b[k];
}

/* Renames of a directory above a mount and above the source of a bind. */
static void places(const char *d)
{
    int i, bad_place = 0, bad_bind = 0, bad_umount = 0, bad_two = 0;

    DO(mkdir(P(d, "a"), 0755));
    DO(mkdir(P(d, "a/m"), 0755));
    DO(mkdir(P(d, "a/b"), 0755));
    DO(mkdir(P(d, "c"), 0755));
    DO(mkdir(P(d, "e"), 0755));
    DO(mkdir(P(d, "e/m"), 0755));
    DO(mkdir(P(d, "e/b"), 0755));
    for (i = 0; i < 24; i++) {
        const char *from = i & 1 ? "z" : "a", *to = i & 1 ? "a" : "z";
        char s[64], r[64];

        snprintf(s, sizeof(s), "%s/m", from);
        DO(mount("t", P(d, s), "tmpfs", 0, NULL));
        snprintf(s, sizeof(s), "%s/m/in", from);
        DO(mkdir(P(d, s), 0755));
        DO(mount("t", P(d, s), "tmpfs", 0, NULL));
        snprintf(s, sizeof(s), "%s/b", from);
        DO(mount(P(d, s), P(d, "c"), NULL, MS_BIND, NULL));
        DO(rename(P(d, from), P(d, to)));
        snprintf(s, sizeof(s), "%s/m", to);
        bad_place += !placed("/", P(d, s));
        snprintf(s, sizeof(s), "%s/m/in", to);
        bad_place += !placed("/", P(d, s));
        snprintf(r, sizeof(r), "/%s/b", to);
        bad_bind += !placed(r, P(d, "c"));
        snprintf(s, sizeof(s), "%s/m/in", to);
        bad_umount += umount(P(d, s)) != 0;
        if (syscall(SYS_renameat2, AT_FDCWD, P(d, to), AT_FDCWD, P(d, "e"), 2) == 0) {
            bad_two += !placed("/", P(d, "e/m"));
            bad_two += !placed("/e/b", P(d, "c"));
            DO(syscall(SYS_renameat2, AT_FDCWD, P(d, to), AT_FDCWD, P(d, "e"), 2));
        }
        snprintf(s, sizeof(s), "%s/m", to);
        if (umount(P(d, s)) != 0) {
            bad_umount++;
            umount2(P(d, s), MNT_DETACH);
        }
        if (umount(P(d, "c")) != 0) {
            bad_umount++;
            umount2(P(d, "c"), MNT_DETACH);
        }
    }
    printf("paths: %s: after 24 renames places wrong %d of 48, roots of binds %d of 24, after "
           "exchanges %d of 48, unmounts failed %d\n",
           d, bad_place, bad_bind, bad_two, bad_umount);
    rmdir(P(d, "a/m"));
    rmdir(P(d, "a/b"));
    rmdir(P(d, "a"));
    rmdir(P(d, "e/m"));
    rmdir(P(d, "e/b"));
    rmdir(P(d, "e"));
    rmdir(P(d, "c"));
}

/* A mount moved below a working directory, and a mount that stays when the ones below it go. */
static void moved(const char *d)
{
    int i, bad_cwd = 0, bad_link = 0, bad_top = 0, bad_sub = 0;
    char l[512];

    DO(mkdir(P(d, "m1"), 0755));
    DO(mkdir(P(d, "m2"), 0755));
    DO(mkdir(P(d, "p1"), 0755));
    DO(mkdir(P(d, "p2"), 0755));
    DO(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL));
    for (i = 0; i < 20; i++) {
        long n;

        DO(mount("t", P(d, "m1"), "tmpfs", 0, NULL));
        DO(mkdir(P(d, "m1/sub"), 0755));
        DO(mkdir(P(d, "m1/s2"), 0755));
        DO(mount("t", P(d, "m1/s2"), "tmpfs", 0, NULL));
        DO(chdir(P(d, "m1/sub")));
        DO(mount(P(d, "m1"), P(d, "m2"), NULL, MS_MOVE, NULL));
        bad_sub += !placed("/", P(d, "m2/s2"));
        DO(rmdir(P(d, "m2/sub")));
        n = readlink("/proc/self/cwd", l, sizeof(l) - 1);
        l[n > 0 ? n : 0] = 0;
        bad_cwd += strncmp(l, P(d, "m2/sub"), strlen(P(d, "m2/sub"))) != 0;
        DO(chdir("/"));
        DO(umount(P(d, "m2/s2")));
        DO(umount(P(d, "m2")));
        /* p1 and p2 are peers; o stays over what the end of p1/d takes from p2 */
        DO(mount("t", P(d, "p1"), "tmpfs", 0, NULL));
        DO(mount(NULL, P(d, "p1"), NULL, MS_SHARED, NULL));
        DO(mkdir(P(d, "p1/d"), 0755));
        DO(mount(P(d, "p1"), P(d, "p2"), NULL, MS_BIND, NULL));
        DO(mount("n", P(d, "p1/d"), "tmpfs", 0, NULL));
        DO(mkdir(P(d, "p1/d/e"), 0755));
        DO(mount("n", P(d, "p1/d/e"), "tmpfs", 0, NULL));
        DO(mount(NULL, P(d, "p2/d/e"), NULL, MS_PRIVATE, NULL));
        DO(mount("o", P(d, "p2/d/e"), "tmpfs", 0, NULL));
        DO(mkdir(P(d, "p2/d/e/o"), 0755));
        DO(mount("o", P(d, "p2/d/e/o"), "tmpfs", 0, NULL));
        DO(umount2(P(d, "p1/d"), MNT_DETACH));
        if (i == 0 && verbose)
            printf("%s", slurp("/proc/self/mountinfo"));
        {
            const char *o = access(P(d, "p2/d/o"), F_OK) == 0
                                ? "p2/d"
                                : "p2/d/e"; /* where it is; 6.18 says p2/d/e */
            char in[64];

            snprintf(in, sizeof(in), "%s/o", o);
            bad_top += placed("/", P(d, "p1/d")) || !placed("/", P(d, o)) ||
                       !placed("/", P(d, in)) || (strlen(o) == 4 && placed("/", P(d, "p2/d/e")));
            bad_link += umount(P(d, in)) != 0;
            bad_link += umount(P(d, o)) != 0;
        }
        umount2(P(d, "p2"), MNT_DETACH);
        umount2(P(d, "p1"), MNT_DETACH);
    }
    printf("paths: %s: 20 moves: paths of the working directory wrong %d, places below %d; 20 "
           "mounts that stay: places wrong %d, unmounts failed %d\n",
           d, bad_cwd, bad_sub, bad_top, bad_link);
    rmdir(P(d, "m1"));
    rmdir(P(d, "m2"));
    rmdir(P(d, "p1"));
    rmdir(P(d, "p2"));
}

/* Paths of the working directory, of files, of mappings and of the program after a rename. */
static void paths(const char *d)
{
    int i, bad_cwd = 0, bad_fd = 0, bad_map = 0, bad_exe = 0, fd, mf;
    char l[512], c[512], link[64];
    long n;

    DO(mkdir(P(d, "q0"), 0755));
    DO(mkdir(P(d, "q0/w"), 0755));
    fd = open(P(d, "q0/w/f"), O_RDWR | O_CREAT, 0644);
    DO(fd);
    DO(ftruncate(fd, 4096));
    DO(chdir(P(d, "q0/w")));
    mf = memfd_create("mem", 0);
    DO(mf);
    DO(ftruncate(mf, 4096));
    for (i = 0; i < 40; i++) {
        char a[8], b[8], t[32];
        void *m, *k;

        snprintf(a, sizeof(a), "q%d", i);
        snprintf(b, sizeof(b), "q%d", i + 1);
        DO(rename(P(d, a), P(d, b)));
        snprintf(t, sizeof(t), "%s/w", b);
        if (!getcwd(c, sizeof(c))) {
            printf("paths: getcwd %s\n", strerror(errno));
            c[0] = 0;
        }
        bad_cwd += strcmp(c, P(d, t)) != 0;
        n = readlink("/proc/self/cwd", l, sizeof(l) - 1);
        l[n > 0 ? n : 0] = 0;
        bad_cwd += strcmp(l, P(d, t)) != 0;
        snprintf(t, sizeof(t), "%s/w/f", b);
        snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
        n = readlink(link, l, sizeof(l) - 1);
        l[n > 0 ? n : 0] = 0;
        bad_fd += strcmp(l, P(d, t)) != 0;
        snprintf(link, sizeof(link), "/proc/self/fd/%d", mf);
        n = readlink(link, l, sizeof(l) - 1);
        l[n > 0 ? n : 0] = 0;
        bad_fd += strcmp(l, "/memfd:mem (deleted)") != 0;
        m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
        DO(m == MAP_FAILED ? -1 : 0);
        k = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, mf, 0);
        DO(k == MAP_FAILED ? -1 : 0);
        slurp("/proc/self/maps");
        bad_map += !strstr(big, P(d, t));
        bad_map += !strstr(big, "/memfd:mem");
        bad_exe += !strstr(big, "/sbin/paths");
        munmap(m, 4096);
        munmap(k, 4096);
    }
    close(fd);
    close(mf);
    DO(chdir("/"));
    snprintf(l, sizeof(l), "q%d/w/f", i);
    unlink(P(d, l));
    snprintf(l, sizeof(l), "q%d/w", i);
    rmdir(P(d, l));
    snprintf(l, sizeof(l), "q%d", i);
    rmdir(P(d, l));
    printf("paths: %s: 40 renames: working directory wrong %d of 80, descriptors %d of 80, maps %d "
           "of 80, program %d of 40\n",
           d, bad_cwd, bad_fd, bad_map, bad_exe);
}

/* The program's own link after a rename of its directory. */
static void exes(const char *d, const char *self)
{
    char cmd[256], a[32], b[32], l[512];
    int i, bad = 0, in, out, n, st;
    int p[2], q[2];
    pid_t c;

    DO(mkdir(P(d, "x0"), 0755));
    in = open(self, O_RDONLY);
    out = open(P(d, "x0/prog"), O_WRONLY | O_CREAT, 0755);
    while ((n = read(in, big, sizeof(big))) > 0)
        if (write(out, big, n) != n) {
            printf("paths: %s: copy: %s\n", d, strerror(errno));
        }
    close(in);
    close(out);
    DO(pipe(p));
    DO(pipe(q));
    c = fork();
    if (c == 0) {
        char s[16];
        close(p[1]);
        dup2(p[0], 0);
        execl(P(d, "x0/prog"), "prog", "wait", (char *)0);
        snprintf(s, sizeof s, "%d", errno);
        _exit(9);
    }
    snprintf(cmd, sizeof(cmd), "/proc/%d/exe", c);
    for (i = 0; i < 100; i++) {
        n = readlink(cmd, l, sizeof(l) - 1);
        l[n > 0 ? n : 0] = 0;
        if (strstr(l, "x0/prog"))
            break;
        usleep(10000);
    }
    for (i = 0; i < 30; i++) {
        snprintf(a, sizeof(a), "x%d", i);
        snprintf(b, sizeof(b), "x%d", i + 1);
        DO(rename(P(d, a), P(d, b)));
        snprintf(b, sizeof(b), "x%d/prog", i + 1);
        n = readlink(cmd, l, sizeof(l) - 1);
        l[n > 0 ? n : 0] = 0;
        if (strcmp(l, P(d, b)) != 0 && bad++ < 2)
            printf("paths: exe %d %s not %s\n", n, l, P(d, b));
    }
    close(p[1]);
    close(p[0]);
    waitpid(c, &st, 0);
    unlink(P(d, b));
    snprintf(b, sizeof(b), "x%d", i);
    rmdir(P(d, b));
    printf("paths: %s: 30 renames: links of the program wrong %d\n", d, bad);
}

/* The events of files made, removed and renamed under a watch. */
static void events(const char *d)
{
    int in = inotify_init1(IN_NONBLOCK), i, n, off, over = 0, made = 0, gone = 0, from = 0, to = 0,
        attr = 0, self = 0, fd, wf;
    char f[256], g[256];

    DO(in);
    DO(mkdir(P(d, "ev"), 0755));
    DO(inotify_add_watch(in, P(d, "ev"), IN_CREATE | IN_DELETE | IN_MOVE));
    for (i = 0; i < 40; i++) {
        snprintf(f, sizeof(f), "%s/ev/file-with-a-name-%d", d, i);
        snprintf(g, sizeof(g), "%s/ev/the-other-name-%d", d, i);
        fd = open(f, O_CREAT | O_WRONLY, 0644);
        DO(fd);
        close(fd);
        wf = inotify_add_watch(in, f, IN_DELETE_SELF | IN_ATTRIB | IN_MOVE_SELF);
        DO(wf);
        DO(rename(f, g));
        DO(unlink(g));
        DO(mkdir(f, 0755));
        DO(rename(f, g));
        DO(rmdir(g));
        while ((n = read(in, big, sizeof(big))) > 0) {
            for (off = 0; off < n;) {
                struct inotify_event *e = (struct inotify_event *)(big + off);

                over += !!(e->mask & IN_Q_OVERFLOW);
                made += !!(e->mask & IN_CREATE);
                gone += !!(e->mask & IN_DELETE);
                from += !!(e->mask & IN_MOVED_FROM);
                to += !!(e->mask & IN_MOVED_TO);
                attr += !!(e->mask & IN_ATTRIB);
                self += !!(e->mask & (IN_DELETE_SELF | IN_MOVE_SELF));
                off += sizeof(*e) + e->len;
            }
        }
    }
    close(in);
    rmdir(P(d, "ev"));
    printf("paths: %s: events of 80 made %d, removed %d, moved from %d to %d; of 40 files' links "
           "%d, of 80 own %d; overflows %d\n",
           d, made, gone, from, to, attr, self, over);
}

int main(int argc, char **argv)
{
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc > 1 && !strcmp(argv[1], "wait")) {
        char c;
        (void)!read(0, &c, 1);
        return 0;
    }
    mkdir("/t", 0755);
    if (argc > 1 && !strcmp(argv[1], "-v")) {
        verbose = 1;
        argv++;
        argc--;
    }
    for (i = 1; i < argc; i++) {
        char *type = strchr(argv[i], '=');

        if (type) {
            *type++ = 0;
            where = type;
            mkdir(argv[i], 0755);
            if (mount(!strcmp(type, "tmpfs") ? "t" : "/dev/disk0", argv[i], type, 0, NULL) != 0) {
                printf("paths: mount %s: %s\n", type, strerror(errno));
                continue;
            }
        }
        where = argv[i];
        paths(argv[i]);
        events(argv[i]);
        exes(argv[i], "/proc/self/exe");
        places(argv[i]);
        moved(argv[i]);
        sync();
    }
    return 0;
}
