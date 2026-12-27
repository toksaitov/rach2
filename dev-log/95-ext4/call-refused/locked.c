/* locked.c: the init of a guest for the calls that need memory at a place where
 * they have changed something or hold a lock that reclaim may take: a rename
 * above a mount and above the root of a bind, the first look at a file that an
 * open has just made, a bind to a path, FUSE's close, unlink and unmount, the
 * entries of /sys, and the removal of an open directory with a watch on. It
 * needs the lockdep kernel with locked.patch, whose /dev/framefail has each of
 * the places refused once (1000001), refused for as long as it asks (1000002),
 * or left alone (0), and which counts reclaim as a lock: it prints what reclaim
 * takes and what each wait holds, and the checker reports a lock on both sides.
 *
 * l.mode=once does each thing over and over for SECONDS, beside a load that
 * fills the caches, swaps and dirties a volume on a loop device, whose file
 * lies on ext4 or, with l.on=v, t, o or w, on FAT32, tmpfs, the overlay or
 * FUSE; every answer must be right. l.mode=vain-files and l.mode=vain-rest do
 * each once, with memory enough, and tell what the call answered, after how
 * long, and what was left. /sys alone waits with a lock held, its own.
 *
 * /dev/disk0 is ext4, /dev/disk1 swap, /dev/disk2 FAT32. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <linux/if.h>
#include <linux/if_tun.h>
#include <linux/loop.h>
#include <linux/netlink.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/swap.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SECONDS 30

static int arm_fd, vain, free_run;
static volatile struct counts {
    long lookups, forgets, opens, releases, destroys;
} *counts;

static double now(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void arm(int on)
{
    const char *text = !on || free_run ? "0" : vain ? "1000002" : "1000001";

    if (write(arm_fd, text, strlen(text)) < 0) {
        perror("LOCKED framefail");
    }
}

static const char *told(long rc)
{
    return rc < 0 ? strerror(errno) : "done";
}

/* Whether /proc/self/mountinfo has a mount at `at`. */
static int mounted(const char *at)
{
    static char text[65536];
    char want[128];
    int fd = open("/proc/self/mountinfo", O_RDONLY), n = 0, got;

    while (fd >= 0 && n < (int)sizeof(text) - 1 && (got = read(fd, text + n, sizeof(text) - 1 - n)) > 0) {
        n += got;
    }
    close(fd);
    text[n < 0 ? 0 : n] = 0;
    snprintf(want, sizeof(want), " %s ", at);
    return strstr(text, want) != NULL;
}

/* A directory renamed above the root of a bind, which /at shows. */
static int roots(const char *dir, const char *name)
{
    char a[96], b[96], part[112];
    const char *answer;
    int rc, new, bad;
    double t;

    snprintf(a, sizeof(a), "%s/a", dir);
    snprintf(b, sizeof(b), "%s/b", dir);
    snprintf(part, sizeof(part), "%s/part", a);
    mkdir(a, 0755);
    mkdir(part, 0755);
    if (mount(part, "/at", NULL, MS_BIND, NULL) != 0) {
        perror("LOCKED bind mount");
    }
    t = now();
    arm(1);
    rc = rename(a, b);
    answer = told(rc);
    arm(0);
    t = now() - t;
    new = mounted("/b/part /at");
    bad = rc != 0 || !new;
    if (vain || bad) {
        printf("LOCKED rename above the root of a bind on %s: %s after %.2f s", name, answer, t);
        printf("; the directory is at the %s name; mountinfo says %s\n", access(b, F_OK) == 0 ? "new" : "old",
               new ? "the new root" : mounted("/a/part /at") ? "the old root" : "NEITHER");
        rc = rc == 0 ? 0 : rename(a, b);
        printf("LOCKED ... with memory: %s, and mountinfo says %s\n", told(rc),
               mounted("/b/part /at") ? "the new root" : "the OLD root");
    }
    umount("/at");
    snprintf(part, sizeof(part), "%s/part", b);
    rmdir(part);
    rmdir(b);
    return bad;
}

/* A directory renamed above a mount. */
static int places(const char *dir, const char *name)
{
    char a[96], b[96], ma[112], mb[112], f[128];
    int rc, at_new, at_old, reach, off, bad;
    double t;

    snprintf(a, sizeof(a), "%s/a", dir);
    snprintf(b, sizeof(b), "%s/b", dir);
    snprintf(ma, sizeof(ma), "%s/m", a);
    snprintf(mb, sizeof(mb), "%s/m", b);
    snprintf(f, sizeof(f), "%s/f", mb);
    mkdir(a, 0755);
    mkdir(ma, 0755);
    if (mount("tmpfs", ma, "tmpfs", 0, NULL) != 0) {
        perror("LOCKED mount");
    }
    snprintf(f, sizeof(f), "%s/f", ma);
    close(open(f, O_CREAT | O_WRONLY, 0644));
    snprintf(f, sizeof(f), "%s/f", mb);
    t = now();
    arm(1);
    rc = rename(a, b);
    arm(0);
    t = now() - t;
    at_new = mounted(mb);
    at_old = mounted(ma);
    reach = access(f, F_OK) == 0;
    bad = rc != 0 || !at_new || at_old || !reach;
    if (vain || bad) {
        printf("LOCKED rename above a mount on %s: %s after %.2f s; mountinfo says %s; the mount's file is %s", name,
               told(rc), t, at_new ? "the new place" : at_old ? "the OLD place" : "NEITHER", reach ? "reached" : "NOT reached");
        if (vain) { /* does the next rename mend it, of whatever it is? */
            close(open("/t/any", O_CREAT | O_WRONLY, 0644));
            rename("/t/any", "/t/one");
            printf("; after a rename elsewhere %s", mounted(mb) ? "right" : "WRONG");
            rename(b, a);
            printf("; after a rename back %s", mounted(ma) ? "the place is right" : "it is still WRONG");
            rename(a, b);
            printf(", and after another rename %s", mounted(mb) ? "right" : "WRONG");
        }
        if (rc != 0) { /* without a refusal, and without the mount */
            printf("; with memory: %s", told(rename(a, b)));
            umount(ma);
            printf(", without the mount too: %s", told(rename(a, b)));
        }
        printf("\n");
    }
    if (vain && rc == 0) {
        rename(b, a);
        arm(1);
        rename(a, b);
        arm(0);
        printf("LOCKED umount by the new path on %s while the record is old: %s\n", name, told(umount(mb)));
        rmdir(mb);
        rmdir(b);
        return bad;
    }
    off = umount(mb);
    if (off != 0) {
        printf("LOCKED umount of the new place on %s: %s\n", name, told(off));
        umount(ma);
    }
    rmdir(mb);
    rmdir(b);
    return bad;
}

/* The first look at a file that an open made. */
static int made(const char *dir, const char *name)
{
    char path[96];
    struct stat st;
    int fd, there, bad, free_fd;
    double t;

    snprintf(path, sizeof(path), "%s/new", dir);
    unlink(path);
    free_fd = dup(arm_fd);
    close(free_fd);
    t = now();
    arm(1);
    fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0644);
    arm(0);
    t = now() - t;
    bad = fd < 0;
    if (vain || bad) {
        printf("LOCKED open that makes a file on %s: %s after %.2f s", name, told(fd), t);
        there = stat(path, &st) == 0;
        printf("; the file is %s", there ? "there" : "not there");
        if (fd < 0) {
            fd = open(path, O_RDWR);
            printf(", it opens then: %s", told(fd));
            printf(", descriptor %d%s", fd, fd == free_fd ? ", none lost" : ", one LOST");
            printf(", writes: %s", told(write(fd, "x", 1)));
        }
        printf(", is removed: %s\n", told(unlink(path)));
    }
    close(fd);
    unlink(path);
    return bad;
}

/* A socket bound to a path. */
static int bound(const char *dir, const char *name)
{
    struct sockaddr_un at = { .sun_family = AF_UNIX }, other = { .sun_family = AF_UNIX };
    int s = socket(AF_UNIX, SOCK_STREAM, 0), rc, bad;
    struct stat st;
    double t;

    snprintf(at.sun_path, sizeof(at.sun_path), "%s/sock", dir);
    snprintf(other.sun_path, sizeof(other.sun_path), "%s/other", dir);
    unlink(at.sun_path);
    unlink(other.sun_path);
    t = now();
    arm(1);
    rc = bind(s, (struct sockaddr *)&at, sizeof(at));
    arm(0);
    t = now() - t;
    bad = rc != 0;
    if (vain || bad) {
        printf("LOCKED bind to a path on %s: %s after %.2f s", name, told(rc), t);
        printf("; the file is %s", stat(at.sun_path, &st) == 0 ? "there" : "not there");
        if (rc != 0) {
            printf(", the same bind again: %s", told(bind(s, (struct sockaddr *)&at, sizeof(at))));
            printf(", to another name: %s", told(bind(s, (struct sockaddr *)&other, sizeof(other))));
            printf(", listens: %s", told(listen(s, 1)));
        }
        printf("\n");
    }
    close(s);
    unlink(at.sun_path);
    unlink(other.sun_path);
    return bad;
}

/* Whether the watch `in` tells next of `mask` at `name`. */
static int heard(int in, unsigned mask, const char *name)
{
    static char events[4096] __attribute__((aligned(8)));
    static int len, at;
    const struct inotify_event *e;

    if (in < 0) { /* another watch */
        len = at = 0;
        return 0;
    }
    if (at >= len) {
        len = (int)read(in, events, sizeof(events));
        at = 0;
        if (len <= 0) {
            return 0;
        }
    }
    e = (const struct inotify_event *)(events + at);
    at += (int)(sizeof(*e) + e->len);
    if ((e->mask & mask) == mask && e->len && strcmp(e->name, name) == 0) {
        return 1;
    }
    printf("LOCKED the watch tells of %x at %s, not %x at %s\n", e->mask, e->len ? e->name : "", mask, name);
    return 0;
}

/* Directories removed and replaced while open, by descriptors older than the
 * watch, which hears of them until their close, and a file removed. */
static int watched(const char *dir, const char *name)
{
    static const char *const names[] = { "removed", "replaced", "moved", "file" };
    const unsigned what = IN_CREATE | IN_DELETE | IN_MOVE | IN_CLOSE;
    char top[96], path[4][128];
    int fd[2], rc[3], in, i, k, bad = 0;
    const char *answer[3];
    double t[3];

    snprintf(top, sizeof(top), "%s/w", dir);
    mkdir(top, 0755);
    for (i = 0; i < 4; i++) {
        snprintf(path[i], sizeof(path[i]), "%s/%s", top, names[i]);
        if (i < 3) {
            mkdir(path[i], 0755);
        } else {
            close(open(path[i], O_CREAT | O_WRONLY, 0644));
        }
    }
    fd[0] = open(path[0], O_RDONLY | O_DIRECTORY);
    fd[1] = open(path[1], O_RDONLY | O_DIRECTORY);
    in = inotify_init1(IN_NONBLOCK);
    if (in < 0 || inotify_add_watch(in, top, what) < 0) {
        perror("LOCKED watch");
    }
    heard(-1, 0, NULL);
    for (i = 0; i < 3; i++) {
        for (k = 0; k < 2; k++) {
            double begun = now();
            int got;

            arm(k == 0);
            got = i == 0 ? rmdir(path[0]) : i == 1 ? rename(path[2], path[1]) : unlink(path[3]);
            if (k == 0) {
                answer[i] = told(rc[i] = got);
                t[i] = now() - begun;
            }
            arm(0);
            if (got == 0) {
                break;
            }
            if (k == 1 || !vain) {
                printf("LOCKED %s on %s: %s\n", names[i], name, strerror(errno));
                bad = 1;
            }
        }
    }
    close(fd[0]);
    close(fd[1]);
    if (!heard(in, IN_DELETE | IN_ISDIR, "removed") ||
        !heard(in, IN_MOVED_FROM | IN_ISDIR, "moved") || !heard(in, IN_MOVED_TO | IN_ISDIR, "replaced") ||
        !heard(in, IN_DELETE, "file") || !heard(in, IN_CLOSE_NOWRITE | IN_ISDIR, "removed") ||
        !heard(in, IN_CLOSE_NOWRITE | IN_ISDIR, "replaced")) {
        printf("LOCKED an event is missing on %s\n", name);
        bad = 1;
    }
    if (vain) {
        printf("LOCKED with a watch on %s, rmdir of an open directory: %s after %.2f s, rename over one: %s after %.2f s, "
               "unlink: %s after %.2f s; with memory all done%s\n", name, answer[0], t[0], answer[1], t[1], answer[2], t[2],
               bad ? ", NOT all" : ", every event told");
    }
    close(in);
    for (i = 0; i < 4; i++) {
        i < 3 ? rmdir(path[i]) : unlink(path[i]);
    }
    rmdir(top);
    return bad;
}

/* The server of a FUSE file system of files that each name makes, which counts
 * what the kernel gives back. The file v has the `size` bytes at `image`. */
static void serve(int dev, char *image, size_t size)
{
    static char request[(128 << 10) + 4096], reply[(128 << 10) + 4096];
    struct fuse_in_header *in = (struct fuse_in_header *)request;
    struct fuse_out_header *head = (struct fuse_out_header *)reply;
    void *body = request + sizeof(*in), *answer = reply + sizeof(*head);

    for (;;) {
        size_t len = 0;
        int error = 0;

        if (read(dev, request, sizeof(request)) < 0) {
            if (errno == ENODEV) {
                _exit(0);
            }
            continue;
        }
        memset(answer, 0, 256);
        switch (in->opcode) {
        case FUSE_INIT:
            ((struct fuse_init_out *)answer)->major = 7;
            ((struct fuse_init_out *)answer)->minor = 31;
            ((struct fuse_init_out *)answer)->max_write = 64 << 10;
            len = sizeof(struct fuse_init_out);
            break;
        case FUSE_LOOKUP:
            ((struct fuse_entry_out *)answer)->nodeid = 2 + ((unsigned char *)body)[0];
            ((struct fuse_entry_out *)answer)->attr.ino = 2 + ((unsigned char *)body)[0];
            ((struct fuse_entry_out *)answer)->attr.mode = 0100644;
            ((struct fuse_entry_out *)answer)->attr.nlink = 1;
            ((struct fuse_entry_out *)answer)->attr.size = ((char *)body)[0] == 'v' ? size : 0;
            counts->lookups++;
            len = sizeof(struct fuse_entry_out);
            break;
        case FUSE_READ: {
            struct fuse_read_in *r = body;

            len = in->nodeid != 'v' + 2 || r->offset >= size ? 0 : size - r->offset < r->size ? size - r->offset : r->size;
            memcpy(answer, image + r->offset, len);
            break;
        }
        case FUSE_WRITE: {
            struct fuse_write_in *w = body;

            memcpy(image + w->offset, w + 1, w->size);
            ((struct fuse_write_out *)answer)->size = w->size;
            len = sizeof(struct fuse_write_out);
            break;
        }
        case FUSE_FSYNC:
        case FUSE_UNLINK:
            break;
        case FUSE_SETATTR:
        case FUSE_GETATTR:
            ((struct fuse_attr_out *)answer)->attr.size = in->nodeid == 'v' + 2 ? size : 0;
            ((struct fuse_attr_out *)answer)->attr.ino = in->nodeid;
            ((struct fuse_attr_out *)answer)->attr.mode = in->nodeid == 1 ? 040755 : 0100644;
            ((struct fuse_attr_out *)answer)->attr.nlink = 1;
            len = sizeof(struct fuse_attr_out);
            break;
        case FUSE_OPEN:
            counts->opens++;
            len = sizeof(struct fuse_open_out);
            break;
        case FUSE_RELEASE:
            counts->releases++;
            break;
        case FUSE_FLUSH:
            break;
        case FUSE_DESTROY:
            counts->destroys++;
            break;
        case FUSE_FORGET:
            counts->forgets += (long)((struct fuse_forget_in *)body)->nlookup;
            continue;
        case FUSE_BATCH_FORGET: {
            struct fuse_batch_forget_in *b = body;
            struct fuse_forget_one *one = (struct fuse_forget_one *)(b + 1);
            unsigned i;

            for (i = 0; i < b->count; i++) {
                counts->forgets += (long)one[i].nlookup;
            }
            continue;
        }
        case FUSE_INTERRUPT:
            continue;
        default:
            error = -ENOSYS;
        }
        head->len = sizeof(*head) + len;
        head->error = error;
        head->unique = in->unique;
        while (write(dev, reply, head->len) < 0 && errno == ENOMEM) {
        }
    }
}

/* Files opened and closed on FUSE, and the unmount; RELEASE, FORGET, DESTROY. */
static int fused(void)
{
    char options[96], path[32];
    int dev = open("/dev/fuse", O_RDWR), i, fd, in, rc, bad, gone = 0;
    double t, closed;
    pid_t pid;

    memset((void *)counts, 0, sizeof(*counts));
    pid = fork();
    if (pid == 0) {
        close(arm_fd);
        serve(dev, NULL, 0);
    }
    snprintf(options, sizeof(options), "fd=%d,rootmode=40000,user_id=0,group_id=0", dev);
    if (vain) {
        strcat(options, ",blksize=4096"); /* a mount on a disk has its DESTROY sent */
    }
    if (mount(vain ? "/dev/disk1" : "locked", "/f", vain ? "fuseblk" : "fuse", 0, options) != 0) {
        perror("LOCKED fuse");
    }
    close(dev);
    in = inotify_init1(IN_NONBLOCK);
    if (inotify_add_watch(in, "/f", IN_DELETE) < 0) {
        perror("LOCKED watch on FUSE");
    }
    heard(-1, 0, NULL);
    t = now();
    arm(1);
    rc = unlink("/f/z");
    if (vain) {
        printf("LOCKED unlink on FUSE with a watch on: %s", told(rc));
        printf(" after %.2f s", now() - t);
        arm(0);
        printf(", with memory %s\n", rc == 0 ? "not tried" : told(rc = unlink("/f/z")));
    }
    arm(0);
    if (rc != 0 || !heard(in, IN_DELETE, "z")) {
        printf("LOCKED unlink on FUSE: %d, or its event is missing\n", rc);
        gone = 1;
    }
    close(in);
    fd = open("/f/a", O_RDONLY);
    t = now();
    arm(1);
    rc = close(fd);
    closed = now() - t;
    if (vain) {
        printf("LOCKED close on FUSE: %s after %.2f s, %ld releases then", told(rc), closed, counts->releases);
        arm(0);
        close(open("/f/b", O_RDONLY));
        usleep(200000);
        printf("; after another open and close with memory %ld opens and %ld releases\n", counts->opens, counts->releases);
        fd = open("/f/c", O_RDONLY);
        arm(1);
        close(fd);
    }
    for (i = 0; i < (vain ? 0 : 6); i++) {
        snprintf(path, sizeof(path), "/f/%c", 'b' + i);
        close(open(path, O_RDONLY));
    }
    usleep(200000); /* a RELEASE waits in the queue, and an unmount ends it, as on Linux */
    t = now();
    rc = umount("/f");
    arm(0);
    t = now() - t;
    for (i = 0; i < 40 && waitpid(pid, NULL, WNOHANG) != pid; i++) {
        usleep(50000);
    }
    if (i == 40) {
        printf("LOCKED the FUSE server did not hear of the end\n");
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
    }
    bad = gone || rc != 0 || counts->opens != counts->releases;
    if (vain || bad) {
        printf("LOCKED umount of FUSE: %s after %.2f s; the server had %ld opens and %ld releases, %ld lookups and %ld "
               "forgets, %ld DESTROY; it %s\n",
               told(rc), t, counts->opens, counts->releases, counts->lookups, counts->forgets, counts->destroys,
               i < 40 ? "ended" : "did NOT end");
    }
    return bad;
}

/* The uevents that came to `s` so far, told when `tell`: how many. */
static int uevents(int s, int tell)
{
    char text[8192];
    int n, count = 0;

    while ((n = recv(s, text, sizeof(text) - 1, MSG_DONTWAIT)) > 0) {
        text[n] = 0;
        count++;
        if (tell) {
            printf(" [%s]", text);
        }
    }
    if (tell && count == 0) {
        printf(" none");
    }
    return count;
}

/* A loop device and a TAP, whose entries come into /sys. */
static int entries(const char *dir)
{
    char path[96], node[32], sys[96], tap[64];
    int ctl = open("/dev/loop-control", O_RDWR), n, file, loop, rc, tun, bad = 0, i;
    struct sockaddr_nl nl = { .nl_family = AF_NETLINK, .nl_groups = 1 };
    int events = socket(AF_NETLINK, SOCK_RAW, NETLINK_KOBJECT_UEVENT);
    struct ifreq r;
    double t;

    bind(events, (struct sockaddr *)&nl, sizeof(nl));
    snprintf(path, sizeof(path), "%s/image", dir);
    file = open(path, O_RDWR | O_CREAT, 0644);
    (void)!ftruncate(file, 1 << 20);
    n = ioctl(ctl, LOOP_CTL_GET_FREE);
    snprintf(node, sizeof(node), "/dev/loop%d", n);
    snprintf(sys, sizeof(sys), "/sys/block/loop%d/loop/backing_file", n);
    loop = open(node, O_RDWR);
    t = now();
    arm(1);
    rc = ioctl(loop, LOOP_SET_FD, file);
    t = now() - t;
    bad |= rc != 0;
    if (vain) {
        printf("LOCKED %sLOOP_SET_FD of %s: %s after %.2f s", free_run ? "with memory: " : "", node, told(rc), t);
        printf("; its entry in /sys is %s", access(sys, F_OK) == 0 ? "there" : "not there");
        usleep(5000000);
        arm(0);
        printf(", 5 s later %s", access(sys, F_OK) == 0 ? "there" : "not there");
        for (i = 0; i < 40 && access(sys, F_OK) != 0; i++) {
            usleep(100000);
        }
        printf(", with memory again %s; uevents:", access(sys, F_OK) == 0 ? "there" : "still not there after 4 s");
        uevents(events, 1);
        printf("\n");
    } else {
        for (i = 0; i < 60 && access(sys, F_OK) != 0; i++) {
            usleep(50000);
        }
        arm(0);
        if (i == 60) {
            printf("LOCKED %s has no entry in /sys after 3 s\n", node);
            bad = 1;
        }
    }
    ioctl(loop, LOOP_CLR_FD);
    close(loop);
    close(file);
    close(ctl);
    unlink(path);
    tun = open("/dev/net/tun", O_RDWR);
    memset(&r, 0, sizeof(r));
    strcpy(r.ifr_name, "lock%d");
    r.ifr_flags = IFF_TAP | IFF_NO_PI;
    t = now();
    arm(1);
    rc = ioctl(tun, TUNSETIFF, &r);
    t = now() - t;
    bad |= rc != 0;
    snprintf(tap, sizeof(tap), "/sys/class/net/%s/address", rc == 0 ? r.ifr_name : "lock0");
    if (vain) {
        printf("LOCKED a TAP: %s after %.2f s", told(rc), t);
        usleep(5000000);
        printf("; its entry in /sys 5 s later is %s", access(tap, F_OK) == 0 ? "there" : "not there");
        arm(0);
        for (i = 0; i < 40 && access(tap, F_OK) != 0; i++) {
            usleep(100000);
        }
        printf(", with memory again %s; uevents:", access(tap, F_OK) == 0 ? "there" : "still not there after 4 s");
        uevents(events, 1);
        printf("\n");
    } else {
        for (i = 0; i < 60 && access(tap, F_OK) != 0; i++) {
            usleep(50000);
        }
        arm(0);
        if (i == 60) {
            printf("LOCKED the TAP has no entry in /sys after 3 s\n");
            bad = 1;
        }
    }
    close(tun);
    close(events);
    return bad;
}

/* The load: anonymous memory past what there is, which goes to swap, a file read
 * through the cache, and a volume on a loop device written without end. */
static void load(void)
{
    static char block[65536];
    int fd, i, n;

    if (fork() == 0) {
        size_t size = (size_t)260 << 20, at;
        char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (p == MAP_FAILED) {
            perror("LOCKED the memory of the load");
            _exit(1);
        }
        for (n = 0;; n++) {
            for (at = 0; at < size; at += 4096) {
                *(long *)(p + at) = (long)(at * 2654435761u + n); /* no two pages are alike */
                *(long *)(p + at + 2048) = (long)(at ^ n * 40503u);
            }
        }
    }
    for (i = 0; i < 2; i++) {
        if (fork() == 0) {
            for (n = 0;; n++) {
                char path[64];

                snprintf(path, sizeof(path), "%s/w%d", i ? "/l" : "/d", n % 8);
                fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
                for (int k = 0; k < 64; k++) {
                    (void)!write(fd, block, sizeof(block));
                }
                close(fd);
            }
        }
    }
}

/* The file of the volume, copied from ext4 to the directory `on`, or served by
 * FUSE there from memory that stays. */
static int volume(const char *on)
{
    static char block[65536];
    char path[64];
    int from = open("/d/volume", O_RDWR), to, n;

    if (strcmp(on, "/d") == 0) {
        return from;
    }
    if (strcmp(on, "/w") == 0) {
        int dev = open("/dev/fuse", O_RDWR);
        size_t size = 48 << 20;

        if (fork() == 0) {
            char *image = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

            mlockall(MCL_CURRENT | MCL_FUTURE);
            for (size_t at = 0; at < size && (n = read(from, image + at, size - at)) > 0; at += (size_t)n) {
            }
            counts = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
            serve(dev, image, size);
        }
        snprintf(path, sizeof(path), "fd=%d,rootmode=40000,user_id=0,group_id=0", dev);
        if (mount("served", "/w", "fuse", 0, path) != 0) {
            perror("LOCKED fuse for the volume");
        }
        close(dev);
        close(from);
        return open("/w/v", O_RDWR);
    }
    snprintf(path, sizeof(path), "%s/volume", on);
    to = open(path, O_RDWR | O_CREAT, 0644);
    while ((n = read(from, block, sizeof(block))) > 0) {
        if (write(to, block, (size_t)n) != n) {
            perror("LOCKED the copy of the volume");
        }
    }
    close(from);
    fsync(to);
    return to;
}

int main(void)
{
    static const char *dirs[] = { "/proc", "/sys", "/d", "/v", "/t", "/f", "/l", "/o", "/w", "/at" };
    static const char *at[][2] = { { "/d", "ext4" }, { "/v", "FAT32" }, { "/t", "tmpfs" }, { "/tmp", "KRFFS" }, { "/o", "an overlay" } };
    char line[512] = "", node[32];
    const char *on = "/d";
    int i, k, fd, n, file, part, bad[6] = { 0 }, did[6] = { 0 };
    double t, begun, worst[6] = { 0 };

    setvbuf(stdout, NULL, _IOLBF, 0);
    for (i = 0; i < 10; i++) {
        mkdir(dirs[i], 0755);
    }
    mount("proc", "/proc", "proc", 0, NULL);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    fd = open("/proc/cmdline", O_RDONLY);
    (void)!read(fd, line, sizeof(line) - 1);
    close(fd);
    vain = strstr(line, "l.mode=vain") != NULL;
    part = strstr(line, "l.mode=vain-files") ? 1 : vain ? 2 : 3;
    arm_fd = open("/dev/framefail", O_WRONLY | O_CLOEXEC);
    counts = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (arm_fd < 0 || mount("/dev/disk0", "/d", "ext4", 0, NULL) != 0 || mount("/dev/disk2", "/v", "vfat", 0, NULL) != 0 ||
        mount("tmpfs", "/t", "tmpfs", 0, NULL) != 0) {
        perror("LOCKED volumes");
    }
    mkdir("/d/low", 0755);
    mkdir("/d/up", 0755);
    mkdir("/d/work", 0755);
    if (mount("overlay", "/o", "overlay", 0, "lowerdir=/d/low,upperdir=/d/up,workdir=/d/work") != 0) {
        perror("LOCKED overlay");
    }
    if (!vain) {
        if (swapon("/dev/disk1", 0) != 0) {
            perror("LOCKED swapon");
        }
        fd = open("/dev/loop-control", O_RDWR);
        n = ioctl(fd, LOOP_CTL_GET_FREE);
        close(fd);
        snprintf(node, sizeof(node), "/dev/loop%d", n);
        for (i = 1; i < 5; i++) {
            snprintf(node, sizeof(node), "l.on=%s", at[i][0] + 1);
            on = strstr(line, node) ? at[i][0] : on;
        }
        on = strstr(line, "l.on=w") ? "/w" : on;
        snprintf(node, sizeof(node), "/dev/loop%d", n);
        file = volume(on);
        fd = open(node, O_RDWR);
        if (ioctl(fd, LOOP_SET_FD, file) != 0 || mount(node, "/l", "ext2", 0, NULL) != 0) {
            perror("LOCKED the volume on the loop device");
        }
        close(file);
        load();
        sleep(8);
    }
    begun = now();
    for (k = 0; vain ? k < 1 : now() - begun < SECONDS; k++) {
        for (i = 0; (part & 1) && i < 5; i++) {
            t = now();
            if (i != 3) { /* KRFFS renames no directory */
                bad[0] += places(at[i][0], at[i][1]);
                bad[0] += roots(at[i][0], at[i][1]);
                did[0]++;
            }
            worst[0] = now() - t > worst[0] ? now() - t : worst[0];
            t = now();
            bad[1] += made(at[i][0], at[i][1]);
            worst[1] = now() - t > worst[1] ? now() - t : worst[1];
            t = now();
            if (i != 1) { /* FAT32 has no sockets */
                bad[2] += bound(at[i][0], at[i][1]);
                did[2]++;
            }
            worst[2] = now() - t > worst[2] ? now() - t : worst[2];
            t = now();
            if (i != 3) { /* KRFFS keeps a directory that is open */
                bad[5] += watched(at[i][0], at[i][1]);
                did[5]++;
            }
            worst[5] = now() - t > worst[5] ? now() - t : worst[5];
            did[1]++;
        }
        if (!(part & 2)) {
            continue;
        }
        t = now();
        bad[3] += fused();
        worst[3] = now() - t > worst[3] ? now() - t : worst[3];
        t = now();
        if (vain) { /* once with memory, to compare */
            free_run = 1;
            entries("/d");
            free_run = 0;
        }
        bad[4] += entries("/d");
        worst[4] = now() - t > worst[4] ? now() - t : worst[4];
        did[3]++, did[4]++;
    }
    if (!vain) {
        static const char *names[] = { "renames above a mount", "opens that make a file", "binds to a path", "FUSE mounts",
                                       "loop devices and TAPs", "removals of three with a watch on" };

        for (i = 0; i < 6; i++) {
            printf("LOCKED %s beside the load: %d, %d wrong, longest %.2f s\n", names[i], did[i], bad[i], worst[i]);
        }
    }
    fd = open("/proc/vmstat", O_RDONLY);
    {
        static char text[16384];
        const char *keys[] = { "\npswpout ",  "\npswpin ",       "\nzswpout ",      "\nzswpin ",
                               "\noom_kill ", "\npgscan_kswapd ", "\npgscan_direct " };

        n = read(fd, text, sizeof(text) - 1);
        text[n < 0 ? 0 : n] = 0;
        printf("LOCKED vmstat:");
        for (i = 0; i < 7; i++) {
            const char *p = strstr(text, keys[i]);

            p = p ? p + 1 : p;
            printf(" %.*s", p ? (int)strcspn(p, "\n") : 1, p ? p : "?");
        }
        printf("\n");
    }
    if (!vain && (fd = open("/proc/swaps", O_RDONLY)) >= 0) {
        for (i = 0; i < (int)sizeof(line) - 1 && (n = read(fd, line + i, sizeof(line) - 1 - (size_t)i)) > 0; i += n) {
        }
        line[i] = 0;
        printf("LOCKED swaps: %s", strchr(line, '\n') ? strchr(line, '\n') + 1 : line);
    }
    while (waitpid(-1, &n, WNOHANG) > 0) {
        printf("LOCKED a program of the load ended with %x\n", n);
    }
    printf("LOCKED end\n");
    fflush(stdout);
    reboot(RB_POWER_OFF);
    for (;;) {
        pause();
    }
}
