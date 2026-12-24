/*
 * opens: what an open with O_CREAT or O_TRUNC of a file that exists answers,
 * and what it does to the file, on a tmpfs and in /dev/shm.
 *
 * Run as init. Prints a line for each open, the same on every kernel that
 * answers alike, and powers off. The last part has one thread open a name
 * with O_TRUNC while another exchanges it with a second file's, and counts
 * the files cut that the open did not return.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static char dir[64];
static int faults;

static const char *in(const char *name)
{
    static char path[4][128];
    static int at;

    at = (at + 1) & 3;
    snprintf(path[at], sizeof(path[at]), "%s/%s", dir, name);
    return path[at];
}

static void put(const char *name, uid_t uid, mode_t mode, int bytes)
{
    int fd;

    unlink(in(name));
    fd = open(in(name), O_RDWR | O_CREAT | O_EXCL, 0600);
    if (fd < 0 || ftruncate(fd, bytes) != 0 || fchown(fd, uid, uid) != 0 || fchmod(fd, mode) != 0) {
        printf("opens: put %s: %s\n", name, strerror(errno));
        faults++;
    }
    close(fd);
}

static long size_of(const char *name)
{
    struct stat st;

    return stat(in(name), &st) == 0 ? (long)st.st_size : -1;
}

static void try(const char *what, const char *name, int flags)
{
    int fd = open(in(name), flags, 0644);
    int err = fd < 0 ? errno : 0;
    struct stat st;

    memset(&st, 0, sizeof(st));
    if (fd >= 0) {
        fstat(fd, &st);
        close(fd);
    }
    stat(in(name), &st);
    printf("opens: %-10s %-34s %-24s size %ld mode %o\n", dir, what, err ? strerror(err) : "opened",
           (long)st.st_size, (unsigned)st.st_mode);
}

static void as(uid_t uid, void (*what)(void))
{
    pid_t pid;

    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        if (uid && (setgid(uid) != 0 || setuid(uid) != 0)) {
            printf("opens: setuid: %s\n", strerror(errno));
        }
        what();
        fflush(stdout);
        _exit(0);
    }
    waitpid(pid, NULL, 0);
}

static void sticky_opens(void)
{
    try("O_CREAT mine", "mine", O_RDWR | O_CREAT);
    try("O_CREAT the directory's owner's", "root", O_RDWR | O_CREAT);
    try("O_CREAT another's", "other", O_RDWR | O_CREAT);
    try("O_CREAT O_RDONLY another's", "other", O_RDONLY | O_CREAT);
    try("another's", "other", O_RDWR);
    try("O_CREAT O_TRUNC another's", "other", O_RDWR | O_CREAT | O_TRUNC);
    try("O_TRUNC another's", "other", O_WRONLY | O_TRUNC);
    put("other", 0, 0666, 5000);
    try("O_CREAT O_EXCL another's", "other", O_RDWR | O_CREAT | O_EXCL);
    try("O_CREAT a directory", "sub", O_RDONLY | O_CREAT);
    try("O_CREAT a link", "link", O_RDWR | O_CREAT);
    try("O_CREAT O_NOFOLLOW a link", "link", O_RDWR | O_CREAT | O_NOFOLLOW);
    try("O_CREAT a FIFO", "fifo", O_RDWR | O_CREAT | O_NONBLOCK);
    try("O_CREAT below", "sub/file", O_RDWR | O_CREAT);
}

static void trunc_opens(void)
{
    try("O_TRUNC", "a", O_WRONLY | O_TRUNC);
    try("O_TRUNC again", "a", O_RDWR | O_TRUNC);
    try("O_TRUNC O_RDONLY", "b", O_RDONLY | O_TRUNC);
    try("O_TRUNC O_APPEND", "c", O_WRONLY | O_TRUNC | O_APPEND);
    try("O_TRUNC O_CREAT", "d", O_WRONLY | O_TRUNC | O_CREAT);
    try("O_TRUNC no write right", "ro", O_WRONLY | O_TRUNC);
    try("O_TRUNC O_RDONLY no write right", "ro", O_RDONLY | O_TRUNC);
    try("O_TRUNC set-id", "setid", O_WRONLY | O_TRUNC);
    try("O_TRUNC a directory", "sub", O_RDONLY | O_TRUNC);
    try("O_TRUNC missing", "none", O_WRONLY | O_TRUNC);
    try("O_TRUNC O_DIRECTORY", "e", O_WRONLY | O_TRUNC | O_DIRECTORY);
    try("O_TRUNC through a link", "link", O_WRONLY | O_TRUNC);
}

static void events(void)
{
    char buf[4096] __attribute__((aligned(8)));
    int in_fd = inotify_init1(IN_NONBLOCK), i;
    ssize_t n, at;

    put("a", 0, 0644, 5000);
    inotify_add_watch(in_fd, dir, IN_ALL_EVENTS);
    inotify_add_watch(in_fd, in("a"), IN_ALL_EVENTS);
    for (i = 0; i < 3; i++) {
        int fd = open(in("a"), i == 1 ? O_RDWR | O_CREAT : O_WRONLY | O_TRUNC, 0600);

        close(fd);
        n = read(in_fd, buf, sizeof(buf));
        printf("opens: %-10s events %d:", dir, i);
        for (at = 0; at < n;) {
            struct inotify_event *e = (struct inotify_event *)(buf + at);

            printf(" %d:%x%s%s", e->wd, e->mask, e->len ? "/" : "", e->len ? e->name : "");
            at += (ssize_t)sizeof(*e) + (ssize_t)e->len;
        }
        printf("\n");
    }
    close(in_fd);
}

static void others(void)
{
    static const char self[] = "/proc/self/fd/%d";
    char path[64], *m;
    struct stat was, now;
    int fd, m2, i;

    put("t", 0, 0644, 100);
    stat(in("t"), &was);
    usleep(20000);
    close(open(in("t"), O_WRONLY | O_TRUNC));
    stat(in("t"), &now);
    printf("opens: %-10s mtime %s ctime %s blocks %ld\n", dir,
           was.st_mtim.tv_nsec != now.st_mtim.tv_nsec ? "moved" : "kept",
           was.st_ctim.tv_nsec != now.st_ctim.tv_nsec ? "moved" : "kept", (long)now.st_blocks);

    fd = open(in("t"), O_RDWR);
    if (ftruncate(fd, 65536) != 0) {
        faults++;
    }
    m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    for (i = 0; i < 65536; i += 4096) {
        m[i] = 1;
    }
    m2 = open(in("t"), O_RDWR | O_TRUNC);
    i = (int)read(fd, path, 1);
    printf("opens: %-10s mapped file cut: read %d, size %ld\n", dir, i, size_of("t"));
    if (ftruncate(m2, 65536) != 0) {
        faults++;
    }
    for (i = 0; i < 65536 && m[i] == 0; i += 4096) {
    }
    printf("opens: %-10s mapped file grown again: %s\n", dir, i == 65536 ? "zeros" : "old bytes");
    munmap(m, 65536);
    close(m2);
    close(fd);

    fd = memfd_create("sealed", MFD_ALLOW_SEALING);
    if (ftruncate(fd, 5000) != 0 || fcntl(fd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) {
        faults++;
    }
    snprintf(path, sizeof(path), self, fd);
    m2 = open(path, O_RDWR | O_TRUNC);
    printf("opens: %-10s sealed memfd O_TRUNC: %s\n", dir, m2 < 0 ? strerror(errno) : "opened");
    fstat(fd, &now);
    printf("opens: %-10s sealed memfd size %ld\n", dir, (long)now.st_size);
    close(fd);
}

static volatile int stop;

static void *exchange(void *arg)
{
    char a[128], b[128];

    (void)arg;
    snprintf(a, sizeof(a), "%s/x", dir);
    snprintf(b, sizeof(b), "%s/y", dir);
    while (!stop) {
        syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, 2);
    }
    return NULL;
}

/* An open that cuts the file it returns leaves the other as long as it was. */
static void cut_race(void)
{
    char a[128];
    pthread_t t;
    int x, y, i, wrong = 0, failed = 0;

    put("x", 0, 0644, 5000);
    put("y", 0, 0644, 5000);
    x = open(in("x"), O_RDWR);
    y = open(in("y"), O_RDWR);
    snprintf(a, sizeof(a), "%s/x", dir);
    stop = 0;
    pthread_create(&t, NULL, exchange, NULL);
    for (i = 0; i < 20000; i++) {
        int fd = open(a, O_RDWR | O_TRUNC);
        struct stat got, sx, sy;

        if (fd < 0) {
            failed++;
            continue;
        }
        fstat(fd, &got);
        fstat(x, &sx);
        fstat(y, &sy);
        wrong += got.st_size != 0 || (sx.st_ino == got.st_ino ? sy.st_size : sx.st_size) != 5000;
        close(fd);
        if (ftruncate(x, 5000) != 0 || ftruncate(y, 5000) != 0) {
            failed++;
        }
    }
    stop = 1;
    pthread_join(t, NULL);
    close(x);
    close(y);
    printf("opens: %-10s O_TRUNC beside an exchange: %d wrong, %d failed\n", dir, wrong, failed);
    faults += wrong != 0 || failed != 0;
}

static void all(const char *where)
{
    static const char *const names[] = {"a", "b", "c", "d", "e"};
    int level, fd;
    unsigned i;

    snprintf(dir, sizeof(dir), "%s", where);
    chmod(dir, 01777);
    mkdir(in("sub"), 0777);
    chmod(in("sub"), 0777);
    unlink(in("link"));
    if (symlink("target", in("link")) != 0) {
        faults++;
    }
    mkfifo(in("fifo"), 0666);
    if (chown(in("fifo"), 77, 77) != 0) {
        faults++;
    }
    for (level = 0; level <= 2; level++) {
        fd = open("/proc/sys/fs/protected_regular", O_WRONLY);
        if (write(fd, level == 0 ? "0" : level == 1 ? "1" : "2", 1) != 1) {
            faults++;
        }
        close(fd);
        printf("opens: %-10s protected_regular %d\n", dir, level);
        put("mine", 1000, 0666, 5000);
        put("root", 0, 0666, 5000);
        put("other", 77, 0666, 5000);
        put("target", 77, 0666, 5000);
        put("sub/file", 77, 0666, 5000);
        as(1000, sticky_opens);
        put("other", 77, 0666, 5000);
        as(0, sticky_opens);
    }
    put("target", 0, 0644, 5000);
    for (i = 0; i < 5; i++) {
        put(names[i], 1000, 0644, 5000);
    }
    put("ro", 1000, 0444, 5000);
    put("setid", 1000, 04777, 5000);
    as(1000, trunc_opens);
    as(0, trunc_opens);
    events();
    others();
    cut_race();
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);
    mkdir("/dev", 0755);
    mount("dev", "/dev", "devtmpfs", 0, NULL);
    mkdir("/dev/shm", 01777);
    mount("shm", "/dev/shm", "tmpfs", 0, NULL);
    mkdir("/mnt", 0755);
    mount("t", "/mnt", "tmpfs", 0, NULL);
    all("/mnt");
    all("/dev/shm");
    printf("opens: done, %d faults\n", faults);
    sync();
    reboot(RB_POWER_OFF);
    return 0;
}
