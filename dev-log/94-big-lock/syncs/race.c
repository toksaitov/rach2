/*
 * race: forced races of sync, syncfs, sync_file_range, a removal's write of
 * another volume and the record of a failed write without the big lock.
 * raceoff.py makes the kernel on which each protection can be left out. Its
 * second disk is a FAT32 of 64 MiB, and its third a KRFFS.
 */
#define _GNU_SOURCE
#include "../last-places/crew.h"
#include "vol.h"

static volatile int stop;
static struct vol vol;

/* A detached tmpfs, which its last descriptor ends with no walk of a path. */
static int detached(void)
{
    int fs = syscall(430, "tmpfs", 1), m;
    must("fsconfig", syscall(431, fs, 6, NULL, NULL, 0));
    must("fsmount", m = syscall(432, fs, 1, 0));
    close(fs);
    return m;
}
static void makers(int id)
{
    int n = 0;
    while (!stop) { int m = detached(), k = n++ % 3 ? -1 : detached(); spin(id * 300); close(m); if (k >= 0) close(k); }
}
static void write_file(const char *p, char c, int n)
{
    static char b[4][65536];
    int fd = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    memset(b[c & 3], c, n);
    if (fd < 0 || write(fd, b[c & 3], n) != n) bad(p, fd, n);
    close(fd);
}

/* Binds of the mount of `fd` that come and go. A new record takes the memory of
 * the one before, so `gap` microseconds without one leave a freed record as it
 * is for who still has its address. */
static void clones(int fd, int gap)
{
    static int n;
    while (!stop) {
        int b = syscall(428, fd, "", 0x1000 | 1 | O_CLOEXEC);
        must("open_tree", b);
        if (gap) usleep(1000 + n++ * 370 % 6000); else spin(200);
        close(b);
        if (gap) usleep(gap); else spin(200);
    }
}
/* 1: sync(2) walks the mounts while an ext2 comes and goes. */
static void syncers(int id)
{
    int r, fd = open("/l", O_RDONLY | O_CLOEXEC);
    for (r = 0; id == 3 && !stop; r++) {
        must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
        usleep(r * 370 % 4000);
        must("umount ext2", umount("/e"));
        usleep(12000);
    }
    for (r = 0; id < 2 && r < rounds * 20; r++) { if (id) must("syncfs", syncfs(fd)); sync(); }
    if (id < 2) stop = 1;
    close(fd);
}
static void row_sync(void)
{
    mkdir("/e", 0755);
    vol_make(&vol, 0, "ext2");
    stop = 0; crew(syncers);
    vol_end(&vol);
}

/* 8: removals from one volume write what was given to another. */
static void givers(int id)
{
    char p[32];
    int r;
    if (id == 3) { makers(id); return; }
    for (r = 0; r < rounds; r++) {
        snprintf(p, sizeof(p), "/l/r%d-%d", id, r % 16);
        if (r % 16 == 0) {
            int k;
            for (k = 0; k < 16; k++) { snprintf(p, sizeof(p), "/l/r%d-%d", id, k); write_file(p, 'a' + id, 8192); }
            snprintf(p, sizeof(p), "/l/r%d-%d", id, 0);
            sync();
        }
        meet(3, r);
        { char g[32]; snprintf(g, sizeof(g), "/e/g%d-%d", id, r % 8); write_file(g, 'b' + id, 8192); }
        must("unlink", unlink(p));
    }
    stop = 1;
}
static void row_given(void)
{
    mkdir("/e", 0755);
    must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
    vol_make(&vol, 0, "ext2");
    stop = 0; crew(givers);
    vol_end(&vol);
    must("umount ext2", umount("/e"));
}

static unsigned long flags_of(int fd)
{
    struct statfs s;
    must("fstatfs", fstatfs(fd, &s));
    return s.f_flags;
}
static volatile int failed_fd, seen_fd;
static volatile long failure;
/* A volume with a dirty file and no room for it. */
static void failing(const char *type, int disk)
{
    vol_make(&vol, disk, type);
    write_file("/l/g", 'g', 4096);
    sync();
    write_file("/l/f", 'x', 65536);
    failed_fd = open("/l", O_RDONLY | O_CLOEXEC);
    vol_fill();
    failure = 0;
}
static void failed(int r)
{
    if (failure != -1) bad("the volume did not fail", failure, r);
    close(failed_fd);
    vol_end(&vol);
}

/* 2: a removal writes a volume that is unmounted meanwhile. */
static void leaving(int id)
{
    int r;
    if (id > 1) return;
    for (r = 0; r < rounds; r++) {
        if (id == 0) must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
        else { write_file("/l/r", 'r', 8192); sync(); }
        meet(2, 3 * r);
        if (id == 0) write_file("/e/g", 'g', 8192);
        meet(2, 3 * r + 1);
        if (id == 0) { spin(r * 71 % 4000); must("umount ext2", umount("/e")); } else must("unlink", unlink("/l/r"));
        meet(2, 3 * r + 2);
    }
}
static void row_leaving(void) { mkdir("/e", 0755); vol_make(&vol, 0, "ext2"); crew(leaving); vol_end(&vol); }

/* 4: a device fails while binds of its volume come and go. */
static void failers(int id)
{
    int r;
    for (r = 0; id < 3 && r < rounds / 2; r++) {
        if (id == 0) { failing("ext2", 0); stop = 0; }
        meet(3, 3 * r);
        if (id == 1) clones(failed_fd, 12000); else if (!id) { spin(r * 97 % 3000); failure = syncfs(failed_fd); stop = 1; }
        meet(3, 3 * r + 1);
        if (id == 0) failed(r);
        meet(3, 3 * r + 2);
    }
}
static void row_record(void) { crew(failers); }

/* 16: a mount remounted writable while its device fails. */
static void remounter(int id)
{
    int r;
    if (id > 1) return;
    for (r = 0; r < rounds / 2; r++) {
        if (id == 0) failing("ext2", 0);
        meet(2, 3 * r);
        if (id == 0) {
            spin(r * 37 % 2000);
            if (mount(NULL, "/l", NULL, MS_REMOUNT, "") != 0 && errno != EROFS && errno != EIO) bad("remount", 0, r);
        } else {
            spin(r * 97 % 3000);
            failure = syncfs(failed_fd);
        }
        meet(2, 3 * r + 1);
        if (id == 0) {
            if (!(flags_of(failed_fd) & 1)) bad("a failed volume is writable after a remount", flags_of(failed_fd), r);
            failed(r);
        }
        meet(2, 3 * r + 2);
    }
}
static void row_remount(void) { crew(remounter); }

/* 32: a mount's own flags change while its device fails. */
struct attr { uint64_t set, clr, prop, ns; };
static void setter(int id)
{
    int r, k;
    if (id > 1) return;
    for (r = 0; r < rounds / 2; r++) {
        if (id == 0) { failing("ext2", 0); stop = 0; }
        meet(2, 3 * r);
        if (id == 0) {
            for (k = 0; !stop || k & 1; k++) {
                struct attr a = {k & 1 ? 0 : 8, k & 1 ? 8 : 0, 0, 0};
                must("mount_setattr", syscall(442, failed_fd, "", 0x1000, &a, sizeof(a)));
                if (!(flags_of(failed_fd) & 8) != (k & 1)) { bad("a mount's flag was lost", k, r); }
            }
        } else {
            spin(r * 97 % 3000);
            failure = syncfs(failed_fd);
            stop = 1;
        }
        meet(2, 3 * r + 1);
        if (id == 0) {
            if (!(flags_of(failed_fd) & 1)) bad("the read-only flag was lost", flags_of(failed_fd), r);
            failed(r);
        }
        meet(2, 3 * r + 2);
    }
}
static void row_word(void) { crew(setter); }

/* 64: a bind takes a slot before its base's while the device's failure is
 * recorded, its walk judged before that began. The kernel of raceoff.py checks
 * the record, since the next fsync, which is asked here, may meet and record the
 * failure again by itself. */
static void binder(int id)
{
    int r, a = -1, b = -1, f = -1, g = -1;
    if (id > 1) return;
    for (r = 0; r < rounds / 2; r++) {
        if (id == 0) {
            a = detached();
            failing("vfat", 1);
            f = open("/l/f", O_RDWR | O_CLOEXEC);
            g = open("/l/g", O_RDONLY | O_CLOEXEC);
            seen_fd = f; stop = 0;
            close(a);
        }
        meet(2, 3 * r);
        if (id == 0) {
            spin(r * 7919 % 300000);
            must("open_tree", b = syscall(428, failed_fd, "", 0x1000 | 1 | O_CLOEXEC));
        } else {
            static char more[65536];
            spin(200000);
            failure = pwrite(seen_fd, more, sizeof(more), 65536) == sizeof(more) && fdatasync(seen_fd) == 0 ? 0 : -1;
            stop = 1;
        }
        meet(2, 3 * r + 1);
        if (id == 0) {
            if (fsync(g) != -1) bad("a failure that the next fsync does not tell of", 0, r);
            close(b); close(f); close(g);
            failed(r);
        }
        meet(2, 3 * r + 2);
    }
}
static void row_bind(void) { crew(binder); }

/* 128 and 256: the syncs of a KRFFS volume and of a file of it and of the
 * root, whose nodes move as files beside them grow. */
static void keepers(int id)
{
    char p[32];
    int r, fd, low;
    snprintf(p, sizeof(p), "/k/f%d", id);
    write_file(p, 'k', 700);
    must("open", fd = open(p, O_RDWR | O_CLOEXEC));
    must("open", low = open("/low", O_CREAT | O_RDWR | O_CLOEXEC, 0644));
    for (r = 0; r < rounds; r++) {
        if (id == 0) sync();
        must("pwrite", pwrite(fd, p, sizeof(p), 700 + r * 40));
        must("fsync", fsync(fd)); must("fdatasync", fdatasync(fd));
        must("sync_file_range", sync_file_range(fd, 0, 0, 7)); must("syncfs", syncfs(fd));
        must("fsync of the root's", fsync(low)); must("syncfs of the root", syncfs(low));
    }
    close(fd); close(low);
    must("unlink", unlink(p));
}
static void row_krffs(void)
{
    mkdir("/k", 0755);
    must("mount krffs", mount("/dev/disk2", "/k", "krffs", 0, ""));
    crew(keepers);
    must("umount krffs", umount("/k"));
}

/* Mapped files made, stored to and removed beside every sync. */
static void mappers(int id)
{
    char p[32];
    int r, fd, i;
    for (r = 0; r < rounds * 2; r++) {
        snprintf(p, sizeof(p), "/e/m%d", id);
        fd = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        must("ftruncate", ftruncate(fd, 65536));
        {
            char *m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), b[4096];
            for (i = 0; i < 16; i++) memset(m + i * 4096, 'a' + (r + i) % 20, 4096);
            if (id == 0) sync();
            if (id == 1) must("syncfs", syncfs(fd));
            if (id == 2) must("sync_file_range", sync_file_range(fd, 4096, 8192, 7));
            munmap(m, 65536);
            if (id == 3) must("fsync", fsync(fd));
            i = r % 16;
            if (pread(fd, b, 4096, i * 4096) != 4096 || b[0] != 'a' + (r + i) % 20 || b[4095] != b[0]) bad("a mapped page", b[0], r);
        }
        close(fd);
        if (r & 1) must("unlink", unlink(p));
    }
}
static void row_mapped(void)
{
    mkdir("/e", 0755);
    must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
    crew(mappers);
    must("umount ext2", umount("/e"));
}

/* A volume written and unmounted beside sync(2): it is there at the next mount. */
static void enders(int id)
{
    int r, fd;
    char c;
    if (id) { while (!stop) sync(); return; }
    for (r = 0; r < rounds / 2; r++) {
        must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
        fd = open("/e/last", O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (r && (pread(fd, &c, 1, 8000) != 1 || c != 'a' + (r - 1) % 20)) bad("what an unmount wrote", c, r);
        close(fd);
        write_file("/e/last", 'a' + r % 20, 9000);
        must("umount ext2", umount("/e"));
    }
    must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, "")); unlink("/e/last"); must("umount ext2", umount("/e"));
    stop = 1;
}
static void row_end(void) { mkdir("/e", 0755); stop = 0; crew(enders); }

int main(void)
{
    static const struct row all[] = {
        {"sync", row_sync}, {"given", row_given}, {"leaving", row_leaving}, {"record", row_record}, {"remount", row_remount},
        {"word", row_word}, {"bind", row_bind}, {"krffs", row_krffs}, {"mapped", row_mapped}, {"end", row_end},
    };
    return crew_main("race", all, sizeof(all) / sizeof(all[0]));
}
