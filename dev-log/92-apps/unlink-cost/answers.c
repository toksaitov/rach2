/*
 * answers.c: a root's init that makes each call that changes a name on each of
 * a table of paths, and prints what it answered and what it left, so that two
 * kernels can be compared line by line.
 *
 * The tree is made anew after each call that changed it. Each path is given
 * whole, from the working directory and from a descriptor, by root and by
 * another user. The word on.tmpfs=0 takes the ext2 of the first disk in place
 * of a tmpfs, and answers.quick=1 one way of the three.
 */
#define _GNU_SOURCE
#include "guest.h"
#include <dirent.h>
#include <linux/fs.h>
#include <stdint.h>
#include <sys/ioctl.h>

#define TOP "/mnt/t"

static char longest[256], longer[257];

/* The paths, below the top. */
static const char *const paths[] = {
    "dir/new", "dir/new/", "dir/new/.", "dir/new/..", "dir//new", "dir/./new", "dir/../dir/new",
    "dir/file", "dir/file/", "dir/file/.", "dir/file/x", "dir/empty", "dir/empty/", "dir/empty/.",
    "dir/empty/..", "dir/full", "dir/full/", "dir/full/x", "dir/link", "dir/link/", "dir/link/x",
    "dir/dlink", "dir/dlink/", "dir/dlink/x", "dir/dlink/new", "dir/dlink/../new", "dir/dangling",
    "dir/dangling/", "dir/loop", "dir/loop/", "dir/loop/x", "nowhere/x", "nowhere", "", ".", "..",
    "dir", "dir/", "dir/.", "dir/..", "dir/kept", "dir/mount", "dir/mount/", "dir/mount/x",
    "dir/mount/..", "dir/over", "dir/LONGEST", "dir/LONGER", "LONGER/x", "sticky/new", "sticky/his",
    "sticky/mine", "sticky/hisdir", "sticky/minedir", "noexec/file", "noexec/new", "nowrite/file",
    "nowrite/new", "fixed/file", "fixed/new", "append/file", "append/new", "ro/file", "ro/new",
    "ro/empty", "dir/file2", "dir/fifo",
};

enum {
    MKDIR, RMDIR, UNLINK, REMOVE, LINK_FROM, LINK_TO, SYMLINK, CREATE, CREATE_NEW, MKNOD, RENAME_FROM,
    RENAME_TO, RENAME_DIR_TO, RENAME_NEW, RENAME_SWAP, OPS
};
static const char *const op_names[OPS] = {
    "mkdir", "rmdir", "unlink", "unlink-dir", "link-from", "link-to", "symlink", "create",
    "create-new", "mknod", "rename-from", "rename-to", "rename-dir-to", "rename-new", "rename-swap"};

/** Set the inode flags `flags` of `path`, on a file system that has them. */
static void flag(const char *path, int flags)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

    if (fd >= 0) {
        ioctl(fd, FS_IOC_SETFLAGS, &flags);
        close(fd);
    }
}

/** Make a file `path`. */
static void file(const char *path)
{
    int fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);

    need(path, fd);
    close(fd);
}

/** Make the tree at TOP, which is not there. */
static void plant(void)
{
    static const char *const dirs[] = {"", "/dir", "/dir/empty", "/dir/full", "/dir/mount", "/sticky",
                                       "/sticky/hisdir", "/sticky/minedir", "/noexec", "/nowrite",
                                       "/fixed", "/append", "/ro"};
    static const char *const files[] = {"/dir/file", "/dir/file2", "/dir/full/x", "/dir/kept",
                                        "/dir/over", "/sticky/his", "/sticky/mine", "/noexec/file",
                                        "/nowrite/file", "/fixed/file", "/append/file"};
    char path[256];
    unsigned i;

    for (i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        snprintf(path, sizeof(path), TOP "%s", dirs[i]);
        need(path, mkdir(path, 0755));
    }
    for (i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(path, sizeof(path), TOP "%s", files[i]);
        file(path);
    }
    need("links", symlink("file", TOP "/dir/link") | symlink("full", TOP "/dir/dlink") |
                      symlink("none", TOP "/dir/dangling") | symlink("loop", TOP "/dir/loop") |
                      mkfifo(TOP "/dir/fifo", 0644));
    need("owners", chown(TOP "/sticky/mine", 1000, 1000) | chown(TOP "/sticky/minedir", 1000, 1000) |
                       chmod(TOP "/dir", 0777) | chmod(TOP "/dir/full", 0777) |
                       chmod(TOP "/sticky", 01777) | chmod(TOP "/noexec", 0666) |
                       chmod(TOP "/nowrite", 0555) | chmod(TOP "/fixed", 0777) |
                       chmod(TOP "/append", 0777) | chmod(TOP, 0777));
    need("mounts", mount("tmpfs", TOP "/dir/mount", "tmpfs", 0, NULL) |
                       mount(TOP "/dir/file2", TOP "/dir/over", NULL, MS_BIND, NULL) |
                       mount(TOP "/dir", TOP "/ro", NULL, MS_BIND, NULL) |
                       mount(NULL, TOP "/ro", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL));
    file(TOP "/dir/mount/x");
    flag(TOP "/dir/kept", FS_IMMUTABLE_FL);
    flag(TOP "/fixed", FS_IMMUTABLE_FL);
    flag(TOP "/append", FS_APPEND_FL);
}

/** Remove `name` of the directory `at` and all below it. */
static void fell(int at, const char *name)
{
    int fd;
    DIR *d;
    struct dirent *e;

    if (unlinkat(at, name, 0) == 0) {
        return;
    }
    fd = openat(at, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    d = fd >= 0 ? fdopendir(fd) : NULL;
    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            fell(fd, e->d_name);
        }
    }
    if (d) {
        closedir(d);
    }
    need(name, unlinkat(at, name, AT_REMOVEDIR));
}

/** Clear the flags of the directory `top` and of all below it, whatever the
 * names are now. */
static void unflag(const char *top)
{
    char path[1024];
    struct dirent *e;
    DIR *d;

    flag(top, 0);
    d = opendir(top);
    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") != 0 && strcmp(e->d_name, "..") != 0) {
            snprintf(path, sizeof(path), "%s/%s", top, e->d_name);
            if (e->d_type == DT_DIR) {
                unflag(path);
            } else if (e->d_type == DT_REG) {
                flag(path, 0);
            }
        }
    }
    if (d) {
        closedir(d);
    }
}

/** Remove the tree at TOP. */
static void uproot(void)
{
    static const char *const mounts[] = {"/ro", "/dir/over", "/dir/mount"};
    char path[128];
    unsigned i;

    for (i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), TOP "%s", mounts[i]);
        umount2(path, MNT_DETACH);
    }
    unflag(TOP);
    fell(AT_FDCWD, TOP);
}

static struct entry {
    char text[1100];
} seen[256];
static int nseen;

static int by_text(const void *a, const void *b)
{
    return strcmp(((const struct entry *)a)->text, ((const struct entry *)b)->text);
}

/** Note each name below `top`: its type and mode, its links and its owner. */
static void survey(const char *top)
{
    char path[1024];
    struct stat st;
    struct dirent *e;
    DIR *d = opendir(top);

    while (d && (e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0 || nseen == 256) {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%s", top, e->d_name);
        if (lstat(path, &st) != 0) {
            st.st_mode = 0;
        }
        snprintf(seen[nseen++].text, sizeof(seen[0].text), "%s %o %d %d", path, (unsigned)st.st_mode,
                 (int)st.st_nlink, (int)st.st_uid);
        if (S_ISDIR(st.st_mode)) {
            survey(path);
        }
    }
    if (d) {
        closedir(d);
    }
}

/** A digest of the whole tree. */
static uint32_t digest(void)
{
    uint32_t h = 2166136261u;
    const char *c;
    int i;

    nseen = 0;
    survey(TOP);
    qsort(seen, (size_t)nseen, sizeof(seen[0]), by_text);
    for (i = 0; i < nseen; i++) {
        for (c = seen[i].text; *c; c++) {
            h = (h ^ (unsigned char)*c) * 16777619u;
        }
        h = (h ^ '\n') * 16777619u;
    }
    return h;
}

/** Make the call `op` on `path` relative to `at`: 0 or its errno. */
static int call(int op, int at, const char *path)
{
    int rc = -1, fd;

    switch (op) {
    case MKDIR: rc = mkdirat(at, path, 0755); break;
    case RMDIR: rc = unlinkat(at, path, AT_REMOVEDIR); break;
    case UNLINK: rc = unlinkat(at, path, 0); break;
    case REMOVE: rc = at == AT_FDCWD ? unlink(path) : unlinkat(at, path, 0); break;
    case LINK_FROM: rc = linkat(at, path, AT_FDCWD, TOP "/dir/fresh", 0); break;
    case LINK_TO: rc = linkat(AT_FDCWD, TOP "/dir/file", at, path, 0); break;
    case SYMLINK: rc = symlinkat("text", at, path); break;
    case CREATE:
    case CREATE_NEW:
        fd = openat(at, path,
                    O_CREAT | O_WRONLY | O_NONBLOCK | O_CLOEXEC | (op == CREATE_NEW ? O_EXCL : 0),
                    0644);
        rc = fd < 0 ? -1 : close(fd);
        break;
    case MKNOD: rc = mknodat(at, path, S_IFIFO | 0644, 0); break;
    case RENAME_FROM: rc = renameat(at, path, AT_FDCWD, TOP "/dir/fresh"); break;
    case RENAME_TO: rc = renameat(AT_FDCWD, TOP "/dir/file2", at, path); break;
    case RENAME_DIR_TO: rc = renameat(AT_FDCWD, TOP "/dir/empty", at, path); break;
    case RENAME_NEW:
        rc = (int)syscall(SYS_renameat2, AT_FDCWD, TOP "/dir/file2", at, path, 1);
        break;
    case RENAME_SWAP:
        rc = (int)syscall(SYS_renameat2, AT_FDCWD, TOP "/dir/file2", at, path, 2);
        break;
    }
    return rc < 0 ? errno : 0;
}

int main(void)
{
    static const char *const ways[] = {"whole", "cwd", "fd"};
    int op, way, user, at, rc, nways, lines = 0;
    unsigned i;
    uint32_t was, is;
    char text[1200], path[1300], *c;

    guest_begin();
    nways = guest_word("answers.quick=", 0) ? 1 : 3;
    guest_mount(100000);
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    memset(longest, 'n', 255);
    memset(longer, 'n', 256);
    plant();
    was = digest();
    for (i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
        snprintf(text, sizeof(text), "%s", paths[i]);
        if ((c = strstr(text, "LONGEST")) != NULL) {
            strcpy(c, longest);
        } else if ((c = strstr(text, "LONGER")) != NULL) {
            snprintf(c, 300, "%s%s", longer, paths[i][6] == '/' ? "/x" : "");
        }
        for (op = 0; op < OPS; op++) {
            for (way = 0; way < nways; way++) {
                for (user = 0; user < 2; user++) {
                    need("chdir", chdir(way == 1 ? TOP : "/"));
                    at = way == 2 ? open(TOP, O_RDONLY | O_DIRECTORY | O_CLOEXEC) : AT_FDCWD;
                    snprintf(path, sizeof(path), "%s%s", way == 0 ? TOP "/" : "", text);
                    if (user) {
                        need("another user", setresgid(1000, 1000, 0) | setresuid(1000, 1000, 0));
                    }
                    rc = call(op, at, path);
                    if (user) {
                        need("root again", setresuid(0, 0, 0) | setresgid(0, 0, 0));
                    }
                    if (at >= 0) {
                        close(at);
                    }
                    need("chdir", chdir("/"));
                    is = digest();
                    printf("answer: %s %s %s %s: %s %08x\n", user ? "user" : "root", op_names[op],
                           ways[way], paths[i], rc ? strerror(rc) : "done", (unsigned)is);
                    lines++;
                    if (is != was) {
                        uproot();
                        plant();
                        if (digest() != was) {
                            printf("answers: the tree made again differs\n");
                            guest_end();
                        }
                    }
                }
            }
        }
    }
    printf("answers: %d lines: done\n", lines);
    guest_end();
    return 0;
}
