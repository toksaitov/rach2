/* made.c [DIR[=TYPE]|ov|fuse|ipc]...: each call that makes, links, renames or
 * removes a name or a System V or POSIX object, forty times over. Every answer
 * must be 0, since a call that ran again after it had made its file would find
 * that file. TYPE mounts /dev/disk0 on DIR, or a tmpfs, ov makes an overlay of
 * its own, and fuse a FUSE file system that a child serves from memory. An
 * overlay has no exchange of names and no O_TMPFILE, so two calls of each round
 * fail there. The FUSE one also counts the lookups and handles that the kernel
 * never gave back, forty programs that end with files open among their owners,
 * and forty lists of a directory by READDIRPLUS, each entry a lookup.
 *
 * An init mounts /proc, /sys and /dev and runs it, on a kernel that refuses
 * each request for memory once (loop a's trial kernel of #7242). */
#define _GNU_SOURCE
#include <sys/wait.h>
#include <signal.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <mqueue.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

static const char *where;
static int bad, done;
#define T(x)                                                                  \
    do {                                                                      \
        done++;                                                               \
        if ((long)(x) < 0) {                                                  \
            int e = errno;                                                    \
            bad++;                                                            \
            printf("made: %s: %s round %d: %s\n", where, #x, i, strerror(e)); \
        }                                                                     \
    } while (0)

static void names(const char *d, int links, int nodes)
{
    char a[200], b[200], c[200], e[200], ev[4096];
    struct sockaddr_un sa;
    int i, fd, s, told = inotify_init1(IN_NONBLOCK);

    where = d;
    bad = done = i = 0;
    T(inotify_add_watch(told, d, IN_ATTRIB));
    for (i = 0; i < 40; i++) {
        snprintf(a, sizeof a, "%s/made-a-%d", d, i);
        snprintf(b, sizeof b, "%s/made-b-%d", d, i);
        snprintf(c, sizeof c, "%s/made-dir-%d", d, i);
        snprintf(e, sizeof e, "%s/made-dir-%d/in", d, i);
        T(fd = open(a, O_CREAT | O_EXCL | O_RDWR, 0644));
        T(write(fd, "x", 1));
        close(fd);
        T(rename(a, b));
        T(mkdir(c, 0755));
        T(rename(b, e));
        T(rename(e, a));
        T(fd = open(b, O_CREAT | O_EXCL | O_RDWR, 0644));
        close(fd);
        if (links == 1)
            T(syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2));
        T(rename(a, b));
        if (links) {
            T(symlink("made-target-with-a-name-of-some-length", a));
            T(unlink(a));
            T(link(b, a));
            T(unlink(a));
        }
        if (links == 1) {
            T(fd = open(d, O_TMPFILE | O_RDWR, 0600));
            if (fd >= 0) {
                char p[40];
                snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
                T(linkat(AT_FDCWD, p, AT_FDCWD, a, AT_SYMLINK_FOLLOW));
                close(fd);
                T(unlink(a));
            }
        }
        if (links == 1) {
            T(setxattr(b, "user.made", "value", 5, XATTR_CREATE));
            T(removexattr(b, "user.made"));
        }
        if (nodes) {
            T(mkfifo(a, 0600));
            T(fd = open(a, O_RDWR | O_NONBLOCK));
            T(write(fd, "x", 1));
            T(read(fd, ev, 1) == 1 && ev[0] == 'x' ? 0 : -1);
            close(fd);
            T(unlink(a));
            T(s = socket(AF_UNIX, SOCK_STREAM, 0));
            memset(&sa, 0, sizeof sa);
            sa.sun_family = AF_UNIX;
            strcpy(sa.sun_path, a);
            T(bind(s, (struct sockaddr *)&sa, sizeof sa));
            T(listen(s, 1));
            close(s);
            T(unlink(a));
        }
        T(fd = open(b, O_RDWR));
        T(s = open(a, O_CREAT | O_EXCL | O_RDWR, 0600));
        T(copy_file_range(fd, NULL, s, NULL, 1, 0));
        close(fd);
        close(s);
        T(unlink(a));
        T(chmod(b, 0444));
        T(read(told, ev, sizeof ev)); /* the change, which its directory hears of */
        T(rmdir(c));
        T(unlink(b));
    }
    close(told);
    printf("made: %s: %d of %d calls failed\n", d, bad, done);
}

/* A FUSE file system of 64 nodes in memory, served by a child: enough for
 * names() with links and nodes. A request goes by its number in linux/fuse.h,
 * 26 for INIT, 1 for LOOKUP. */
struct in {
    uint32_t len, op;
    uint64_t uniq, node;
    uint32_t uid, gid, pid, pad;
    char d[8192];
};
/* What the kernel has yet to give back: lookups by FORGET, handles by RELEASE. */
static volatile long *owed;
static struct {
    int mode, links;
    long size;
} nd[64];
static struct {
    int used, in;
    uint64_t dir;
    char name[64];
} en[64];
static int ent(uint64_t dir, const char *n)
{
    int i;
    for (i = 0; i < 64; i++)
        if (en[i].used && en[i].dir == dir && !strcmp(en[i].name, n))
            return i;
    return -1;
}
static int add(uint64_t dir, const char *n, int in)
{
    int i;
    if (ent(dir, n) >= 0)
        return -EEXIST;
    for (i = 0; i < 64 && en[i].used; i++)
        ;
    en[i].used = 1;
    en[i].dir = dir;
    en[i].in = in;
    strcpy(en[i].name, n);
    nd[in].links++;
    return 0;
}
static int fresh(int mode)
{
    int i;
    for (i = 2; i < 63 && (nd[i].links || nd[i].mode); i++)
        ;
    nd[i].mode = mode;
    nd[i].size = 0;
    return i;
}
static void attr(char *o, int n)
{
    uint64_t *q = (uint64_t *)o;
    uint32_t *w = (uint32_t *)(o + 48);
    memset(o, 0, 88);
    q[0] = n;
    q[1] = nd[n].size;
    w[3] = nd[n].mode;
    w[4] = nd[n].links;
}
static int entry(char *o, int n)
{
    owed[0]++;
    memset(o, 0, 128);
    *(uint64_t *)o = n;
    attr(o + 40, n);
    return 128;
}
static void serve(int fd)
{
    static struct in q;
    struct {
        uint32_t len;
        int err;
        uint64_t uniq;
        char d[4096];
    } r;

    nd[1].mode = S_IFDIR | 0755;
    nd[1].links = 2;
    while (read(fd, &q, sizeof q) > 0) {
        int out = 0, i, n;
        char *nm = q.d;
        uint32_t *w = (uint32_t *)q.d;

        memset(&r, 0, 16);
        r.uniq = q.uniq;
        q.d[q.len - 40] = 0;
        switch (q.op) {
        case 26:
            memset(r.d, 0, 64);
            ((uint32_t *)r.d)[0] = 7;
            ((uint32_t *)r.d)[1] = 31;
            ((uint32_t *)r.d)[3] = 1u << 13; /* FUSE_DO_READDIRPLUS */
            ((uint32_t *)r.d)[5] = 4096;
            out = 64;
            break;
        case 1:
            i = ent(q.node, nm);
            if (i < 0)
                r.err = -ENOENT;
            else
                out = entry(r.d, en[i].in);
            break;
        case 2:
            owed[0] -= *(uint64_t *)q.d;
            continue;
        case 42:
            for (i = 0; i < (int)w[0]; i++)
                owed[0] -= ((uint64_t *)q.d)[2 + 2 * i];
            continue;
        case 3:
            memset(r.d, 0, 16);
            attr(r.d + 16, q.node);
            out = 104;
            break;
        case 4:
            if (w[0] & 8)
                nd[q.node].size = 0;
            memset(r.d, 0, 16);
            attr(r.d + 16, q.node);
            out = 104;
            break;
        case 35:
        case 8:
            nm += 16;
            n = fresh(q.op == 8 ? w[0] : S_IFREG | (w[1] & 07777));
            if ((r.err = add(q.node, nm, n)))
                nd[n].mode = 0;
            else {
                out = entry(r.d, n);
                if (q.op == 35) {
                    owed[1]++;
                    memset(r.d + out, 0, 16);
                    out += 16;
                }
            }
            break;
        case 9:
            nm += 8;
            n = fresh(S_IFDIR | (w[0] & 07777));
            if ((r.err = add(q.node, nm, n)))
                nd[n].mode = 0;
            else
                out = entry(r.d, n);
            break;
        case 6:
            n = fresh(S_IFLNK | 0777);
            if ((r.err = add(q.node, nm, n)))
                nd[n].mode = 0;
            else
                out = entry(r.d, n);
            break;
        case 13:
            n = *(uint64_t *)q.d;
            if (!(r.err = add(q.node, nm + 8, n)))
                out = entry(r.d, n);
            break;
        case 10:
        case 11:
            i = ent(q.node, nm);
            if (i < 0)
                r.err = -ENOENT;
            else {
                en[i].used = 0;
                if (--nd[en[i].in].links == 0)
                    nd[en[i].in].mode = 0;
            }
            break;
        case 12: {
            char *to = nm + 8 + strlen(nm + 8) + 1;
            int j;
            i = ent(q.node, nm + 8);
            if (i < 0) {
                r.err = -ENOENT;
                break;
            }
            j = ent(*(uint64_t *)q.d, to);
            if (j >= 0) {
                en[j].used = 0;
                if (--nd[en[j].in].links == 0)
                    nd[en[j].in].mode = 0;
            }
            en[i].dir = *(uint64_t *)q.d;
            strcpy(en[i].name, to);
            break;
        }
        case 14:
        case 27:
            owed[1]++;
            memset(r.d, 0, 16);
            out = 16;
            break;
        case 15:
            n = nd[q.node].size > (long)*(uint64_t *)(q.d + 8) ? 1 : 0;
            r.d[0] = 'x';
            out = n;
            break;
        case 16:
            n = w[4];
            nd[q.node].size = *(uint64_t *)(q.d + 8) + n;
            memset(r.d, 0, 8);
            *(uint32_t *)r.d = n;
            out = 8;
            break;
        case 17:
            memset(r.d, 0, 80);
            out = 80;
            break;
        case 18:
        case 29:
            owed[1]--;
            break;
        case 44: /* READDIRPLUS: an entry, then a dirent, for each name */
            for (i = *(uint64_t *)(q.d + 8); i < 64; i++) {
                char *at = r.d + out;
                uint32_t len = strlen(en[i].name);
                if (!en[i].used || en[i].dir != q.node)
                    continue;
                if (out + 128 + 24 + ((len + 7) & ~7u) > w[4])
                    break;
                memset(at, 0, 128 + 24 + ((len + 7) & ~7u));
                entry(at, en[i].in);
                *(uint64_t *)(at + 128) = en[i].in;
                *(uint64_t *)(at + 136) = i + 1;
                *(uint32_t *)(at + 144) = len;
                memcpy(at + 152, en[i].name, len);
                out += 128 + 24 + ((len + 7) & ~7u);
            }
            break;
        case 25:
            break;
        default:
            r.err = -ENOSYS;
        }
        r.len = 16 + out;
        if (write(fd, &r, r.len) < 0 && errno != ENOENT)
            break;
    }
    _exit(0);
}
/* Programs that end with a file and a directory open, by themselves or by
 * SIGKILL, whose RELEASEs the end of the program sends. */
static void ended(const char *d)
{
    char f[64];
    int i, st;
    pid_t p;

    snprintf(f, sizeof(f), "%s/kept", d);
    close(open(f, O_CREAT | O_WRONLY, 0644));
    for (i = 0; i < 40; i++) {
        p = fork();
        if (p == 0) {
            (void)open(f, O_RDWR);
            (void)open(d, O_RDONLY | O_DIRECTORY);
            if (i % 2)
                _exit(0);
            raise(SIGKILL);
        }
        if (p > 0)
            waitpid(p, &st, 0);
    }
    unlink(f);
}

/* List forty files forty times: every name is there each time. */
static void listed(const char *d)
{
    char f[64];
    struct dirent *e;
    int i, n, wrong = 0;
    DIR *dir;

    for (i = 0; i < 40; i++) {
        snprintf(f, sizeof(f), "%s/listed-%d", d, i);
        close(open(f, O_CREAT | O_WRONLY, 0644));
    }
    for (i = 0; i < 40; i++) {
        n = 0;
        dir = opendir(d);
        while (dir && (e = readdir(dir)))
            n += !strncmp(e->d_name, "listed-", 7);
        if (dir)
            closedir(dir);
        wrong += n != 40;
    }
    for (i = 0; i < 40; i++) {
        snprintf(f, sizeof(f), "%s/listed-%d", d, i);
        unlink(f);
    }
    printf("made: %s: %d of 40 lists wrong\n", d, wrong);
}

static void fuse(void)
{
    char o[100];
    int fd = open("/dev/fuse", O_RDWR);
    pid_t p;

    mkdir("/fu", 0755);
    snprintf(o, sizeof o, "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    if (fd < 0 || mount("fuse", "/fu", "fuse", 0, o)) {
        printf("made: fuse: %s\n", strerror(errno));
        return;
    }
    owed = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    p = fork();
    if (p == 0)
        serve(fd);
    close(fd);
    names("/fu", 2, 1);
    ended("/fu");
    listed("/fu");
    usleep(300000); /* the last ones are sent with nobody waiting */
    printf("made: /fu: never given back: %ld lookups, %ld handles\n", owed[0], owed[1]);
    umount2("/fu", MNT_DETACH);
    (void)p;
}

static void ipc(void)
{
    struct mq_attr at = {0, 4, 64, 0};
    int i, id;

    where = "ipc";
    bad = done = 0;
    for (i = 0; i < 40; i++) {
        char n[32];
        mqd_t q;
        struct {
            long t;
            char b[32];
        } m = {1, "m"};
        struct sembuf sb = {0, 1, SEM_UNDO};
        void *p;

        snprintf(n, sizeof n, "/made%d", i);
        T(q = mq_open(n, O_CREAT | O_EXCL | O_RDWR, 0600, &at));
        T(mq_send(q, "x", 1, 0));
        T(mq_receive(q, m.b, 64 > sizeof m.b ? sizeof m.b : 64, NULL) < 0 && errno != EMSGSIZE ? -1
                                                                                               : 0);
        close(q);
        T(mq_unlink(n));
        T(id = msgget(7000 + i, IPC_CREAT | IPC_EXCL | 0600));
        T(msgsnd(id, &m, 32, 0));
        T(msgrcv(id, &m, 32, 0, IPC_NOWAIT));
        T(msgctl(id, IPC_RMID, NULL));
        T(id = semget(7000 + i, 2, IPC_CREAT | IPC_EXCL | 0600));
        T(semop(id, &sb, 1));
        T(semctl(id, 0, IPC_RMID));
        T(id = shmget(7000 + i, 8192, IPC_CREAT | IPC_EXCL | 0600));
        T((p = shmat(id, NULL, 0)) == (void *)-1 ? -1 : 0);
        T(shmctl(id, IPC_RMID, NULL));
        T(shmdt(p));
    }
    printf("made: ipc: %d of %d calls failed\n", bad, done);
}

int main(int argc, char **argv)
{
    int i;

    setvbuf(stdout, NULL, _IOLBF, 0);
    for (i = 1; i < argc; i++) {
        char *type = strchr(argv[i], '=');
        int fat;

        if (!strcmp(argv[i], "ipc")) {
            ipc();
            continue;
        }
        if (!strcmp(argv[i], "fuse")) {
            fuse();
            continue;
        }
        if (type && !strcmp(type, "=dir")) {
            *type = 0;
            mkdir(argv[i], 0755);
            names(argv[i], 1, 1);
            continue;
        }
        if (!strcmp(argv[i], "ov")) {
            mkdir("/ov", 0755);
            mount("t", "/ov", "tmpfs", 0, NULL);
            mkdir("/ov/l", 0755);
            mkdir("/ov/u", 0755);
            mkdir("/ov/w", 0755);
            mkdir("/ov/m", 0755);
            if (mount("o", "/ov/m", "overlay", 0, "lowerdir=/ov/l,upperdir=/ov/u,workdir=/ov/w"))
                printf("made: overlay: %s\n", strerror(errno));
            else
                names("/ov/m", 1, 1);
            continue;
        }
        if (!type) {
            mkdir(argv[i], 0755);
            names(argv[i], 0, 1);
            continue;
        }
        *type++ = 0;
        fat = strstr(type, "fat") != NULL;
        mkdir(argv[i], 0755);
        if (mount(!strcmp(type, "tmpfs") ? "t" : "/dev/disk0", argv[i], type, 0, NULL) != 0) {
            printf("made: mount %s: %s\n", type, strerror(errno));
            continue;
        }
        names(argv[i], !fat, !fat);
        sync();
        if (umount(argv[i]))
            printf("made: umount: %s\n", strerror(errno));
    }
    return 0;
}
