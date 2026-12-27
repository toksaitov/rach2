/*
 * held.c: a directory that is removed while somebody has it, on the KRFFS boot
 * root and a KRFFS volume of Rach2, or the root and an ext4 volume of Linux, as
 * process 1 of a guest.
 *
 * Each line is `HELD PLACE ROW: ANSWER`, the same on both. The last row of the
 * volume leaves two removed directories to a third that is held, and then the
 * power is cut: the guest says `HELD cut` and waits for its end. With `p.after`
 * on the kernel's line it only mounts and unmounts the volume, which frees what
 * the cut left. held.py starts it and judges.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define DEEP    60 /* the directories of the long row, whose path KRFFS bounds */
#define HOLDERS 3  /* the threads of the load that hold directories */
#define SECONDS 3  /* of the load */

static const char *place;
static char top[64]; /* the directory the rows are in */

static void say(const char *row, const char *answer)
{
    printf("HELD %s %s: %s\n", place, row, answer);
}

/** The word for `ok`, or the errno of what failed. */
static const char *was(int ok)
{
    return ok ? "ok" : strerror(errno);
}

/** As `was`, for a row of `kind`. */
static void tell(const char *kind, const char *row, int ok)
{
    const char *answer = was(ok);
    char text[96];

    snprintf(text, sizeof(text), "%s, %s", kind, row);
    say(text, answer);
}

static int dir_open(const char *path)
{
    return open(path, O_RDONLY | O_DIRECTORY);
}

/** What the held directory `fd`, which was `then`, still answers once its name
 * is gone. */
static void rows_of(const char *kind, int fd, const struct stat *then, const struct stat *up)
{
    char text[300], link[40];
    struct stat st;
    ssize_t n;
    int d;

    tell(kind, "stat", fstat(fd, &st) == 0);
    tell(kind, "the same directory", st.st_ino == then->st_ino && S_ISDIR(st.st_mode));
    tell(kind, "no link", st.st_nlink == 0);
    d = openat(fd, ".", O_RDONLY | O_DIRECTORY);
    tell(kind, "an open of .", d >= 0);
    tell(kind, "a list of it", syscall(SYS_getdents64, d, text, sizeof(text)) >= 0);
    tell(kind, "fsync", fsync(d) == 0);
    close(d);
    tell(kind, "access of .", faccessat(fd, ".", R_OK, 0) == 0);
    tell(kind, "a name in it", fstatat(fd, "x", &st, 0) == 0);
    tell(kind, "a file made in it", openat(fd, "x", O_WRONLY | O_CREAT, 0644) >= 0);
    tell(kind, "a directory made in it", mkdirat(fd, "x", 0755) == 0);
    tell(kind, "a pipe made in it", mknodat(fd, "x", S_IFIFO | 0644, 0) == 0);
    close(open("t", O_WRONLY | O_CREAT, 0644));
    tell(kind, "a file moved into it", renameat(AT_FDCWD, "t", fd, "t") == 0);
    unlink("t");
    tell(kind, "its ..", fstatat(fd, "..", &st, 0) == 0);
    tell(kind, "is where it was", st.st_ino == up->st_ino);
    tell(kind, "chmod", fchmodat(fd, ".", 0700, 0) == 0 && fstatat(fd, ".", &st, 0) == 0);
    tell(kind, "and the mode", (st.st_mode & 07777) == 0700);
    tell(kind, "chown", fchownat(fd, ".", 5, 6, 0) == 0 && fstatat(fd, ".", &st, 0) == 0);
    tell(kind, "and the owner", st.st_uid == 5 && st.st_gid == 6);
    snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    n = readlink(link, text, sizeof(text) - 1);
    text[n < 0 ? 0 : n] = 0;
    say("its link in /proc", n > 0 ? text : strerror(errno));
}

/** A directory held by a descriptor of `flags`, and another of its name. */
static void by_descriptor(const char *kind, int flags)
{
    struct stat then, up, st, now;
    int fd, f;

    mkdir("d", 0755);
    stat("d", &then);
    stat(".", &up);
    fd = open("d", flags | O_DIRECTORY);
    tell(kind, "the removal", rmdir("d") == 0);
    tell(kind, "its name", stat("d", &st) == 0);
    tell(kind, "a second removal", rmdir("d") == 0);
    rows_of(kind, fd, &then, &up);
    tell(kind, "another of its name", mkdir("d", 0755) == 0);
    f = open("d/f", O_RDWR | O_CREAT, 0644);
    tell(kind, "with a file in it", f >= 0 && write(f, "f", 1) == 1);
    stat("d", &st);
    tell(kind, "which is another", st.st_ino != then.st_ino && st.st_nlink != 0);
    tell(kind, "the first is as it was", fstat(fd, &now) == 0 && now.st_ino == then.st_ino);
    tell(kind, "and has not the file", fstatat(fd, "f", &now, 0) == 0);
    tell(kind, "the file's ..", stat("d/f", &now) == 0 && stat("d/..", &now) == 0 &&
                                    now.st_ino == up.st_ino);
    tell(kind, "a removal with the file", rmdir("d") == 0);
    unlink("d/f");
    tell(kind, "one beside the open file", rmdir("d") == 0);
    mkdir("d", 0755);
    close(open("d/f", O_RDWR | O_CREAT, 0644));
    tell(kind, "the first file", pread(f, &st, 9, 0) == 1 && fstat(f, &st) == 0);
    tell(kind, "is not the second", stat("d/f", &now) == 0 && now.st_ino != st.st_ino);
    tell(kind, "and has no link", st.st_nlink == 0 && now.st_nlink == 1);
    close(f);
    close(fd);
    unlink("d/f");
    rmdir("d");
}

/** A working directory. */
static void by_working(void)
{
    char text[300], path[80];
    struct stat then, up, st;

    mkdir("w", 0755);
    stat("w", &then);
    stat(".", &up);
    snprintf(path, sizeof(path), "%s/w", top);
    chdir("w");
    tell("cwd", "the removal", rmdir(path) == 0);
    tell("cwd", "getcwd", syscall(SYS_getcwd, text, sizeof(text)) > 0);
    tell("cwd", "stat", stat(".", &st) == 0 && st.st_ino == then.st_ino && st.st_nlink == 0);
    tell("cwd", "a file made in it", open("x", O_WRONLY | O_CREAT, 0644) >= 0);
    tell("cwd", "its ..", stat("..", &st) == 0 && st.st_ino == up.st_ino);
    tell("cwd", "cd ..", chdir("..") == 0 && syscall(SYS_getcwd, text, sizeof(text)) > 0 &&
                             strcmp(text, top) == 0);
    chdir(top);
}

/** The root of another process, the root of a bind and a descriptor in flight
 * on a socket. */
static void by_others(void)
{
    char control[CMSG_SPACE(sizeof(int))], byte = 0;
    struct iovec iov = {&byte, 1};
    struct msghdr msg = {0};
    struct cmsghdr *c;
    struct stat st;
    int ready[2], go[2], pair[2], fd, status = 0;

    mkdir("r", 0755);
    pipe(ready);
    pipe(go);
    if (fork() == 0) {
        fd = chroot("r") == 0 && chdir("/") == 0;
        write(ready[1], &byte, 1);
        read(go[0], &byte, 1);
        fd = fd && stat("/", &st) == 0 && st.st_nlink == 0 && stat("/..", &st) == 0 &&
             st.st_nlink == 0 && mkdir("/x", 0755) != 0 && errno == ENOENT;
        _exit(!fd);
    }
    read(ready[0], &byte, 1);
    tell("root", "the removal", rmdir("r") == 0);
    write(go[1], &byte, 1);
    wait(&status);
    tell("root", "what the process has", status == 0);
    rmdir("r");
    close(ready[0]);
    close(ready[1]);
    close(go[0]);
    close(go[1]);

    mkdir("b", 0755);
    mkdir("m", 0755);
    tell("bind", "the mount", mount("b", "m", NULL, MS_BIND, NULL) == 0);
    tell("bind", "the removal", rmdir("b") == 0);
    tell("bind", "stat", stat("m", &st) == 0 && st.st_nlink == 0);
    tell("bind", "a directory made in it", mkdir("m/x", 0755) == 0);
    tell("bind", "the unmount", umount("m") == 0);
    rmdir("b");
    tell("bind", "the place", rmdir("m") == 0);

    mkdir("s", 0755);
    socketpair(AF_UNIX, SOCK_DGRAM, 0, pair);
    fd = dir_open("s");
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof(control);
    c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof(fd));
    sendmsg(pair[0], &msg, 0);
    close(fd);
    tell("flight", "the removal", rmdir("s") == 0);
    msg.msg_controllen = sizeof(control);
    recvmsg(pair[1], &msg, 0);
    c = CMSG_FIRSTHDR(&msg);
    memcpy(&fd, CMSG_DATA(c), sizeof(fd));
    tell("flight", "stat", fstat(fd, &st) == 0 && st.st_nlink == 0);
    close(fd);
    close(pair[0]);
    close(pair[1]);
    rmdir("s");
}

/** A long row of directories, all removed, of which the innermost is held. */
static void deep(void)
{
    static ino_t numbers[DEEP + 1];
    static int dirs[DEEP + 1];
    struct stat st;
    char text[64];
    int i, fd, up, gone = 0;

    dirs[0] = dir_open(".");
    for (i = 0; i <= DEEP; i++) {
        if (i > 0) {
            mkdirat(dirs[i - 1], "d", 0755);
            dirs[i] = openat(dirs[i - 1], "d", O_RDONLY | O_DIRECTORY);
        }
        fstat(dirs[i], &st);
        numbers[i] = st.st_ino;
    }
    for (i = DEEP; i > 0; i--) {
        gone += unlinkat(dirs[i - 1], "d", AT_REMOVEDIR) == 0;
        close(dirs[i - 1]);
    }
    fd = dirs[DEEP];
    for (i = DEEP; i > 0; i--) {
        up = openat(fd, "..", O_RDONLY | O_DIRECTORY);
        if (up < 0 || fstat(up, &st) != 0 || st.st_ino != numbers[i - 1]) {
            break;
        }
        close(fd);
        fd = up;
    }
    snprintf(text, sizeof(text), "%d removed, %d climbed", gone, DEEP - i);
    say("a long row", text);
    close(fd);
}

/** The events `fd` has. */
static void events(const char *row, int fd)
{
    static const struct {
        unsigned bit;
        const char *name;
    } names[] = {{IN_DELETE, "delete"},           {IN_DELETE_SELF, "self"}, {IN_IGNORED, "ignored"},
                 {IN_CLOSE_NOWRITE, "close"},     {IN_OPEN, "open"},        {IN_ATTRIB, "attrib"},
                 {IN_CLOSE_WRITE, "close-write"}, {IN_CREATE, "create"},    {IN_UNMOUNT, "unmount"}};
    char buf[4096] __attribute__((aligned(8))), text[300] = "";
    ssize_t n = read(fd, buf, sizeof(buf)), at;
    unsigned i;

    for (at = 0; at < n;) {
        struct inotify_event *e = (void *)(buf + at);

        for (i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
            if (e->mask & names[i].bit) {
                snprintf(text + strlen(text), sizeof(text) - strlen(text), "%s%s%s ",
                         names[i].name, e->len ? " " : "", e->len ? e->name : "");
            }
        }
        at += sizeof(*e) + e->len;
    }
    say(row, text);
}

/** The watches of a directory and of the one it is in. */
static void watched(void)
{
    int in = inotify_init1(IN_NONBLOCK), out = inotify_init1(IN_NONBLOCK), fd;

    mkdir("n", 0755);
    inotify_add_watch(in, "n", IN_ALL_EVENTS);
    inotify_add_watch(out, ".", IN_ALL_EVENTS);
    fd = dir_open("n");
    events("a watch at the open", in);
    events("one above at the open", out);
    rmdir("n");
    events("a watch at the removal", in);
    events("one above at the removal", out);
    close(fd);
    events("a watch at the close", in);
    events("one above at the close", out);
    rmdir("n");
    close(in);
    close(out);
}

/* ---- the load ---- */

static volatile int held[HOLDERS], stop, wrong;
static volatile long made, looks, files;

/** Make a directory of one name again and again, two levels of it, remove both
 * with the inner held, make the names anew, and close it while others look. */
static void *holder(void *arg)
{
    int me = (int)(long)arg, fd;
    char out[16], in[24], file[32];
    struct stat st, now;

    snprintf(out, sizeof(out), "h%d", me);
    snprintf(in, sizeof(in), "%s/d", out);
    snprintf(file, sizeof(file), "%s/f", in);
    while (!stop) {
        if (mkdir(out, 0755) != 0 || mkdir(in, 0755) != 0 || (fd = dir_open(in)) < 0) {
            wrong = errno;
            break;
        }
        fstat(fd, &st);
        held[me] = fd;
        if (rmdir(in) != 0 || rmdir(out) != 0 || mkdir(out, 0755) != 0 || mkdir(in, 0755) != 0) {
            wrong = errno;
            break;
        }
        close(open(file, O_WRONLY | O_CREAT, 0644));
        if (fstat(fd, &now) != 0 || now.st_ino != st.st_ino || now.st_nlink != 0 ||
            fstatat(fd, "f", &now, 0) == 0 || unlink(file) != 0 || rmdir(in) != 0 ||
            rmdir(out) != 0) {
            wrong = errno ? errno : EIO;
            break;
        }
        held[me] = -1;
        close(fd);
        made++;
    }
    return NULL;
}

/** Look from the directories held. */
static void *looker(void *arg)
{
    struct stat st;
    int i, fd;

    for (i = 0; !stop; i = (i + 1) % HOLDERS) {
        fd = held[i];
        if (fd >= 0 && fstatat(fd, "../..", &st, 0) == 0) {
            looks++;
        }
    }
    return arg;
}

/** Make, grow and remove files, so that nodes beside the directories move. */
static void *writer(void *arg)
{
    static char block[3000];
    int i, fd;

    while (!stop) {
        fd = open("grows", O_WRONLY | O_CREAT, 0644);
        for (i = 0; i < 6; i++) {
            write(fd, block, sizeof(block));
            close(open("beside", O_WRONLY | O_CREAT, 0644));
        }
        close(fd);
        unlink("beside");
        unlink("grows");
        files++;
    }
    return arg;
}

static void load(void)
{
    pthread_t t[HOLDERS + 3];
    int i;

    stop = wrong = 0;
    looks = made = files = 0;
    for (i = 0; i < HOLDERS; i++) {
        held[i] = -1;
        pthread_create(&t[i], NULL, holder, (void *)(long)i);
    }
    pthread_create(&t[i++], NULL, looker, NULL);
    pthread_create(&t[i++], NULL, looker, NULL);
    pthread_create(&t[i++], NULL, writer, NULL);
    sleep(SECONDS);
    stop = 1;
    while (i > 0) {
        pthread_join(t[--i], NULL);
    }
    printf("load %s: %ld rows, %ld looks, %ld files\n", place, made, looks, files);
    say("the load", wrong ? strerror(wrong) : made > 0 && looks > 0 ? "ok" : "nothing done");
}

static struct statfs begun;

/** Whether the file system has the free blocks it began with. */
static void all_free(const char *row)
{
    struct statfs now;
    char text[80] = "ok";

    sync();
    statfs(".", &now);
    if (now.f_bfree != begun.f_bfree || now.f_ffree != begun.f_ffree) {
        snprintf(text, sizeof(text), "%ld blocks and %ld nodes lost",
                 (long)(begun.f_bfree - now.f_bfree), (long)(begun.f_ffree - now.f_ffree));
    }
    say(row, text);
}

/** Every row in `dir`. */
static void run(const char *name, const char *dir)
{
    place = name;
    mkdir(dir, 0755);
    chdir(dir);
    snprintf(top, sizeof(top), "%s", dir);
    sync();
    statfs(".", &begun);
    by_descriptor("open", O_RDONLY);
    by_descriptor("O_PATH", O_PATH);
    all_free("the free counts");
    by_working();
    by_others();
    all_free("the free counts after others");
    deep();
    all_free("the free counts after the row");
    watched();
    load();
    all_free("the free counts after the load");
}

/** Three directories, removed, the innermost held for good. */
static void leave(void)
{
    mkdir("a", 0755);
    mkdir("a/b", 0755);
    mkdir("a/b/c", 0755);
    if (dir_open("a/b/c") < 0 || rmdir("a/b/c") != 0 || rmdir("a/b") != 0 || rmdir("a") != 0) {
        say("the last row", strerror(errno));
    }
    sync();
}

/** Load the modules of a Linux guest in their order, and wait for its disk. */
static void modules(void)
{
    char path[32];
    int i, fd;

    for (i = 0; snprintf(path, sizeof(path), "/m/%d.ko", i), (fd = open(path, O_RDONLY)) >= 0;
         i++) {
        syscall(SYS_finit_module, fd, "", 0);
        close(fd);
    }
    for (i = 0; i < 300 && access("/m", F_OK) == 0 && access("/dev/vda", F_OK) != 0; i++) {
        usleep(10000);
    }
}

int main(void)
{
    char line[512] = "";
    int i, fd, after;

    mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    mount("proc", "/proc", "proc", 0, NULL);
    for (i = 0; i < 3; i++) {
        dup2(open("/dev/console", O_RDWR), i);
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    fd = open("/proc/cmdline", O_RDONLY);
    read(fd, line, sizeof(line) - 1);
    close(fd);
    after = strstr(line, "p.after") != NULL;
    modules();
    place = "volume";
    mkdir("/v", 0755);
    if (mount("/dev/disk0", "/v", "krffs", 0, NULL) != 0 &&
        mount("/dev/vda", "/v", "ext4", 0, NULL) != 0) {
        say("the mount", strerror(errno));
    }
    if (after) {
        say("the unmount", was(umount("/v") == 0));
        printf("HELD end\n");
        reboot(RB_POWER_OFF);
    }
    run("root", "/w");
    run("volume", "/v/w");
    leave();
    printf("HELD cut\n");
    pause();
    return 0;
}
