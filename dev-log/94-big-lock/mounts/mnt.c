/* mnt.c: asks a kernel, as process 1 or as root in a namespace of mounts, what
 * mount, umount2, pivot_root, unshare, setns and clone answer. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <unistd.h>

static const char *name;
static void a(const char *what, const char *fmt, ...)
{
    va_list v;
    char b[600];
    va_start(v, fmt);
    vsnprintf(b, sizeof b, fmt, v);
    va_end(v);
    printf("A %s: %s: %s\n", name, what, b);
    fflush(stdout);
}
#define E(x) ((x) == 0 ? "0" : strerror(errno))
#define ASK(what, call) do { errno = 0; long r_ = (long)(call); int e_ = errno; \
    a(what, "%s", r_ >= 0 ? "ok" : strerror(e_)); } while (0)
static int mk(const char *p) { return mkdir(p, 0755); }
static int put(const char *p, const char *t)
{
    int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    if (fd < 0) return -1;
    int n = write(fd, t, strlen(t));
    close(fd);
    return n == (int)strlen(t) ? 0 : -1;
}
static const char *get(const char *p)
{
    static char b[4][200]; static int i;
    char *s = b[i++ & 3];
    int fd = open(p, O_RDONLY), n;
    if (fd < 0) { snprintf(s, 200, "(%s)", strerror(errno)); return s; }
    n = read(fd, s, 199); if (n < 0) n = 0; s[n] = 0; close(fd);
    return s;
}
/* The mounts whose place begins with `under`: place type mount-options fields. */
static void table(const char *what, const char *file, const char *under)
{
    static char t[65536]; char *l, *save; int fd = open(file, O_RDONLY), n = 0, r, k = 0;
    if (fd < 0) { a(what, "(%s)", strerror(errno)); return; }
    while (n < (int)sizeof t - 1 && (r = read(fd, t + n, sizeof t - 1 - n)) > 0) n += r;
    close(fd); t[n] = 0;
    for (l = strtok_r(t, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        char root[200], at[200], opt[200], rest[300]; int id, par;
        if (sscanf(l, "%d %d %*s %199s %199s %199s %299[^\n]", &id, &par, root, at, opt, rest) < 6) continue;
        if (strncmp(at, under, strlen(under))) continue;
        char *q = rest, *d = strstr(rest, "- "); char ty[40] = "";
        int sh = strstr(rest, "shared:") != 0, ma = strstr(rest, "master:") != 0, un = strstr(rest, "unbindable") != 0;
        if (d) sscanf(d + 2, "%39s", ty);
        (void)q;
        a(what, "%d %s %s %s %s%s%s%s", ++k, root, at, ty, opt, sh ? " shared" : "", ma ? " slave" : "", un ? " unbindable" : "");
    }
    a(what, "%d", k);
}
static int sib(int (*f)(void)) { pid_t p = fork(); if (!p) { fflush(stdout); _exit(f()); } return p; }
static int end(int p) { int s; waitpid(p, &s, 0); return WIFEXITED(s) ? WEXITSTATUS(s) : 1000 + WTERMSIG(s); }

static void q_tmpfs(void)
{
    mk("/tmp/a");
    ASK("mount", mount("src", "/tmp/a", "tmpfs", MS_NOSUID, "size=1m,mode=750"));
    put("/tmp/a/f", "hi"); a("read", "%s", get("/tmp/a/f"));
    table("table", "/proc/self/mountinfo", "/tmp");
    ASK("again", mount("src", "/tmp/a", "tmpfs", 0, NULL)); a("hidden", "%s", get("/tmp/a/f"));
    ASK("umount", umount("/tmp/a")); a("shown", "%s", get("/tmp/a/f"));
    ASK("umount", umount("/tmp/a")); a("gone", "%s", get("/tmp/a/f"));
    ASK("umount", umount("/tmp/a"));
    ASK("no such", mount("src", "/tmp/none", "tmpfs", 0, NULL));
    ASK("no type", mount("src", "/tmp/a", "nofs", 0, NULL));
    put("/tmp/file", "x"); ASK("on a file", mount("src", "/tmp/file", "tmpfs", 0, NULL));
    ASK("bad option", mount("src", "/tmp/a", "tmpfs", 0, "what=1"));
    ASK("expire", umount2("/tmp/a", 4)); ASK("bad flag", umount2("/tmp/a", 64));
    ASK("empty", mount("src", "", "tmpfs", 0, NULL)); ASK("null", mount("src", NULL, "tmpfs", 0, NULL));
}
static void q_busy(void)
{
    int fd; char c[8] = "";
    mk("/tmp/a"); mount("t", "/tmp/a", "tmpfs", 0, NULL); put("/tmp/a/f", "hi"); mk("/tmp/a/d");
    fd = open("/tmp/a/f", O_RDONLY); ASK("open file", umount("/tmp/a")); close(fd);
    chdir("/tmp/a/d"); ASK("cwd", umount("/tmp/a")); ASK("cwd by .", umount(".")); chdir("/");
    mount("t", "/tmp/a/d", "tmpfs", 0, NULL); ASK("child", umount("/tmp/a")); ASK("child itself", umount("/tmp/a/d"));
    fd = open("/tmp/a/f", O_RDONLY); chdir("/tmp/a/d");
    ASK("detach", umount2("/tmp/a", MNT_DETACH)); read(fd, c, 7); a("file after", "%s", c);
    ASK("make in the detached", put("here", "y")); a("and read", "%s", get("here"));
    ASK("mount in the detached", mount("t", "/tmp/a/d", "tmpfs", 0, NULL));
    ASK("mount on .", mount("t", ".", "tmpfs", 0, NULL));
    a("getcwd", "%s", getcwd(malloc(300), 300) ? "path" : strerror(errno));
    chdir("/"); close(fd); table("table", "/proc/self/mountinfo", "/tmp");
}
static void q_bind(void)
{
    mk("/tmp/a"); mk("/tmp/b"); mount("t", "/tmp/a", "tmpfs", 0, NULL); mk("/tmp/a/d"); mk("/tmp/a/d/s"); put("/tmp/a/d/f", "one");
    mount("t2", "/tmp/a/d/s", "tmpfs", 0, NULL); put("/tmp/a/d/s/g", "two");
    ASK("bind", mount("/tmp/a/d", "/tmp/b", NULL, MS_BIND, NULL)); a("f", "%s", get("/tmp/b/f")); a("g", "%s", get("/tmp/b/s/g"));
    ASK("umount", umount("/tmp/b"));
    ASK("rbind", mount("/tmp/a/d", "/tmp/b", NULL, MS_BIND | MS_REC, NULL)); a("g", "%s", get("/tmp/b/s/g"));
    table("table", "/proc/self/mountinfo", "/tmp");
    ASK("remount ro", mount(NULL, "/tmp/b", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NODEV, NULL));
    ASK("write there", put("/tmp/b/x", "z")); ASK("write here", put("/tmp/a/d/x", "z"));
    ASK("remount of no mount", mount(NULL, "/tmp/a/d", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL));
    ASK("umount source", umount2("/tmp/a", MNT_DETACH)); a("f", "%s", get("/tmp/b/f"));
    put("/tmp/one", "1"); put("/tmp/two", "2"); ASK("file bind", mount("/tmp/one", "/tmp/two", NULL, MS_BIND, NULL)); a("two", "%s", get("/tmp/two"));
    ASK("dir on file", mount("/tmp/b", "/tmp/one", NULL, MS_BIND, NULL));
    ASK("unlink under it", unlink("/tmp/two")); a("two", "%s", get("/tmp/two"));
    table("table", "/proc/self/mountinfo", "/tmp");
}
static void q_move(void)
{
    mk("/tmp/a"); mk("/tmp/b"); mount("t", "/tmp/a", "tmpfs", 0, NULL); mk("/tmp/a/s"); mount("u", "/tmp/a/s", "tmpfs", 0, NULL); put("/tmp/a/s/f", "f");
    ASK("move", mount("/tmp/a", "/tmp/b", NULL, MS_MOVE, NULL)); a("f", "%s", get("/tmp/b/s/f"));
    ASK("into itself", mount("/tmp/b", "/tmp/b/s", NULL, MS_MOVE, NULL)); ASK("no root", mount("/tmp/b/s/f", "/tmp/a", NULL, MS_MOVE, NULL));
    table("table", "/proc/self/mountinfo", "/tmp");
    ASK("rename below a mount", rename("/tmp/b", "/tmp/c")); mk("/tmp/p"); mk("/tmp/p/q"); mount("v", "/tmp/p/q", "tmpfs", 0, NULL);
    ASK("rename above a mount", rename("/tmp/p", "/tmp/r")); table("table", "/proc/self/mountinfo", "/tmp"); ASK("umount", umount("/tmp/r/q"));
    ASK("rmdir under", rmdir("/tmp/b"));
}
static void q_share(void)
{
    int p; mk("/tmp/a"); mk("/tmp/b"); mount("t", "/tmp/a", "tmpfs", 0, NULL); mk("/tmp/a/s"); mk("/tmp/a/u");
    ASK("shared", mount(NULL, "/tmp/a", NULL, MS_SHARED, NULL)); mount("/tmp/a", "/tmp/b", NULL, MS_BIND, NULL);
    mount("u", "/tmp/a/s", "tmpfs", 0, NULL); put("/tmp/a/s/f", "f"); a("peer", "%s", get("/tmp/b/s/f")); table("table", "/proc/self/mountinfo", "/tmp");
    ASK("umount at the peer", umount("/tmp/b/s")); a("here", "%s", get("/tmp/a/s/f"));
    ASK("slave", mount(NULL, "/tmp/b", NULL, MS_SLAVE, NULL)); mount("u", "/tmp/a/s", "tmpfs", 0, NULL); mount("u", "/tmp/b/u", "tmpfs", 0, NULL);
    table("slave", "/proc/self/mountinfo", "/tmp");
    p = fork(); if (!p) { unshare(CLONE_NEWNS); mount("w", "/tmp/a/u", "tmpfs", 0, NULL); table("child", "/proc/self/mountinfo", "/tmp"); _exit(0); } end(p);
    table("parent after", "/proc/self/mountinfo", "/tmp");
    ASK("two changes", mount(NULL, "/tmp/a", NULL, MS_SHARED | MS_PRIVATE, NULL)); ASK("unbindable", mount(NULL, "/tmp/b", NULL, MS_UNBINDABLE, NULL)); mk("/tmp/c");
    ASK("bind it", mount("/tmp/b", "/tmp/c", NULL, MS_BIND, NULL)); ASK("no mount", mount(NULL, "/tmp/c", NULL, MS_PRIVATE, NULL));
    ASK("private rec", mount(NULL, "/tmp", NULL, MS_PRIVATE | MS_REC, NULL)); ASK("detach all", umount2("/tmp/a", MNT_DETACH)); table("end", "/proc/self/mountinfo", "/tmp");
}
static void ls(const char *what, const char *p)
{
    DIR *d = opendir(p); struct dirent *e; int n = 0;
    if (!d) { a(what, "(%s)", strerror(errno)); return; }
    while ((e = readdir(d))) n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
    closedir(d); a(what, "%d names", n);
}
static void q_pivot(void)
{
    int go[2], back[2], p; char c;
    pipe(go); pipe(back); mk("/tmp/n"); mount("t", "/tmp/n", "tmpfs", 0, NULL); mk("/tmp/n/old"); mk("/tmp/n/w"); mk("/tmp/n/proc"); put("/tmp/n/mark", "new");
    mount("/proc", "/tmp/n/proc", NULL, MS_BIND | MS_REC, NULL);
    p = fork(); if (!p) { chdir("/tmp/n/w"); write(back[1], "", 1); read(go[0], &c, 1); char b[300]; name = "pivot other"; a("cwd", "%s", getcwd(b, 300) ? b : strerror(errno)); a("mark", "%s", get("/mark")); a("by cwd", "%s", get("../mark")); _exit(0); }
    read(back[0], &c, 1); chdir("/tmp/n/w");
    ASK("no mount", syscall(SYS_pivot_root, "/tmp/n/w", "/tmp/n/w")); ASK("old outside", syscall(SYS_pivot_root, "/tmp/n", "/tmp")); ASK("no dir", syscall(SYS_pivot_root, "/tmp/n", "/tmp/n/none"));
    ASK("pivot", syscall(SYS_pivot_root, "/tmp/n", "/tmp/n/old")); { char b[300]; a("cwd", "%s", getcwd(b, 300) ? b : strerror(errno)); }
    a("mark", "%s", get("/mark")); write(go[1], "", 1); end(p); table("table", "/proc/self/mountinfo", "/"); ls("old", "/old/tmp");
    ASK("detach old", umount2("/old", MNT_DETACH)); ls("old", "/old"); table("table", "/proc/self/mountinfo", "/");
}
static void q_pivotdot(void)
{
    int o; mk("/tmp/n"); mount("t", "/tmp/n", "tmpfs", 0, NULL); mk("/tmp/n/proc"); mount("/proc", "/tmp/n/proc", NULL, MS_BIND, NULL); put("/tmp/n/mark", "new");
    o = open("/", O_DIRECTORY | O_RDONLY); chdir("/tmp/n"); ASK("pivot . .", syscall(SYS_pivot_root, ".", ".")); fchdir(o); ASK("detach .", umount2(".", MNT_DETACH)); ASK("chdir", chdir("/"));
    a("mark", "%s", get("/mark")); ls("root", "/"); table("table", "/proc/self/mountinfo", "/"); close(o);
}
static void q_rel(void)
{
    mk("/tmp/r"); mk("/tmp/r/x"); mk("/tmp/r/y"); chdir("/tmp/r"); ASK("mount x", mount("t", "x", "tmpfs", 0, NULL)); ASK("bind x y", mount("x", "y", NULL, MS_BIND, NULL)); ASK("ro ./y/", mount(NULL, "./y/", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL));
    chdir("x"); put("f", "ff"); a("../y/f", "%s", get("../y/f")); ASK("umount ../y", umount("../y")); chdir(".."); ASK("umount x/.", umount("x/.")); ASK("umount x", umount("x"));
    symlink("x", "l"); mount("t", "l", "tmpfs", 0, NULL); table("by link", "/proc/self/mountinfo", "/tmp"); ASK("nofollow", umount2("l", UMOUNT_NOFOLLOW)); ASK("follow", umount("l")); chdir("/");
}
static void q_fd(void)
{
    int fd; char p[40]; mk("/tmp/a"); mk("/tmp/b"); mount("t", "/tmp/a", "tmpfs", 0, NULL); put("/tmp/a/f", "by fd"); fd = open("/tmp/a", O_PATH); sprintf(p, "/proc/self/fd/%d", fd);
    ASK("bind", mount(p, "/tmp/b", NULL, MS_BIND, NULL)); a("f", "%s", get("/tmp/b/f")); ASK("ro", mount(NULL, p, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL)); table("table", "/proc/self/mountinfo", "/tmp");
    ASK("umount", umount2(p, MNT_DETACH)); table("table", "/proc/self/mountinfo", "/tmp"); close(fd);
}
static int link_of(const char *p, const char *k, char *o) { char f[80]; int n; sprintf(f, "/proc/%s/ns/%s", p, k); n = readlink(f, o, 79); o[n > 0 ? n : 0] = 0; return n; }
static void q_unshare(void)
{
    static const struct { const char *k; int f; } K[] = {{"mnt", CLONE_NEWNS}, {"net", CLONE_NEWNET}, {"uts", CLONE_NEWUTS}, {"ipc", CLONE_NEWIPC}, {"cgroup", CLONE_NEWCGROUP}, {"user", CLONE_NEWUSER}};
    char x[80], y[80], h[70]; unsigned i;
    for (i = 0; i < 6; i++) { link_of("self", K[i].k, x); ASK(K[i].k, unshare(K[i].f)); link_of("self", K[i].k, y); a("changed", "%d", strcmp(x, y) != 0); }
    ASK("pid", unshare(CLONE_NEWPID)); int p = fork(); if (!p) _exit(getpid() == 1 ? 7 : 8); a("child", "%d", end(p));
    p = fork(); a("second", "%s", p < 0 ? strerror(errno) : "made"); if (!p) _exit(0); if (p > 0) end(p);
    ASK("files", unshare(CLONE_FILES | CLONE_FS)); ASK("bad", unshare(1)); (void)h;
}
static void q_setns(void)
{
    int go[2], back[2], p, fd, r; char c, f[60]; pipe(go); pipe(back); mk("/tmp/a");
    p = fork(); if (!p) { unshare(CLONE_NEWNS | CLONE_NEWUTS); mount("t", "/tmp/a", "tmpfs", 0, NULL); put("/tmp/a/f", "theirs"); sethostname("inner", 5); write(back[1], "", 1); read(go[0], &c, 1); _exit(0); }
    read(back[0], &c, 1); a("before", "%s", get("/tmp/a/f")); sprintf(f, "/proc/%d/ns/mnt", p); fd = open(f, O_RDONLY); sprintf(f, "/proc/%d/ns/uts", p); r = open(f, O_RDONLY);
    int q = fork(); if (!q) { name = "setns in"; chdir("/tmp"); ASK("setns", setns(fd, CLONE_NEWNS)); a("after", "%s", get("/tmp/a/f")); char b[300]; a("cwd", "%s", getcwd(b, 300)); ASK("kind", setns(r, CLONE_NEWNS)); ASK("uts", setns(r, 0)); gethostname(b, 300); a("host", "%s", b); ASK("umount", umount("/tmp/a")); _exit(0); } end(q);
    ASK("bad fd", setns(77, 0)); ASK("pipe", setns(go[0], 0)); write(go[1], "", 1); end(p);
    q = fork(); if (!q) { name = "setns late"; ASK("setns", setns(fd, 0)); a("after", "%s", get("/tmp/a/f")); table("table", "/proc/self/mountinfo", "/tmp"); _exit(0); } end(q); close(fd); close(r);
}
static int shares(void *x) { (void)x; name = "shared fs"; int fd = open("/proc/self/ns/mnt", O_RDONLY); ASK("setns", setns(fd, 0)); ASK("unshare", unshare(CLONE_NEWNS)); chdir("/tmp"); fflush(stdout); return 0; }
static void q_shared(void) { static char st[65536]; char b[300]; int p = clone(shares, st + 65536, CLONE_FS | SIGCHLD, NULL); end(p); a("cwd", "%s", getcwd(b, 300)); }
static void q_user(void)
{
    int p; mk("/tmp/a"); mk("/tmp/b"); chmod("/tmp/b", 0777); mount("t", "/tmp/a", "tmpfs", MS_RDONLY | MS_NOSUID, NULL); mount(NULL, "/", NULL, MS_REC | MS_SHARED, NULL);
    p = fork(); if (!p) { setgid(1000); setuid(1000); ASK("mount as a user", mount("t", "/tmp/b", "tmpfs", 0, NULL)); ASK("unshare as a user", unshare(CLONE_NEWNS)); ASK("with a user namespace", unshare(CLONE_NEWUSER | CLONE_NEWNS));
        ASK("umount theirs", umount("/tmp/a")); ASK("clear ro", mount(NULL, "/tmp/a", NULL, MS_BIND | MS_REMOUNT | MS_NOSUID, NULL)); ASK("keep ro", mount(NULL, "/tmp/a", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL));
        ASK("tmpfs", mount("t", "/tmp/b", "tmpfs", 0, NULL)); ASK("bind", mount("/tmp/a", "/tmp/b", NULL, MS_BIND, NULL)); ASK("ext2", mount("/dev/loop0", "/tmp/b", "ext2", 0, NULL)); ASK("rbind /", mount("/", "/tmp/b", NULL, MS_BIND | MS_REC, NULL)); ASK("plain bind /", mount("/", "/tmp/b", NULL, MS_BIND, NULL)); table("table", "/proc/self/mountinfo", "/tmp/a"); _exit(0); } end(p);
    table("outside", "/proc/self/mountinfo", "/tmp"); mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
}
static void q_types(void)
{
    mk("/tmp/a"); unshare(CLONE_NEWIPC); ASK("proc", mount("p", "/tmp/a", "proc", 0, "hidepid=2")); a("own comm", "%s", get("/tmp/a/self/comm")); table("table", "/proc/self/mountinfo", "/tmp"); ASK("umount", umount("/tmp/a"));
    ASK("sysfs", mount("s", "/tmp/a", "sysfs", 0, NULL)); ASK("umount", umount("/tmp/a")); ASK("devpts", mount("d", "/tmp/a", "devpts", 0, "newinstance,ptmxmode=0666,mode=620")); int fd = open("/tmp/a/ptmx", O_RDWR); a("ptmx", "%s", fd >= 0 ? "open" : strerror(errno)); ASK("busy", umount("/tmp/a")); close(fd); ASK("umount", umount("/tmp/a"));
    ASK("mqueue", mount("m", "/tmp/a", "mqueue", 0, NULL)); ASK("umount", umount("/tmp/a")); mk("/tmp/l"); mk("/tmp/u"); mount("t", "/tmp/u", "tmpfs", 0, NULL); mk("/tmp/u/up"); mk("/tmp/u/work"); put("/tmp/l/low", "low");
    ASK("overlay", mount("o", "/tmp/a", "overlay", 0, "lowerdir=/tmp/l,upperdir=/tmp/u/up,workdir=/tmp/u/work")); a("low", "%s", get("/tmp/a/low")); put("/tmp/a/new", "n"); a("up", "%s", get("/tmp/u/up/new")); ASK("umount", umount("/tmp/a")); ASK("umount", umount("/tmp/u"));
    ASK("cgroup2", mount("c", "/tmp/a", "cgroup2", 0, NULL)); ASK("umount", umount("/tmp/a"));
}
static void q_volume(void)
{
    int c, l, n; char d[40]; if (access("/img", F_OK)) return; c = open("/dev/loop-control", O_RDWR); n = ioctl(c, 0x4C82); sprintf(d, "/dev/loop%d", n); l = open(d, O_RDWR); int f = open("/img", O_RDWR); ASK("loop", ioctl(l, 0x4C00, f));
    mk("/tmp/v"); mk("/tmp/w"); ASK("mount", mount(d, "/tmp/v", "ext2", 0, NULL)); ASK("mount again", mount(d, "/tmp/w", "ext2", 0, NULL)); umount("/tmp/w"); ASK("write", put("/tmp/v/f", "kept")); ASK("bind", mount("/tmp/v", "/tmp/w", NULL, MS_BIND, NULL)); ASK("umount", umount("/tmp/v")); a("through the bind", "%s", get("/tmp/w/f")); ASK("umount", umount("/tmp/w"));
    ASK("mount ro", mount(d, "/tmp/v", "ext2", MS_RDONLY, NULL)); a("read", "%s", get("/tmp/v/f")); ASK("remount rw", mount(NULL, "/tmp/v", NULL, MS_REMOUNT, NULL)); ASK("write", put("/tmp/v/g", "g")); fflush(stdout); int o = open("/tmp/v/g", O_RDONLY); ASK("busy", umount("/tmp/v")); ASK("detach", umount2("/tmp/v", MNT_DETACH)); ASK("still open: clear", ioctl(l, 0x4C01, 0)); close(o); ASK("mount", mount(d, "/tmp/v", "ext2", 0, NULL)); a("read", "%s", get("/tmp/v/g")); ASK("umount", umount("/tmp/v")); close(l); close(f); close(c);
}
static int child_ns(void *x) { (void)x; name = "clone in"; char b[80]; a("pid", "%d", getpid()); ASK("mount", mount("t", "/tmp/a", "tmpfs", 0, NULL)); table("table", "/proc/self/mountinfo", "/tmp"); (void)b; fflush(stdout); return 0; }
static void q_clone(void) { static char st[262144]; mk("/tmp/a"); int p = clone(child_ns, st + 262144, CLONE_NEWNS | CLONE_NEWPID | CLONE_NEWUTS | CLONE_NEWIPC | CLONE_NEWNET | CLONE_NEWCGROUP | SIGCHLD, NULL); a("clone", "%s", p > 0 ? "ok" : strerror(errno)); end(p); a("outside", "%d", access("/tmp/a/x", F_OK)); table("outside", "/proc/self/mountinfo", "/tmp");
    p = clone(child_ns, st + 262144, CLONE_NEWNS | CLONE_FS | SIGCHLD, NULL); a("with FS", "%s", p > 0 ? "ok" : strerror(errno)); if (p > 0) end(p); }

/* The roots of /proc, debugfs and cgroup2 as targets and sources, with mounts over them, and paths that end on them. */
static void q_roots(void)
{
    int i, bad = 0; struct stat x, y; char b[300];
    static const char *T[] = {"debugfs", "cgroup2", "proc", "mqueue"};
    mk("/tmp/a"); mk("/tmp/b"); mk("/tmp/c"); mk("/tmp/t"); put("/tmp/t/mark", "mark"); ASK("debugfs", mount("d", "/sys/kernel/debug", "debugfs", 0, NULL));
    for (i = 0; i < 4; i++) {
        int k; name = T[i]; ASK("mount", mount("x", "/tmp/a", T[i], 0, NULL)); ASK("bind", mount("/tmp/a", "/tmp/b", NULL, MS_BIND, NULL)); stat("/tmp/a", &x); stat("/tmp/b", &y); a("same root", "%d %o", x.st_ino == y.st_ino, y.st_mode);
        ASK("over it", mount("/tmp/t", "/tmp/a", NULL, MS_BIND, NULL)); a("mark", "%s", get("/tmp/a/mark")); ASK("off", umount("/tmp/a")); ASK("over with a slash", mount("/tmp/t", "/tmp/a/", NULL, MS_BIND, NULL)); a("mark", "%s", get("/tmp/a/mark")); ASK("off", umount("/tmp/a"));
        ASK("again on it", mount("x", "/tmp/a", T[i], 0, NULL)); ASK("off", umount("/tmp/a")); ASK("base off", umount("/tmp/a")); stat("/tmp/b", &x); a("bind lives", "%d", x.st_ino == y.st_ino); ASK("move", mount("/tmp/b", "/tmp/c", NULL, MS_MOVE, NULL));
        ASK("file as target", mount("/tmp/t/mark", "/tmp/c", NULL, MS_BIND, NULL)); ASK("file as source", mount("/tmp/c", "/tmp/t/mark", NULL, MS_BIND, NULL)); chdir("/tmp/c"); ASK("busy", umount("/tmp/c")); ASK("dot onto dot", mount(".", ".", NULL, MS_BIND, NULL)); ASK("dot off", umount2(".", MNT_DETACH)); chdir("/"); ASK("off", umount2("/tmp/c", MNT_DETACH));
        for (k = 0; k < 300; k++) { if (mount("x", "/tmp/a", T[i], 0, NULL) || mount("/tmp/a", "/tmp/b", NULL, MS_BIND, NULL) || umount("/tmp/a") || umount("/tmp/b")) bad++; } a("three hundred times", "%d bad", bad);
    }
    name = "roots"; for (i = 0; i < 100; i++) { int p = fork(); if (!p) _exit(unshare(CLONE_NEWNS) || mount("/sys", "/tmp/a", NULL, MS_BIND | MS_REC, NULL) || mount("/proc", "/tmp/b", NULL, MS_BIND | MS_REC, NULL) || umount2("/tmp/a", MNT_DETACH)); if (end(p)) bad++; } a("trees", "%d bad", bad);
    ASK("debugfs is there", access("/sys/kernel/debug/bkl", F_OK)); ASK("a directory of it", mount("/sys/kernel/debug/bkl", "/tmp/a", NULL, MS_BIND, NULL)); ASK("its file", access("/tmp/a/calls", F_OK)); ASK("off", umount("/tmp/a")); ASK("debugfs off", umount("/sys/kernel/debug")); ASK("on", mount("d", "/sys/kernel/debug", "debugfs", 0, NULL));
    ASK("proc over /proc", mount("p", "/proc", "proc", 0, NULL)); a("comm", "%d", (int)strlen(get("/proc/self/comm"))); ASK("tmpfs over /proc", mount("t", "/proc", "tmpfs", 0, NULL)); ASK("no self", access("/proc/self", F_OK)); ASK("off", umount("/proc")); ASK("off", umount2("/proc", UMOUNT_NOFOLLOW)); a("comm", "%d", (int)strlen(get("/proc/self/comm")));
    symlink("/proc", "/tmp/link"); symlink("/proc/", "/tmp/slash"); ASK("through a link", mount("t", "/tmp/link", "tmpfs", 0, NULL)); ASK("off", umount("/tmp/slash")); ASK("not the link", umount2("/tmp/link", UMOUNT_NOFOLLOW)); ASK("a name below", mount("/proc/sys", "/proc/sys", NULL, MS_BIND, NULL)); ASK("ro", mount(NULL, "/proc/sys", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL)); ASK("write", put("/proc/sys/kernel/hostname", "x")); ASK("off", umount("/proc/sys")); ASK("none", mount("/proc/none", "/tmp/a", NULL, MS_BIND, NULL)); ASK("onto none", mount("/tmp/t", "/proc/none", NULL, MS_BIND, NULL));
    put("/tmp/n", ""); ASK("a namespace", mount("/proc/self/ns/net", "/tmp/n", NULL, MS_BIND, NULL)); i = open("/tmp/n", O_RDONLY); ASK("into it", setns(i, CLONE_NEWNET)); close(i); ASK("off", umount("/tmp/n"));
    mk("/tmp/r"); mount("t", "/tmp/r", "tmpfs", 0, NULL); mk("/tmp/r/old"); mk("/tmp/r/d"); chdir("/tmp/r"); i = open("/", O_RDONLY | O_DIRECTORY); ASK("pivot", syscall(SYS_pivot_root, ".", ".")); fchdir(i); a("cwd", "%s", getcwd(b, 300) ? b : strerror(errno)); ASK("umount in the old root", umount2("proc", MNT_DETACH)); ASK("mount in the old root", mount("t", "sys", "tmpfs", 0, NULL)); ASK("dot off", umount2(".", MNT_DETACH)); ASK("again", umount2(".", MNT_DETACH)); chdir("/"); ASK("new root", access("/old", F_OK));
}

static const struct { const char *n; void (*f)(void); } Q[] = {{"tmpfs", q_tmpfs}, {"busy", q_busy}, {"bind", q_bind}, {"move", q_move}, {"share", q_share}, {"pivot", q_pivot}, {"pivot dot", q_pivotdot}, {"relative", q_rel}, {"fd", q_fd}, {"unshare", q_unshare}, {"setns", q_setns}, {"shared", q_shared}, {"user", q_user}, {"types", q_types}, {"volume", q_volume}, {"clone", q_clone}, {"roots", q_roots}};

int main(void)
{
    unsigned i; int first = getpid() == 1;
    if (first) { mount("proc", "/proc", "proc", 0, NULL); mount("sysfs", "/sys", "sysfs", 0, NULL); mount("dev", "/dev", "devtmpfs", 0, NULL); int c = open("/dev/console", O_RDWR); if (c >= 0) { dup2(c, 0); dup2(c, 1); dup2(c, 2); } }
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (i = 0; i < sizeof Q / sizeof Q[0]; i++) {
        pid_t p = fork(); int s;
        if (!p) { name = Q[i].n; if (unshare(CLONE_NEWNS)) { a("unshare", "%s", strerror(errno)); _exit(1); } mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL); if (mount("base", "/tmp", "tmpfs", 0, NULL)) a("base", "%s", strerror(errno)); alarm(30); Q[i].f(); fflush(stdout); _exit(0); }
        waitpid(p, &s, 0); name = Q[i].n; if (s) a("ended", "%s %d", WIFSIGNALED(s) ? "signal" : "code", WIFSIGNALED(s) ? WTERMSIG(s) : WEXITSTATUS(s));
    }
    name = "end"; table("left", "/proc/self/mountinfo", "/tmp"); puts("MNT DONE"); fflush(stdout);
    if (first) { sync(); reboot(RB_POWER_OFF); }
    return 0;
}
