/*
 * answers: what calls answer on the first root, a KRFFS image, and on a KRFFS
 * volume, and what each leaves there: files made, written, grown past their
 * place, held without a name, renamed and removed, directories, listings beside
 * removals, mappings, programs, locks, pipes, sockets, loop devices and a full
 * volume. ../krffs.md names the lines that differ from the base's. Run as init
 * with a KRFFS volume as its first disk; powers off.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static const char *where;
static char home[64];
static int line;
static char buf[400000], back[400000];

#define SAY(name, x)                                                                              \
    do {                                                                                          \
        long rc_;                                                                                 \
        errno = 0;                                                                                \
        rc_ = (long)(x);                                                                          \
        printf("answers: %s %d %s: %ld%s%s\n", where, ++line, name, rc_ < 0 ? -1 : rc_,           \
               rc_ < 0 ? " " : "", rc_ < 0 ? strerror(errno) : "");                               \
    } while (0)

/* An open's answer without its number. */
#define OPENED(name, fd)                                                                          \
    do {                                                                                          \
        int fd_ = (fd);                                                                           \
        SAY(name, fd_ < 0 ? (errno = EBADF, -1) : 0);                                             \
    } while (0)

/* An open that nobody uses: its answer, and it is closed. */
#define TRIED(name, x)                                                                            \
    do {                                                                                          \
        int fd_;                                                                                  \
        SAY(name, (fd_ = (x)) < 0 ? -1 : 0);                                                      \
        if (fd_ >= 0) {                                                                           \
            close(fd_);                                                                           \
        }                                                                                         \
    } while (0)

/* The state of a file, by its descriptor or, with fd -1, by its path. */
static void state(const char *name, int fd, const char *p)
{
    struct stat st;
    int rc = fd >= 0 ? fstat(fd, &st) : lstat(p, &st);

    if (rc != 0) {
        printf("answers: %s %d %s: %s\n", where, ++line, name, strerror(errno));
        return;
    }
    printf("answers: %s %d %s: mode %o links %d ids %d:%d size %lld blocks %lld blksize %ld ino %s\n",
           where, ++line, name, (unsigned)st.st_mode, (int)st.st_nlink, (int)st.st_uid,
           (int)st.st_gid, (long long)st.st_size, (long long)st.st_blocks, (long)st.st_blksize,
           st.st_ino ? "set" : "0");
}

/* The sum of the first `size` bytes of a file, so that contents compare. */
static void sum(const char *name, int fd)
{
    unsigned h = 5381;
    ssize_t n, i;
    off_t at = 0;

    while ((n = pread(fd, back, sizeof(back), at)) > 0) {
        for (i = 0; i < n; i++) {
            h = h * 33 ^ (unsigned char)back[i];
        }
        at += n;
    }
    printf("answers: %s %d %s: %lld bytes, sum %08x%s%s\n", where, ++line, name, (long long)at, h,
           n < 0 ? " " : "", n < 0 ? strerror(errno) : "");
}

/* Write all of it: a kernel may take less in one call. */
static long whole(int fd, const char *from, long size, long at)
{
    long done = 0;
    ssize_t n;

    while (done < size && (n = pwrite(fd, from + done, size - done, at + done)) > 0) {
        done += n;
    }
    return done;
}

static int put(const char *p, int size, int byte)
{
    int fd = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644);

    memset(buf, byte, size);
    if (fd >= 0 && whole(fd, buf, size, 0) != size) {
        printf("answers: %s %d put %s: short\n", where, ++line, p);
    }
    return fd;
}

static int compare(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The names in a directory, sorted. */
static void names(const char *name, const char *p)
{
    char *all[400];
    int n = 0, i;
    DIR *d = opendir(p);
    struct dirent *e;

    if (!d) {
        printf("answers: %s %d %s: %s\n", where, ++line, name, strerror(errno));
        return;
    }
    while ((e = readdir(d)) && n < 400) {
        char one[300];

        snprintf(one, sizeof(one), "%s/%d", e->d_name, e->d_type);
        all[n++] = strdup(one);
    }
    closedir(d);
    qsort(all, n, sizeof(all[0]), compare);
    printf("answers: %s %d %s: %d names", where, ++line, name, n);
    for (i = 0; i < n; i++) {
        if (n < 40) {
            printf(" %s", all[i]);
        }
        free(all[i]);
    }
    printf("\n");
}

/* Where /proc says that a descriptor's file is. */
static void place(const char *name, int fd)
{
    char p[64], to[300];
    ssize_t n;

    snprintf(p, sizeof(p), "/proc/self/fd/%d", fd);
    n = readlink(p, to, sizeof(to) - 1);
    to[n > 0 ? n : 0] = 0;
    printf("answers: %s %d %s: %s\n", where, ++line, name, n < 0 ? strerror(errno) : to);
}

static int ran(const char *p)
{
    int st;
    pid_t pid = fork();

    if (pid == 0) {
        execl(p, p, "child", (char *)NULL);
        _exit(100 + errno);
    }
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
}

static void files(void)
{
    struct timespec t[2] = {{1000, 5}, {2000, 6}};
    struct stat st, st2;
    struct statfs sf;
    int a, b, c, i, size;

    TRIED("open of nothing", open("no", O_RDONLY));
    TRIED("open in nothing", open("no/no", O_CREAT | O_RDWR, 0644));
    a = open("a", O_CREAT | O_EXCL | O_RDWR, 0640);
    OPENED("create", a);
    TRIED("create again", open("a", O_CREAT | O_EXCL | O_RDWR, 0640));
    TRIED("open through a file", open("a/b", O_RDONLY));
    TRIED("open of a file as a directory", open("a", O_RDONLY | O_DIRECTORY));
    state("the new file", a, 0);
    memset(buf, 'a', sizeof(buf));
    SAY("write", write(a, buf, 100));
    SAY("write at 5000", pwrite(a, buf, 100, 5000));
    state("written", a, 0);
    sum("written", a);
    b = put("b", 3000, 'b');
    c = put("c", 7000, 'c');
    /* a cannot grow in place now. */
    for (size = 20000; size <= 260000; size *= 3) {
        SAY("grow past a neighbour", whole(a, buf, size, 6000));
        sum("a", a);
        sum("b", b);
    }
    fstat(a, &st);
    stat("a", &st2);
    SAY("one inode number by both", st.st_ino == st2.st_ino && st.st_dev == st2.st_dev);
    SAY("ftruncate", ftruncate(a, 1234));
    sum("cut", a);
    SAY("ftruncate up", ftruncate(a, 40000));
    sum("grown", a);
    SAY("ftruncate below 0", ftruncate(a, -1));
    SAY("truncate", truncate("b", 10));
    sum("b", b);
    SAY("truncate of a directory", truncate(".", 10));
    SAY("lseek hole", lseek(a, 0, SEEK_HOLE));
    SAY("lseek data", lseek(a, 0, SEEK_DATA));
    SAY("fallocate", fallocate(a, 0, 0, 50000));
    SAY("fallocate, a hole", fallocate(a, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, 4096));
    SAY("fsync", fsync(a));
    SAY("fdatasync", fdatasync(a));
    SAY("syncfs", syncfs(a));
    SAY("chmod", chmod("a", 04711));
    SAY("fchmod", fchmod(b, 0600));
    SAY("chown", chown("a", 7, 8));
    SAY("lchown", lchown("b", 9, -1));
    state("a", -1, "a");
    state("b", -1, "b");
    SAY("utimensat", utimensat(AT_FDCWD, "a", t, 0));
    stat("a", &st);
    SAY("its time", st.st_mtime);
    SAY("a write that clears set-ID", pwrite(a, "x", 1, 0));
    state("a", -1, "a");
    SAY("setxattr", setxattr("a", "user.k", "v", 1, 0));
    SAY("getxattr", getxattr("a", "user.k", back, 10));
    SAY("listxattr", listxattr("a", back, 10));
    SAY("statfs", statfs("a", &sf));
    printf("answers: %s %d statfs: type %lx bsize %ld blocks %ld files %ld namelen %ld\n", where,
           ++line, (long)sf.f_type, (long)sf.f_bsize, (long)sf.f_blocks, (long)sf.f_files,
           (long)sf.f_namelen);
    SAY("link", link("a", "a2"));
    SAY("link of nothing", link("no", "a2"));
    SAY("symlink", symlink("a", "l"));
    SAY("mknod of a device", mknod("dev", S_IFCHR | 0600, 0x103));
    SAY("mknod of a file", mknod("node", S_IFREG | 0600, 0));
    TRIED("O_TMPFILE", open(".", O_TMPFILE | O_RDWR, 0600));
    i = open("a", O_RDONLY | O_DIRECT);
    OPENED("O_DIRECT", i);
    close(i);
    i = open("a", O_PATH);
    OPENED("O_PATH", i);
    SAY("a read of it", read(i, back, 1));
    place("its place", i);
    close(i);
    i = open("b", O_RDWR | O_APPEND);
    SAY("an append", write(i, "appended", 8));
    sum("b", i);
    close(i);
    i = open("b", O_RDWR | O_TRUNC);
    state("O_TRUNC", i, 0);
    close(i);
    i = open("/dev/null", O_WRONLY);
    lseek(a, 0, SEEK_SET);
    SAY("sendfile", sendfile(i, a, NULL, 3000));
    close(i);
    SAY("copy_file_range", copy_file_range(a, &(off_t){0}, b, &(off_t){0}, 9000, 0));
    sum("b", b);
    close(a);
    close(b);
    close(c);
}

static void renames(void)
{
    struct stat st, st2;
    int a, b, fd, i;
    char name[300];

    a = open("a", O_RDWR);
    b = open("b", O_RDWR);
    fstat(a, &st);
    place("a", a);
    SAY("rename", rename("a", "a new name"));
    place("a", a);
    stat("a new name", &st2);
    SAY("one file", st.st_size == st2.st_size && st.st_mode == st2.st_mode);
    SAY("rename to itself", rename("b", "b"));
    SAY("rename of nothing", rename("no", "b"));
    SAY("rename over a held file", rename("a new name", "b"));
    place("the file that was there", b);
    state("the file that was there", b, 0);
    sum("the file that was there", b);
    SAY("a write to it", pwrite(b, "kept", 4, 12000));
    sum("it", b);
    sum("the file over it", a);
    close(b);
    SAY("exchange", syscall(SYS_renameat2, AT_FDCWD, "b", AT_FDCWD, "c", 2));
    SAY("no replace", syscall(SYS_renameat2, AT_FDCWD, "b", AT_FDCWD, "c", 1));
    SAY("no replace, free", syscall(SYS_renameat2, AT_FDCWD, "b", AT_FDCWD, "b2", 1));
    names("names", ".");
    close(a);
    SAY("unlink", unlink("b2"));
    SAY("unlink again", unlink("b2"));
    a = put("held", 5000, 'h');
    SAY("unlink of a held file", unlink("held"));
    state("held", a, 0);
    place("held", a);
    SAY("grow it", whole(a, buf, 100000, 0));
    sum("held", a);
    TRIED("open of its name", open("held", O_RDONLY));
    fd = put("held", 10, 'n');
    sum("another of its name", fd);
    sum("held", a);
    snprintf(name, sizeof(name), "/proc/self/fd/%d", a);
    i = open(name, O_RDONLY);
    OPENED("open of it by /proc", i);
    sum("by /proc", i);
    close(i);
    close(a);
    close(fd);
    memset(name, 'n', 255);
    name[255] = 0;
    fd = open(name, O_CREAT | O_RDWR, 0644);
    OPENED("a name of 255", fd);
    close(fd);
    SAY("unlink of it", unlink(name));
    name[255] = 'n';
    name[256] = 0;
    TRIED("a name of 256", open(name, O_CREAT | O_RDWR, 0644));
}

static void directories(void)
{
    char p[64], cwd[300];
    int fd, d, i, n, seen;
    struct dirent *e;

    SAY("mkdir", mkdir("d", 0750));
    SAY("mkdir again", mkdir("d", 0750));
    SAY("mkdir in it", mkdir("d/e", 0755));
    state("d", -1, "d");
    state("d/e", -1, "d/e");
    SAY("rmdir of a full one", rmdir("d"));
    SAY("rmdir of a file", rmdir("c"));
    SAY("rmdir of .", rmdir("d/."));
    SAY("unlink of a directory", unlink("d"));
    SAY("rename into itself", rename("d", "d/e/d"));
    SAY("rename of a file over a directory", rename("c", "d"));
    SAY("rename of a directory over a file", rename("d", "c"));
    SAY("rename over a full directory", (mkdir("d2", 0755), rename("d2", "d")));
    SAY("rename over an empty directory", rename("d2", "d/e"));
    SAY("rename of a directory", rename("d", "g"));
    rmdir("d2");
    rmdir("d/e");
    rmdir("d");
    mkdir("g", 0755);
    mkdir("g/e", 0755);
    fd = put("g/e/f", 100, 'f');
    place("a file in it", fd);
    sum("a file in it", fd);
    SAY("chdir", chdir("g/e"));
    SAY("getcwd", getcwd(cwd, sizeof(cwd)) ? 0 : -1);
    printf("answers: %s %d %s\n", where, ++line, cwd);
    names("..", "..");
    SAY("stat of ..", stat("../e", &(struct stat){0}));
    SAY("unlink in it", unlink("f"));
    close(fd);
    SAY("rmdir of the working directory", rmdir("../e"));
    SAY("getcwd", getcwd(cwd, sizeof(cwd)) ? 0 : -1);
    SAY("chdir ..", chdir(".."));
    SAY("chdir", chdir(home));
    names("names", ".");
    d = open("g/e", O_RDONLY | O_DIRECTORY);
    OPENED("open of a directory", d);
    SAY("rmdir of an open one", rmdir("g/e"));
    TRIED("create in it", openat(d, "x", O_CREAT | O_RDWR, 0644));
    close(d);
    TRIED("a directory to write", open("g", O_RDWR));
    d = open("g", O_RDONLY);
    SAY("read of a directory", read(d, back, 10));
    close(d);
    mkdir("m", 0755);
    for (i = 0; i < 120; i++) {
        sprintf(p, "m/file %d", i);
        close(put(p, 50 + i, i));
    }
    names("many", "m");
    /* Removal between two reads of the listing: no name that stays is lost. */
    d = open("m", O_RDONLY | O_DIRECTORY);
    seen = 0;
    i = 0;
    while ((n = syscall(SYS_getdents64, d, back, 512)) > 0) {
        int at;

        for (at = 0; at < n; at += e->d_reclen) {
            e = (struct dirent *)(back + at);
            if (e->d_name[0] != '.') {
                seen++;
                snprintf(p, sizeof(p), "m/%.60s", e->d_name);
                unlink(p);
            }
        }
    }
    SAY("listing beside removals", n);
    SAY("names seen", seen);
    SAY("rewind", lseek(d, 0, SEEK_SET));
    close(d);
    names("many", "m");
    SAY("rmdir", rmdir("m"));
    SAY("rmdir", rmdir("g/e"));
    SAY("rmdir", rmdir("g"));
}

static void memory(void)
{
    char *m, *p;
    int fd, fd2;
    int c = open("c", O_RDONLY);

    fd = put("map", 9000, 'm');
    m = mmap(NULL, 12288, PROT_READ, MAP_PRIVATE, fd, 0);
    SAY("a private mapping", m == MAP_FAILED ? -1 : m[100] * 1000 + m[8999] + m[9001]);
    p = mmap(NULL, 12288, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    SAY("a shared mapping to write", p == MAP_FAILED ? -1 : 0);
    if (p != MAP_FAILED) {
        memset(p, 'p', 5000);
        SAY("msync", msync(p, 12288, MS_SYNC));
        sum("the file", fd);
        SAY("write below it", pwrite(fd, "zz", 2, 1));
        SAY("and in memory", p[1] * 1000 + p[3]);
        /* The file moves: the mapping stays on it. */
        fd2 = put("behind", 5000, 'q');
        SAY("grow", whole(fd, buf, 200000, 9000));
        SAY("in memory", p[1] * 1000 + p[9500]);
        p[4] = 'w';
        SAY("rename", rename("map", "map2"));
        SAY("unlink", unlink("map2"));
        p[5] = 'w';
        SAY("msync without a name", msync(p, 12288, MS_SYNC));
        sum("the file", fd);
        munmap(p, 12288);
        close(fd2);
        unlink("behind");
    }
    munmap(m, 12288);
    close(fd);
    p = mmap(NULL, 4096, PROT_READ | PROT_EXEC, MAP_PRIVATE, c, 0);
    SAY("a mapping to run", p == MAP_FAILED ? -1 : p[0]);
    munmap(p, 4096);
    close(c);
    unlink("map");
}

static void programs(void)
{
    int in = open("/sbin/init", O_RDONLY), out = open("prog", O_CREAT | O_RDWR, 0755), fd;
    ssize_t n;
    off_t at = 0;
    char to[300];

    while ((n = read(in, back, sizeof(back))) > 0) {
        if (whole(out, back, n, at) != n) {
            printf("answers: %s: prog: short\n", where);
        }
        at += n;
    }
    close(in);
    SAY("exec of a file open to write", ran("./prog"));
    close(out);
    SAY("exec", ran("./prog"));
    fd = open("prog", O_RDONLY);
    snprintf(to, sizeof(to), "/proc/self/fd/%d", fd);
    SAY("rename", rename("prog", "prog2"));
    SAY("exec by its descriptor", ran(to));
    SAY("exec without x", (chmod("prog2", 0644), ran("./prog2")));
    chmod("prog2", 0755);
    SAY("unlink", unlink("prog2"));
    SAY("exec without a name", ran(to));
    close(fd);
    fd = open("script", O_CREAT | O_WRONLY, 0755);
    SAY("a script", write(fd, "#!/sbin/init child\n", 19));
    close(fd);
    SAY("exec of it", ran("./script"));
    unlink("script");
    SAY("exec of a directory", ran("."));
}

static void kinds(void)
{
    struct sockaddr_un sun = {AF_UNIX, "sock"};
    struct flock fl = {F_WRLCK, SEEK_SET, 0, 0, 0};
    int a, b, s, s2, r, w;
    pid_t pid;
    char got[10];

    a = open("lock", O_CREAT | O_RDWR, 0644);
    b = open("lock", O_RDWR);
    SAY("flock", flock(a, LOCK_EX | LOCK_NB));
    SAY("flock by another", flock(b, LOCK_EX | LOCK_NB));
    SAY("grow", whole(a, buf, 90000, 0));
    SAY("flock by another", flock(b, LOCK_EX | LOCK_NB));
    SAY("OFD lock", fcntl(a, F_OFD_SETLK, &fl));
    fl.l_pid = 0;
    SAY("OFD lock by another", fcntl(b, F_OFD_SETLK, &fl));
    unlink("lock");
    r = open("lock", O_CREAT | O_RDWR, 0644);
    SAY("flock of a new file of the name", flock(r, LOCK_EX | LOCK_NB));
    fl.l_pid = 0;
    SAY("OFD lock of it", fcntl(r, F_OFD_SETLK, &fl));
    close(r);
    close(a);
    SAY("flock after the close", flock(b, LOCK_EX | LOCK_NB));
    close(b);
    unlink("lock");

    SAY("mkfifo", mkfifo("fifo", 0600));
    state("fifo", -1, "fifo");
    r = open("fifo", O_RDONLY | O_NONBLOCK);
    w = open("fifo", O_WRONLY | O_NONBLOCK);
    SAY("write", write(w, "through", 7));
    SAY("read", read(r, got, sizeof(got)));
    unlink("fifo");
    mkfifo("fifo", 0600);
    TRIED("a new pipe of the name", open("fifo", O_WRONLY | O_NONBLOCK));
    SAY("write to the old one", write(w, "through", 7));
    close(w);
    close(r);
    unlink("fifo");

    s = socket(AF_UNIX, SOCK_STREAM, 0);
    SAY("bind", bind(s, (struct sockaddr *)&sun, sizeof(sun)));
    SAY("listen", listen(s, 5));
    state("socket", -1, "sock");
    s2 = socket(AF_UNIX, SOCK_STREAM, 0);
    SAY("bind again", bind(s2, (struct sockaddr *)&sun, sizeof(sun)));
    SAY("connect", connect(s2, (struct sockaddr *)&sun, sizeof(sun)));
    close(s2);
    SAY("rename", rename("sock", "sock2"));
    strcpy(sun.sun_path, "sock2");
    s2 = socket(AF_UNIX, SOCK_STREAM, 0);
    SAY("connect by the new name", connect(s2, (struct sockaddr *)&sun, sizeof(sun)));
    close(s2);
    SAY("unlink", unlink("sock2"));
    s2 = socket(AF_UNIX, SOCK_STREAM, 0);
    SAY("connect to nothing", connect(s2, (struct sockaddr *)&sun, sizeof(sun)));
    /* The first socket still listens: its old name must not lead to it. */
    strcpy(sun.sun_path, "sock");
    r = socket(AF_UNIX, SOCK_STREAM, 0);
    SAY("bind another to its first name", bind(r, (struct sockaddr *)&sun, sizeof(sun)));
    w = socket(AF_UNIX, SOCK_STREAM, 0);
    SAY("connect to that one", connect(w, (struct sockaddr *)&sun, sizeof(sun)));
    close(w);
    close(r);
    unlink("sock");
    strcpy(sun.sun_path, "sock2");
    SAY("bind to the free name", bind(s2, (struct sockaddr *)&sun, sizeof(sun)));
    r = socket(AF_UNIX, SOCK_STREAM, 0);
    SAY("connect to one that does not listen", connect(r, (struct sockaddr *)&sun, sizeof(sun)));
    close(r);
    close(s);
    close(s2);
    r = socket(AF_UNIX, SOCK_STREAM, 0);
    SAY("connect to a closed one", connect(r, (struct sockaddr *)&sun, sizeof(sun)));
    close(r);
    unlink("sock2");

    a = inotify_init1(IN_NONBLOCK);
    close(put("w", 10, 'w'));
    SAY("a watch", inotify_add_watch(a, "w", IN_ALL_EVENTS) > 0);
    SAY("a watch of the directory", inotify_add_watch(a, ".", IN_ALL_EVENTS) > 0);
    close(put("w", 60000, 'w'));
    rename("w", "w2");
    unlink("w2");
    {
        ssize_t n = read(a, back, sizeof(back)), at;

        for (at = 0; at < n;) {
            struct inotify_event *e = (struct inotify_event *)(back + at);

            printf("answers: %s %d event %d %x %s\n", where, ++line, e->wd, e->mask,
                   e->len ? e->name : "");
            at += sizeof(*e) + e->len;
        }
    }
    close(a);
    pid = fork();
    if (pid == 0) {
        setgid(1000);
        setuid(1000);
        TRIED("another user's create", open("other", O_CREAT | O_RDWR, 0644));
        SAY("another user's unlink", unlink("c"));
        SAY("another user's chmod", chmod("c", 0777));
        fflush(stdout);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}

static void loops(void)
{
    int ctl = open("/dev/loop-control", O_RDWR), n, l, fd;
    char dev[32];

    fd = put("image", 102400, 'i');
    n = ctl < 0 ? -1 : ioctl(ctl, LOOP_CTL_GET_FREE);
    snprintf(dev, sizeof(dev), "/dev/loop%d", n);
    l = open(dev, O_RDWR);
    OPENED("a loop device", l);
    SAY("a file for it", ioctl(l, LOOP_SET_FD, fd));
    SAY("a write to it", pwrite(l, buf, 4096, 4096));
    SAY("fsync", fsync(l));
    sum("the file", fd);
    SAY("grow the file", whole(fd, buf, 204800, 102400));
    SAY("a read of it", pread(l, back, 4096, 4096));
    SAY("rename of the file", rename("image", "image2"));
    SAY("unlink of the file", unlink("image2"));
    SAY("a read of it", pread(l, back, 4096, 0));
    SAY("its end", ioctl(l, LOOP_CLR_FD, 0));
    close(l);
    close(fd);
    close(ctl);
    unlink("image2");
}

static void full(void)
{
    struct statfs a, b;
    int fd = open("full", O_CREAT | O_RDWR, 0644), n = 0;
    ssize_t got;

    statfs(".", &a);
    memset(buf, 'f', sizeof(buf));
    while ((got = write(fd, buf, 50000)) == 50000) {
        n++;
    }
    printf("answers: %s %d full: %s\n", where, ++line, got < 0 ? strerror(errno) : "short");
    TRIED("a new file then", open("one more", O_CREAT | O_RDWR, 0644));
    SAY("a mkdir then", mkdir("one", 0755));
    SAY("writes", n > 0);
    SAY("unlink", unlink("full"));
    close(fd);
    unlink("one more");
    rmdir("one");
    statfs(".", &b);
    SAY("all of it is free again", a.f_bfree == b.f_bfree);
}

static void all(const char *name, const char *at)
{
    struct statfs a, b;

    where = name;
    line = 0;
    SAY("chdir", chdir(at));
    SAY("mkdir", mkdir("work", 0755));
    snprintf(home, sizeof(home), "%s/work", at);
    SAY("chdir", chdir(home));
    statfs(".", &a);
    files();
    renames();
    directories();
    memory();
    programs();
    kinds();
    loops();
    full();
    names("left", ".");
    unlink("c");
    unlink("held");
    unlink("node");
    unlink("a2");
    unlink("l");
    names("left", ".");
    statfs(".", &b);
    SAY("nothing is lost", a.f_bfree == b.f_bfree ? 0 : (long)(a.f_bfree - b.f_bfree));
    chdir("..");
    SAY("rmdir", rmdir("work"));
    chdir("/");
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) {
        return 42;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/dev", 0755);
    mkdir("/proc", 0755);
    mkdir("/v", 0755);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    all("root", "/tmp");
    where = "volume";
    SAY("mount", mount("/dev/disk0", "/v", "krffs", 0, ""));
    all("volume", "/v");
    SAY("umount", umount("/v"));
    SAY("mount to read", mount("/dev/disk0", "/v", "krffs", MS_RDONLY, ""));
    TRIED("a create", open("/v/x", O_CREAT | O_RDWR, 0644));
    names("names", "/v");
    SAY("umount", umount("/v"));
    printf("answers: end\n");
    reboot(RB_POWER_OFF);
    return 0;
}
