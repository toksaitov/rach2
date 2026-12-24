/* asleep.c: process 1 of a guest: what becomes of a disk whose unmount answered
 * while a call was still on it, once that call ends, and whether a sync that
 * waits for a FUSE server holds up an umount. The server is a process of this
 * program that keeps back its answers to one kind of request until it is told
 * to give them. asleep.sh boots it, with the words of its rows on the kernel's
 * line: row=program, a rename that waits for the server; row=flusher
 * vt=flusher, the flusher on the disk; row=mark vt=mark, a rename that ends as
 * the unmount gives up; row=sync vt=syncfs, the syncs; and row=cut. The words
 * vt= need the kernel edit of asleep.py. A row gives each umount's answer and
 * its time; WAITS is none in 6 s. "free" is the time from the end of the call to
 * the first mount of the disk that succeeds, with no other change of the mounts
 * between; NEVER is none in 3 s. row=cut leaves a file on the disk and says CUT
 * 0.3 s after the end of the call, and asleep.sh kills the guest there and reads
 * the disk. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { LOOKUP = 1, FORGET = 2, GETATTR = 3, SETATTR = 4, OPEN = 14, WRITE = 16, RELEASE = 18,
       FSYNC = 20, FLUSH = 25, INIT = 26, OPENDIR = 27, RELEASEDIR = 29, CREATE = 35,
       INTERRUPT = 36, DESTROY = 38, BATCH_FORGET = 42, SYNCFS = 50 };

/* What the program and its servers share. */
static volatile struct { int hold, held, umounts, rc; double ended; } *sh;
static char line[512], buf[65536];
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void nap(int ms) { poll(0, 0, ms); }
static void die(const char *w) { printf("FAIL %s: %s\n", w, strerror(errno)); nap(300); reboot(RB_POWER_OFF); _exit(1); }

struct in { uint32_t len, op; uint64_t uniq, node; uint32_t uid, gid, pid, pad; };
struct attr { uint64_t ino, size, blocks, t[3]; uint32_t tn[3], mode, nlink, uid, gid, rdev, blksize, flags; };
static void reply(int fd, uint64_t uniq, int err, const void *body, uint32_t n)
{
    static char b[512]; struct { uint32_t len; int32_t err; uint64_t uniq; } h;
    h.len = 16 + n; h.err = err; h.uniq = uniq;
    memcpy(b, &h, 16); if (n) memcpy(b + 16, body, n);
    if (write(fd, b, h.len) < 0) { }
}
static void fill(struct attr *a, uint64_t node)
{
    memset(a, 0, sizeof *a); a->ino = node; a->mode = node == 1 ? 040755 : 0100644; a->nlink = node == 1 ? 2 : 1; a->blksize = 4096;
}
/* Answer the request at `h`, of a file system with the writeback cache that has
 * a root and one file, which is made and not found by name. */
static void answer(int fd, const struct in *h)
{
    struct { uint64_t node, gen, ev, av; uint32_t en, an; struct attr a; uint64_t fh; uint32_t fl, pad; } e;
    struct { uint64_t valid; uint32_t vn, pad; struct attr a; } a;
    uint32_t w[16];

    memset(&e, 0, sizeof e); memset(&a, 0, sizeof a); memset(w, 0, sizeof w);
    switch (h->op) {
    case INIT: w[0] = 7; w[1] = 34; w[3] = 1u << 16; w[5] = 4096; reply(fd, h->uniq, 0, w, 64); break;
    case GETATTR: case SETATTR: fill(&a.a, h->node); reply(fd, h->uniq, 0, &a, sizeof a); break;
    case CREATE: e.node = 2; fill(&e.a, 2); reply(fd, h->uniq, 0, &e, sizeof e); break;
    case LOOKUP: reply(fd, h->uniq, -ENOENT, 0, 0); break;
    case OPEN: case OPENDIR: reply(fd, h->uniq, 0, w, 16); break;
    case WRITE: w[0] = *(const uint32_t *)((const char *)(h + 1) + 16); reply(fd, h->uniq, 0, w, 8); break;
    case RELEASE: case RELEASEDIR: case FSYNC: case FLUSH: case SYNCFS: case DESTROY: reply(fd, h->uniq, 0, 0, 0); break;
    case FORGET: case BATCH_FORGET: case INTERRUPT: break;
    default: reply(fd, h->uniq, -ENOSYS, 0, 0); break;
    }
}
static void serve(int fd)
{
    static char b[70000]; static struct { struct in h; char rest[64]; } kept[64]; int n = 0, i, got;
    struct pollfd p; struct in *h = (void *)b;
    p.fd = fd; p.events = POLLIN;
    for (;;) {
        if (!sh->hold && n) { for (i = 0; i < n; i++) answer(fd, &kept[i].h); n = 0; sh->held = 0; }
        if (poll(&p, 1, 5) <= 0) continue;
        got = read(fd, b, sizeof b);
        if (got < 0) { if (errno == ENODEV) _exit(0); continue; }
        if (h->op == (uint32_t)sh->hold && n < 64) { memcpy(&kept[n++], b, sizeof kept[0]); sh->held = n; continue; }
        answer(fd, h);
    }
}
/* Mount a FUSE file system at `at`, on `dev` when that is not NULL. */
static void fuse_on(const char *dev, const char *at)
{
    char o[128]; int fd = open("/dev/fuse", O_RDWR | O_CLOEXEC);
    if (fd < 0) die("/dev/fuse");
    sh->hold = sh->held = 0;
    snprintf(o, sizeof o, "fd=%d,rootmode=40000,user_id=0,group_id=0%s", fd, dev ? ",blksize=4096" : "");
    if (mount(dev ? dev : "fuse", at, dev ? "fuseblk" : "fuse", 0, o)) die("mount fuse");
    if (!fork()) serve(fd);
    close(fd);
    { struct stat st; if (stat(at, &st)) die("stat fuse"); }
}
static void held(void) { int i; for (i = 0; i < 400 && !sh->held; i++) nap(5); if (!sh->held) printf("  nothing was asked of the server\n"); nap(100); }

/* umount2 in a process of its own; its answer and time go to `out`. The answer
 * comes by `sh`, since the exit closes the program's files, which may wait for
 * a server too. */
static int un(const char *at, int flag, char *out)
{
    double t = now(); int nr = sh->umounts, i, rc; pid_t p = fork();
    if (!p) { rc = umount2(at, flag) ? errno : 0; if (sh->umounts == nr) { sh->rc = rc; sh->umounts = nr + 1; } _exit(0); }
    for (i = 0; i < 1200 && sh->umounts == nr; i++) nap(5);
    if (sh->umounts == nr) { sh->umounts = nr + 1; sprintf(out, "WAITS"); return -1; }
    rc = sh->rc; sprintf(out, "%s after %.2f s", !rc ? "0" : rc == EBUSY ? "EBUSY" : strerror(rc), now() - t);
    return rc;
}
/* How long after `since` the disk `dev` can be mounted. */
static const char *freed(const char *dev, double since)
{
    static char s[2][64]; static int k; int i; char *o = s[k ^= 1];
    for (i = 0; i < 600; i++) {
        if (!mount(dev, "/m/try", "ext2", 0, 0)) { double t = now(); if (umount("/m/try")) die("umount try"); sprintf(o, "free %.0f ms after its end", (t - since) * 1e3); return o; }
        if (errno != EBUSY) die("mount try");
        nap(5);
    }
    return "NEVER free";
}
/* Leave nothing for the next row, by a change of the mounts too. */
static void clean(void)
{
    static const char *const at[] = {"/m/b", "/m/at", "/m/k", "/m/kb", "/m/f"}; unsigned i;
    sh->hold = 0; nap(50);
    for (i = 0; i < 5; i++) while (!umount2(at[i], MNT_DETACH)) { }
    if (mount("t", "/m/o", "tmpfs", 0, 0) || umount("/m/o")) die("other");
    while (waitpid(-1, 0, WNOHANG) > 0) { }
}
static pid_t p_rename(void)
{
    pid_t p = fork();
    if (!p) { rename("/m/at/a", "/m/f/d/x"); sh->ended = now(); for (;;) pause(); }
    return p;
}
static pid_t p_sync(const char *fs)
{
    pid_t p = fork();
    if (!p) { int fd = fs ? open(fs, O_RDONLY) : -1; if (fs) syncfs(fd); else sync(); sh->ended = now(); if (fd >= 0) close(fd); for (;;) pause(); }
    return p;
}
static void let_go(void) { double t = now(); sh->ended = 0; sh->hold = 0; while (!sh->ended && now() - t < 3) nap(2); if (!sh->ended) printf("  the call did not end\n"); }
static void disk_on(void) { int fd; if (mount("/dev/disk1", "/m/at", "ext2", 0, 0)) die("mount disk1"); fd = open("/m/at/a", O_CREAT | O_WRONLY, 0644); if (fd < 0 || write(fd, "abc", 3) != 3 || close(fd)) die("a"); }

static void rows_program(void)
{
    char a[96], b[96]; pid_t p;

    disk_on(); fuse_on(0, "/m/f"); sh->hold = LOOKUP; p = p_rename(); held();
    un("/m/at", MNT_DETACH, a); let_go();
    printf("ROW a rename, umount -l: %s; %s\n", a, freed("/dev/disk1", sh->ended)); kill(p, 9); clean();

    disk_on(); fuse_on(0, "/m/f"); sh->hold = LOOKUP; p = p_rename(); held();
    un("/m/at", MNT_DETACH, a); { double t = now(); kill(p, 9); waitpid(p, 0, 0); printf("ROW a rename that is killed, umount -l: %s; %s\n", a, freed("/dev/disk1", t)); } clean();

    disk_on(); if (mount("/m/at", "/m/b", 0, MS_BIND, 0)) die("bind");
    fuse_on(0, "/m/f"); sh->hold = LOOKUP; p = p_rename(); held();
    un("/m/at", MNT_DETACH, a); un("/m/b", 0, b); let_go();
    printf("ROW a rename, umount -l, and umount of the bind: %s, %s; %s\n", a, b, freed("/dev/disk1", sh->ended)); kill(p, 9); clean();
}
static void rows_flusher(void)
{
    char a[96]; int fd;

    disk_on(); if ((fd = open("/m/at/a", O_WRONLY)) < 0 || write(fd, "xyz", 3) != 3) die("open a");
    un("/m/at", MNT_DETACH, a); nap(600); { double t = now(); close(fd); printf("ROW a file, closed with the flusher on the disk: %s, close took %.2f s; %s\n", a, now() - t, freed("/dev/disk1", t)); } clean();
}
static void rows_mark(void)
{
    char a[96]; pid_t p, q; int st;

    disk_on(); fuse_on(0, "/m/f"); sh->hold = LOOKUP; p = p_rename(); held();
    if (!(q = fork())) _exit(umount2("/m/at", MNT_DETACH) ? errno : 0);
    nap(1300); let_go(); waitpid(q, &st, 0); sprintf(a, "%d", WEXITSTATUS(st));
    printf("ROW a rename that ends as the unmount gives up: %s; %s\n", a, freed("/dev/disk1", sh->ended)); kill(p, 9); clean();
}
static void rows_sync(void)
{
    char a[96], b[96], c[96]; pid_t p, q; int fd, i;

    fuse_on("/dev/disk2", "/m/k"); sh->hold = SYNCFS; p = p_sync(0); held();
    un("/m/k", 0, a); let_go(); un("/m/k", 0, b);
    printf("ROW sync, the only mount: %s; once the server has answered %s; %s\n", a, b, freed("/dev/disk2", now())); kill(p, 9); clean();

    fuse_on("/dev/disk2", "/m/k"); if (mount("/m/k", "/m/kb", 0, MS_BIND, 0)) die("bind k");
    sh->hold = SYNCFS; p = p_sync(0); held();
    un("/m/k", 0, a); un("/m/kb", 0, b); un("/m/kb", MNT_DETACH, c); let_go();
    printf("ROW sync, a bind stays: %s; then umount of the bind: %s; umount -l: %s; %s\n", a, b, c, freed("/dev/disk2", sh->ended)); kill(p, 9); clean();

    fuse_on("/dev/disk2", "/m/k"); if (mount("/m/k", "/m/kb", 0, MS_BIND, 0)) die("bind k");
    sh->hold = SYNCFS; p = p_sync(0); held(); sh->hold = LOOKUP; sh->held = 0; q = fork(); if (!q) { access("/m/k/none", 0); _exit(0); } held();
    un("/m/k", 0, a); printf("ROW sync and a look-up, a bind stays: %s\n", a); kill(q, 9); kill(p, 9); clean();

    fuse_on(0, "/m/k"); if (mount("/m/k", "/m/kb", 0, MS_BIND, 0)) die("bind k");
    if ((fd = open("/m/kb/x", O_CREAT | O_WRONLY, 0644)) < 0) die("create x");
    for (i = 0; i < 4; i++) if (write(fd, buf, 4096) != 4096) die("write x");
    sh->hold = WRITE; p = p_sync("/m/kb"); held();
    un("/m/k", 0, a); un("/m/kb", 0, b); let_go(); close(fd); kill(p, 9); waitpid(p, 0, 0); un("/m/kb", 0, c);
    printf("ROW syncfs, a bind with the file open: %s; umount of the bind: %s; at the end %s\n", a, b, c); clean();

    fuse_on("/dev/disk2", "/m/k"); sh->hold = SYNCFS; p = p_sync(0); held();
    sh->ended = 0; un("/m/k", MNT_FORCE, a); for (i = 0; i < 200 && !sh->ended; i++) nap(5);
    printf("ROW sync, umount -f: %s; the sync %s; %s\n", a, sh->ended ? "ended" : "WAITS", freed("/dev/disk2", now())); kill(p, 9); clean();
}
static void cut(void)
{
    char a[96]; int fd, i; pid_t p;

    disk_on(); fuse_on(0, "/m/f");
    if ((fd = open("/m/at/file", O_CREAT | O_WRONLY, 0644)) < 0) die("file");
    for (i = 0; i < 64; i++) { memset(buf, 'a' + i % 26, sizeof buf); if (write(fd, buf, sizeof buf) != sizeof buf) die("write file"); }
    close(fd);
    sh->hold = LOOKUP; p = p_rename(); held(); un("/m/at", MNT_DETACH, a); let_go(); nap(300);
    printf("CUT umount -l: %s\n", a); nap(5000); kill(p, 9);
}
int main(void)
{
    const char *f[] = {"/proc/sys/vm/dirty_writeback_centisecs", "/proc/sys/vm/dirty_expire_centisecs"};
    static const char *const d[] = {"/m", "/m/at", "/m/b", "/m/f", "/m/k", "/m/kb", "/m/o", "/m/try", "/proc", "/dev"};
    unsigned i; int fd;

    setvbuf(stdout, 0, _IOLBF, 0);
    for (i = 0; i < sizeof d / sizeof *d; i++) mkdir(d[i], 0755);
    if (mount("proc", "/proc", "proc", 0, 0) && errno != EBUSY) die("proc");
    if ((fd = open("/proc/cmdline", O_RDONLY)) < 0 || read(fd, line, sizeof line - 1) < 0) die("cmdline");
    close(fd);
    sh = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (sh == MAP_FAILED) die("mmap");
    if (strstr(line, "row=cut")) cut();
    if (strstr(line, "vt=flusher")) for (i = 0; i < 2; i++) if ((fd = open(f[i], O_WRONLY)) < 0 || write(fd, "20\n", 3) != 3 || close(fd)) die(f[i]);
    if (strstr(line, "row=mark")) rows_mark();
    if (strstr(line, "row=program")) rows_program();
    if (strstr(line, "row=flusher")) rows_flusher();
    if (strstr(line, "row=sync")) rows_sync();
    printf("ASLEEP DONE\n"); nap(200); reboot(RB_POWER_OFF); return 1;
}
