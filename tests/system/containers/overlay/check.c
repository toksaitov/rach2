/* Exercise an overlay mount as process 1, using disposable backing layers. */

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define MAPPED 9000   /* bytes of the lower file that is mapped, in three pages */
#define LISTED 60     /* names that each layer has of the directory `many` */
#define SHARED 20     /* those of them that both have */
#define CLIMBS 200000 /* the opens of `climbs` */

/* openat2's argument, and its rule that a walk stays below its directory. */
struct open_how {
    unsigned long long flags;
    unsigned long long mode;
    unsigned long long resolve;
};

#define BENEATH 0x08
#ifndef SYS_openat2
#define SYS_openat2 437
#endif

/** Report a failed operation and power off the guest. */
static void require(int ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "overlay: fail: %s: %s\n", what, strerror(errno));
        reboot(RB_POWER_OFF);
        _exit(1);
    }
}

/** Put text in a new fixture file. */
static void make_file(const char *name, const char *text)
{
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0640);

    require(fd >= 0, name);
    require(write(fd, text, strlen(text)) == (ssize_t)strlen(text), "write fixture");
    require(close(fd) == 0, "close fixture");
}

/** Read and compare the entire contents of one fixture file. */
static void read_file(const char *name, const char *text)
{
    char buf[32];
    int fd = open(name, O_RDONLY);
    ssize_t n;

    require(fd >= 0, name);
    n = read(fd, buf, sizeof(buf));
    require(n == (ssize_t)strlen(text) && memcmp(buf, text, (size_t)n) == 0, "read fixture");
    require(close(fd) == 0, "close reader");
}

/** Check that an overlay name is absent. */
static void absent(const char *name)
{
    struct stat st;

    require(lstat(name, &st) < 0 && errno == ENOENT, "name hidden");
}

/* The type of the file system on the disk that has the layers, or NULL when
 * they are on tmpfs. */
static const char *disk;

/** Mount the disk with the layers, as ext3 when it has a journal, which ext3
 * alone asks for and ext2 does not write. */
static void mount_disk(void)
{
    disk = "ext3";
    if (mount("/dev/disk0", "/back", disk, 0, NULL) < 0) {
        disk = "ext2";
        require(mount("/dev/disk0", "/back", disk, 0, NULL) == 0, "mount backing disk");
    }
}

/** Mount the writable view with its upper and work on the same file system. */
static void mount_view(void)
{
    const char *paths = "lowerdir=/back/near:/back/far,upperdir=/back/upper,workdir=/back/work";
    const char *user =
        "lowerdir=/back/near:/back/far,upperdir=/back/upper,workdir=/back/work,userxattr";

    require(mount("overlay", "/merged", "overlay", 0, disk ? paths : user) == 0, "mount overlay");
}

/** Copy the check's own program to `name`, which a lower layer then has. */
static void copy_program(const char *name)
{
    static char bytes[16384];
    int from = open("/proc/self/exe", O_RDONLY);
    int to = open(name, O_CREAT | O_EXCL | O_WRONLY, 0755);
    ssize_t n;

    require(from >= 0 && to >= 0, "open program");
    while ((n = read(from, bytes, sizeof(bytes))) > 0) {
        require(write(to, bytes, (size_t)n) == n, "copy program");
    }
    require(n == 0 && close(from) == 0 && close(to) == 0, "close program");
}

/** Make the lower files that `listing` and `mappings` read. */
static void prepare_files(void)
{
    static char bytes[MAPPED];
    char name[40];
    int fd, i;

    require(mkdir("/back/near/many", 0755) == 0 && mkdir("/back/far/many", 0755) == 0,
            "make directory of many names");
    for (i = 0; i < LISTED; i++) {
        snprintf(name, sizeof(name), "/back/near/many/name-%03d", i);
        make_file(name, "");
        snprintf(name, sizeof(name), "/back/far/many/name-%03d", LISTED - SHARED + i);
        make_file(name, "");
    }
    for (i = 0; i < MAPPED; i++) {
        bytes[i] = (char)('a' + i % 23);
    }
    fd = open("/back/far/mapped", O_CREAT | O_EXCL | O_WRONLY, 0644);
    require(fd >= 0 && write(fd, bytes, MAPPED) == MAPPED && close(fd) == 0, "make mapped file");
    copy_program("/back/near/program");
}

/** Make two layers with a conflict and one opaque directory. */
static void prepare(void)
{
    struct stat st;

    require(mkdir("/back", 0755) == 0 && mkdir("/merged", 0755) == 0, "make mount points");
    if (stat("/dev/disk0", &st) == 0) {
        mount_disk();
    } else {
        require(mount("tmpfs", "/back", "tmpfs", 0, "size=8m") == 0, "mount tmpfs backing");
    }
    require(mkdir("/back/near", 0755) == 0 && mkdir("/back/far", 0755) == 0 &&
                mkdir("/back/upper", 0755) == 0 && mkdir("/back/work", 0700) == 0,
            "make layers");
    require(mkdir("/back/near/sub", 0755) == 0 && mkdir("/back/far/sub", 0755) == 0,
            "make merged directory");
    require(mkdir("/back/near/opaque", 0755) == 0 && mkdir("/back/far/opaque", 0755) == 0,
            "make opaque directory");
    require(setxattr("/back/near/opaque", disk ? "trusted.overlay.opaque" : "user.overlay.opaque",
                     "y", 1, 0) == 0,
            "mark opaque");
    make_file("/back/far/opaque/hidden", "hidden");
    make_file("/back/far/sub/value", "far");
    make_file("/back/far/sub/other", "other");
    make_file("/back/near/sub/value", "near");
    make_file("/back/near/move", "move");
    make_file("/back/near/link", "old link");
    make_file("/back/far/reuse", "old file");
    require(mkdir("/back/near/remove", 0755) == 0, "make lower directory to remove");
    make_file("/back/near/remove/a", "old a");
    make_file("/back/near/remove/b", "old b");
    make_file("/back/near/remove/c", "old c");
    prepare_files();
    require(setxattr("/back/near/sub/value", "user.check", "yes", 3, 0) == 0,
            "set lower attribute");
}

/** Read the merged view and count each directory name once. */
static void layers(void)
{
    struct statfs fs;
    struct dirent *ent;
    DIR *d;
    int value = 0, other = 0, dots = 0;

    require(statfs("/merged", &fs) == 0 && fs.f_type == 0x794c7630, "overlay magic");
    read_file("/merged/sub/value", "near");
    read_file("/merged/sub/other", "other");
    absent("/merged/opaque/hidden");
    d = opendir("/merged/sub");
    require(d != NULL, "open merged directory");
    while ((ent = readdir(d)) != NULL) {
        value += strcmp(ent->d_name, "value") == 0;
        other += strcmp(ent->d_name, "other") == 0;
        dots += strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0;
    }
    require(closedir(d) == 0 && value == 1 && other == 1 && dots == 2, "list merged directory");
    puts("overlay: merged lookup and listing");
}

/** Remove each name of a merged directory as a listing gives it, with room
 * for a few in each call, as `rm -r` does: the listing misses none, so that
 * the directory can be removed after it. */
static void listing(void)
{
    static union {
        struct dirent first;
        char bytes[200];
    } buf;
    int fd = open("/merged/many", O_RDONLY | O_DIRECTORY), removed = 0;
    long n, at;

    require(fd >= 0, "open directory of many names");
    while ((n = syscall(SYS_getdents64, fd, buf.bytes, sizeof(buf.bytes))) > 0) {
        for (at = 0; at < n;) {
            struct dirent *ent = (struct dirent *)(void *)(buf.bytes + at);

            at += ent->d_reclen;
            if (ent->d_name[0] != '.') {
                require(unlinkat(fd, ent->d_name, 0) == 0, "remove a name as it is listed");
                removed++;
            }
        }
    }
    require(n == 0 && close(fd) == 0, "end of the listing");
    require(removed == 2 * LISTED - SHARED, "each name listed once");
    require(rmdir("/merged/many") == 0, "remove the emptied directory");
    absent("/merged/many");
    puts("overlay: names removed while their directory is listed");
}

/** Whether /proc/self/maps shows the mapping at `p` as `path`, by the device
 * and the inode number that a stat of it gives. */
static int maps_show(const void *p, const char *path)
{
    char line[256];
    unsigned long from, to, offset, ino;
    unsigned major, minor;
    struct stat st;
    FILE *f = fopen("/proc/self/maps", "r");
    int shown = 0;

    if (f == NULL || stat(path, &st) != 0) {
        require(0, "open maps");
        return 0;
    }
    while (!shown && fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = '\0';
        shown = sscanf(line, "%lx-%lx %*s %lx %x:%x %lu", &from, &to, &offset, &major, &minor,
                       &ino) == 6 &&
                from <= (unsigned long)p && (unsigned long)p < to && strchr(line, '/') &&
                strcmp(strchr(line, '/'), path) == 0 && major == major(st.st_dev) &&
                minor == minor(st.st_dev) && ino == (unsigned long)st.st_ino;
    }
    fclose(f);
    return shown;
}

/** Run a program of a lower layer, with the word that has it end at once. */
static void run_program(void)
{
    int status;
    pid_t pid = fork();

    if (pid == 0) {
        execl("/merged/program", "program", "end", (char *)NULL);
        _exit(1);
    }
    require(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
                WEXITSTATUS(status) == 42,
            "run a program of a lower layer");
}

/** Map a lower file, whose own pages the mappings show, and copy it up beside
 * them: they keep the lower file, and a mapping made after shows the copy. */
static void mappings(void)
{
    int fd = open("/merged/mapped", O_RDONLY), up;
    char *own, *all, *after;

    require(fd >= 0, "open lower file to map");
    own = mmap(NULL, MAPPED, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    all = mmap(NULL, MAPPED, PROT_READ, MAP_SHARED, fd, 0);
    require(own != MAP_FAILED && all != MAP_FAILED, "map lower file");
    require(own[8999] == 'a' + 8999 % 23 && all[4096] == 'a' + 4096 % 23 && own[MAPPED] == 0,
            "read mapped lower file");
    own[4096] = '!';
    require(all[4096] == 'a' + 4096 % 23, "keep a private store out of the file");
    require(mprotect(all, MAPPED, PROT_READ | PROT_WRITE) < 0 && errno == EACCES,
            "refuse stores to a shared mapping of a file opened to read");
    require(maps_show(own, "/merged/mapped") && maps_show(all, "/merged/mapped"),
            "show mappings by the overlay's file");
    require(close(fd) == 0 && umount("/merged") < 0 && errno == EBUSY,
            "refuse to unmount below a mapping");
    up = open("/merged/mapped", O_RDWR);
    require(up >= 0 && pwrite(up, "?", 1, 0) == 1, "copy up a mapped file");
    require(all[0] == 'a' && own[0] == 'a', "keep the lower file in its mappings");
    after = mmap(NULL, MAPPED, PROT_READ, MAP_SHARED, up, 0);
    require(after != MAP_FAILED && after[0] == '?' && after[1] == 'b', "map the copy");
    require(munmap(after, MAPPED) == 0 && munmap(own, MAPPED) == 0 && munmap(all, MAPPED) == 0 &&
                close(up) == 0,
            "unmap");
    run_program();
    puts("overlay: mappings and a program of the lower layers");
}

/** A file of the overlay open to write, or a mapping left of it, is a writer of
 * the file system of its upper copy, which cannot be made read-only meanwhile,
 * and of the copy, which does not run; one open to read is none. */
static void writers(void)
{
    int fd = open("/merged/written", O_RDWR | O_CREAT, 0755);
    void *map;

    require(fd >= 0 && write(fd, "no program", 10) == 10, "open a file of the overlay to write");
    require(execl("/back/upper/written", "written", (char *)NULL) < 0 && errno == ETXTBSY,
            "refuse to run a copy that the overlay has open to write");
    require(mount(NULL, "/back", NULL, MS_REMOUNT | MS_RDONLY, NULL) < 0 && errno == EBUSY,
            "keep the upper file system writable below a file open to write");
    map = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    require(map != MAP_FAILED && close(fd) == 0, "map the file and close it");
    require(mount(NULL, "/back", NULL, MS_REMOUNT | MS_RDONLY, NULL) < 0 && errno == EBUSY,
            "and below a mapping of it");
    require(munmap(map, 4096) == 0 && (fd = open("/merged/written", O_RDONLY)) >= 0,
            "unmap the file and open it to read");
    require(mount(NULL, "/back", NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0,
            "make the upper file system read-only once nothing writes there");
    require(open("/merged/written", O_WRONLY) < 0 && errno == EROFS,
            "refuse to open to write above it");
    require(mount(NULL, "/back", NULL, MS_REMOUNT, NULL) == 0 && close(fd) == 0 &&
                unlink("/merged/written") == 0,
            "make it writable again");
}

/** Copy up a lower file and verify shared stores and hard-link identity. */
static void copy_up(void)
{
    struct stat st, alias;
    char attr[4], previous[4];
    char *p;
    int old = open("/merged/sub/value", O_RDONLY);
    int fd = open("/merged/sub/value", O_RDWR);

    require(old >= 0 && fd >= 0, "write open copies up");
    require(fstat(fd, &st) == 0 && (st.st_mode & 0777) == 0640, "copy mode");
    require(fgetxattr(fd, "user.check", attr, sizeof(attr)) == 3 && !memcmp(attr, "yes", 3),
            "copy attribute");
    p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    require(p != MAP_FAILED && !memcmp(p, "near", 4), "map copied file");
    p[0] = 'b';
    read_file("/merged/sub/value", "bear");
    require(read(old, previous, sizeof(previous)) == 4 && !memcmp(previous, "near", 4) &&
                close(old) == 0,
            "old reader keeps lower file");
    require(msync(p, 4096, MS_SYNC) == 0 && munmap(p, 4096) == 0, "sync shared mapping");
    require(close(fd) == 0, "close copy");
    read_file("/back/upper/sub/value", "bear");
    read_file("/back/near/sub/value", "near");
    require(link("/merged/sub/value", "/merged/alias") == 0, "link copied file");
    require(stat("/merged/alias", &alias) == 0 && alias.st_ino == st.st_ino && alias.st_nlink == 2,
            "hard-link identity");
    puts("overlay: copy-up, metadata and shared mapping");
}

/** Whether the work directory has a file that the overlay stages. */
static int staged(void)
{
    DIR *dir = opendir("/back/work");
    struct dirent *ent;
    int found = 0;

    require(dir != NULL, "list the work directory");
    while (!found && (ent = readdir(dir)) != NULL) {
        found = strncmp(ent->d_name, "rach2-", 6) == 0;
    }
    closedir(dir);
    return found;
}

/** Copy the lower file `long` up in another process and ask meanwhile for a
 * read-only remount of the file system the copy goes to: how often that was
 * refused. The copy is made whole each time. */
static int remount_beside_copy(void)
{
    int busy = 0, ended = 0, status = -1;
    pid_t pid;

    mount_view();
    pid = fork();
    require(pid >= 0, "fork the process that copies");
    if (pid == 0) {
        _exit(open("/merged/long", O_WRONLY) < 0);
    }
    while (!ended && !staged()) {
        ended = waitpid(pid, &status, WNOHANG) == pid;
    }
    while (!ended && mount(NULL, "/back", NULL, MS_REMOUNT | MS_RDONLY, NULL) < 0) {
        require(errno == EBUSY, "refuse a remount read-only beside a copy");
        busy++;
        ended = waitpid(pid, &status, WNOHANG) == pid;
    }
    require(ended || waitpid(pid, &status, 0) == pid, "wait for the copy");
    errno = 0;
    require(status == 0, "a remount read-only leaves a copy that has begun whole");
    require(mount(NULL, "/back", NULL, MS_REMOUNT, NULL) == 0, "make the disk writable again");
    require(!staged(), "no part of a copy stays in the work directory");
    require(umount("/merged") == 0 && unlink("/back/upper/long") == 0, "take the copy away");
    return busy;
}

/** The file system that an overlay copies a file up to is not made read-only
 * before the copy has ended. */
static void remounts(void)
{
    static char bytes[65536];
    int fd, i, busy = 0;

    require(umount("/merged") == 0, "unmount to add a long file");
    fd = open("/back/near/long", O_WRONLY | O_CREAT | O_EXCL, 0600);
    require(fd >= 0, "create a long lower file");
    for (i = 0; i < 32; i++) {
        require(write(fd, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes), "write the long file");
    }
    require(close(fd) == 0, "close the long file");
    for (i = 0; i < 50 && busy == 0; i++) {
        busy = remount_beside_copy();
    }
    require(busy > 0, "ask for a remount while a copy runs");
    require(unlink("/back/near/long") == 0, "remove the long file");
    mount_view();
}

/** Exhaust the backing store during copy-up, then retry after remount. */
static void interrupted_copy(void)
{
    static char bytes[16384];
    struct statfs space;
    struct stat st;
    int fd, fill, retry;
    size_t i;

    memset(bytes, 'c', sizeof(bytes));
    require(umount("/merged") == 0, "unmount to add copy fixture");
    fd = open("/back/near/large", O_WRONLY | O_CREAT | O_EXCL, 0600);
    require(fd >= 0, "create large lower file");
    for (i = 0; i < 32; i++) {
        require(write(fd, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes), "write large fixture");
    }
    require(close(fd) == 0, "close large fixture");
    require(statfs("/back", &space) == 0 && space.f_bfree > 32, "count backing blocks");
    fill = open("/back/fill", O_RDWR | O_CREAT | O_EXCL, 0600);
    require(fill >= 0 && fallocate(fill, 0, 0, (off_t)(space.f_bfree - 32) * space.f_bsize) == 0,
            "reserve blocks beside the overlay");
    mount_view();
    require(open("/merged/large", O_RDWR) < 0 && errno == ENOSPC, "copy-up out of space");
    absent("/back/upper/large");
    require(stat("/merged/large", &st) == 0 && st.st_size == 32 * (off_t)sizeof(bytes),
            "complete lower file after failed copy");
    require(umount("/merged") == 0 && close(fill) == 0 && unlink("/back/fill") == 0,
            "free the reserve and unmount");
    mount_view();
    retry = open("/merged/large", O_RDWR);
    require(retry >= 0 && fstat(retry, &st) == 0 && st.st_size == 32 * (off_t)sizeof(bytes) &&
                close(retry) == 0,
            "copy file again after remount");
    require(chmod("/merged/large", 0640) == 0 && stat("/back/upper/large", &st) == 0 &&
                (st.st_mode & 07777) == 0640,
            "change the mode of the copy");
    puts("overlay: failed copy leaves the lower file visible");
}

/** Rename and remove lower files, then remount and check the persisted view. */
static void names(void)
{
    struct stat st;

    require(rename("/merged/move", "/merged/sub/moved") == 0, "rename lower file");
    read_file("/merged/sub/moved", "move");
    absent("/merged/move");
    require(lstat("/back/upper/move", &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == 0,
            "persist source whiteout");
    require(unlink("/merged/link") == 0 && link("/merged/alias", "/merged/link") == 0,
            "link over whiteout");
    read_file("/merged/link", "bear");
    require(unlink("/merged/reuse") == 0 && mkdir("/merged/reuse", 0755) == 0,
            "make directory over whiteout");
    require(rmdir("/merged/reuse") == 0, "remove directory over lower file");
    require(mkdir("/merged/source", 0755) == 0, "make upper-only directory");
    make_file("/merged/source/data", "new");
    require(rename("/merged/source", "/merged/reuse") == 0, "move directory over whiteout");
    read_file("/merged/reuse/data", "new");

    require(rmdir("/merged/remove") < 0 && errno == ENOTEMPTY,
            "refuse removal of nonempty merged directory");
    require(unlink("/merged/remove/a") == 0 && unlink("/merged/remove/b") == 0 &&
                unlink("/merged/remove/c") == 0 && rmdir("/merged/remove") == 0,
            "remove directory containing only whiteouts");
    absent("/merged/remove");
    require(unlink("/merged/sub/other") == 0, "whiteout lower file");
    absent("/merged/sub/other");
    require(umount("/merged") == 0, "unmount overlay");
    if (disk) {
        require(umount("/back") == 0, "unmount backing disk");
        mount_disk();
    }
    mount_view();
    absent("/merged/move");
    absent("/merged/sub/other");
    absent("/merged/remove");
    absent("/merged/source");
    read_file("/merged/sub/moved", "move");
    read_file("/merged/reuse/data", "new");
    read_file("/merged/link", "bear");
    read_file("/merged/alias", "bear");
    require(umount("/merged") == 0, "unmount overlay after checking names");
    puts("overlay: whiteouts across a remount");
}

/** Move `stay/dir` to `away` and back until `*stop` is set, and end: 0, or 1
 * after a rename that failed. */
static int mover(const volatile int *stop)
{
    while (!*stop) {
        if (rename("/merged/stay/dir", "/merged/away/dir") != 0 ||
            rename("/merged/away/dir", "/merged/stay/dir") != 0) {
            return 1;
        }
    }
    return 0;
}

/** Open `dir/../file` from `stay` with RESOLVE_BENEATH while another process
 * moves `dir` to `away` and back: each open that succeeds has the file of
 * `stay`, never that of `away`, and some do. */
static void climbs(void)
{
    struct open_how how;
    volatile int *stop =
        mmap(NULL, sizeof(*stop), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    int stay, fd, i, status, in = 0, out = 0;
    struct stat home, st;
    pid_t pid;

    how.flags = O_RDONLY;
    how.mode = 0;
    how.resolve = BENEATH;
    mount_view();
    require(stop != MAP_FAILED, "map the stop flag");
    require(mkdir("/merged/stay", 0755) == 0 && mkdir("/merged/away", 0755) == 0 &&
                mkdir("/merged/stay/dir", 0755) == 0,
            "make the directories to climb in");
    make_file("/merged/stay/file", "in");
    make_file("/merged/away/file", "out");
    stay = open("/merged/stay", O_RDONLY | O_DIRECTORY);
    require(stay >= 0 && stat("/merged/stay/file", &home) == 0, "open the directory to stay in");
    pid = fork();
    require(pid >= 0, "fork the mover");
    if (pid == 0) {
        _exit(mover(stop));
    }
    for (i = 0; i < CLIMBS; i++) {
        fd = (int)syscall(SYS_openat2, stay, "dir/../file", &how, sizeof(how));
        if (fd >= 0) {
            require(fstat(fd, &st) == 0 && close(fd) == 0, "stat an opened file");
            *(st.st_ino == home.st_ino ? &in : &out) += 1;
        } else {
            require(errno == ENOENT || errno == EAGAIN, "open beside a rename");
        }
    }
    *stop = 1;
    require(waitpid(pid, &status, 0) == pid && status == 0, "the mover's renames");
    if (out) {
        fprintf(stderr, "overlay: %d of %d opens left their directory\n", out, in + out);
        errno = 0;
    }
    require(in > 0 && out == 0, "a walk stays below its directory");
    require(close(stay) == 0 && munmap((void *)stop, sizeof(*stop)) == 0 && umount("/merged") == 0,
            "unmount overlay after the climbs");
    puts("overlay: climbs beside a rename stay below their directory");
}

/** Mount a backing tree left between a pending whiteout and its settlement. */
static void pending_whiteout(void)
{
    struct dirent *ent;
    DIR *dir;

    make_file("/back/near/pending", "lower");
    require(setxattr("/back/upper", "trusted.overlay.rach2.whiteout", "pending", 7, 0) == 0,
            "leave pending whiteout on the disk");
    require(mount("overlay", "/merged", "overlay", MS_RDONLY, "lowerdir=/back/upper:/back/near") ==
                0,
            "use a layer with a pending whiteout as a lower");
    absent("/merged/pending");
    dir = opendir("/merged");
    require(dir != NULL, "list a layer with a pending whiteout");
    while ((ent = readdir(dir)) != NULL) {
        require(strcmp(ent->d_name, "pending") != 0, "pending whiteout hides a listing");
    }
    require(closedir(dir) == 0 && umount("/merged") == 0, "unmount read-only overlay");
    mount_view();
    require(mkdir("/merged/pending", 0755) == 0, "replace a pending whiteout with a directory");
    require(rmdir("/merged/pending") == 0 && umount("/merged") == 0,
            "remove the replacement directory");
    printf("overlay: pending whiteout recovered on %s\n", disk);
}

/** Run the layer, copy-up, and namespace checks, then stop the machine; or,
 * run by `run_program` with a word, end. */
int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) {
        return 42;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    prepare();
    mount_view();
    layers();
    listing();
    copy_up();
    mappings();
    writers();
    remounts();
    interrupted_copy();
    names();
    climbs();
    if (disk) {
        pending_whiteout();
    }
    /* no change, done or failed, counts as a writer any more, and every file
     * removed through the overlay is gone */
    require(mount(NULL, "/back", NULL, MS_REMOUNT | MS_RDONLY, NULL) == 0,
            "make the disk read-only after every change");
    require(umount("/back") == 0, "unmount backing layers");
    puts("OVERLAY OK");
    reboot(RB_POWER_OFF);
    return 1;
}
