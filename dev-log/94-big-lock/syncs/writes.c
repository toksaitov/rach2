/*
 * writes: one process changes an ext2, or a volume of the type that fs=TYPE on
 * the kernel's line names, and has it written by each kind of call in turn, sync, syncfs, sync_file_range, fsync and fdatasync, a removal from
 * another volume, the flusher, sync with mapped pages, and an unmount, for a
 * comparison of the disk's requests on two kernels. Prints how many writes the
 * disk had been given at the end of each. Run as init by order.sh.
 */
#define _GNU_SOURCE
#include "../last-places/crew.h"
#include "vol.h"

static char data[200000];
static char type[16] = "ext2";
static long disk_writes(void)
{
    char b[8192], *w;
    long n = -1;
    slurp("/proc/diskstats", b, sizeof(b));
    if ((w = strstr(b, " disk0 "))) sscanf(w, " disk0 %*d %*d %*d %*d %ld", &n);
    return n;
}
static void mark(const char *what) { printf("writes: phase %s %ld\n", what, disk_writes()); }
static void rest(int ms) { usleep(ms * 1000); }

/* Files written, cut, renamed, removed and made in four directories. */
static void changes(int r)
{
    char p[64], q[64];
    int i, fd;
    for (i = 0; i < 4; i++) { snprintf(p, sizeof(p), "/e/d%d", i); mkdir(p, 0755); }
    for (i = 0; i < 16; i++) {
        snprintf(p, sizeof(p), "/e/d%d/f%d", i % 4, i);
        must("open", fd = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0644));
        must("pwrite", pwrite(fd, data, 2500 * (i + 1), r * 5003));
        if (i % 3 == 0) must("ftruncate", ftruncate(fd, 30000 + r * 1000));
        if (i % 4 == 1 && type[0] == 'e') must("fchmod", fchmod(fd, 0600 + r % 8));
        close(fd);
        snprintf(q, sizeof(q), "/e/d%d/g%d", (i + 1) % 4, i);
        if (i % 5 == r % 5) must("rename", rename(p, q));
        if (i % 7 == r % 7) unlink(q);
    }
}
static void row_all(void)
{
    struct vol v;
    char *m, cmd[1024], *w;
    int r, fd, d;
    slurp("/proc/cmdline", cmd, sizeof(cmd));
    if ((w = strstr(cmd, "fs="))) sscanf(w + 3, "%15s", type);
    memset(data, 'w', sizeof(data));
    put("/proc/sys/vm/dirty_writeback_centisecs", "0");
    vol_make(&v, 0, type);
    mkdir("/e", 0755);
    must("mount", mount("/dev/disk0", "/e", type, 0, ""));
    must("open", d = open("/e", O_RDONLY | O_CLOEXEC));
    changes(0); mark("start");
    for (r = 1; r < 7; r++) { changes(r); sync(); }
    mark("sync");
    for (r = 7; r < 13; r++) { changes(r); must("syncfs", syncfs(d)); }
    mark("syncfs");
    must("open", fd = open("/e/range", O_CREAT | O_RDWR | O_CLOEXEC, 0644));
    for (r = 0; r < 8; r++) {
        changes(13 + r);
        must("pwrite", pwrite(fd, data, 60000, r * 30000));
        must("sync_file_range", sync_file_range(fd, r * 30000, 20000, r & 1 ? 7 : 2));
    }
    mark("sync_file_range");
    for (r = 0; r < 8; r++) { must("pwrite", pwrite(fd, data, 60000, r * 20000)); must("fsync", r & 1 ? fsync(fd) : fdatasync(fd)); }
    must("fsync of a directory", fsync(d));
    mark("fsync");
    for (r = 0; r < 12; r++) { char p[32]; snprintf(p, sizeof(p), "/l/r%d", r); int g = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0644); must("write", write(g, data, 9000)); close(g); }
    must("fsync of the other volume", ({ int l = open("/l", O_RDONLY | O_CLOEXEC), e = syncfs(l); close(l); e; }));
    for (r = 0; r < 12; r++) { char p[32]; changes(21 + r); snprintf(p, sizeof(p), "/l/r%d", r); must("unlink", unlink(p)); }
    mark("removal");
    put("/proc/sys/vm/dirty_expire_centisecs", "10");
    for (r = 0; r < 6; r++) {
        changes(33 + r); rest(150);
        put("/proc/sys/vm/dirty_writeback_centisecs", "20"); rest(900);
        put("/proc/sys/vm/dirty_writeback_centisecs", "0"); rest(100);
    }
    mark("flusher");
    if (type[0] == 'e') { /* no other type maps a file shared */
        must("ftruncate", ftruncate(fd, 262144));
        must("mmap", (m = mmap(NULL, 262144, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0)) == MAP_FAILED ? -1 : 0);
        for (r = 0; r < 6; r++) {
            int i;
            for (i = r; i < 64; i += 3) memset(m + i * 4096, 'a' + r, 4096);
            if (r % 3 == 0) sync(); else if (r % 3 == 1) must("syncfs", syncfs(d)); else must("sync_file_range", sync_file_range(fd, 0, 0, 7));
        }
        munmap(m, 262144);
        mark("mapped");
    }
    changes(39); close(fd); close(d);
    must("umount", umount("/e"));
    mark("unmount");
    vol_end(&v);
}
int main(void)
{
    static const struct row all[] = {{"all", row_all}};
    return crew_main("writes", all, 1);
}
