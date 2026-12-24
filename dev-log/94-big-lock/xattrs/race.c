/*
 * race: forced races of the calls on extended attributes and file handles
 * without the big lock, on tmpfs, ext2, an overlay on each and a device of /dev.
 * raceoff.py makes the kernel on which each protection can be left out.
 */
#define _GNU_SOURCE
#include "../last-places/crew.h"
#include <sys/fsuid.h>
#include <sys/xattr.h>

#ifdef __i386__
#define NR_SETRESUID SYS_setresuid32
#else
#define NR_SETRESUID SYS_setresuid
#endif
#define ACCESS "system.posix_acl_access"
struct handle { unsigned bytes; int type; unsigned char f[128]; };
static const char *file;
static volatile int stop;
static struct handle keep;
static ino_t want_ino;

static void must(const char *what, long rc) { if (rc < 0) bad(what, rc, 0); }
static void touch(const char *p)
{
    int fd = open(p, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    if (fd < 0) bad("open", 0, 0);
    close(fd);
}
/* A value of one letter whose length the letter gives. */
static int len_of(int c) { return c == 'a' ? 40 : c == 'b' ? 700 : 1500; }
static void check(const char *b, int n, long r)
{
    int i;
    if (n <= 0 || b[0] < 'a' || b[0] > 'c' || len_of(b[0]) != n) { bad("a value's length", n, b[0]); return; }
    for (i = 1; i < n; i++) if (b[i] != b[0]) { bad("a torn value", b[i], r); return; }
}

/* Two threads change a value and two read it and the list. */
static void values(int id)
{
    char b[2048], l[512];
    int i, r, n, c;
    for (r = 0; r < rounds * 8; r++) {
        if (r % 64 == 0) meet(THREADS, r / 64);
        if (id < 2) {
            c = 'a' + (r + id) % 3;
            memset(b, c, sizeof(b));
            must("setxattr", setxattr(file, "user.v", b, len_of(c), 0));
            if (id == 1 && r % 4 == 0) setxattr(file, "user.w", b, 8, 0);
            if (id == 1 && r % 4 == 2) removexattr(file, "user.w");
        } else {
            n = getxattr(file, "user.v", b, sizeof(b));
            if (n < 0) bad("getxattr", n, r); else check(b, n, r);
            n = listxattr(file, l, sizeof(l));
            if (n < 0) bad("listxattr", n, r);
            for (i = 0; i < n; i += strlen(l + i) + 1)
                if (strcmp(l + i, "user.v") && strcmp(l + i, "user.w")) { bad("a name in the list", l[i], r); break; }
        }
    }
}
static void row_get(void)
{
    file = "/tmp/get"; touch(file);
    must("the first value", setxattr(file, "user.v", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 40, 0));
    crew(values);
    unlink(file);
}
static void row_disk(void)
{
    mkdir("/e", 0755);
    must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
    file = "/e/get"; touch(file);
    must("the first value", setxattr(file, "user.v", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", 40, 0));
    crew(values);
    unlink(file);
    must("umount ext2", umount("/e"));
}

/* The only attribute of a file, whose block goes when it is removed and is
 * soon the block of another file's, since the disk has three free blocks. */
static void blocks(int id)
{
    const char *p = id ? "/e/other" : file;
    char b[2048];
    int r, n;
    for (r = 0; id < 2 && r < rounds; r++) {
        memset(b, 'b' + id, sizeof(b));
        if (setxattr(p, "user.v", b, len_of(b[0]), 0) != 0) { if (errno != ENOSPC) bad("setxattr of a block", id, r); continue; }
        spin(2000);
        must("removexattr", removexattr(p, "user.v"));
    }
    if (id < 2) __sync_fetch_and_add(&sh->at[0], 1);
    while (sh->at[0] < 2) {
        n = getxattr(file, "user.v", b, sizeof(b));
        if (n < 0 && errno != ENODATA) bad("getxattr of a block", n, 0);
        if (n >= 0) check(b, n, 0);
        if (n >= 0 && b[0] != 'b') bad("another file's attribute", b[0], n);
    }
}
static void row_block(void)
{
    static char fill[1 << 18];
    long size = 0, n;
    int fd;
    mkdir("/e", 0755);
    must("mount ext2", mount("/dev/disk0", "/e", "ext2", 0, ""));
    file = "/e/block"; touch(file); touch("/e/other");
    fd = open("/e/fill", O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    while ((n = write(fd, fill, sizeof(fill))) > 0) size += n;
    must("ftruncate", ftruncate(fd, size - 3 * 4096));
    must("fsync", fsync(fd));
    crew(blocks);
    close(fd);
    unlink(file); unlink("/e/other"); unlink("/e/fill");
    must("umount ext2", umount("/e"));
}

/* An ACL of the owner, `users` named users, the group, the mask and others. */
static int acl_make(char *b, int users)
{
    struct { uint16_t tag, perm; uint32_t id; } e;
    int n = 4, i;
    memcpy(b, "\2\0\0\0", 4);
#define ENTRY(t, p, w) (e.tag = (t), e.perm = (p), e.id = (w), memcpy(b + n, &e, 8), n += 8)
    ENTRY(1, 6, -1);
    for (i = 0; i < users; i++) ENTRY(2, 4, 100 + i);
    ENTRY(4, 4, -1); ENTRY(16, 4, -1); ENTRY(32, 0, -1);
    return n;
}
static void acls(int id)
{
    char a[2][600], b[700];
    int n[2], r, got;
    n[0] = acl_make(a[0], 1); n[1] = acl_make(a[1], 60);
    for (r = 0; r < rounds * 8; r++) {
        if (r % 64 == 0) meet(THREADS, r / 64);
        if (id < 2) {
            must("setxattr of an ACL", setxattr(file, ACCESS, a[(r + id) & 1], n[(r + id) & 1], 0));
        } else {
            got = getxattr(file, ACCESS, b, sizeof(b));
            if (!((got == n[0] && !memcmp(b, a[0], got)) || (got == n[1] && !memcmp(b, a[1], got)))) bad("an ACL", got, r);
        }
    }
}
static void row_acl(void)
{
    char a[600];
    file = "/tmp/acl"; touch(file);
    must("the first ACL", setxattr(file, ACCESS, a, acl_make(a, 1), 0));
    crew(acls);
    unlink(file);
}

/* The length of a list through an overlay, while names come and go. */
static void lists(int id)
{
    char name[64];
    int r, n;
    for (r = 0; r < rounds * 8; r++) {
        if (r % 64 == 0) meet(THREADS, r / 64);
        if (id == 0) {
            snprintf(name, sizeof(name), "user.a_long_name_%d", r / 2 % 3);
            if (r & 1) removexattr(file, name); else must("setxattr on the overlay", setxattr(file, name, "x", 1, 0));
        } else {
            n = listxattr(file, NULL, 0);
            if (n < 0) bad("listxattr of the overlay", n, r);
        }
    }
}
static void overlay_on(const char *at)
{
    char o[200], p[64];
    static const char *d[] = {"low", "up", "work", "low/d", "low/m"};
    unsigned i;
    for (i = 0; i < 5; i++) { snprintf(p, sizeof(p), "%s/%s", at, d[i]); mkdir(p, 0755); }
    snprintf(p, sizeof(p), "%s/low/f", at); touch(p);
    snprintf(p, sizeof(p), "%s/low/d/g", at); touch(p);
    mkdir("/o", 0755);
    snprintf(o, sizeof(o), "lowerdir=%s/low,upperdir=%s/up,workdir=%s/work", at, at, at);
    must("mount overlay", mount("o", "/o", "overlay", 0, o));
}
static void row_list(void)
{
    mkdir("/tmp/l", 0755);
    must("mount tmpfs", mount("l", "/tmp/l", "tmpfs", 0, ""));
    overlay_on("/tmp/l");
    file = "/o/f";
    must("a first name", setxattr(file, "user.v", "x", 1, 0));
    crew(lists);
    must("umount the overlay", umount("/o"));
    must("umount tmpfs", umount("/tmp/l"));
}
/* The overlay's own attributes on a tmpfs: a directory made over a whiteout,
 * and one with whiteouts removed. */
static void row_opaque(void)
{
    int r;
    mkdir("/tmp/l", 0755);
    must("mount tmpfs", mount("l", "/tmp/l", "tmpfs", 0, ""));
    overlay_on("/tmp/l");
    for (r = 0; r < rounds / 20 + 1; r++) {
        unlink("/o/d/g");
        rmdir("/o/d");
        must("mkdir over a whiteout", mkdir("/o/d", 0755));
        touch("/o/d/h");
        must("unlink", unlink("/o/d/h"));
        must("rmdir", rmdir("/o/d"));
        must("mkdir again", mkdir("/o/d", 0755));
    }
    must("umount the overlay", umount("/o"));
    must("umount tmpfs", umount("/tmp/l"));
}

/* A device's owner sets its ACL while root takes the device back. */
#define DEVICE "/dev/zero"
static void owner(int id)
{
    char a[600], b[600];
    int n = acl_make(a, 2), r, got, had;
    if (id > 1) return;
    if (id == 1) syscall(NR_SETRESUID, 1000, 1000, 1000);
    for (r = 0; r < rounds * 4; r++) {
        if (id == 0) {
            must("chown to the user", chown(DEVICE, 1000, 0));
            meet(2, 3 * r); meet(2, 3 * r + 1);
            spin(r * 37 % 6000);
            must("chown back", chown(DEVICE, 0, 0));
            had = getxattr(DEVICE, ACCESS, b, sizeof(b));
            meet(2, 3 * r + 2);
            got = getxattr(DEVICE, ACCESS, b, sizeof(b));
            if (had < 0 && got >= 0) bad("an ACL by one who no longer owns the device", got, r);
            removexattr(DEVICE, ACCESS);
        } else {
            meet(2, 3 * r); meet(2, 3 * r + 1);
            setxattr(DEVICE, ACCESS, a, n, 0);
            meet(2, 3 * r + 2);
        }
    }
}
static void row_owner(void) { crew(owner); must("chmod", chmod(DEVICE, 0666)); }

/* A change by a name that is renamed away: none after the rename's end. */
static int count_at(const char *p)
{
    int v = -1;
    getxattr(p, "user.n", &v, sizeof(v));
    return v;
}
static void names(int id)
{
    int r, v, w;
    if (id > 1) return;
    for (r = 0; r < rounds * 4; r++) {
        if (id == 0) { touch("/tmp/x"); v = -1; must("a count", setxattr("/tmp/x", "user.n", &v, 4, 0)); }
        meet(2, 2 * r);
        if (id == 0) {
            spin(r * 41 % 5000);
            must("rename", rename("/tmp/x", "/tmp/y"));
            v = count_at("/tmp/y"); spin(9000); w = count_at("/tmp/y");
            if (v != w) bad("a change by the old name", v, w);
        } else {
            setxattr("/tmp/x", "user.n", &r, 4, 0);
        }
        meet(2, 2 * r + 1);
    }
}
static void row_name(void) { crew(names); unlink("/tmp/x"); unlink("/tmp/y"); }

/* A change through a mount that is made read-only: none after that. */
static void readonly(int id)
{
    int r, k, v, w, fd = open("/b/f", O_RDONLY | O_CLOEXEC);
    if (id > 1) { close(fd); return; }
    for (r = 0; r < rounds; r++) {
        meet(2, 2 * r);
        if (id == 0) {
            usleep(r * 370 % 6000);
            if (mount(NULL, "/b", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL) == 0) {
                v = count_at("/b/f"); usleep(8000); w = count_at("/b/f");
                if (v != w) bad("a change of a read-only mount", v, w);
            } else if (errno != EBUSY) bad("remount", 0, r);
        } else {
            for (k = r * 100; k < r * 100 + 3 && fsetxattr(fd, "user.n", &k, 4, 0) == 0; k++) { }
        }
        meet(2, 2 * r + 1);
        if (id == 0) must("remount back", mount(NULL, "/b", NULL, MS_BIND | MS_REMOUNT, NULL));
    }
    close(fd);
}
static void row_readonly(void)
{
    mkdir("/b", 0755); mkdir("/tmp/b", 0755); touch("/tmp/b/f");
    must("bind", mount("/tmp/b", "/b", NULL, MS_BIND, NULL));
    crew(readonly);
    must("umount", umount("/b"));
    unlink("/tmp/b/f");
}

/* Four make one attribute: one does. */
static void makers(int id)
{
    char l[256];
    int r, n, fd = open("/tmp/make", O_RDWR | O_CLOEXEC);
    for (r = 0; r < rounds * 4; r++) {
        meet(THREADS, 3 * r);
        if (fsetxattr(fd, "user.one", "x", 1, XATTR_CREATE) == 0) __sync_fetch_and_add(&sh->at[0], 1);
        else if (errno != EEXIST) bad("XATTR_CREATE", id, r);
        meet(THREADS, 3 * r + 1);
        if (id == 0) {
            n = flistxattr(fd, l, sizeof(l));
            if (sh->at[0] != 1 || n != 9) bad("one attribute made", sh->at[0], n);
            sh->at[0] = 0;
            while (fremovexattr(fd, "user.one") == 0) { }
        }
        meet(THREADS, 3 * r + 2);
    }
    close(fd);
}
static void row_make(void) { touch("/tmp/make"); crew(makers); unlink("/tmp/make"); }

/* The handle of a file whose mount goes while another takes its number. */
static void mounts(int id)
{
    struct handle h;
    int r, m;
    if (id > 1) return;
    if (id == 0) {
        for (r = 0; r < rounds; r++) {
            must("mount tmpfs", mount("m", "/m", "tmpfs", 0, ""));
            touch("/m/f");
            spin(r * 53 % 20000);
            while (umount("/m") != 0) sched_yield();
            must("mount proc", mount("p", "/n", "proc", 0, ""));
            spin(20000);
            must("umount proc", umount("/n"));
        }
        stop = 1;
    } else {
        while (!stop) {
            h.bytes = 128;
            if (name_to_handle_at(AT_FDCWD, "/m/f", (struct file_handle *)&h, &m, 0) != 0 && errno != ENOENT)
                bad("name_to_handle_at", 0, 0);
        }
    }
}
static void row_mount(void) { mkdir("/m", 0755); mkdir("/n", 0755); stop = 0; crew(mounts); }

/* An open by handle in the working directory's mount, which goes. */
static void leavers(int id)
{
    static struct handle h;
    int r, m, fd;
    if (id > 1) return;
    for (r = 0; r < rounds; r++) {
        if (id == 0) {
            must("mount tmpfs", mount("m", "/m", "tmpfs", 0, ""));
            touch("/m/f");
            h.bytes = 128;
            must("a handle", name_to_handle_at(AT_FDCWD, "/m/f", (struct file_handle *)&h, &m, 0));
            must("chdir", chdir("/m"));
        }
        meet(2, 2 * r);
        if (id == 0) {
            spin(r * 53 % 20000);
            must("chdir back", chdir("/"));
            for (m = 0; m < 2000 && umount("/m") != 0; m++) spin(50);
            m = m == 2000;
        } else {
            fd = open_by_handle_at(AT_FDCWD, (struct file_handle *)&h, O_RDONLY);
            if (fd >= 0) close(fd);
            else if (errno != ESTALE) bad("open_by_handle_at", errno, r);
        }
        meet(2, 2 * r + 1);
        if (id == 0 && m) must("umount at last", umount("/m"));
    }
}
static void row_leave(void) { mkdir("/m", 0755); crew(leavers); }

/* An open by handle while its file and another exchange names. */
static void swaps(int id)
{
    struct stat st;
    int r, fd, at;
    if (id > 1) return;
    at = open("/tmp/s", O_RDONLY | O_CLOEXEC);
    for (r = 0; r < rounds * 4; r++) {
        meet(2, r);
        if (id == 0) {
            spin(r * 41 % 20000);
            must("exchange", syscall(SYS_renameat2, AT_FDCWD, "/tmp/s/f", AT_FDCWD, "/tmp/s/g", 2));
        } else {
            fd = open_by_handle_at(at, (struct file_handle *)&keep, O_RDONLY);
            if (fd < 0) bad("the file of a handle is not found", 0, r);
            else if (fstat(fd, &st) != 0 || st.st_ino != want_ino) bad("another file than the handle's", st.st_ino, r);
            close(fd);
        }
    }
    close(at);
}
static void row_swap(void)
{
    struct stat st;
    int m;
    mkdir("/tmp/s", 0755); touch("/tmp/s/f"); touch("/tmp/s/g");
    stat("/tmp/s/f", &st); want_ino = st.st_ino;
    keep.bytes = 128;
    must("a handle", name_to_handle_at(AT_FDCWD, "/tmp/s/f", (struct file_handle *)&keep, &m, 0));
    crew(swaps);
    unlink("/tmp/s/f"); unlink("/tmp/s/g");
}

int main(void)
{
    static const struct row all[] = {
        {"get", row_get}, {"acl", row_acl}, {"list", row_list}, {"opaque", row_opaque},
        {"owner", row_owner}, {"name", row_name}, {"readonly", row_readonly}, {"make", row_make},
        {"mount", row_mount}, {"leave", row_leave}, {"swap", row_swap}, {"disk", row_disk}, {"block", row_block},
    };
    return crew_main("race", all, sizeof(all) / sizeof(all[0]));
}
