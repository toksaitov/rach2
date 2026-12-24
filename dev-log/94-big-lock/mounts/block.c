/* block.c: process 1 of a guest: does umount2(MNT_DETACH), or umount, of a disk
 * answer while a program is asleep for good in a call that names something on
 * the disk: an open of a FIFO, a connect to a full socket, a look-up below a
 * FUSE mount on the disk whose server never answers, and a rename, a link and a
 * bind mount from the disk into that FUSE mount. A row gives the answer, its
 * time and what a sleeper's end gives; "WAITS" is no answer in 3 s. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static const char *disk;
static int fuse = -1;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void nap(int ms) { poll(0, 0, ms); }
static void die(const char *w) { printf("FAIL %s: %s\n", w, strerror(errno)); sleep(1); reboot(RB_POWER_OFF); _exit(1); }
struct in { uint32_t len, op; uint64_t uniq, node; uint32_t uid, gid, pid, pad; };
/* Mount a FUSE file system at /m/at/f whose server answers INIT and nothing else, and the attributes of the root. */
static const char *fuse_at;
static void fuse_on(const char *at)
{
    char o[128], b[70000]; int n; struct in *h = (void *)b;
    fuse_at = at; if (mkdir(at, 0755) && errno != EEXIST) die("mkdir f");
    if ((fuse = open("/dev/fuse", O_RDWR)) < 0) die("fuse");
    snprintf(o, sizeof o, "fd=%d,rootmode=40000,user_id=0,group_id=0", fuse);
    if (mount("fuse", at, "fuse", 0, o)) die("mount fuse");
    n = read(fuse, b, sizeof b); if (n < 40 || h->op != 26) die("init");
    { struct { uint32_t len; int32_t err; uint64_t uniq; uint32_t w[16]; } a; memset(&a, 0, sizeof a); a.len = 16 + 64; a.uniq = h->uniq; a.w[0] = 7; a.w[1] = 31; a.w[5] = 65536; if (write(fuse, &a, a.len) != (int)a.len) die("init answer"); }
}
static void sleeper(int what)
{
    struct sockaddr_un u; int s, i;
    switch (what) {
    case 0: open("/m/at/fifo", O_RDONLY); break;
    case 1: memset(&u, 0, sizeof u); u.sun_family = AF_UNIX; strcpy(u.sun_path, "/m/at/s"); for (i = 0; i < 40; i++) { s = socket(AF_UNIX, SOCK_STREAM, 0); connect(s, (void *)&u, sizeof u); } break;
    case 2: access("/m/at/f/x", 0); break;
    case 3: rename("/m/at/a", "/m/at/f/x"); break;
    case 4: link("/m/at/a", "/m/at/f/x"); break;
    case 5: mount("/m/at/a", "/m/at/f/x", 0, MS_BIND, 0); break;
    case 6: nap(100000); break;
    case 7: rename("/m/at/a", "/m/f/x"); break;
    case 8: nap(100000); break;
    }
    _exit(errno);
}
static const char *const names[] = {"open of a FIFO", "connect to a full socket", "look-up in FUSE", "rename into FUSE", "link into FUSE", "bind onto FUSE", "nobody", "rename into FUSE elsewhere", "a FUSE mount detached before"};
static void row(int what, int flag)
{
    pid_t p, q; int st = 0, i, s = -1; double t; struct sockaddr_un u;
    if (mount(disk, "/m/at", "ext2", 0, 0)) die("mount");
    unlink("/m/at/fifo"); unlink("/m/at/s"); rmdir("/m/at/f"); 
    if (what == 0) mkfifo("/m/at/fifo", 0644);
    if (what == 1) { memset(&u, 0, sizeof u); u.sun_family = AF_UNIX; strcpy(u.sun_path, "/m/at/s"); s = socket(AF_UNIX, SOCK_STREAM, 0); if (bind(s, (void *)&u, sizeof u) || listen(s, 1)) die("listen"); }
    i = open("/m/at/a", O_CREAT | O_WRONLY, 0644); write(i, "abc", 3); close(i);
    if (what >= 2 && what <= 5 || what == 8) fuse_on("/m/at/f");
    if (what == 7) fuse_on("/m/f");
    if (what == 8) { double u = now(); if (!(q = fork())) _exit(umount2("/m/at/f", MNT_DETACH) ? errno : 0); for (i = 0; i < 300 && waitpid(q, &st, WNOHANG) != q; i++) nap(10); printf("  the FUSE mount was detached after %.2f s%s\n", now() - u, i == 300 ? ": it WAITS" : ""); st = 0; }
    if (!(p = fork())) sleeper(what);
    nap(400);
    if (waitpid(p, &st, WNOHANG) == p) { printf("ROW %s: the sleeper did not sleep: %s\n", names[what], strerror(WEXITSTATUS(st))); p = 0; }
    t = now();
    if (!(q = fork())) _exit(umount2("/m/at", flag) ? errno : 0);
    for (i = 0; i < 300 && waitpid(q, &st, WNOHANG) != q; i++) nap(10);
    if (i < 300) printf("ROW %s, %s: %s after %.2f s\n", names[what], flag ? "umount -l" : "umount", WEXITSTATUS(st) ? strerror(WEXITSTATUS(st)) : "0", now() - t);
    else printf("ROW %s, %s: WAITS\n", names[what], flag ? "umount -l" : "umount");
    if (p) { kill(p, 9); waitpid(p, 0, 0); }
    if (i == 300) { t = now(); for (i = 0; i < 300 && waitpid(q, &st, WNOHANG) != q; i++) nap(10); printf("  and %s once the sleeper is killed\n", i == 300 ? "still waits" : WEXITSTATUS(st) ? strerror(WEXITSTATUS(st)) : "0"); }
    if (s >= 0) close(s);
    if (fuse >= 0) { umount2(fuse_at, MNT_DETACH); close(fuse); fuse = -1; }
    nap(100);
    if (mount(disk, "/m/at", "ext2", 0, 0) == 0) { umount("/m/at"); return; }
    printf("  the disk is not free 0.1 s after the sleeper's end\n");
    for (i = 0; i < 5; i++) if (umount2("/m/at", MNT_DETACH)) break;
    mkdir("/m/o", 0755); if (mount("t", "/m/o", "tmpfs", 0, 0) || umount("/m/o")) die("other");
    for (i = 0; i < 40; i++) { if (mount(disk, "/m/at", "ext2", 0, 0) == 0) { umount("/m/at"); break; } nap(50); }
    printf("  the disk was free %d ms after an unmount elsewhere\n", i * 50);
}
int main(void)
{
    int i;
    setvbuf(stdout, 0, _IOLBF, 0);
    mkdir("/m", 0755), mkdir("/m/at", 0755), mkdir("/proc", 0755), mkdir("/dev", 0755);
    mount("proc", "/proc", "proc", 0, 0);
    disk = access("/dev/disk1", 0) ? "/dev/vdb" : "/dev/disk1";
    if (access(disk, 0)) mount("dev", "/dev", "devtmpfs", 0, 0);
    for (i = 8; i >= 0; i--) row(i, MNT_DETACH);
    row(0, 0); row(2, 0); row(3, 0); row(7, 0); row(8, 0);
    printf("BLOCK DONE\n"); sync(); reboot(RB_POWER_OFF); return 1;
}
