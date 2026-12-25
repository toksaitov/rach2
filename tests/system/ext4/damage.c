/*
 * damage.c: the load `damage` of the ext4 suite, which mounts one volume after
 * the other that damage.py broke, each in one place, reads all that is there,
 * works on the files that the broken place belongs to, and reads again on a new
 * mount. No answer of the kernel ends it: each is a line for the host, which
 * knows what must come of each volume.
 */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <unistd.h>

#include "../ext2cut/cut.h"

#define DESK      "/desk"
#define PARTS     15   /* the volumes of a disk */
#define NAMES     4000 /* more names than a directory here ever has */
#define FEW       100  /* a directory of more names gets one line for all */
#define PIECE     65536
#define ROOM      256
#define FILE_MOST (64L << 20) /* no file here is as long */

static FILE *paper;

/** Note the outcome of `what` on `path`: 0, or the error in errno. */
static void outcome(const char *when, const char *path, const char *what, int ok)
{
    fprintf(paper, "%s %s %s %d\n", when, path, what, ok ? 0 : errno);
}

/** The checksum of the names and values of the attributes of `path`, or a line
 * for what cannot be read and 0. */
static unsigned long attributes(const char *when, const char *path)
{
    static char names[PIECE], value[PIECE];
    ssize_t len = llistxattr(path, names, sizeof(names)), n;
    unsigned long crc = 0;
    const char *p;

    if (len < 0) {
        outcome(when, path, "attributes", 0);
        return 0;
    }
    for (p = names; p < names + len; p += strlen(p) + 1) {
        n = lgetxattr(path, p, value, sizeof(value));
        if (n < 0)
            outcome(when, path, p, 0);
        else
            crc = crc32(crc32(crc, p, strlen(p)), value, (unsigned long)n);
    }
    return crc;
}

/** Add a line for the file at `path`: its size and the checksums of its bytes
 * and of its attributes, or what it answers instead. */
static void look_file(const char *when, const char *path, const struct stat *st)
{
    static char buf[PIECE];
    unsigned long crc = 0, more;
    long at = 0;
    ssize_t n = 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);

    if (fd < 0) {
        outcome(when, path, "open", 0);
        return;
    }
    while (at < FILE_MOST && (n = read(fd, buf, sizeof(buf))) > 0) {
        crc = crc32(crc, buf, (unsigned long)n);
        at += n;
    }
    if (n < 0)
        outcome(when, path, "read", 0);
    close(fd);
    more = attributes(when, path);
    if (n >= 0)
        fprintf(paper, "%s %s file %lld,%08lx,%08lx\n", when, path, (long long)st->st_size, crc,
                more);
}

/** Add the lines for the directory at `path` and all below it. */
static void look_dir(const char *when, const char *path, int depth)
{
    char (*names)[ROOM] = malloc(NAMES * ROOM), own[PATH_MAX];
    unsigned long all = 0;
    int count = 0, lost = 0, i;
    struct dirent *e;
    struct stat st;
    DIR *d = opendir(path);

    require(names != NULL, "memory for the names");
    if (d == NULL) {
        outcome(when, path, "list", 0);
        free(names);
        return;
    }
    while (errno = 0, (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
        if (count == NAMES)
            fail("%s has no end", path);
        snprintf(names[count++], ROOM, "%s", e->d_name);
    }
    if (errno != 0)
        outcome(when, path, "list", 0);
    closedir(d);
    for (i = 0; i < count; i++) {
        snprintf(own, sizeof(own), "%s/%s", path, names[i]);
        if (lstat(own, &st) != 0) {
            if (count <= FEW)
                outcome(when, own, "stat", 0);
            lost++;
            continue;
        }
        all += crc32(crc32(0, names[i], strlen(names[i])), &st.st_ino, sizeof(st.st_ino));
        if (count > FEW)
            continue;
        if (S_ISREG(st.st_mode))
            look_file(when, own, &st);
        else if (S_ISDIR(st.st_mode) && depth < 5)
            look_dir(when, own, depth + 1);
    }
    fprintf(paper, "%s %s names %d,%d,%08lx\n", when, path, count, lost, all & 0xFFFFFFFFul);
    free(names);
}

/** Write `len` bytes at `at` to the file at `path`, made when it is missing. */
static void put(const char *path, long at, long len)
{
    static char buf[PIECE];
    int fd = open(path, O_WRONLY | O_CREAT, 0644);
    int ok = fd >= 0;

    memset(buf, 'w', sizeof(buf));
    ok = ok && pwrite(fd, buf, (size_t)len, at < 0 ? lseek(fd, 0, SEEK_END) : at) == len;
    ok = ok && fsync(fd) == 0;
    outcome("work", path, at < 0 ? "append" : "write", ok);
    if (fd >= 0)
        close(fd);
}

/** Change and then remove the files that a row of damage.py may break, and make
 * others, which must not get what the broken ones seem to give back. */
static void work(void)
{
    static const char *const files[] = {VOLUME "/flat", VOLUME "/tree", VOLUME "/attrs"};
    char own[PATH_MAX], value[200];
    struct dirent *e;
    DIR *d;
    int fd, i, bad = 0;

    memset(value, 'v', sizeof(value));
    for (i = 0; i < 3; i++) {
        put(files[i], -1, 3000);
        put(files[i], 5000, 3000);
        fd = open(files[i], O_RDWR);
        outcome("work", files[i], "punch",
                fd >= 0 &&
                    fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 9000, 40000) == 0);
        outcome("work", files[i], "cut", fd >= 0 && ftruncate(fd, 20000) == 0);
        if (fd >= 0)
            close(fd);
        outcome("work", files[i], "give",
                setxattr(files[i], "user.new", value, sizeof(value), 0) == 0);
    }
    outcome("work", files[2], "take", removexattr(files[2], "user.small") == 0);
    for (i = 0; i < 20; i++) {
        snprintf(own, sizeof(own), VOLUME "/names/new.%d", i);
        fd = open(own, O_WRONLY | O_CREAT | O_EXCL, 0644);
        bad += fd < 0;
        if (fd >= 0)
            close(fd);
    }
    outcome("work", VOLUME "/names", "make", bad == 0);
    outcome("work", VOLUME "/names", "rename",
            rename(VOLUME "/names/new.3", VOLUME "/names/moved") == 0);
    outcome("work", VOLUME "/new", "mkdir", mkdir(VOLUME "/new", 0755) == 0);
    for (i = 0; i < 10; i++) {
        snprintf(own, sizeof(own), VOLUME "/new/%d", i);
        put(own, 0, 50000);
    }
    for (i = 0; i < 3; i++)
        outcome("work", files[i], "remove", unlink(files[i]) == 0);
    d = opendir(VOLUME "/names");
    for (i = bad = 0; d != NULL && (e = readdir(d)) != NULL && i < 2 * NAMES; i++) {
        snprintf(own, sizeof(own), VOLUME "/names/%s", e->d_name);
        bad += e->d_name[0] != '.' && unlink(own) != 0;
    }
    outcome("work", VOLUME "/names", "empty", d != NULL && bad == 0);
    if (d != NULL)
        closedir(d);
    outcome("work", VOLUME "/names", "rmdir", rmdir(VOLUME "/names") == 0);
    fd = open(VOLUME, O_RDONLY);
    outcome("work", VOLUME, "sync", fd >= 0 && syncfs(fd) == 0);
    if (fd >= 0)
        close(fd);
}

/** Mount the volume at `dev` and read all of it, with `more` work on it too. */
static void examine(const char *when, const char *dev, int more)
{
    struct statvfs sv;
    int rc = mount_volume(dev, MS_NOATIME);

    outcome(when, dev, "mount", rc == 0);
    if (rc != 0)
        return;
    if (statvfs(VOLUME, &sv) == 0)
        fprintf(paper, "%s %s is %s\n", when, dev,
                sv.f_flag & ST_RDONLY ? "read-only" : "writable");
    look_dir(when, VOLUME, 0);
    if (more)
        work();
    outcome(when, dev, "unmount", umount(VOLUME) == 0);
}

/**
 * Examine the `cut.volumes=` volumes, PARTS to a disk from the first disk on,
 * and leave the lines in the file `look` of the disk behind theirs. The last
 * volume is left mounted, as every load leaves one.
 */
void damage_load(void)
{
    long v, volumes = opt("cut.volumes=", 1);
    char dev[32];

    snprintf(dev, sizeof(dev), "/dev/disk%ld", (volumes + PARTS - 1) / PARTS);
    require(mkdir(DESK, 0700) == 0 && mount(dev, DESK, "ext2", 0, NULL) == 0,
            "mount the disk of the look's lines");
    paper = fopen(DESK "/look", "w");
    require(paper != NULL, DESK "/look");
    for (v = 0; v < volumes; v++) {
        snprintf(dev, sizeof(dev), "/dev/disk%ldp%ld", v / PARTS, v % PARTS + 1);
        fprintf(paper, "volume %ld\n", v);
        say("ext2cut: volume %ld\n", v);
        examine("first", dev, 1);
        examine("second", dev, 0);
    }
    say("ext2cut: volume end\n");
    fprintf(paper, "end\n");
    require(fclose(paper) == 0 && umount(DESK) == 0, "the look's lines");
    require(mount("none", VOLUME, "tmpfs", 0, NULL) == 0, "something to unmount");
}
