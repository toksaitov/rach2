/*
 * asked.c: what a FUSE server is asked for by an open, an access check, a
 * change of the working directory or of the root and an exec, and what the
 * program is told, as process 1 of a guest of Linux or of Rach2.
 *
 * The server is a process of this program. It keeps the directory "d", in it
 * the directory "s" and the files "f", "x", with an execute bit, and "n", and
 * forgets "s" at its rmdir: every later request for that node is ENOENT. Each
 * line is `ASK MOUNT: CALL = ANSWER | REQUESTS`, the same on both but for the
 * requests and the answers that asked.py prints. The last rows go through a
 * descriptor's link in /proc, on FUSE, a tmpfs and the root.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

struct in_h {
    uint32_t len, op;
    uint64_t uniq, node;
    uint32_t uid, gid, pid, pad;
};
struct out_h {
    uint32_t len;
    int32_t err;
    uint64_t uniq;
};
struct attr {
    uint64_t ino, size, blocks, at, mt, ct;
    uint32_t atn, mtn, ctn, mode, nlink, uid, gid, rdev, blksize, flags;
};
struct entry {
    uint64_t node, gen, ev, av;
    uint32_t evn, avn;
    struct attr a;
};
struct attr_out {
    uint64_t av;
    uint32_t avn, dummy;
    struct attr a;
};
struct init_out {
    uint32_t major, minor, ra, flags;
    uint16_t mb, ct;
    uint32_t mw, tg;
    uint16_t mp, ma;
    uint32_t f2, un[7];
};

enum { ROOT = 1, D, S, F, X, N, NODES };
static const struct {
    const char *name;
    int up;
    uint32_t mode;
} node[NODES] = {{0, 0, 0},
                 {"", 0, S_IFDIR | 0755},
                 {"d", ROOT, S_IFDIR | 0755},
                 {"s", D, S_IFDIR | 0755},
                 {"f", D, S_IFREG | 0644},
                 {"x", D, S_IFREG | 0755},
                 {"n", D, S_IFREG | 0644}};
static struct shared {
    volatile int n;      /* requests since the last `said` */
    volatile int gone;   /* "s" is removed */
    volatile int access; /* the error ACCESS answers */
    volatile int valid;  /* seconds the attributes hold */
    volatile int lost;   /* every request for this node is ENOENT */
    char log[4096];
} *sh;

/** The name of the request `op`, or its number, written into `b`. */
static const char *opname(int op, char *b)
{
    static const char *const n[] = {
        [1] = "LOOKUP",     [2] = "FORGET",      [3] = "GETATTR", [4] = "SETATTR",
        [9] = "MKDIR",      [10] = "UNLINK",     [11] = "RMDIR",  [14] = "OPEN",
        [15] = "READ",      [16] = "WRITE",      [17] = "STATFS", [18] = "RELEASE",
        [22] = "GETXATTR",  [25] = "FLUSH",      [26] = "INIT",   [27] = "OPENDIR",
        [28] = "READDIR",   [29] = "RELEASEDIR", [34] = "ACCESS", [35] = "CREATE",
        [36] = "INTERRUPT", [44] = "READDIRPLUS"};
    if (op < 45 && n[op])
        return n[op];
    sprintf(b, "op%d", op);
    return b;
}

/** The attributes of the node `n`, into `a`. */
static void fill(struct attr *a, int n)
{
    memset(a, 0, sizeof *a);
    a->ino = n + 100;
    a->mode = node[n].mode;
    a->nlink = S_ISDIR(a->mode) ? 2 : 1;
    a->blksize = 4096;
    a->size = S_ISREG(a->mode) ? 10 : 0;
}

/** Be the server on the device `fd` until the unmount. */
static void serve(int fd)
{
    static char buf[1 << 17];
    ssize_t r;

    while ((r = read(fd, buf, sizeof buf)) > 0 || errno == EINTR || errno == ENOENT ||
           errno == EAGAIN) {
        struct in_h *h = (void *)buf;
        char *arg = buf + sizeof *h, b[16];
        struct out_h o = {sizeof o, 0, 0};
        union {
            struct entry e;
            struct attr_out a;
            struct init_out i;
            char b[256];
        } u;
        struct iovec v[2];
        int n = 0, i, id;

        if (r <= 0)
            continue;
        memset(&u, 0, sizeof u);
        o.uniq = h->uniq;
        id = (int)h->node;
        if (h->op != 2 && h->op != 42 && h->op != 18 && h->op != 29 && h->op != 26 && h->op != 25) {
            char *p = sh->log + strlen(sh->log);
            p += sprintf(p, " %s", opname(h->op, b));
            if (h->op == 34)
                p += sprintf(p, "(%u,uid%u)", *(uint32_t *)arg, h->uid);
            if (h->op == 1)
                p += sprintf(p, "(%s)", arg);
            sprintf(p, "%s%s", ":", id < NODES ? (node[id].name[0] ? node[id].name : "/") : "?");
        }
        if (h->op != 2 && h->op != 42 && ((id == S && sh->gone) || (id && id == sh->lost)) &&
            h->op != 29 && h->op != 18) {
            o.err = -ENOENT;
        } else
            switch (h->op) {
            case 26:
                u.i.major = 7;
                u.i.minor = 31;
                u.i.ra = 65536;
                u.i.mw = 65536;
                u.i.mb = 12;
                u.i.ct = 9;
                n = sizeof u.i;
                break;
            case 1:
                for (i = D; i < NODES && !(node[i].up == id && !strcmp(node[i].name, arg) &&
                                           !(i == S && sh->gone));
                     i++)
                    ;
                if (i == NODES) {
                    o.err = -ENOENT;
                    break;
                }
                u.e.node = i;
                u.e.ev = 3600;
                u.e.av = sh->valid;
                fill(&u.e.a, i);
                n = sizeof u.e;
                break;
            case 3:
            case 4:
                u.a.av = sh->valid;
                fill(&u.a.a, id);
                n = sizeof u.a;
                break;
            case 11:
                sh->gone = 1;
                break;
            case 14:
            case 27:
                n = 16;
                break;
            case 15:
                strcpy(u.b, "#!/none/x\n");
                n = 10;
                break;
            case 17:
                n = 80;
                break;
            case 34:
                o.err = -sh->access;
                break;
            case 18:
            case 25:
            case 28:
            case 29:
            case 44:
                break;
            case 2:
            case 42:
                continue;
            default:
                o.err = -ENOSYS;
            }
        o.len = sizeof o + n;
        v[0].iov_base = &o;
        v[0].iov_len = sizeof o;
        v[1].iov_base = &u;
        v[1].iov_len = n;
        writev(fd, v, 2);
    }
    _exit(0);
}

static const char *now;          /* the mount the rows are on */
static int dfd, sfd, spath, ffd; /* "d", "s", "s" by O_PATH and "f", open */

/** One line: the answer `rc` of the call `what`, whose descriptor is closed,
 * and what the server was asked for. */
static void said(const char *what, long rc)
{
    int e = errno;

    if (rc >= 0)
        printf("ASK %s: %s = ok", now, what);
    else
        printf("ASK %s: %s = %s", now, what, strerror(e));
    printf(" |%s\n", sh->log);
    sh->log[0] = 0;
    if (rc > 2 && strncmp(what, "access", 6))
        close((int)rc);
    fflush(stdout);
}
#define T(what, call)               \
    do {                            \
        sh->log[0] = 0;             \
        errno = 0;                  \
        {                           \
            long r_ = (long)(call); \
            said(what, r_);         \
        }                           \
    } while (0)
/* The same by a child, for what changes the process. */
#define C(what, call)          \
    do {                       \
        sh->log[0] = 0;        \
        fflush(stdout);        \
        if (!fork()) {         \
            long r_;           \
            errno = 0;         \
            r_ = (long)(call); \
            said(what, r_);    \
            _exit(0);          \
        }                      \
        wait(0);               \
    } while (0)

/** faccessat2(2), which musl gives no name. */
static long fa2(int fd, const char *p, int mode, int flags)
{
    return syscall(439, fd, p, mode, flags);
}

static char *const av[] = {"x", 0}, *const ev[] = {0};

/** Opens of what is there. */
static void rows_open(void)
{
    T("open d", open("/m/d", O_RDONLY | O_DIRECTORY));
    T("open d plain", open("/m/d", O_RDONLY));
    T("openat d .", openat(dfd, ".", O_RDONLY | O_DIRECTORY));
    T("openat d . path", openat(dfd, ".", O_PATH));
    T("open d/", open("/m/d/", O_RDONLY));
    T("open d for writing", open("/m/d", O_RDWR));
    T("open f", open("/m/d/f", O_RDONLY));
    T("openat f", openat(dfd, "f", O_RDONLY));
    T("open f write", open("/m/d/f", O_WRONLY));
    T("open f creat", open("/m/d/f", O_RDWR | O_CREAT, 0644));
    T("open f directory", open("/m/d/f", O_RDONLY | O_DIRECTORY));
    T("open absent", open("/m/d/q", O_RDONLY));
}

/** Access checks of what is there. */
static void rows_access(void)
{
    T("access d f", access("/m/d", F_OK));
    T("access d r", access("/m/d", R_OK));
    T("access d w", access("/m/d", W_OK));
    T("access d x", access("/m/d", X_OK));
    T("access f f", access("/m/d/f", F_OK));
    T("access f rw", access("/m/d/f", R_OK | W_OK));
    T("access f x", access("/m/d/f", X_OK));
    T("access x x", access("/m/d/x", X_OK));
    T("access x rwx", access("/m/d/x", 7));
    T("access fd empty", fa2(ffd, "", R_OK, AT_EMPTY_PATH));
    T("access dirfd empty", fa2(dfd, "", X_OK, AT_EMPTY_PATH));
    T("access eaccess", faccessat(dfd, "f", R_OK, AT_EACCESS));
    T("access absent", access("/m/d/q", R_OK));
}

/** What enters "d", runs a file and changes one. */
static void rows_enter(void)
{
    C("chdir d", chdir("/m/d"));
    C("fchdir d", fchdir(dfd));
    C("chroot d", chroot("/m/d"));
    C("chroot d .", chdir("/m/d") ? -1 : (sh->log[0] = 0, chroot(".")));
    C("execve x", execve("/m/d/x", av, ev));
    C("execve n", execve("/m/d/n", av, ev));
    T("truncate f", truncate("/m/d/f", 10));
    T("statfs d", ({
          struct statfs b;
          statfs("/m/d", &b);
      }));
}

/** The server's own word on an access, and who asks. */
static void rows_refused(void)
{
    sh->access = EACCES;
    T("access d r, refused", access("/m/d", R_OK));
    C("chdir d, refused", chdir("/m/d"));
    C("fchdir d, refused", fchdir(dfd));
    C("chroot d, refused", chroot("/m/d"));
    T("open d, refused", open("/m/d", O_RDONLY));
    sh->access = EIO;
    T("access f r, EIO", access("/m/d/f", R_OK));
    sh->access = 0;
    C("other user: open d", setresuid(5, 5, 5) ? -1 : open("/m/d", O_RDONLY));
    C("other user: access d", setresuid(5, 5, 5) ? -1 : access("/m/d", R_OK));
    C("other user: fchdir d", setresuid(5, 5, 5) ? -1 : fchdir(dfd));
    C("other user: openat d .", setresuid(5, 5, 5) ? -1 : openat(dfd, ".", O_RDONLY));
    C("real user 5: access f r", setresuid(5, 0, 0) ? -1 : access("/m/d/f", R_OK));
    C("real user 5: eaccess f r", setresuid(5, 0, 0) ? -1 : eaccess("/m/d/f", R_OK));
}

/** The removed directory "s", looked at and entered. */
static void rows_gone(void)
{
    T("rmdir s", rmdir("/m/d/s"));
    T("gone: open", open("/m/d/s", O_RDONLY));
    T("gone: openat .", openat(sfd, ".", O_RDONLY));
    T("gone: openat . directory", openat(sfd, ".", O_RDONLY | O_DIRECTORY));
    T("gone: openat . path", openat(sfd, ".", O_PATH));
    T("gone: openat ..", openat(sfd, "..", O_RDONLY));
    T("gone: openat q", openat(sfd, "q", O_RDONLY));
    T("gone: openat q creat", openat(sfd, "q", O_RDWR | O_CREAT, 0644));
    T("gone: mkdirat q", mkdirat(sfd, "q", 0755));
    T("gone: access .", faccessat(sfd, ".", R_OK, 0));
    T("gone: access . f", faccessat(sfd, ".", F_OK, 0));
    T("gone: access empty", fa2(sfd, "", X_OK, AT_EMPTY_PATH));
    T("gone: access q", faccessat(sfd, "q", F_OK, 0));
    T("gone: fstat", ({
          struct stat st;
          fstat(sfd, &st);
      }));
    T("gone: fstatat .", ({
          struct stat st;
          fstatat(sfd, ".", &st, 0);
      }));
    C("gone: fchdir", fchdir(sfd));
    C("gone: fchdir path", fchdir(spath));
    T("gone: open fd link", ({
          char b[64];
          sprintf(b, "/proc/self/fd/%d", sfd);
          open(b, O_RDONLY);
      }));
    C("gone: chdir fd link", ({
          char b[64];
          sprintf(b, "/proc/self/fd/%d", sfd);
          chdir(b);
      }));
    C("gone: chroot fd link", ({
          char b[64];
          sprintf(b, "/proc/self/fd/%d", sfd);
          chroot(b);
      }));
    T("gone: openat . of path", openat(spath, ".", O_RDONLY));
}

/** Names in the removed directory, and what it is. */
static void rows_gone_names(void)
{
    T("gone: getdents", ({
          char b[512];
          syscall(SYS_getdents64, sfd, b, sizeof b);
      }));
    T("gone: unlinkat q", unlinkat(sfd, "q", 0));
    T("gone: symlinkat q", symlinkat("a", sfd, "q"));
    T("gone: linkat q", linkat(dfd, "f", sfd, "q", 0));
    T("gone: renameat q", renameat(dfd, "f", sfd, "q"));
    T("gone: renameat back", renameat(sfd, "q", dfd, "z"));
    T("gone: mknodat q", mknodat(sfd, "q", S_IFREG | 0644, 0));
    T("gone: fstatat ..", ({
          struct stat st;
          int r1 = fstatat(sfd, "..", &st, 0);
          r1 ? r1 : st.st_ino == D + 100 ? 0 : 1;
      }));
    T("gone: fstatat ../f", ({
          struct stat st;
          int r1 = fstatat(sfd, "../f", &st, 0);
          r1 ? r1 : st.st_ino == F + 100 ? 0 : 1;
      }));
    T("gone: fsync", fsync(sfd));
    T("gone: fchmod", fchmod(sfd, 0700));
    T("gone: link text", ({
          char b[64], t[128] = "";
          int r1;
          sprintf(b, "/proc/self/fd/%d", sfd);
          r1 = readlink(b, t, 127);
          strcpy(sh->log, t);
          r1 < 0 ? r1 : 0;
      }));
    T("gone: mount on it", ({
          char b[64];
          int r1;
          sprintf(b, "/proc/self/fd/%d", sfd);
          r1 = mount("t", b, "tmpfs", 0, 0);
          r1 ? r1 : (umount2(b, MNT_DETACH), 0);
      }));
}

/** The removed directory as the working directory. */
static void rows_gone_cwd(void)
{
    C("gone: cwd, getcwd", ({
          char b[256];
          long r1;
          sh->access = ENOSYS;
          fchdir(sfd);
          sh->access = 0;
          sh->log[0] = 0;
          r1 = syscall(SYS_getcwd, b, sizeof b);
          r1 < 0 ? r1 : 0;
      }));
    C("gone: cwd, open .", ({
          fchdir(sfd);
          sh->log[0] = 0;
          open(".", O_RDONLY);
      }));
    C("gone: cwd, open ..", ({
          fchdir(sfd);
          sh->log[0] = 0;
          open("..", O_RDONLY);
      }));
    C("gone: cwd, mkdir q", ({
          fchdir(sfd);
          sh->log[0] = 0;
          mkdir("q", 0755);
      }));
}

/** A server that forgets a file and a directory by itself, and one without
 * ACCESS. */
static void rows_lost(void)
{
    sh->lost = D;
    T("lost: openat .", openat(dfd, ".", O_RDONLY));
    T("lost: access .", faccessat(dfd, ".", R_OK, 0));
    C("lost: fchdir", fchdir(dfd));
    T("lost: openat f", openat(dfd, "f", O_RDONLY));
    sh->lost = F;
    T("lost: openat f itself", openat(dfd, "f", O_RDONLY));
    T("lost: access f itself", faccessat(dfd, "f", R_OK, 0));
    sh->lost = 0;
    sh->access = ENOSYS;
    T("access d, ENOSYS", access("/m/d", R_OK));
    T("access d, after ENOSYS", access("/m/d", R_OK));
    C("fchdir d, after ENOSYS", fchdir(dfd));
    T("access gone, after ENOSYS", faccessat(sfd, ".", R_OK, 0));
    C("fchdir gone, after ENOSYS", fchdir(sfd));
    sh->access = 0;
}

/** chdir and chroot by a descriptor's link on the file system `type`, in `dir`,
 * of a directory that is there and, but on FUSE, of one that was removed. */
static void links(const char *type, const char *dir)
{
    char d[64], b[64];
    int fd;

    now = type;
    snprintf(d, sizeof d, "%s/l", dir);
    if (!strcmp(type, "fuse"))
        snprintf(d, sizeof d, "%s/d", dir);
    else
        mkdir(d, 0755);
    fd = open(d, O_RDONLY | O_DIRECTORY);
    sprintf(b, "/proc/self/fd/%d", fd);
    C("link: chdir", chdir(b));
    C("link: chroot", chroot(b));
    C("link: chroot path", ({
          int p = open(d, O_PATH);
          char c[64];
          sprintf(c, "/proc/self/fd/%d", p);
          chroot(c);
      }));
    C("link: chroot .", chdir(b) ? -1 : chroot("."));
    C("link: chroot and .. ", ({
          struct stat a, e;
          int r1 = chroot(b) || chdir("/") || stat("..", &a) || stat("/", &e) ? -1
                   : a.st_ino == e.st_ino                                     ? 0
                                                                              : 1;
          r1;
      }));
    if (strcmp(type, "fuse")) {
        char t[256] = "", u[256] = "";
        rmdir(d);
        C("gone link: chdir", chdir(b));
        C("gone link: chdir, cwd", ({
              int r1 = chdir(b);
              if (!r1) {
                  r1 = readlink("/proc/self/cwd", t, 255) < 0 ? -1 : 0;
                  strcpy(sh->log, t);
              }
              r1;
          }));
        C("gone link: chdir, ..", ({
              int r1 = chdir(b) || chdir("..") ? -1 : 0;
              if (!r1) {
                  syscall(SYS_getcwd, u, 256);
                  strcpy(sh->log, u);
              }
              r1;
          }));
        C("gone link: chroot", chroot(b));
        C("gone link: chroot, open /", ({
              int r1 = chroot(b) || chdir("/") ? -1 : open("/", O_RDONLY);
              r1;
          }));
    }
    close(fd);
}

/** Every row on a mount called `name`, with the mount options `opt` and
 * attributes that hold for `valid` seconds. */
static void rows(const char *name, const char *opt, int valid)
{
    char o[160];
    int dev = open("/dev/fuse", O_RDWR), pid;

    now = name;
    memset((void *)sh, 0, sizeof *sh);
    sh->valid = valid;
    snprintf(o, sizeof o, "fd=%d,rootmode=40000,user_id=0,group_id=0%s", dev, opt);
    if (dev < 0 || mount("x", "/m", "fuse", 0, o)) {
        printf("ASK %s: mount: %s\n", name, strerror(errno));
        return;
    }
    if (!(pid = fork()))
        serve(dev);
    close(dev);
    T("open mount", open("/m", O_RDONLY));
    C("chdir mount", chdir("/m"));
    dfd = open("/m/d", O_RDONLY | O_DIRECTORY);
    sfd = open("/m/d/s", O_RDONLY | O_DIRECTORY);
    spath = open("/m/d/s", O_PATH);
    ffd = open("/m/d/f", O_RDONLY);
    rows_open();
    rows_access();
    rows_enter();
    rows_refused();
    rows_gone();
    rows_gone_names();
    rows_gone_cwd();
    rows_lost();
    if (!opt[0] && !valid) {
        links("fuse", "/m");
        now = name;
    }
    close(dfd);
    close(sfd);
    close(spath);
    close(ffd);
    T("umount", umount("/m"));
    waitpid(pid, 0, 0);
}

/** Load the module `p`, if it is there, as on Linux alone. */
static void module(const char *p)
{
    int fd = open(p, O_RDONLY);

    if (fd >= 0 && syscall(SYS_finit_module, fd, "", 0))
        printf("ASK module %s: %s\n", p, strerror(errno));
    if (fd >= 0)
        close(fd);
}

int main(void)
{
    setvbuf(stdout, 0, _IONBF, 0);
    mkdir("/dev", 0755);
    mkdir("/proc", 0755);
    mkdir("/m", 0755);
    mount("d", "/dev", "devtmpfs", 0, 0);
    mount("p", "/proc", "proc", 0, 0);
    module("/f.ko");
    mkdir("/tmp", 0777);
    mount("t", "/tmp", "tmpfs", 0, 0);
    mkdir("/tmp/m", 0755);
    if (access("/m", F_OK))
        printf("ASK no /m\n");
    sh = mmap(0, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    rows("server judges, 0 s", "", 0);
    rows("server judges, 1 h", "", 3600);
    rows("kernel judges, 0 s", ",default_permissions", 0);
    rows("kernel judges, 1 h", ",default_permissions", 3600);
    rows("all, server judges, 0 s", ",allow_other", 0);
    links("tmpfs", "/tmp");
    links("root", "/");
    printf("ASK END\n");
    syscall(SYS_reboot, 0xfee1dead, 672274793, 0x4321fedc, 0);
    for (;;)
        pause();
}
