/*
 * holds: how often each sync, a removal that writes another volume and the
 * flusher take the big lock. Run as init of a guest whose disk is an empty
 * ext2, whose second is a FAT32, whose third is a KRFFS and whose root is a
 * KRFFS in memory: makes each call 100 times on a dirty file of six volumes, reads the thread's row of debugfs's bkl/calls after each,
 * then the flusher's, prints calls and holds, and powers off.
 */
#define _GNU_SOURCE
#include "../last-places/crew.h"
#include "vol.h"

static char text[1 << 18];
static int calls, failed;

static void read_calls(void)
{
    ssize_t got = pread(calls, text, sizeof(text) - 1, 0);
    text[got > 0 ? got : 0] = 0;
}
static void count(const char *where, const char *name, int nr, int e)
{
    unsigned n, seen = 0, held = 0, c, w, h;
    char kind[16], *at;
    read_calls();
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n"))
        if (sscanf(at, "%15s %u %u %u %u", kind, &n, &c, &w, &h) == 5 && !strcmp(kind, "syscall") && (int)n == nr) { seen = c; held = h; }
    printf("holds: %-11s %-18s %4u calls %4u holds%s%s\n", where, name, seen, held, e ? " " : "", e ? strerror(e) : "");
    failed += e != 0;
}
#define COUNT(name, nr, before, call) do { \
        char l_[32]; int i_, f_ = 0; \
        snprintf(l_, sizeof(l_), "thread %d", (int)syscall(SYS_gettid)); \
        if (write(calls, l_, strlen(l_)) < 0) printf("holds: bkl/calls: %d\n", errno); \
        for (i_ = 0; i_ < 100; i_++) { before; if ((long)(call) < 0) f_ = errno; } \
        count(where, name, nr, f_); \
    } while (0)
static void one(const char *where, const char *dir)
{
    static char b[8192];
    char f[64], g[64];
    int fd;
    snprintf(f, sizeof(f), "%s/f", dir); snprintf(g, sizeof(g), "%s/g", dir);
    fd = open(f, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    COUNT("sync", SYS_sync, pwrite(fd, b, 8192, i_ * 4096), (sync(), 0));
    COUNT("syncfs", SYS_syncfs, pwrite(fd, b, 8192, i_ * 4096), syncfs(fd));
    COUNT("sync_file_range", SYS_sync_file_range, pwrite(fd, b, 8192, i_ * 4096), sync_file_range(fd, 0, 0, 7));
    COUNT("fsync", SYS_fsync, pwrite(fd, b, 8192, i_ * 4096), fsync(fd));
    COUNT("fdatasync", SYS_fdatasync, pwrite(fd, b, 8192, i_ * 4096), fdatasync(fd));
    COUNT("fsync, directory", SYS_fsync, ; , ({ int d = open(dir, O_RDONLY | O_CLOEXEC), r = fsync(d); close(d); r; }));
    close(fd);
    unlink(f);
}
static void put_file(const char *p, int sync_it)
{
    static char b[8192];
    int fd = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    must(p, write(fd, b, sizeof(b)));
    if (sync_it) fsync(fd);
    close(fd);
}
/* The holds of the kernel thread `name`, which has no line while its counts are
 * 0. */
static long kthread_holds(const char *name)
{
    unsigned pid, c, w, h, us, wait;
    char *at, who[32];
    read_calls();
    for (at = strtok(text, "\n"); at; at = strtok(NULL, "\n"))
        if (sscanf(at, "kthread %u %u %u %u %u %u %31s", &pid, &c, &w, &h, &us, &wait, who) == 7 && strstr(who, name)) return h;
    return 0;
}
static void row_all(void)
{
    static const char *dirs[] = {"/e", "/t", "/o", "/t/low", "/t/up", "/t/work", "/g", "/k"};
    const char *where = "ext2";
    struct vol v;
    unsigned i;
    int fd, r;
    long before;
    vol_make(&v, 0, "ext2");
    for (i = 0; i < 8; i++) { if (i == 1) { mkdir("/t", 0755); must("mount tmpfs", mount("t", "/t", "tmpfs", 0, "")); } mkdir(dirs[i], 0755); }
    must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
    must("mount overlay", mount("o", "/o", "overlay", 0, "lowerdir=/t/low,upperdir=/t/up,workdir=/t/work"));
    must("mount debugfs", mount("g", "/g", "debugfs", 0, ""));
    calls = open("/g/bkl/calls", O_RDWR | O_CLOEXEC);
    one("ext2", "/e"); one("tmpfs", "/t"); one("overlay", "/o"); one("krffs, root", "/k");
    mkdir("/f", 0755); must("mount vfat", mount("/dev/disk1", "/f", "vfat", 0, "")); one("fat32", "/f"); must("umount vfat", umount("/f"));
    mkdir("/v", 0755); must("mount krffs", mount("/dev/disk2", "/v", "krffs", 0, "")); one("krffs, disk", "/v"); must("umount krffs", umount("/v"));
    where = "ext2";
    for (r = 0; r < 100; r++) { char p[32]; snprintf(p, sizeof(p), "/l/r%d", r); put_file(p, 0); }
    sync();
    COUNT("unlink, given", SYS_unlink, put_file("/e/given", 0), ({ char p_[32]; snprintf(p_, sizeof(p_), "/l/r%d", i_); unlink(p_); }));
    put("/proc/sys/vm/dirty_expire_centisecs", "10");
    put("/proc/sys/vm/dirty_writeback_centisecs", "10");
    usleep(300000);
    if (write(calls, "all", 3) < 0) {}
    before = kthread_holds("writeback");
    fd = open("/e/f", O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    for (r = 0; r < 40; r++) { must("pwrite", pwrite(fd, text, 65536, r * 65536)); usleep(50000); }
    close(fd);
    printf("holds: flusher  2 s of write-back: %ld holds\n", kthread_holds("writeback") - before);
    must("umount ext2", umount("/e"));
    vol_end(&v);
    close(calls);
}
int main(void)
{
    static const struct row all[] = {{"all", row_all}};
    return crew_main("holds", all, 1);
}
