/* late: process 1 of a guest whose kernel, made with late.patch, refuses the
 * caller of prctl(0x7279) every request for memory for six seconds, from the
 * moment its open has made a file or from the start of a close: what the open
 * and the close then answer, on tmpfs, ext4, an overlay and FUSE. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fuse.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define TICKS 1500 /* six seconds at 250 a second */
static int bad;
static long now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }
static void answer(int fd, uint64_t u, int err, const void *b, size_t n)
{
    struct fuse_out_header o = {0}; char m[8192];
    o.len = sizeof o + n; o.error = err; o.unique = u;
    memcpy(m, &o, sizeof o); if (n) memcpy(m + sizeof o, b, n);
    if (write(fd, m, o.len) < 0 && errno != ENOENT) perror("answer");
}
static void attrs(struct fuse_attr *a, uint64_t ino)
{
    memset(a, 0, sizeof *a); a->ino = ino; a->nlink = 1; a->mode = ino == 1 ? S_IFDIR | 0755 : S_IFREG | 0644; a->blksize = 4096;
}
/* A daemon with one directory: `made` files, the N-th node 2 + N; OPEN of a name "no*" is ENOMEM. */
static void daemon_run(int fd, int create)
{
    static char buf[1 << 18]; static char name[64][32]; int made = 0, i, flushes = 0;
    for (;;) {
        struct fuse_in_header *in = (void *)buf; ssize_t r = read(fd, buf, sizeof buf); char *b = buf + sizeof *in;
        if (r < 0) { if (errno == EINTR || errno == ENOENT || errno == ENOMEM) continue; break; }
        switch (in->opcode) {
        case FUSE_INIT: { struct fuse_init_out o = {0}; o.major = 7; o.minor = 31; o.max_write = 4096; answer(fd, in->unique, 0, &o, sizeof o); break; }
        case FUSE_GETATTR: { struct fuse_attr_out o = {0}; attrs(&o.attr, in->nodeid); answer(fd, in->unique, 0, &o, sizeof o); break; }
        case FUSE_LOOKUP: { struct fuse_entry_out o = {0};
            for (i = 0; i < made && strcmp(name[i], b); i++) { }
            if (i == made) { answer(fd, in->unique, -ENOENT, NULL, 0); break; }
            o.nodeid = 2 + i; attrs(&o.attr, o.nodeid); answer(fd, in->unique, 0, &o, sizeof o); break; }
        case FUSE_MKNOD: { struct fuse_entry_out o = {0}; struct fuse_mknod_in *m = (void *)b;
            snprintf(name[made], 32, "%s", (char *)(m + 1)); o.nodeid = 2 + made++; attrs(&o.attr, o.nodeid); answer(fd, in->unique, 0, &o, sizeof o); break; }
        case FUSE_CREATE: { struct { struct fuse_entry_out e; struct fuse_open_out p; } o; struct fuse_create_in *m = (void *)b;
            if (!create) { answer(fd, in->unique, -ENOSYS, NULL, 0); break; }
            memset(&o, 0, sizeof o); snprintf(name[made], 32, "%s", (char *)(m + 1)); o.e.nodeid = 2 + made++; attrs(&o.e.attr, o.e.nodeid); answer(fd, in->unique, 0, &o, sizeof o); break; }
        case FUSE_OPEN: { struct fuse_open_out o = {0};
            if (in->nodeid >= 2 && !strncmp(name[in->nodeid - 2], "no", 2)) { answer(fd, in->unique, -ENOMEM, NULL, 0); break; }
            answer(fd, in->unique, 0, &o, sizeof o); break; }
        case FUSE_WRITE: { struct fuse_write_out o = {0}; o.size = ((struct fuse_write_in *)b)->size; answer(fd, in->unique, 0, &o, sizeof o); break; }
        case FUSE_FORGET: case FUSE_BATCH_FORGET: case FUSE_INTERRUPT: break;
        case FUSE_DESTROY: answer(fd, in->unique, 0, NULL, 0); goto end;
        case FUSE_FLUSH: flushes++; answer(fd, in->unique, 0, NULL, 0); break;
        case FUSE_RELEASE: case FUSE_SETATTR: answer(fd, in->unique, in->opcode == FUSE_RELEASE ? 0 : -ENOSYS, NULL, 0); break;
        default: answer(fd, in->unique, -ENOSYS, NULL, 0);
        }
    }
end:
    _exit(flushes > 100 ? 100 : flushes);
}
static pid_t up(int create)
{
    char o[128]; int fd = open("/dev/fuse", O_RDWR); pid_t c;
    mkdir("/tmp/fuse", 0755);
    snprintf(o, sizeof o, "fd=%d,rootmode=40000,user_id=0,group_id=0", fd);
    if (fd < 0 || mount("short", "/tmp/fuse", "fuse", 0, o)) { perror("fuse"); exit(1); }
    fflush(stdout);
    if (!(c = fork())) daemon_run(fd, create);
    close(fd);
    return c;
}
static int down(pid_t c) { int st = 0; umount("/tmp/fuse"); waitpid(c, &st, 0); return WEXITSTATUS(st); }
static void opens(const char *dir, const char *name, int flags, const char *how, int want)
{
    char p[128]; struct stat st; long t, h; int fd, e;
    snprintf(p, sizeof p, "%s/%s", dir, name);
    prctl(0x7279, TICKS, 1);
    t = now(); fd = open(p, flags | O_CREAT | O_RDWR, 0644); e = fd < 0 ? errno : 0; t = now() - t;
    h = prctl(0x7279, 0, 0);
    if (e != want) bad++;
    printf("LATE %s open %-10s %-7s: %s after %ld ms, %ld refusals, file %s\n", e == want ? "ok" : "BAD", dir, how, e ? strerror(e) : "a descriptor", t, h, stat(p, &st) ? "absent" : "there");
    if (fd >= 0) close(fd);
}
static void closes(int dirty)
{
    long t, h; int fd = open("/tmp/fuse/c", O_CREAT | O_RDWR, 0644), e;
    if (fd < 0) { perror("open c"); bad++; return; }
    if (dirty && write(fd, "abc", 3) != 3) perror("write");
    prctl(0x7279, TICKS, 0);
    t = now(); e = close(fd) ? errno : 0; t = now() - t;
    h = prctl(0x7279, 0, 0);
    if (e) bad++;
    printf("LATE %s close of a FUSE file%s: %s after %ld ms, %ld refusals\n", e ? "BAD" : "ok", dirty ? " written" : "", e ? strerror(e) : "0", t, h);
}
int main(void)
{
    pid_t c;
    int n;

    n = open("/dev/console", O_RDWR);
    dup2(n, 1);
    dup2(n, 2);
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/dev/shm", 01777);
    if (mount("tmpfs", "/dev/shm", "tmpfs", 0, NULL) != 0 ||
        mount("/dev/disk0", "/mnt", "ext4", 0, NULL) != 0) {
        perror("LATE mount");
    }
    opens("/dev/shm", "a", O_EXCL, "O_EXCL", 0);
    opens("/dev/shm", "b", 0, "O_CREAT", 0);
    opens("/mnt", "a", O_EXCL, "O_EXCL", 0);
    opens("/mnt", "b", 0, "O_CREAT", 0);
    mkdir("/dev/shm/l", 0755);
    mkdir("/dev/shm/u", 0755);
    mkdir("/dev/shm/w", 0755);
    mkdir("/tmp/o", 0755);
    if (mount("o", "/tmp/o", "overlay", 0,
              "lowerdir=/dev/shm/l,upperdir=/dev/shm/u,workdir=/dev/shm/w") != 0) {
        perror("LATE overlay");
    }
    opens("/tmp/o", "a", O_EXCL, "O_EXCL", 0);
    opens("/tmp/o", "b", 0, "O_CREAT", 0);
    c = up(1);
    opens("/tmp/fuse", "a", O_EXCL, "O_EXCL", 0);
    opens("/tmp/fuse", "b", 0, "O_CREAT", 0);
    down(c);
    c = up(0);
    opens("/tmp/fuse", "a", O_EXCL, "MKNOD", 0);
    opens("/tmp/fuse", "no", O_EXCL, "refused", ENOMEM);
    down(c);
    c = up(1);
    closes(0);
    closes(1);
    n = down(c);
    bad += n != 2;
    printf("LATE end: %d of 2 FLUSH, %d wrong\n", n, bad);
    reboot(RB_POWER_OFF);
    return 0;
}
