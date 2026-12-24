/* What a name relative to an open directory answers when the directory has
 * been moved, removed, covered by a mount, left outside a chroot or belongs to
 * another mount namespace, one line a case, so that the output of Linux and
 * of Rach2 can be compared. As init, or on a host in `unshare -Urm`, with a
 * scratch directory as the argument. */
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

#define NOFOLLOW_PATH (O_PATH | O_NOFOLLOW | O_CLOEXEC)

#ifdef SYS_setresuid32
#define SETRESUID SYS_setresuid32
#else
#define SETRESUID SYS_setresuid
#endif

static char base[256];
static const char *kind;
static ino_t known[32];
static const char *names[32];
static int nknown;

static void die(const char *what)
{
    printf("FAIL %s: %s\n", what, strerror(errno));
    if (getpid() == 1) {
        sync();
        reboot(RB_POWER_OFF);
    }
    exit(1);
}

/** Give the inode of `path` a name for the output. */
static void know(const char *path, const char *name)
{
    struct stat st;

    if (lstat(path, &st))
        die(path);
    known[nknown] = st.st_ino;
    names[nknown++] = name;
}

static const char *who(const struct stat *st)
{
    int i;

    for (i = nknown - 1; i >= 0; i--)
        if (known[i] == st->st_ino)
            return names[i];
    return "other";
}

static void say(const char *what, const char *call, int rc, const char *more)
{
    printf("CASE %s: %s: %s: %s%s%s\n", kind, what, call, rc < 0 ? strerror(errno) : "ok",
           more && rc >= 0 ? " " : "", more && rc >= 0 ? more : "");
}

static void stat_at(const char *what, int dfd, const char *name)
{
    char label[200];
    struct stat st;
    int rc = fstatat(dfd, name, &st, 0);

    snprintf(label, sizeof(label), "stat %s", name);
    say(what, label, rc, rc ? "" : who(&st));
}

/** Every call on `name` at `dfd`, twice, so that the second finds it cached. */
static void all(const char *what, int dfd, const char *name)
{
    static const struct { const char *how; int flags; } opens[] = {
        {"open read", O_RDONLY | O_CLOEXEC}, {"open O_PATH", O_PATH | O_CLOEXEC},
        {"open O_PATH nofollow", NOFOLLOW_PATH}, {"open directory", O_RDONLY | O_DIRECTORY | O_CLOEXEC},
        {"open O_PATH directory", O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC}};
    char label[200], text[600], proc[64], buf[600];
    struct stat st;
    int turn, i, fd, rc;

    for (turn = 0; turn < 2; turn++) {
        for (i = 0; i < 5; i++) {
            fd = openat(dfd, name, opens[i].flags);
            snprintf(label, sizeof(label), "%s %s", opens[i].how, name);
            buf[0] = '\0';
            if (fd >= 0) {
                ssize_t n;

                if (fstat(fd, &st))
                    die("fstat");
                snprintf(proc, sizeof(proc), "/proc/self/fd/%d", fd);
                n = readlink(proc, text, sizeof(text) - 1);
                text[n < 0 ? 0 : n] = '\0';
                n = snprintf(buf, sizeof(buf), "%s text %s%s", who(&st),
                             strncmp(text, base, strlen(base)) ? text : text + strlen(base),
                             fcntl(fd, F_GETFL) & O_PATH ? " PATH" : "");
                if (strcmp(who(&st), "other"))
                    snprintf(buf + n, sizeof(buf) - n, " mode %o links %d", st.st_mode,
                             (int)st.st_nlink);
            }
            say(what, label, fd, buf);
            if (fd >= 0)
                close(fd);
        }
        rc = fstatat(dfd, name, &st, 0);
        snprintf(label, sizeof(label), "stat %s", name);
        say(what, label, rc, rc ? "" : who(&st));
        rc = fstatat(dfd, name, &st, AT_SYMLINK_NOFOLLOW);
        snprintf(label, sizeof(label), "lstat %s", name);
        say(what, label, rc, rc ? "" : who(&st));
        snprintf(label, sizeof(label), "access %s", name);
        say(what, label, faccessat(dfd, name, R_OK, 0), "");
        rc = readlinkat(dfd, name, text, sizeof(text) - 1);
        text[rc < 0 ? 0 : rc] = '\0';
        snprintf(label, sizeof(label), "readlink %s", name);
        say(what, label, rc, text);
    }
}

/** The calls that make and remove a name at `dfd`. */
static void makes(const char *what, int dfd)
{
    int fd = openat(dfd, "new", O_CREAT | O_RDWR | O_CLOEXEC, 0644);

    say(what, "create new", fd, "");
    if (fd >= 0) {
        close(fd);
        say(what, "link new new2", linkat(dfd, "new", dfd, "new2", 0), "");
        say(what, "unlink new", unlinkat(dfd, "new", 0), "");
        say(what, "unlink new2", unlinkat(dfd, "new2", 0), "");
    }
    say(what, "mkdir newd", mkdirat(dfd, "newd", 0755), "");
    say(what, "rmdir newd", unlinkat(dfd, "newd", AT_REMOVEDIR), "");
    say(what, "symlink news", symlinkat("x", dfd, "news"), "");
    say(what, "unlink news", unlinkat(dfd, "news", 0), "");
}

static const char *at(const char *rest)
{
    static char buf[8][512];
    static int i;

    i = (i + 1) % 8;
    snprintf(buf[i], sizeof(buf[i]), "%s/%s", base, rest);
    return buf[i];
}

static void mk(const char *rest)
{
    if (mkdir(at(rest), 0755))
        die(at(rest));
}

static void file(const char *rest)
{
    int fd = open(at(rest), O_CREAT | O_RDWR, 0644);

    if (fd < 0 || close(fd))
        die(at(rest));
}

static int dir(const char *rest)
{
    int fd = open(at(rest), O_RDONLY | O_DIRECTORY | O_CLOEXEC);

    if (fd < 0)
        die(at(rest));
    return fd;
}

/** p1/d with f, sub/x, a link to f, one up and one absolute. */
static void tree(void)
{
    nknown = 0;
    mk("p1"), mk("p2"), mk("p1/d"), mk("p1/d/sub"), mk("p1/side");
    file("p1/d/f"), file("p1/d/sub/x"), file("p1/pf"), file("p2/pf"), file("p1/d/dev");
    if (symlink("f", at("p1/d/lf")) || symlink("../pf", at("p1/d/lup")) ||
        symlink("/etc", at("p1/d/labs")) || symlink("sub", at("p1/d/ls")) ||
        symlink("loop", at("p1/d/loop")) || symlink("gone", at("p1/d/lgone")))
        die("symlink");
    know(at("p1"), "p1"), know(at("p2"), "p2"), know(at("p1/d"), "d"), know(at("p1/d/f"), "f");
    know(at("p1/d/sub"), "sub"), know(at("p1/d/sub/x"), "x"), know(at("p1/pf"), "p1's pf");
    know(at("p2/pf"), "p2's pf"), know(at("p1/side"), "side"), know(at("p1/d/lf"), "lf");
    know(at("p1/d/labs"), "labs"), know(at("p1/d/ls"), "ls"), know(at("p1/d/lup"), "lup");
}

static void plain(void)
{
    static const char *n[] = {"f", "sub", "sub/x", "lf", "lup", "ls", "ls/x", "loop", "lgone",
        "missing", "missing/x", "f/", "f/x", "sub/", "sub/.", ".", "./f", "..", "../pf",
        "sub/../f", "sub/../../pf", "", "dev", "sub//x", "labs"};
    char big[300];
    int d = dir("p1/d"), p = open(at("p1/d"), O_PATH | O_CLOEXEC), f = open(at("p1/d/f"), O_RDONLY);
    int l = open(at("p1/d/ls"), NOFOLLOW_PATH);
    size_t i;

    for (i = 0; i < sizeof(n) / sizeof(n[0]); i++) {
        all("plain", d, n[i]);
        all("by O_PATH", p, n[i]);
    }
    memset(big, 'a', 299);
    big[299] = '\0';
    say("plain", "long name", openat(d, big, O_RDONLY), "");
    say("plain", "long name O_PATH", openat(d, big, O_PATH), "");
    all("at a file", f, "x");
    all("at a link", l, "x");
    all("at a closed one", 77, "x");
    all("at a closed one, empty", 77, "");
    makes("plain", d);
    makes("by O_PATH", p);
    close(d), close(p), close(f), close(l);
}

static void moved(void)
{
    int d = dir("p1/d"), s = dir("p1/d/sub");

    if (fstatat(d, "f", &(struct stat){0}, 0) || rename(at("p1/d"), at("p2/e")))
        die("rename");
    all("moved", d, "f"), all("moved", d, "lf"), all("moved", d, "lup"), all("moved", d, "..");
    all("moved", d, "../pf"), all("moved", d, "."), all("moved", d, "missing"), all("moved", d, "sub/x");
    all("above moved", s, "x"), all("above moved", s, "../f"), all("above moved", s, "../../pf");
    makes("moved", d);
    if (rename(at("p2/e"), at("p1/d")))
        die("rename back");
    all("moved back", d, "f"), all("moved back", d, "..");
    close(d), close(s);
}

static void removed(void)
{
    int d, i, s;

    mk("p1/r"), file("p1/r/f"), mk("p1/r/in");
    know(at("p1/r"), "r"), know(at("p1/r/in"), "in");
    d = dir("p1/r");
    i = openat(d, "in", NOFOLLOW_PATH);
    s = openat(i, "nothing", O_RDONLY);
    if (s >= 0 || unlinkat(d, "f", 0) || unlinkat(d, "in", AT_REMOVEDIR) || rmdir(at("p1/r")))
        die("rmdir");
    all("removed", d, "f"), all("removed", d, "."), all("removed", d, ".."), all("removed", d, "../pf");
    all("removed", d, "new"), makes("removed", d);
    all("removed, O_PATH", i, "."), all("removed, O_PATH", i, "nothing"), makes("removed, O_PATH", i);
    mk("p1/r"), file("p1/r/f");
    all("removed and made again", d, "f"), all("removed and made again", d, "..");
    unlink(at("p1/r/f")), rmdir(at("p1/r"));
    close(d), close(i);
}

static void covered(void)
{
    int d = dir("p1/d"), p = dir("p1"), over;

    if (mount("tmpfs", at("p1/d"), "tmpfs", 0, NULL))
        die("mount over");
    file("p1/d/f"), file("p1/d/only");
    know(at("p1/d/f"), "the mount's f");
    all("covered", d, "f"), all("covered", d, "."), all("covered", d, ".."), all("covered", d, "only");
    all("covered", d, "sub/x"), makes("covered", d);
    all("beside a mount", p, "d/f"), all("beside a mount", p, "d/only"), all("beside a mount", p, "d/..");
    over = openat(p, "d", NOFOLLOW_PATH);
    all("in the mount", over, "f"), all("in the mount", over, ".."), all("in the mount", over, "../pf");
    close(over);
    if (umount(at("p1/d")) || mount(at("p2"), at("p1/d/sub"), NULL, MS_BIND, NULL))
        die("bind");
    all("a bind below", d, "sub/pf"), all("a bind below", d, "sub/.."), all("a bind below", d, "sub");
    over = dir("p1/d/sub");
    if (umount2(at("p1/d/sub"), MNT_DETACH))
        die("detach");
    all("detached", over, "pf"), all("detached", over, "."), all("detached", over, "..");
    close(over);
    if (mount(at("p1/d/f"), at("p1/d/dev"), NULL, MS_BIND, NULL))
        die("bind a file");
    all("a file's bind", d, "dev");
    umount(at("p1/d/dev"));
    close(d), close(p);
}

static void rooted(void)
{
    int d = dir("p1/d"), top = dir("p1"), in;
    pid_t pid;

    mk("p2/jail"), mk("p2/jail/etc"), mk("p2/jail/proc"), file("p2/jail/pf");
    know(at("p2/jail"), "jail"), know(at("p2/jail/etc"), "jail's etc"), know(at("p2/jail/pf"), "jail's pf");
    in = dir("p2");
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        if (chroot(at("p2/jail")) || chdir("/"))
            die("chroot");
        stat_at("chroot", d, "f");
        stat_at("chroot", d, "f");
        stat_at("chroot", d, "..");
        stat_at("chroot", d, "labs");
        stat_at("chroot", d, "labs");
        stat_at("chroot", d, "lup");
        say("chroot", "open f", openat(d, "f", O_RDONLY), "");
        say("chroot", "open f", openat(d, "f", O_RDONLY), "");
        say("chroot", "open O_PATH f", openat(d, "f", NOFOLLOW_PATH), "");
        say("chroot", "open d/../pf", openat(top, "d/../pf", O_RDONLY), "");
        stat_at("chroot", in, "jail/..");
        stat_at("chroot", in, "jail/..");
        stat_at("chroot", in, "jail/../pf");
        stat_at("chroot", in, "jail/../../pf");
        makes("chroot", d);
        fflush(stdout);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    unlink(at("p2/jail/pf")), rmdir(at("p2/jail/etc")), rmdir(at("p2/jail/proc")), rmdir(at("p2/jail"));
    close(d), close(top), close(in);
}

static void spaces(void)
{
    int d = dir("p1/d"), go[2], back[2], mine;
    char c;
    pid_t pid;

    if (pipe(go) || pipe(back))
        die("pipe");
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
            mount(at("p2"), at("p1/d/sub"), NULL, MS_BIND, NULL))
            die("namespace");
        all("the old namespace's directory", d, "sub/x"), all("the old namespace's directory", d, "sub/pf");
        all("the old namespace's directory", d, "f"), all("the old namespace's directory", d, "..");
        mine = dir("p1/d");
        all("the new namespace's directory", mine, "sub/x"), all("the new namespace's directory", mine, "sub/pf");
        fflush(stdout);
        if (write(back[1], "x", 1) != 1 || read(go[0], &c, 1) != 1)
            die("pipe");
        all("a mount made in the old namespace", d, "sub/x");
        all("a mount made in the old namespace", mine, "side/pf");
        fflush(stdout);
        _exit(0);
    }
    if (read(back[0], &c, 1) != 1)
        die("child");
    if (mount(at("p2"), at("p1/d/sub"), NULL, MS_BIND, NULL) || write(go[1], "x", 1) != 1)
        die("mount in the old namespace");
    waitpid(pid, NULL, 0);
    umount(at("p1/d/sub"));
    close(d), close(go[0]), close(go[1]), close(back[0]), close(back[1]);
}

/** A directory another user may not search, and one it may. */
static void rights(void)
{
    int d, s;
    pid_t pid;

    mk("p1/shut"), file("p1/shut/f"), chmod(at("p1/shut"), 0700), chmod(at("p1/pf"), 0600);
    d = dir("p1/shut"), s = dir("p1");
    fstatat(d, "f", &(struct stat){0}, 0);
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        if (syscall(SETRESUID, 1000, 1000, 1000)) {
            printf("SKIP rights: no other user here\n");
        } else {
            stat_at("no search right", d, "f");
            stat_at("no search right", d, ".");
            stat_at("no search right", d, "missing");
            say("no search right", "open f", openat(d, "f", O_RDONLY), "");
            say("no search right", "open O_PATH f", openat(d, "f", NOFOLLOW_PATH), "");
            say("no read right", "open pf", openat(s, "pf", O_RDONLY), "");
            say("no read right", "open O_PATH pf", openat(s, "pf", NOFOLLOW_PATH), "");
            say("no read right", "access pf", faccessat(s, "pf", R_OK, 0), "");
            say("no read right", "open shut", openat(s, "shut", O_RDONLY), "");
        }
        fflush(stdout);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    chmod(at("p1/pf"), 0644);
    unlink(at("p1/shut/f")), rmdir(at("p1/shut"));
    close(d), close(s);
}

int main(int argc, char **argv)
{
    int init = getpid() == 1, turn;

    setvbuf(stdout, NULL, _IOLBF, 0);
    if (init) {
        mkdir("/proc", 0755), mkdir("/vol", 0755), mkdir("/etc", 0755);
        if (mount("proc", "/proc", "proc", 0, NULL))
            die("proc");
    }
    umask(022);
    for (turn = 0; turn < 2; turn++) {
        snprintf(base, sizeof(base), "%s/%s", argc > 1 ? argv[1] : "/vol", turn ? "mem" : "disk");
        if (mkdir(base, 0755))
            die(base);
        if (turn && mount("tmpfs", base, "tmpfs", 0, NULL))
            die("tmpfs");
        kind = turn ? "tmpfs" : "disk";
        tree(), plain(), moved(), removed(), covered(), rooted(), spaces(), rights();
    }
    puts("CASES DONE");
    fflush(stdout);
    if (init) {
        sync();
        reboot(RB_POWER_OFF);
    }
    return 0;
}
